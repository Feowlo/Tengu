// SPDX-License-Identifier: GPL-3.0-or-later
// The art server's requests (art_server.h) on a PC: signed as the art server (not in this repository) expects them, its lists
// read, its "wait" kept over a restart, and links that do not load reported to a pretend server.
#undef NDEBUG
#include "art_server.h"
#include "background_art.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

int main() {
    using namespace Eden::ArtServer;
    // RFC 4231, cases 2 and 6 (a key longer than a block).
    assert(HmacSha256("Jefe", "what do ya want for nothing?") == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    assert(HmacSha256(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First") ==
           "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    const std::string server = "https://art.test", secret = "00112233445566778899aabbccddeeff", id = "0123456789abcdef0123456789abcdef";
    assert(Authorization(server, secret, id, server + "/v1/search/Kart%20Carnival%208") ==
           "EgArt id=0123456789abcdef0123456789abcdef, sig=4241673d42607971b6481521ca0f5f0d35feabac766b26fbe5c33d95b88c9a0c");
    // Nothing is signed for another host, or by a build without a server.
    assert(Authorization(server, secret, id, "https://art.test.elsewhere.example/v1/heroes/7").empty());
    assert(Authorization("", "", id, "https://cdn2.steamgriddb.com/hero/x.png").empty());
    assert(!Eden::BackgroundArt::ValidKey(kAccess));

    const std::string path = (std::filesystem::temp_directory_path() / "art-server-check-id.txt").string();
    std::filesystem::remove(path);
    if (std::FILE* file = std::fopen(path.c_str(), "wb")) std::fclose(file); // what an older version kept
    const std::string made = Console(path);
    assert(ValidConsole(made) && Console(path) != made && std::fopen(path.c_str(), "rb") == nullptr);
    std::filesystem::remove(path);

    using namespace Eden::BackgroundArt;
    const char* list = R"({"success":true,"data":[
        {"url":"https://cdn2.steamgriddb.com/hero/a.png","style":"alternate","width":1920,"height":620,"upvotes":3,"author":"Ann"},
        {"url":"https://art.test/v1/image/hero/b.png","width":1920,"height":620},
        {"url":"https://cdn2.steamgriddb.com.elsewhere.example/hero/c.png","width":1920,"height":620},
        {"url":"http://cdn2.steamgriddb.com/hero/d.png","width":1920,"height":620}]})";
    // Its links are SteamGridDB's own: nothing else is downloaded, and nothing is signed for them.
    const auto pictures = SteamGridDbCandidates(list, kBackground);
    assert(pictures.size() == 1 && pictures[0].url == "https://cdn2.steamgriddb.com/hero/a.png" && pictures[0].votes == 3);
    assert(Authorization(server, secret, id, pictures[0].url).empty());
    assert(pictures[0].author == "Ann");
    const auto named = SteamGridDbCandidates(
        R"({"success":true,"data":[{"url":"https://cdn2.steamgriddb.com/hero/a.png","author":{"name":"Bo","steam64":"1"}}]})", kBackground);
    assert(named.size() == 1 && named[0].author == "Bo"); // as SteamGridDB itself says it

    // What is asked. A name is cut between characters.
    assert(SearchUrl(server, 0x0100C2500FC20000ull, "Paint%20Arena%203") == server + "/v1/search/0100C2500FC20000/Paint%20Arena%203");
    assert(IiDbUrl(server, 0x0100C2500FC20000ull, "Paint%20Arena%203") == server + "/v1/iidb/0100C2500FC20000/Paint%20Arena%203");
    assert(ListUrl(server, kCard, 0x0100C2500FC20000ull, 7, "x") == server + "/v1/grids/0100C2500FC20000/7/x");
    assert(BrokenUrl(server, kBackground, 7, "https://cdn2.steamgriddb.com/hero/a.png") == server + "/v1/broken/heroes/7/hero/a.png");
    assert(ListUrl(server, kSquare, 0x0100C2500FC20000ull, 7, "x") == server + "/v1/squares/0100C2500FC20000/7/x");
    assert(BrokenUrl(server, kBackground, 7, "https://elsewhere.example/hero/a.png").empty());
    assert(Name("Karla") == "Karla" && Name(std::string(99, 'a') + "\xC3\xA9") == std::string(99, 'a'));

    // A wait is kept over a restart, and is never longer than two days.
    const std::string wait_file = (std::filesystem::temp_directory_path() / "art-server-check-wait.txt").string();
    std::filesystem::remove(wait_file);
    assert(LoadWaits(wait_file, 1000).requests == 0);
    assert(Until(1000, 40) == 1040 && Until(1000, 0) == 1060 && Until(1000, 999999999) == 1000 + kLongestWait);
    SaveWaits(wait_file, {Until(1000, 40), Until(1000, 86400)});
    assert(LoadWaits(wait_file, 1001).requests == 1040 && LoadWaits(wait_file, 1001).reports == 87400);
    SaveWaits(wait_file, {4000000000ll, 0});
    assert(LoadWaits(wait_file, 1000).requests == 1000 + kLongestWait); // the clock was set back
    std::filesystem::remove(wait_file);

    // Links tried one after another, a pretend server giving the others for one that does not load.
    const auto links = [](std::initializer_list<const char*> names) {
        std::vector<Candidate> list;
        for (const char* name : names) {
            Candidate candidate;
            candidate.url = name;
            list.push_back(candidate);
        }
        return list;
    };
    std::vector<std::string> loaded, reported;
    int index = -1;
    const auto quiet = [&](const Candidate& c, int) {
        reported.push_back(c.url);
        return Reply{};
    };
    {
        // The first is gone: reported, and the server's others are tried, from their first.
        auto list = links({"a", "b", "c"});
        const Outcome got = PickPicture(
            list, index, 0, "",
            [&](const Candidate& c, int) { return c.url == "a" ? Tried::broken : Tried::used; },
            [&](const Candidate& c, int failed) {
                assert(c.url == "a" && failed == 1);
                return Reply{links({"d", "b"}), false};
            });
        assert(got == Outcome::used && index == 0 && list[0].url == "d" && list.size() == 2);
    }
    {
        // One that loads and does not fit is not reported; nothing fits: no picture.
        auto list = links({"a", "b"});
        assert(PickPicture(list, index, 0, "", [](const Candidate&, int) { return Tried::unfit; }, quiet) == Outcome::none);
        assert(reported.empty());
        // Try another: never the one shown.
        const Outcome got = PickPicture(
            list, index, 1, "b",
            [&](const Candidate& c, int) {
                loaded.push_back(c.url);
                return Tried::used;
            },
            quiet);
        assert(got == Outcome::used && index == 0 && loaded == std::vector<std::string>{"a"});
    }
    {
        // Every link fails, and the server, after 4 others, says it is this network: it stops there.
        auto list = links({"a", "b", "c", "d", "e", "f", "g", "h"});
        int attempts = 0, reports = 0;
        const Outcome got = PickPicture(
            list, index, 0, "", [&](const Candidate&, int) { return ++attempts, Tried::silent; },
            [&](const Candidate&, int failed) {
                ++reports;
                return Reply{std::nullopt, failed >= kNetworkFault};
            });
        assert(got == Outcome::later && attempts == 5 && reports == 5);
    }
    {
        // A server that says nothing: at most kTries downloads. A CDN that did not answer is no "no art".
        auto list = links({"a", "b", "c", "d", "e", "f", "g", "h"});
        int attempts = 0;
        assert(PickPicture(list, index, 0, "", [&](const Candidate&, int) { return ++attempts, Tried::silent; }, quiet) ==
               Outcome::later);
        assert(attempts == kTries);
        attempts = 0;
        assert(PickPicture(list, index, 0, "", [&](const Candidate&, int) { return ++attempts, Tried::broken; }, quiet) ==
               Outcome::none);
        attempts = 0;
        (void)PickPicture(list, index, 0, "", [&](const Candidate&, int) { return ++attempts, Tried::unfit; }, quiet, 2);
        assert(attempts == 2);
        // The CDN's own trouble ends it, unreported.
        reported.clear();
        assert(PickPicture(list, index, 0, "", [](const Candidate&, int) { return Tried::trouble; }, quiet) == Outcome::later);
        assert(reported.empty());
        // A list the server empties.
        assert(PickPicture(list, index, 0, "", [](const Candidate&, int) { return Tried::broken; },
                           [](const Candidate&, int) { return Reply{std::vector<Candidate>{}, false}; }) == Outcome::none);
    }
    std::puts("art server: ok");
    return 0;
}
