// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of the update check (update_check/): GitHub's answer for the newest release, as this
// app reads it, with a platform that answers from memory instead of the network.
#include "update_check/self_update.h"
#include "update_check/update_check.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
const std::string kRepo = "https://github.com/" UPDATE_CHECK_REPO_OWNER "/" UPDATE_CHECK_REPO_NAME;
const std::string kDigest = "sha256:" + std::string(64, 'a');

// What the platform answers and what it was asked.
struct Fake {
    int failed = 0;  // fetch's result: not 0 is offline
    int status = 200;
    std::string body;
    std::string etag = "W/\"one\"";
    std::string asked_url;
    std::string asked_etag;
    std::string cache;
    std::string stable_cache;
    int asked = 0;
    uint64_t now = 1'800'000'000;
};

int Fetch(void* user, const char* url, const char* etag, char* body, size_t capacity, size_t* length, int* status,
          char* new_etag, size_t new_etag_size) {
    Fake& fake = *static_cast<Fake*>(user);
    ++fake.asked;
    fake.asked_url = url;
    fake.asked_etag = etag;
    if (fake.failed != 0) return fake.failed;
    assert(fake.body.size() <= capacity);
    std::memcpy(body, fake.body.data(), fake.body.size());
    *length = fake.body.size();
    *status = fake.status;
    std::snprintf(new_etag, new_etag_size, "%s", fake.etag.c_str());
    return 0;
}

int LoadCache(void* user, int channel, char* data, size_t capacity, size_t* length) {
    const Fake& fake = *static_cast<Fake*>(user);
    const std::string& cache = channel == UPDATE_CHANNEL_STABLE ? fake.stable_cache : fake.cache;
    if (cache.empty() || cache.size() > capacity) return 0;
    std::memcpy(data, cache.data(), cache.size());
    *length = cache.size();
    return 1;
}

int SaveCache(void* user, int channel, const char* data, size_t length) {
    Fake& fake = *static_cast<Fake*>(user);
    (channel == UPDATE_CHANNEL_STABLE ? fake.stable_cache : fake.cache).assign(data, length);
    return 1;
}

uint64_t Now(void* user) { return static_cast<Fake*>(user)->now; }

self_update_offer offer;

self_update_check_result Check(Fake& fake, const char* installed = "01.000.040", int channel = UPDATE_CHANNEL_STABLE,
                               int ask = 1) {
    self_update_platform platform{};
    platform.fetch = Fetch;
    platform.load_cache = LoadCache;
    platform.save_cache = SaveCache;
    platform.unix_time = Now;
    platform.user = &fake;
    return self_update_check(&platform, channel, ask, "PPSA73648", installed, &offer);
}

std::string Asset(const std::string& name, const std::string& digest = kDigest, const std::string& url = "",
                  const std::string& size = "1000") {
    std::string json = "{\"name\":\"" + name + "\",\"uploader\":{\"name\":\"x\"},\"size\":" + size;
    if (!digest.empty()) json += ",\"digest\":\"" + digest + "\"";
    return json + ",\"browser_download_url\":\"" + (url.empty() ? kRepo + "/releases/download/v1.000.050/" + name : url) + "\"}";
}

const std::string kZip = "Tengu-v1.000.050.zip";

std::string Release(const std::string& tag, const std::vector<std::string>& assets, const std::string& body = "null",
                    const std::string& more = "") {
    std::string json = "{\"url\":\"https://api.github.com/x\",\"tag_name\":\"" + tag + "\",\"draft\":false,\"prerelease\":false" + more;
    json += ",\"assets\":[";
    for (size_t i = 0; i < assets.size(); ++i) json += (i ? "," : "") + assets[i];
    return json + "],\"body\":" + body + "}";
}

self_update_check_result Answer(const std::string& json, const char* installed = "01.000.040") {
    Fake fake;
    fake.body = json;
    return Check(fake, installed);
}

// Refused: nothing to download, and the log is told why.
void Refused(const std::string& json, const char* why) {
    assert(Answer(json) == SELF_UPDATE_NOT_INSTALLABLE);
    if (!std::strstr(offer.why, why)) std::fprintf(stderr, "reason: %s\n", offer.why);
    assert(std::strstr(offer.why, why) && offer.artifact[0] == '\0' && offer.sha256[0] == '\0' && offer.size == 0);
}
} // namespace

int main() {
    // The app's content version (sce_sys/param.json) is NN.NNN.NNN; a tag may carry a "v" and one
    // leading digit.
    unsigned parts[3];
    char version[12];
    assert(update_check_version_parse("01.000.040", parts) == 1 && parts[0] == 1 && parts[1] == 0 && parts[2] == 40);
    assert(update_check_version_from_tag("v1.000.060", version) && std::strcmp(version, "01.000.060") == 0);
    assert(update_check_version_from_tag("1.000.060", version) && std::strcmp(version, "01.000.060") == 0);
    assert(update_check_version_from_tag("v11.000.060", version) && std::strcmp(version, "11.000.060") == 0);
    assert(!update_check_version_from_tag("dev-1234567", version) && !update_check_version_from_tag("v1.0", version));

    // A newer release: the request is the repository's newest release, and the offer is complete.
    Fake fake;
    fake.body = Release("v1.000.050", {Asset("SHA256SUMS"), Asset(kZip), Asset("symbols.elf", "")});
    assert(Check(fake) == SELF_UPDATE_AVAILABLE);
    assert(fake.asked == 1 && fake.asked_url == UPDATE_CHECK_STABLE_URL && fake.asked_etag.empty());
    assert(std::strcmp(offer.available, "01.000.050") == 0 && std::strcmp(offer.version, "v1.000.050") == 0);
    assert(offer.size == 1000 && std::string(offer.sha256) == std::string(64, 'a') && offer.why[0] == '\0');
    assert(std::string(offer.artifact) == kRepo + "/releases/download/v1.000.050/" + kZip);
    assert(offer.notes[0] == '\0' && !offer.notes_truncated);
    // The numbers compare as numbers, field by field.
    assert(Answer(Release("1.000.050", {Asset(kZip)}), "01.000.049") == SELF_UPDATE_AVAILABLE);

    // The same release, or an older one than this build.
    assert(Answer(Release("v1.000.050", {Asset(kZip)}), "01.000.050") == SELF_UPDATE_UP_TO_DATE);
    assert(Answer(Release("v1.000.050", {Asset(kZip)}), "01.001.000") == SELF_UPDATE_UP_TO_DATE);

    // No repository or no release yet; GitHub's limit; offline; another status: quiet.
    for (const int status : {404, 403, 429, 301, 500}) {
        Fake quiet;
        quiet.status = status;
        quiet.body = "{\"message\":\"Not Found\"}";
        assert(Check(quiet) == (status == 404 ? SELF_UPDATE_NO_RELEASE : SELF_UPDATE_UNKNOWN));
        assert(offer.why[0] != '\0' && offer.artifact[0] == '\0');
        assert((offer.checked != 0) == (status == 404));
    }
    Fake offline;
    offline.failed = -10007;
    assert(Check(offline) == SELF_UPDATE_UNKNOWN);

    // Broken or unexpected answers.
    const std::string whole = Release("v1.000.050", {Asset(kZip)});
    assert(Answer(whole.substr(0, whole.size() - 1)) == SELF_UPDATE_UNKNOWN);
    assert(Answer("<html>sign in to this network</html>") == SELF_UPDATE_UNKNOWN);
    assert(Answer("[]") == SELF_UPDATE_UNKNOWN);
    assert(Answer("{\"tag_name\":\"v1.000.050\",\"prerelease\":true,\"assets\":[]}") == SELF_UPDATE_UNKNOWN);
    // The same file under the updater's name goes first, wherever it stands; each at most once.
    const std::string mine = "Tengu-update-v1.000.050.zip";
    for (const auto& both : {std::vector<std::string>{Asset(kZip), Asset(mine)}, {Asset(mine), Asset(kZip)}, {Asset(mine)}}) {
        assert(Answer(Release("v1.000.050", both)) == SELF_UPDATE_AVAILABLE);
        assert(std::string(offer.artifact) == kRepo + "/releases/download/v1.000.050/" + mine);
    }
    Refused(Release("v1.000.050", {Asset(kZip), Asset(mine), Asset(mine)}), "several");
    Refused(Release("v1.000.050", {Asset(kZip), Asset("Tengu-update-v1.000.049.zip")}), "version");
    Refused(Release("nightly", {Asset(kZip)}), "tag");

    // What is not installed.
    Refused(Release("v1.000.050", {Asset(kZip, "")}), "digest");
    Refused(Release("v1.000.050", {Asset(kZip, "sha1:" + std::string(64, 'a'))}), "digest");
    Refused(Release("v1.000.050", {Asset(kZip, "sha256:abc")}), "digest");
    Refused(Release("v1.000.050", {Asset("Tengu.zip"), Asset("Tengu-v1.000.050.zip.sig")}), "package's name");
    Refused(Release("v1.000.050", {}), "package's name");
    Refused(Release("v1.000.050", {Asset(kZip), Asset("Tengu-v1.000.049.zip")}), "version");
    Refused(Release("v1.000.050", {Asset(kZip), Asset(kZip)}), "several");
    Refused(Release("v1.000.050", {Asset(kZip, kDigest, "https://github.com/someone/else/releases/download/v1/" + kZip)}), "release file");
    Refused(Release("v1.000.050", {Asset(kZip, kDigest, "https://example.com/" + kZip)}), "release file");
    Refused(Release("v1.000.050", {Asset(kZip, kDigest, kRepo + "/releases/download/../../../x/" + kZip)}), "release file");
    Refused(Release("v1.000.050", {Asset(kZip, kDigest, "", "3000000000")}), "larger");
    Refused(Release("v1.000.050", {Asset(kZip, kDigest, "", "null")}), "size");

    // The notes: Markdown to plain lines.
    assert(Answer(Release("v1.000.050", {Asset(kZip)},
                          "\"## New\\r\\n* **One** `thing`, see [the page](https://example.com/a)\\r\\n> [!WARNING]\\r\\n> Careful\"")) ==
           SELF_UPDATE_AVAILABLE);
    assert(std::string(offer.notes) == "New\n- One thing, see the page\nWarning: Careful" && !offer.notes_truncated);
    // Long notes are cut at 4,000 characters, never inside one; longer than the buffer too.
    for (const size_t count : {size_t{4000}, size_t{4001}, size_t{40000}}) {
        std::string notes = "\"";
        for (size_t i = 0; i < count; ++i) notes += "é";
        assert(Answer(Release("v1.000.050", {Asset(kZip)}, notes + "\"")) == SELF_UPDATE_AVAILABLE);
        assert(std::strlen(offer.notes) == 2 * std::min<size_t>(count, 4000));
        assert((offer.notes_truncated != 0) == (count > 4000));
    }

    // The answer is kept with its ETag: asked again with it, and 304 gives the same offer.
    Fake cached;
    cached.body = whole;
    assert(Check(cached) == SELF_UPDATE_AVAILABLE && offer.checked == cached.now);
    assert(cached.stable_cache == "uc2 1 1800000000 1800000000 " + cached.etag + "\n" + whole && cached.cache.empty());
    cached.status = 304;
    cached.body.clear();
    cached.now += 60;
    assert(Check(cached) == SELF_UPDATE_AVAILABLE && cached.asked_etag == cached.etag && offer.size == 1000);
    assert(offer.checked == cached.now);
    // A kept answer cut short is not asked about.
    cached.stable_cache.resize(cached.stable_cache.size() - 5);
    assert(Check(cached) == SELF_UPDATE_UNKNOWN && cached.asked_etag.empty());

    // Back from a game: GitHub is not asked again for a few hours, the kept answer is read.
    Fake later;
    later.body = whole;
    assert(Check(later) == SELF_UPDATE_AVAILABLE);
    const uint64_t first = later.now;
    later.now += SELF_UPDATE_ASK_AGAIN_SECONDS - 1;
    later.failed = -1;
    assert(Check(later, "01.000.040", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_AVAILABLE && later.asked == 1);
    assert(offer.checked == first);
    // Then it is; offline is quiet, keeps the answer, and counts as asked.
    later.now += 1;
    assert(Check(later, "01.000.040", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_UNKNOWN && later.asked == 2);
    assert(offer.checked == first);
    assert(Check(later, "01.000.040", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_AVAILABLE && later.asked == 2);
    // A clock set back counts as long ago.
    later.now = first - 100;
    assert(Check(later, "01.000.040", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_UNKNOWN && later.asked == 3);
    // Never answered: asked a short while ago is not asked again.
    Fake never;
    never.status = 403;
    assert(Check(never) == SELF_UPDATE_UNKNOWN);
    assert(Check(never, "01.000.040", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_UNKNOWN && never.asked == 1);

    // The beta channel: the list, pre-releases included; the highest that can be installed.
    const auto entry = [](const std::string& number, const std::string& more = "", const std::string& digest = kDigest) {
        const std::string name = "Tengu-v" + number + ".zip";
        std::string json = "{\"tag_name\":\"v" + number + "\"" + more + ",\"body\":\"notes of " + number + "\",\"assets\":[";
        return json + Asset(name, digest, kRepo + "/releases/download/v" + number + "/" + name) + "]}";
    };
    const auto list = [](const std::vector<std::string>& releases) {
        std::string json = "[";
        for (size_t i = 0; i < releases.size(); ++i) json += (i ? "," : "") + releases[i];
        return json + "]";
    };
    const std::string pre = ",\"prerelease\":true", full = ",\"prerelease\":false";
    Fake beta;
    beta.body = list({entry("1.000.090", ",\"draft\":true"), "17", "{\"tag_name\":\"nightly\",\"assets\":[]}",
                      entry("1.000.080", pre, ""), entry("1.000.045", full), entry("1.000.070", pre),
                      entry("1.000.060", full), "{\"no\":\"tag\"}"});
    assert(Check(beta, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_AVAILABLE);
    assert(beta.asked_url == UPDATE_CHECK_BETA_URL && std::strcmp(offer.available, "01.000.070") == 0);
    assert(std::strcmp(offer.notes, "notes of 1.000.070") == 0 && offer.why[0] == '\0' && offer.size == 1000);
    // Never an older version than installed, pre-release or not.
    assert(Check(beta, "01.000.090", UPDATE_CHANNEL_BETA) == SELF_UPDATE_UP_TO_DATE && offer.artifact[0] == '\0');
    // Only a broken newer one: said why, nothing offered.
    assert(Check(beta, "01.000.075", UPDATE_CHANNEL_BETA) == SELF_UPDATE_NOT_INSTALLABLE);
    assert(std::strstr(offer.why, "digest") && std::strcmp(offer.available, "01.000.080") == 0 && offer.artifact[0] == '\0');
    // No list, only drafts, no repository; a list cut short; an object where the list belongs.
    for (const std::string& empty : {list({}), list({entry("1.000.090", ",\"draft\":true")})}) {
        Fake none;
        none.body = empty;
        assert(Check(none, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_NO_RELEASE);
    }
    Fake gone;
    gone.status = 404;
    assert(Check(gone, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_NO_RELEASE);
    for (const std::string& bad : {beta.body.substr(0, beta.body.size() - 1), whole}) {
        Fake broken;
        broken.body = bad;
        assert(Check(broken, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_UNKNOWN);
    }
    for (const int status : {403, 429}) {
        Fake limited;
        limited.status = status;
        assert(Check(limited, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_UNKNOWN && std::strstr(offer.why, "limit"));
    }

    // The channel changes: the other channel's kept answer and ETag are not used.
    Fake console;
    console.body = beta.body;
    assert(Check(console, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_AVAILABLE);
    console.status = 404;
    console.body.clear();
    assert(Check(console, "01.000.070", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_NO_RELEASE);
    assert(console.asked == 2 && console.asked_url == UPDATE_CHECK_STABLE_URL && console.asked_etag.empty());
    // "No stable version yet" is kept like any answer.
    assert(Check(console, "01.000.070", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_NO_RELEASE && console.asked == 2);
    // A newer beta than the first stable one: up to date until a stable one is higher.
    console.status = 200;
    console.body = whole;  // v1.000.050
    assert(Check(console, "01.000.070") == SELF_UPDATE_UP_TO_DATE && std::strcmp(offer.available, "01.000.050") == 0);
    assert(Check(console, "01.000.040") == SELF_UPDATE_AVAILABLE);

    // Is there a stable release yet? Asked beside Beta's check, with a kept answer of its own.
    Fake probe;
    probe.body = beta.body;
    assert(Check(probe, "01.000.040", UPDATE_CHANNEL_BETA) == SELF_UPDATE_AVAILABLE);
    const std::string betas = probe.cache;
    probe.status = 404;
    assert(Check(probe, "01.000.040", UPDATE_CHANNEL_STABLE) == SELF_UPDATE_NO_RELEASE && !offer.has_release);
    assert(Check(probe, "01.000.040", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_NO_RELEASE && probe.asked == 2);
    probe.status = 200;
    probe.body = whole;
    probe.now += SELF_UPDATE_ASK_AGAIN_SECONDS;
    // One that is older than the app, or can't be installed, is a stable release all the same.
    assert(Check(probe, "01.000.090", UPDATE_CHANNEL_STABLE, 0) == SELF_UPDATE_UP_TO_DATE && offer.has_release);
    probe.failed = -1;
    assert(Check(probe, "01.000.040", UPDATE_CHANNEL_STABLE) == SELF_UPDATE_UNKNOWN && offer.has_release);
    assert(probe.cache == betas);

    // The download's hosts: GitHub, and only after a redirect its release file host.
    assert(self_update_url_allowed((kRepo + "/releases/download/v1/x.zip").c_str(), 0));
    assert(!self_update_url_allowed("https://release-assets.githubusercontent.com/x", 0));
    assert(self_update_url_allowed("https://release-assets.githubusercontent.com/x", 1));
    assert(!self_update_url_allowed("https://api.github.com/repos/x", 0));

    std::puts("update check: both channels, newer/same/older, quiet answers, refused releases, notes, kept answer PASS");
    return 0;
}
