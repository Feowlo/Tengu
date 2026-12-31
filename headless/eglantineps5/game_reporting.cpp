// SPDX-License-Identifier: GPL-3.0-or-later
#include "game_reporting.h"
#include "achievement_request.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
#include <stdexcept>
#include <utility>

#include "common/string_util.h"

#include "../game_reports_session.h"
#include "../system_keyboard.h"
#include "version.h"

namespace Eden {
namespace {
namespace Reports = GameReports;

constexpr std::size_t kMostAnswer = 64u << 10;
constexpr auto kFirst = std::chrono::seconds(20); // a player who only passes through the menu asks nothing of the network
constexpr auto kAgain = std::chrono::minutes(5);  // (what may be sent then is for the queue's own waits to say)

std::int64_t Now() { return static_cast<std::int64_t>(std::time(nullptr)); }
bool There() { return Achievements::Sharing::kCanSend && !Reports::kServer.empty() && FilesystemAccess(); }
} // namespace

GameReporting::GameReporting() {
    if (!There()) return;
    Refresh();
    pthread_attr_t attributes;
    pthread_t thread{};
    if (pthread_attr_init(&attributes) != 0) return;
    // 2 MiB of stack, as the other downloads' (the console's default is small).
    if (pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
        pthread_create(&thread, &attributes, [](void* self) -> void* {
            static_cast<GameReporting*>(self)->Run();
            return nullptr;
        }, this) == 0)
        thread_ = thread;
    pthread_attr_destroy(&attributes);
}

GameReporting::~GameReporting() {
    {
        const std::lock_guard lock(lock_);
        stop_ = true;
    }
    wake_.notify_all();
    if (thread_) pthread_join(*thread_, nullptr);
}

void GameReporting::Refresh() {
    const Reports::State state = Reports::Look(Reports::Folder());
    const Reports::Choice choice = Reports::ReadChoice(Reports::Folder());
    open_ = state.open;
    yes_ = choice == Reports::Choice::yes;
    answered_ = choice != Reports::Choice::open;
    unasked_ = choice == Reports::Choice::open &&
               std::any_of(state.queue.begin(), state.queue.end(), [](const Reports::Item& item) { return item.crash; });
}

void GameReporting::Run() {
    RunBelowAll();
    const Reports::Client client{Reports::Folder(), std::string{Reports::kServer}, Now, [this] { return !stop_.load(); },
                                 [this](const std::string& url, const std::string* post) {
                                     return Ask({.most = kMostAnswer, .content_type = "text/plain", .no_redirect = true, .timeout_ms = 15000}, url, post, stop_);
                                 }};
    for (bool first = true;; first = false) {
        std::string wanted;
        {
            std::unique_lock lock(lock_);
            wake_.wait_for(lock, first ? std::chrono::duration_cast<std::chrono::seconds>(kFirst) : kAgain, [this] { return stop_ || again_; });
            if (stop_) return;
            again_ = false;
            wanted = std::exchange(waited_for_, {});
        }
        Reports::Outcome outcome;
        try {
            const std::string said = Reports::Round(client, wanted, &outcome);
            if (!said.empty()) std::fprintf(stderr, "EDEN_GAME_REPORTS %s\n", said.c_str());
            Refresh();
        } catch (const std::exception& error) { // (out of memory: tried again later)
            std::fprintf(stderr, "EDEN_GAME_REPORTS %s\n", error.what());
            outcome.why = "offline";
        }
        if (stop_ || wanted.empty()) continue;
        const std::lock_guard lock(lock_);
        sent_ = {sent_.revision + 1, false, outcome.taken, outcome.gone, outcome.why};
    }
}

bool GameReporting::in_use() { return There(); }

std::string GameReporting::site() { return std::string{Reports::kServer.substr(Reports::kServer.find("//") + 2)}; }

pe::ui::ReportStart GameReporting::last_start(std::uint64_t title_id) {
    Reports::Session last = Reports::LastStart(Reports::Folder(), Reports::TitleOf(title_id));
    if (last.of.title.empty()) return {};
    pe::ui::ReportStart start{true, Reports::VersionOf(last.of.version), std::move(last.of.mods), last.of.frames, last.of.target};
    if (last.of.settings) {
        start.settings.emplace();
        for (std::size_t i = 0; i < std::size(Reports::kSettings); ++i)
            if (std::find(last.of.settings->begin(), last.of.settings->end(), Reports::kSettings[i]) != last.of.settings->end()) start.settings->push_back(static_cast<int>(i));
    }
    return start;
}

void GameReporting::send(const pe::ui::ReportDraft& draft) {
    const std::string title = Reports::TitleOf(draft.title_id);
    // Its name is the one it had when it ran: the menu's may be made from its file's name, which is nobody's business.
    Reports::Said said{{title, Reports::LastStart(Reports::Folder(), title).of.name, draft.version, kAppVersion, draft.mods, draft.frames, draft.target}, {}, {}, draft.note, draft.after};
    if (draft.status >= 0 && draft.status < static_cast<int>(std::size(Reports::kStatuses))) said.status = Reports::kStatuses[draft.status];
    if (draft.settings) {
        said.of.settings.emplace();
        for (const int one : *draft.settings)
            if (one >= 0 && one < static_cast<int>(std::size(Reports::kSettings))) said.of.settings->emplace_back(Reports::kSettings[one]);
    }
    for (const int one : draft.problems)
        if (one >= 0 && one < static_cast<int>(std::size(Reports::kProblems))) said.problems.emplace_back(Reports::kProblems[one]);
    const std::string number = There() ? Reports::AddReport(Reports::Folder(), said, Now()) : std::string{};
    {
        const std::lock_guard lock(lock_);
        // (Without the thread it waits for the next start.)
        const bool goes = !number.empty() && thread_.has_value();
        sent_ = {sent_.revision + 1, goes, false, number.empty(), goes ? "" : number.empty() ? "disk" : "offline"};
        if (goes) waited_for_ = number, again_ = true;
    }
    wake_.notify_all();
}
pe::ui::ReportSent GameReporting::sent() {
    const std::lock_guard lock(lock_);
    return sent_;
}

bool GameReporting::set_crash_reports(bool on) {
    if (!Reports::WriteChoice(Reports::Folder(), on)) return false;
    Refresh();
    {
        const std::lock_guard lock(lock_);
        again_ = again_ || on;
    }
    wake_.notify_all();
    return true;
}

std::optional<std::string> GameReporting::ask_note(const std::string& now, const std::atomic<bool>& stop) {
    TextRequest request;
    request.title = u"What should others know?";
    request.initial = Common::UTF8ToUTF16(now);
    request.max_length = Reports::kNoteLetters;
    const auto answer = AskSystemKeyboard(request, stop);
    if (answer.outcome == TextOutcome::unavailable) throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != TextOutcome::accepted) return std::nullopt;
    return Reports::Plain(Common::UTF16ToUTF8(answer.text), Reports::kNoteLetters);
}

} // namespace Eden
