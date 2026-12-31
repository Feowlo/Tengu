// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The console memory size a game gets: 4 GB, as on the console, or the 6 and 8 GB of the
// core's larger memory layouts, which heavy mods (higher resolutions, texture packs) can need.
// Library > Game settings > System > Console memory chooses Auto (the default), 4, 6 or 8 GB for a
// game. Second-generation games are not concerned: the core always gives them their 12 GB.
//
// Auto starts a game at 4 GB, which is what games are made for, and goes up only when it must:
//
// - Ahead of time, for the game's mods (ModsSize): a mod folder can say what it needs in a file
//   named memory-size.txt, holding 6 or 8 (the size in GB; "6 GB" is read too), and mods whose
//   game files (romfs) add up to more than kLargeMods start at 6 GB. 8 GB is never chosen from
//   the files' size alone.
// - After the game ran out of memory (Grow): the kernel refused a memory request for want of
//   memory (svcSetHeapSize, svcMapPhysicalMemory: out of resource, out of memory or limit reached;
//   boot_watch.h) and the start failed after it, or the game stopped within kRecentMs of it. The
//   next size (6, then 8) is kept for the game and its set of mods and version, the game starts
//   again at once with it, and the launcher says so the next time it opens ("This game needed
//   more memory. It now starts with 6 GB."). At 8 GB, or with a size chosen by hand, a failure is
//   reported as before.
//
// The cost on the console: the guest's memory is backed where it is used (src/memory_pages.cpp,
// AllocateGuestMemoryWhereUsed): a larger size reserves address space and a few bytes of tables
// per 2 MiB, and holds nothing of the pool until the game writes to it. What a game does use
// shares the pool with the graphics memory, as at 4 GB (docs/GUEST-MEMORY-SWAP.md). Sizes are
// capped (HostLimit) so that the size and kHostReserve for the graphics and the emulator fit in
// the pool; with the guest's memory taken whole (the fastmem window, a development switch) a
// larger size would be held from the start, and Auto stays at 4 GB.
//
// In the settings file, per game ("games/<title>"): "memory_size" is "4gb", "6gb" or "8gb" when
// chosen by hand (absent: Auto); "memory_auto" holds what Auto learned: "needs", the size each set
// of mods and version needed (at most kKeptSets), and "last" and "why", the size of the game's
// last start on Auto above 4 GB and why ("needed" or "mods"), which the launcher shows. The
// launcher's notice waits in "memory_notice".
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "boot_watch.h"
#include "diagnostics.h"
#include "mods.h"
#include "packed_name.h"
#include "settings_store.h"

#ifdef PS5_NATIVE
extern "C" std::int64_t sceKernelGetDirectMemorySize();
#endif

namespace Eden::MemorySize {
inline constexpr int kSizes[] = {4, 6, 8};  // GB, the launcher's choices in order
inline constexpr const char* kKeys[] = {"4gb", "6gb", "8gb"};
inline constexpr int kChoices = int(std::size(kSizes));
inline constexpr const char* kHintFile = "memory-size.txt";
inline constexpr uint64_t kGiB = 1ull << 30;
inline constexpr uint64_t kLargeMods = 3 * kGiB;     // mods' game files from which Auto starts at 6 GB
inline constexpr unsigned kWalkEntries = 100000;     // at most this many files are looked at for it
inline constexpr uint64_t kHostReserve = 4 * kGiB;   // the pool kept for the graphics and the emulator
inline constexpr int64_t kRecentMs = 30000;          // a stop this soon after a refusal ran out of memory
inline constexpr std::size_t kKeptSets = 8;
// The notice's words; the launcher translates them (eden_services.cpp).
inline constexpr const char* kNotice = "This game needed more memory. It now starts with {0} GB.";

inline int Next(int gib) { return gib < 6 ? 6 : 8; }

// The game's choice: -1 for Auto, else an index into kSizes.
inline int LoadChoice(uint64_t title_id, const std::string& file = SettingsFile()) {
    if (!title_id) return -1;
    using Settings::Json;
    const Json document = Settings::Load(file);
    return KeyIndex(Settings::String(document, Json::json_pointer("/games/" + Settings::TitleKey(title_id) +
                                                                 "/memory_size")),
                    kKeys, kChoices, -1);
}
inline bool SaveChoice(uint64_t title_id, int choice, const std::string& file = SettingsFile()) {
    if (!title_id || choice < -1 || choice >= kChoices) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    if (choice < 0) {
        if (!game.contains("memory_size")) return true;
        game.erase("memory_size");
    } else {
        if (Settings::String(game, Settings::Json::json_pointer("/memory_size")) == kKeys[choice]) return true;
        game["memory_size"] = kKeys[choice];
    }
    return Settings::Write(document, file);
}

// What Auto learned for a game.
struct Learned {
    int needed = 0;      // what the set asked about needed (0: nothing learned)
    int last = 0;        // the size of the last start on Auto, when above 4 GB (0: 4 GB)
    bool for_mods = false;  // last was chosen for the mods, not after running out
};
inline Learned LoadLearned(uint64_t title_id, const std::string& set = {}, const std::string& file = SettingsFile()) {
    Learned result;
    if (!title_id) return result;
    using Settings::Json;
    const Json document = Settings::Load(file);
    const std::string base = "/games/" + Settings::TitleKey(title_id) + "/memory_auto";
    const auto size = [](const Json& value) {
        const int gib = value.is_number_integer() ? value.get<int>() : 0;
        return gib == 6 || gib == 8 ? gib : 0;
    };
    const Json::json_pointer last(base + "/last"), needs(base + "/needs");
    if (document.contains(last)) result.last = size(document.at(last));
    result.for_mods = Settings::String(document, Json::json_pointer(base + "/why")) == "mods";
    if (!set.empty() && document.contains(needs) && document.at(needs).is_object() &&
        document.at(needs).contains(set))
        result.needed = size(document.at(needs).at(set));
    return result;
}
// needed > 0: what the set needs (kept); last: the start's size and why.
inline bool SaveLearned(uint64_t title_id, const std::string& set, int needed, int last, bool for_mods,
                        const std::string& file = SettingsFile()) {
    if (!title_id) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    auto& learned = game["memory_auto"];
    if (!learned.is_object()) learned = Settings::Json::object();
    if (needed > 0 && !set.empty()) {
        auto& needs = learned["needs"];
        if (!needs.is_object()) needs = Settings::Json::object();
        needs.erase(set);
        // The oldest sets go first (the object keeps no order: any other one goes).
        while (needs.size() >= kKeptSets) needs.erase(needs.begin());
        needs[set] = needed;
    }
    if (last > 4) {
        learned["last"] = last;
        learned["why"] = for_mods ? "mods" : "needed";
    } else {
        learned.erase("last");
        learned.erase("why");
    }
    if (learned.empty()) game.erase("memory_auto");
    return Settings::Write(document, file);
}

// The launcher's notice after a game started again with more memory, once: its words, or empty.
inline std::string TakeNotice(const std::string& file = SettingsFile()) {
    Settings::Json document = Settings::Load(file);
    if (!document.contains("memory_notice")) return {};
    const int gib = document["memory_notice"].is_number_integer() ? document["memory_notice"].get<int>() : 0;
    document.erase("memory_notice");
    (void)Settings::Write(document, file);
    if (gib != 6 && gib != 8) return {};
    std::string words = kNotice;
    words.replace(words.find("{0}"), 3, std::to_string(gib));
    return words;
}
// The size a notice names, or 0 when the words are not one.
inline int NoticeSize(const std::string& words) {
    for (const int gib : {6, 8}) {
        std::string expected = kNotice;
        expected.replace(expected.find("{0}"), 3, std::to_string(gib));
        if (words == expected) return gib;
    }
    return 0;
}

// The set of mods and version a size was learned for: a short hash of the mods in use (sorted
// names) and the game version (game_versions.h; empty without one).
inline std::string SetKey(std::vector<std::string> mods, const std::string& version) {
    std::sort(mods.begin(), mods.end());
    uint64_t hash = 0xcbf29ce484222325ull;  // FNV-1a
    const auto add = [&hash](const std::string& text) {
        for (const unsigned char c : text) hash = (hash ^ c) * 0x100000001b3ull;
        hash = (hash ^ 0xff) * 0x100000001b3ull;
    };
    add(version);
    for (const std::string& mod : mods) add(mod);
    char key[20];
    std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(hash));
    return key;
}

// The size a mod folder asks for in kHintFile: 6 or 8, else 0.
inline int HintOf(const std::filesystem::path& mod) {
    std::ifstream in(mod / kHintFile);
    std::string text;
    if (!in || !std::getline(in, text)) return 0;
    std::size_t at = 0;
    while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at;
    int gib = 0;
    while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])) && gib < 100)
        gib = gib * 10 + (text[at++] - '0');
    return gib == 6 || gib == 8 ? gib : 0;
}

// The bytes of the files under folder, adding to `bytes` until it passes `stop` or `left` files
// were looked at.
inline void AddFolder(const std::filesystem::path& folder, uint64_t& bytes, uint64_t stop, unsigned& left,
                      int depth = 0) {
    if (depth > 24) return;
    for (const auto& entry : Mods::ListFolder(folder)) {
        if (bytes > stop || left == 0) return;
        --left;
        if (Mods::IsFolder(entry)) {
            AddFolder(entry.path(), bytes, stop, left, depth + 1);
            continue;
        }
        std::error_code error;
        const auto size = entry.file_size(error);
        // (A compressed one counts as what the game reads.)
        const auto packed = Packed::Parse(entry.path().filename().string());
        if (!error) bytes += packed ? packed->size : size;
    }
}

// What the mods in use ask for: the largest size a mod's kHintFile names, else 6 when their game
// files are larger than kLargeMods, else 4. `why` says which.
// mods: the game's, as mods.h lists them (any layout); only their folders are looked at, when
// the game starts, never by the launcher's lists.
inline int ModsSize(const std::vector<Mods::Mod>& mods, const std::vector<std::string>& used, std::string& why) {
    if (used.empty()) return 4;
    int hinted = 4;
    std::string hinted_by;
    uint64_t bytes = 0;
    unsigned left = kWalkEntries;
    for (const Mods::Mod& mod : mods) {
        const std::string& name = mod.name;
        if (mod.folder.empty() || mod.layout == Mods::Layout::cheat_file ||
            std::find(used.begin(), used.end(), name) == used.end())
            continue;
        const std::filesystem::path folder = mod.folder;
        if (const int gib = HintOf(folder); gib > hinted) {
            hinted = gib;
            hinted_by = name;
        }
        for (const auto& part : Mods::ListFolder(folder)) {
            const std::string kind = Mods::Lower(part.path().filename().string());
            if (Mods::IsFolder(part) && (kind == "romfs" || kind == "romfs_ext" || kind == "romfslite"))
                AddFolder(part.path(), bytes, kLargeMods, left);
        }
    }
    if (hinted > 4) {
        why = "the mod " + hinted_by + " asks for it (" + kHintFile + ")";
        return hinted;
    }
    if (bytes > kLargeMods) {
        why = "the mods' game files are larger than " + std::to_string(kLargeMods / kGiB) + " GB";
        return 6;
    }
    if (left == 0) why = "the mods' game files were not all counted (more than " + std::to_string(kWalkEntries) + ")";
    return 4;
}
inline int ModsSize(const std::string& root, uint64_t title_id, const std::vector<std::string>& used,
                    std::string& why) {
    return ModsSize(Mods::List(root, title_id), used, why);
}

// The largest size the console's memory pool takes for a game (4 at least). `why` says why when
// it is less than 8.
inline int HostLimit(bool whole_block, std::string& why) {
    if (whole_block) {
        why = "the game's memory is taken whole (fastmem window), so a larger size would be held from the start";
        return 4;
    }
#ifdef PS5_NATIVE
    const std::int64_t total = sceKernelGetDirectMemorySize();
    if (total <= 0) return 8;
    for (const int gib : {8, 6}) {
        if (static_cast<uint64_t>(gib) * kGiB + kHostReserve <= static_cast<uint64_t>(total)) return gib;
    }
    why = "the memory pool (" + std::to_string(static_cast<long long>(total >> 20)) + " MiB) is too small for more";
    return 4;
#else
    return 8;
#endif
}

// The running game's size and how it was chosen (main.cpp sets it as a game starts).
struct Session {
    uint64_t title = 0;
    std::string set;
    int gib = 4;
    bool automatic = false;  // Auto: it may grow
    int limit = 8;           // HostLimit
    bool grew = false;       // the game is to start again with more (once a session)
    std::string file;        // the settings file
};
inline Session& Current() {
    static Session session;
    return session;
}

// The size for a game's start, which `line` describes for the log. choice: LoadChoice.
inline int Choose(uint64_t title_id, int choice, const std::string& set, int for_mods, const std::string& mods_why,
                  bool whole_block, std::string& line, const std::string& file = SettingsFile()) {
    Session& session = Current();
    session = {};
    session.title = title_id;
    session.set = set;
    session.file = file;
    std::string limit_why;
    session.limit = HostLimit(whole_block, limit_why);
    if (choice >= 0) {
        session.gib = kSizes[choice];
        line = std::to_string(session.gib) + " GB (chosen for this game)";
        return session.gib;
    }
    session.automatic = true;
    const Learned learned = LoadLearned(title_id, set, file);
    int gib = std::max({4, learned.needed, for_mods});
    line = std::to_string(gib) + " GB (Auto" +
           (learned.needed >= gib && gib > 4 ? std::string(": it needed it before with these mods") :
            for_mods > 4 ? ": " + mods_why : std::string{}) + ")";
    if (gib > session.limit) {
        line += "; " + std::to_string(session.limit) + " GB at most: " + limit_why;
        gib = session.limit;
    }
    session.gib = gib;
    const bool by_mods = for_mods >= gib && learned.needed < gib;
    if (learned.last != (gib > 4 ? gib : 0) || (gib > 4 && learned.for_mods != by_mods))
        (void)SaveLearned(title_id, set, 0, gib, by_mods, file);
    return gib;
}

// The game ran out of memory (why: for the log). True when it is to start again with the next size:
// kept for its set of mods, and the launcher's notice. False on a size chosen by hand, at the largest
// size, or once already this session.
inline bool Grow(const std::string& why) {
    Session& session = Current();
    if (!session.title || !session.automatic || session.grew) return false;
    if (session.gib >= session.limit) {
        Report("memory", ("The game ran out of memory at " + std::to_string(session.gib) +
                          " GB, the largest size here: reported as usual (" + why + ")").c_str());
        return false;
    }
    const int next = std::min(Next(session.gib), session.limit);
    // The next start reads the size from the settings file (it may be a fresh process): without
    // it the game would only run out again.
    if (!SaveLearned(session.title, session.set, next, next, false, session.file)) {
        Report("memory", ("The game ran out of memory at " + std::to_string(session.gib) + " GB (" + why +
                          "); the larger size could not be saved: reported as usual").c_str());
        return false;
    }
    session.grew = true;
    Report("memory", ("The game ran out of memory at " + std::to_string(session.gib) + " GB (" + why +
                      "): it starts again with " + std::to_string(next) + " GB").c_str());
    Settings::Json document = Settings::Load(session.file);
    document["memory_notice"] = next;
    (void)Settings::Write(document, session.file);
    session.gib = next;
    return true;
}
// Whether the session just stopped for want of memory: a memory request was refused within
// kRecentMs. `why` says which.
inline bool RanOut(std::string& why) {
    const BootWatch::MemoryRefusal refusal = BootWatch::LastOutOfMemory();
    if (refusal.request == nullptr || BootWatch::NowMs() - refusal.at_ms > kRecentMs) return false;
    char line[160];
    std::snprintf(line, sizeof(line), "%s for %llu MiB refused with %#x %.1f s before", refusal.request,
                  static_cast<unsigned long long>(refusal.size >> 20), refusal.result,
                  static_cast<double>(BootWatch::NowMs() - refusal.at_ms) / 1000.0);
    why = line;
    return true;
}
} // namespace Eden::MemorySize
