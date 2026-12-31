// SPDX-License-Identifier: GPL-3.0-or-later
// Achievement lists fetched from where they come from (achievements/list_sources.h), on the PC with a made-up repository, and the
// table tools/make-list-sources.py makes of this tree.
#undef NDEBUG
#include "achievements/list_sources.h"
#include "achievements/places.h"

#include <cassert>
#include <filesystem>

using namespace Eden::Achievements;
using namespace Eden::Achievements::ListSources;

int main(int count, char** words) {
    assert(count == 2);
    const std::vector<ListSources::Source> real = ReadSources(Sharing::ReadUpTo(words[1], 4u << 20));
    assert(real.size() == 3);
    // Each comes into a folder the app looks in.
    const Places app = AppPlaces();
    const std::set<std::string> folders{app.lists, app.packs, app.drafts};
    for (const ListSources::Source& s : real) {
        assert(folders.contains(app.state + "/fetched/" + s.folder));
        assert(s.lists.size() >= 30 && s.files.find(s.commit) != std::string::npos && !s.licence.empty());
        for (const auto& [title, file] : s.lists) assert(file.second.size() == 64 && title.ends_with("000"));
    }
    for (const char* bad : {"", "{}", "[]", R"({"sources":[{"name":"x"}]})", R"({"sources":7})"}) assert(ReadSources(bad).empty());

    char made[] = "/tmp/sources-XXXXXX";
    assert(::mkdtemp(made));
    const std::string state = std::string(made) + "/state", folder = state + "/fetched/a/";
    const std::string kOne = "0100000000001000", kTwo = "0100000000002000", list = "{\"title_id\": \"x\"}\n";
    ListSources::Source s{"A", "https://host.test/a", std::string(40, 'c'), "GPL", "a", "https://host.test/files/", "https://host.test/LICENSE", HexOf(Sha256("the licence")), {}};
    s.lists.emplace(kOne, std::pair{kOne + ".json", HexOf(Sha256(list))}), s.lists.emplace(kTwo, std::pair{std::string("0100000000002800.json"), HexOf(Sha256("two"))});
    std::map<std::string, Sharing::Answer> host = {{"LICENSE", {200, 0, "the licence"}}, {"files/" + kOne + ".json", {200, 0, list}}, {"files/0100000000002800.json", {200, 0, "another"}}};
    std::vector<std::string> asked;
    std::string said;
    bool on = true, cut_off = false;
    const auto fetch = [&](const std::vector<std::string>& titles) {
        asked.clear();
        const Fetched came = Fetch(state, {s}, titles, [&] { return on; }, [&](const std::string& url) { return asked.push_back(url.substr(18)), host[asked.back()]; });
        return said = came.said, cut_off = came.cut_off, came.files;
    };
    const auto missing = [&](const std::vector<std::string>& titles) { return Missing(state, std::vector<ListSources::Source>(1, s), titles); };
    // Nothing for games the player does not have, and nothing without its licence.
    assert(fetch({"0100000000009000"}) == 0 && asked.empty());
    host["LICENSE"].body = "another licence";
    assert(fetch({kOne}) == 0 && asked.size() == 1);
    host["LICENSE"].body = "the licence";
    assert(fetch({kOne, kTwo}) == 2 && Sharing::ReadUpTo(folder + kOne + ".json", 100) == list && !std::filesystem::exists(folder + "0100000000002800.json"));
    assert(said.find("not the file we know") != std::string::npos && !cut_off);
    assert((missing({kOne, kTwo, "0100000000009000"}) == std::set<std::string>{kTwo}));
    assert(fetch({kOne}) == 0 && asked.empty());
    // Another commit in a later version of the app: the new file takes the old one's place when it is there, not before.
    const std::string newer = "{\"title_id\": \"y\"}\n";
    s.lists[kOne].second = HexOf(Sha256(newer));
    assert(fetch({kOne}) == 0 && asked.size() == 1 && Sharing::ReadUpTo(folder + kOne + ".json", 100) == list && missing(std::vector{kOne}).empty());
    host["files/" + kOne + ".json"].body = newer;
    assert(fetch({kOne}) == 1 && Sharing::ReadUpTo(folder + kOne + ".json", 100) == newer);
    // Offline: it stops at the first, and goes on another time.
    std::filesystem::remove_all(state);
    host["LICENSE"].status = 0;
    assert(fetch({kOne, kTwo}) == 0 && asked.size() == 1 && cut_off);
    on = false;
    assert(fetch({kOne}) == 0 && asked.empty());
    // Many games: some now, the rest another time.
    std::filesystem::remove_all(state);
    on = true, host["LICENSE"].status = 200;
    std::vector<std::string> many;
    for (int i = 0; i < 30; ++i) {
        char title[17];
        std::snprintf(title, sizeof(title), "01000000%05X000", 0x100 + i);
        many.push_back(title);
        s.lists[title] = {std::string(title) + ".json", HexOf(Sha256(title))};
        host["files/" + many.back() + ".json"] = {200, 0, title};
    }
    assert(fetch(many) == kAtOnce && fetch(many) == 31 - kAtOnce && missing(many).empty() && fetch(many) == 0 && asked.empty());
    std::filesystem::remove_all(made);
    std::puts("list sources: ok");
}
