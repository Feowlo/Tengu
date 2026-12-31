// SPDX-License-Identifier: GPL-3.0-or-later
#include "update_notice.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <utility>

#include "app_name.h"
#include "diagnostics.h"
#include "storage_paths.h"
#include "update_check/self_update.h"
#include "update_check/update_check.h"
#ifdef EDEN_DEV_PROFILE
#include <fstream>
#endif

// The kit's paths, the app's own (update_check/eden_paths.h): after elevation /app0 and /download0
// are gone, so they follow storage_paths.h.
extern "C" const char* eden_self_update_path(int which) {
    static const std::string helper = Eden::AppFile("self-updater.elf");
    static const std::string param = Eden::AppFile("sce_sys/param.json");
    static const std::string cache = Eden::ConfigFile("update-check.cache");
    return which == 0 ? helper.c_str() : which == 1 ? param.c_str() : cache.c_str();
}

namespace Eden::UpdateNotice {
namespace {
// libcurl and OpenSSL want more stack than a default thread of the console has.
constexpr std::size_t kStackSize = 1024 * 1024;

std::mutex lock;
bool found = false;  // an offer nobody has been told about yet
bool asked_for = false;  // and the player asked for the check that found it
self_update_check_result answer = SELF_UPDATE_UNKNOWN;
self_update_offer offer{};
self_update_job job{};  // zero until the first Begin, as the kit asks
bool begun = false;
// The check: one thread at a time; what arrives while it runs is done after it.
bool running = false;
bool pending = false;
bool pending_ask = false;   // ask GitHub even if the kept answer is fresh
bool pending_user = false;  // the player asked: the offer is put before them
int wanted_channel = UPDATE_CHECK_DEFAULT_CHANNEL;
Status last;
// The first stable release: not seen yet, seen (the player is to be told), or told. Kept in a
// small file of its own, which only this file writes.
enum class Stable { none, seen, told };
Stable stable = Stable::none;
bool stable_read = false;

// With the lock held.
Stable KnownStable() {
    if (stable_read) return stable;
    stable_read = true;
    if (std::FILE* file = std::fopen(ConfigFile("update-stable").c_str(), "rb")) {
        const int first = std::fgetc(file);
        stable = first == 't' ? Stable::told : first == 's' ? Stable::seen : Stable::none;
        std::fclose(file);
    }
    return stable;
}

// With the lock held.
void KeepStable(Stable state) {
    stable = state;
    stable_read = true;
    if (std::FILE* file = std::fopen(ConfigFile("update-stable").c_str(), "wb")) {
        std::fputs(state == Stable::told ? "told" : "seen", file);
        std::fclose(file);
    }
}

const char* ResultName(self_update_check_result result) {
    static const char* const names[] = {"available", "up-to-date", "unknown", "not-installable", "no-release"};
    return static_cast<unsigned>(result) < 5 ? names[result] : "?";
}

#ifdef EDEN_DEV_PROFILE
// Development: update-offer.txt in the app folder replaces GitHub's answer (also the rule that the
// ZIP is the repository's own), so the update can be tried before there is a newer release. Five
// lines, as the boilerplate's example takes them: the new content version, the release's name,
// its ZIP on GitHub, its SHA-256, its size in bytes; any further lines are the release notes.
bool DevelopmentOffer(self_update_offer& out) {
    std::ifstream file(AppFile("update-offer.txt"));
    std::string available, version, artifact, sha256, size;
    if (!file || !std::getline(file, available) || !std::getline(file, version) || !std::getline(file, artifact) ||
        !std::getline(file, sha256) || !std::getline(file, size))
        return false;
    self_update_offer filled{};
    if (!update_check_read_param(AppFile("sce_sys/param.json").c_str(), filled.title, filled.installed)) return false;
    std::snprintf(filled.name, sizeof(filled.name), EDEN_APP_NAME);
    std::snprintf(filled.available, sizeof(filled.available), "%s", available.c_str());
    std::snprintf(filled.version, sizeof(filled.version), "%s", version.c_str());
    std::snprintf(filled.artifact, sizeof(filled.artifact), "%s", artifact.c_str());
    std::snprintf(filled.sha256, sizeof(filled.sha256), "%s", sha256.c_str());
    filled.size = std::strtoull(size.c_str(), nullptr, 10);
    std::string notes, line;
    while (std::getline(file, line)) notes += (notes.empty() ? "" : "\n") + line;
    std::snprintf(filled.notes, sizeof(filled.notes), "%s", notes.c_str());
    // As for a real release, only a newer version is offered (content versions compare as text).
    if (std::strcmp(filled.available, filled.installed) <= 0) return false;
    out = filled;
    return true;
}
#endif

// What one check means for the screens. Called with the lock held.
void Publish(self_update_check_result state, const self_update_offer& result, bool user) {
    if (result.checked != 0) last.checked = result.checked;
    last.version.clear();
    const bool older = result.available[0] != '\0' && std::strcmp(result.available, result.installed) < 0;
    switch (state) {
    case SELF_UPDATE_AVAILABLE: last.state = State::available; break;
    case SELF_UPDATE_UP_TO_DATE: last.state = older ? State::ahead : State::up_to_date; break;
    case SELF_UPDATE_NO_RELEASE: last.state = State::no_release; break;
    case SELF_UPDATE_NOT_INSTALLABLE: last.state = State::unusable; break;
    default: last.state = State::failed; break;
    }
    if (last.state == State::available || last.state == State::ahead)
        last.version = result.version[0] == 'v' || result.version[0] == 'V' ? result.version + 1 : result.version;
    // No answer leaves what was found before; any other answer replaces it.
    if (state == SELF_UPDATE_UNKNOWN) return;
    answer = state;
    found = state == SELF_UPDATE_AVAILABLE;
    asked_for = user;
    if (found) offer = result;
}

void* Check(void*) {
    // (The offer is large: not on this thread's stack.)
    const auto result = std::make_unique<self_update_offer>();
    for (;;) {
        int channel;
        bool ask, user;
        {
            const std::lock_guard guard(lock);
            if (!pending) {
                running = false;
                return nullptr;
            }
            pending = false;
            channel = wanted_channel;
            ask = std::exchange(pending_ask, false);
            user = std::exchange(pending_user, false);
        }
        self_update_check_result state = self_update_check_self(channel, ask ? 1 : 0, result.get());
#ifdef EDEN_DEV_PROFILE
        if (DevelopmentOffer(*result)) {
            Report("update check", "Development: update-offer.txt replaces GitHub's answer");
            state = SELF_UPDATE_AVAILABLE;
        }
#endif
        char line[400];
        std::snprintf(line, sizeof(line), "channel=%s result=%s installed=%s available=%s version=%s size=%llu%s%s",
                      channel == UPDATE_CHANNEL_STABLE ? "stable" : "beta", ResultName(state),
                      result->installed[0] ? result->installed : "-", result->available[0] ? result->available : "-",
                      result->version[0] ? result->version : "-", static_cast<unsigned long long>(result->size),
                      result->why[0] ? ": " : "", result->why);
        Report("update check", line);
        bool probe;
        {
            const std::lock_guard guard(lock);
            // Another channel was chosen meanwhile: this answer is not shown.
            if (channel == wanted_channel) Publish(state, *result, user);
            // Who is on Stable knows about it.
            if (channel == UPDATE_CHANNEL_STABLE && result->has_release && KnownStable() != Stable::told)
                KeepStable(Stable::told);
            probe = channel == UPDATE_CHANNEL_BETA && KnownStable() == Stable::none;
        }
        // On Beta, until there is a stable release: is there one now? As often as the check above.
        if (probe) {
            (void)self_update_check_self(UPDATE_CHANNEL_STABLE, ask ? 1 : 0, result.get());
            std::snprintf(line, sizeof(line), "a stable release: %s%s%s", result->has_release ? "yes" : "no",
                          result->why[0] ? ": " : "", result->why);
            Report("update check", line);
            const std::lock_guard guard(lock);
            if (result->has_release && KnownStable() == Stable::none) KeepStable(Stable::seen);
        }
    }
}

// Asks for a check, with the lock held.
void Request(int channel, bool ask, bool user) {
    wanted_channel = channel;
    pending = true;
    pending_ask = pending_ask || ask;
    pending_user = pending_user || user;
    if (ask) last.state = State::checking;
    if (running) return;
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) return;
    pthread_attr_setstacksize(&attributes, kStackSize);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    running = pthread_create(&thread, &attributes, Check, nullptr) == 0;
    if (!running) {
        Report("update check", "The thread could not start");
        last.state = State::failed;
    }
    pthread_attr_destroy(&attributes);
}

Phase FromKit(self_update_phase phase) {
    switch (phase) {
    case SELF_UPDATE_STARTING: return Phase::starting;
    case SELF_UPDATE_DOWNLOADING: return Phase::downloading;
    case SELF_UPDATE_UNPACKING: return Phase::unpacking;
    case SELF_UPDATE_READY: return Phase::ready;
    case SELF_UPDATE_APPLYING: return Phase::applying;
    case SELF_UPDATE_CANCELLED: return Phase::cancelled;
    case SELF_UPDATE_FAILED: return Phase::failed;
    default: return Phase::idle;
    }
}
} // namespace

void Start(int channel, bool opening) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point looked{};
    static bool any = false;
    const std::lock_guard guard(lock);
    // Back from a game in the same process: what this process knows is recent enough.
    if (!opening && any && Clock::now() - looked < std::chrono::seconds(SELF_UPDATE_ASK_AGAIN_SECONDS)) return;
    any = true;
    looked = Clock::now();
    Request(channel, opening, false);
}

void CheckNow(int channel) {
    const std::lock_guard guard(lock);
    Request(channel, true, true);
}

void ChannelChanged(int channel) {
    const std::lock_guard guard(lock);
    found = false;
    answer = SELF_UPDATE_UNKNOWN;
    last = {};
    Request(channel, true, true);
}

Status LastCheck() {
    const std::lock_guard guard(lock);
    return last;
}

bool StableAvailable() {
    const std::lock_guard guard(lock);
    return KnownStable() != Stable::none;
}

bool TakeStableNote() {
    const std::lock_guard guard(lock);
    if (KnownStable() != Stable::seen) return false;
    KeepStable(Stable::told);
    return true;
}

bool Take(Offer* out) {
    const std::lock_guard guard(lock);
    if (!found) return false;
    found = false;
    if (out) {
        out->installable = answer == SELF_UPDATE_AVAILABLE;
        out->version = offer.version[0] != '\0' ? offer.version : offer.available;
        out->available = offer.available;
        out->size = offer.size;
        out->notes = offer.notes;
        out->notes_truncated = offer.notes_truncated != 0;
        out->asked = asked_for;
    }
    return true;
}

bool Begin() {
    const std::lock_guard guard(lock);
    if (answer != SELF_UPDATE_AVAILABLE) return false;
    if (begun) self_update_finish(&job);
    begun = self_update_start(&job, self_update_console(), &offer) == 1;
    Report("update", begun ? ("Updating to " + std::string(offer.available)).c_str() : "The update could not begin");
    return begun;
}

Progress Poll() {
    Progress progress;
    const std::lock_guard guard(lock);
    if (!begun) return progress;
    self_update_status status{};
    self_update_poll(&job, &status);
    progress.phase = FromKit(status.phase);
    progress.done = status.done;
    progress.total = status.total;
    progress.time_left = status.time_left;
    progress.error = status.error;
    return progress;
}

void Cancel() {
    const std::lock_guard guard(lock);
    if (begun) self_update_cancel(&job);
}

bool Apply() {
    const std::lock_guard guard(lock);
    if (!begun) return false;
    const bool going = self_update_apply(&job) == 1;
    Report("update", going ? "Staged: the helper replaces the files once Tengu has closed"
                           : "The helper did not take the go-ahead");
    return going;
}

void Finish() {
    const std::lock_guard guard(lock);
    if (!begun) return;
    self_update_finish(&job);
    begun = false;
}
} // namespace Eden::UpdateNotice
