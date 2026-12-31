// SPDX-License-Identifier: GPL-3.0-or-later
// The trophy packs a player took (market.h writes them) among a game's lists. A part of achievements.cpp, after its AddList.
//
// They come last and take nothing's place: their achievements have IDs of their own, and are not confirmed until the pack's
// confirmed.json says so. A game's save is read in one way: a pack that reads it in another than the lists before it (the app's,
// then the packs in the order they were taken) is shown with the reason, and unlocks nothing.
#pragma once

constexpr std::size_t kPacksOfGame = 8;

std::string PackFile(const Places& places, const std::string& code, const std::string& name) { return places.state + "/packs/" + code + "/" + name; }

// Those taken, the oldest first (market.h: order.txt).
std::vector<std::string> PackCodes(const Places& places) {
    std::vector<std::string> codes;
    std::string text;
    if (!ReadText(places.state + "/packs/order.txt", text, 8192)) return codes;
    for (std::size_t at = 0; at < text.size() && codes.size() < 40;) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string code = text.substr(at, std::min<std::size_t>(end - at, 4));
        if (end - at > 4 && text[at + 4] == ' ' && code.find_first_not_of("23456789BCDFGHJKMNPQRSTVWXZ") == std::string::npos) codes.push_back(code);
        at = end + 1;
    }
    return codes;
}

bool AddPacks(const Places& places, std::uint64_t title, const std::string& build, Lists& out) {
    for (const std::string& code : PackCodes(places)) {
        struct stat info{};
        const std::string path = PackFile(places, code, Hex(BaseTitle(title)) + ".json"), prefix = "pack:" + code + ":";
        if (out.packs.size() >= kPacksOfGame || ::stat(path.c_str(), &info) != 0 || !AddList(path, Kind::pack, build, out, prefix)) continue;
        out.packs.push_back(code);
        const bool rests = ::stat(PackFile(places, code, "slow").c_str(), &info) == 0;
        std::string text;
        const bool has = ReadText(PackFile(places, code, "confirmed.json"), text, 1u << 20);
        const Json root{has ? cJSON_Parse(text.c_str()) : nullptr};
        const cJSON* const game = root ? Get(Get(root.root, "confirmed"), Hex(BaseTitle(title)).c_str()) : nullptr;
        for (Watched& w : out.all) {
            if (!w.ach.id.starts_with(prefix)) continue;
            if (rests && w.why_not.empty()) w.why_not = "this pack takes too long to read the save";
            const cJSON* const entry = Get(game, w.ach.id.c_str() + prefix.size());
            if (!entry) continue;
            w.confirmed_rule = Text(entry, "rule");
            const cJSON* node = nullptr;
            cJSON_ArrayForEach(node, Get(entry, "builds")) if (cJSON_IsString(node)) w.confirmed_builds.push_back(node->valuestring);
            if (w.confirmed_builds.empty()) w.confirmed_rule.clear(); // (always for named builds)
        }
    }
    return !out.packs.empty();
}

// One look at the save took too long, and there are packs: they rest until their next version is taken, so that none can slow a
// game down for long. (The work is on a thread beside the game. The app's own lists take milliseconds.)
void RestPacks(const Places& places, Lists& lists) {
    for (const std::string& code : std::exchange(lists.packs, {})) {
        (void)WriteText(PackFile(places, code, "slow"), "");
        for (Watched& w : lists.all)
            if (w.ach.id.starts_with("pack:" + code + ":") && w.why_not.empty()) w.why_not = "this pack takes too long to read the save";
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS pack=%s rests: reading the save took too long\n", code.c_str());
    }
}
