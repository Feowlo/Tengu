// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's side of the achievements that are not confirmed yet (achievements/sharing.h), on the PC with a made-up
// server: what is sent, when, and what may take the place of the list. What a game session notes: tools/check-achievements.py.
#undef NDEBUG
#include "achievements/sharing.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace Eden::Achievements::Sharing;

namespace {
constexpr const char *kGame = "0400C3F00006E000", *kRule = "00112233445566AA", *kBuild = "BE0DAE7B2C1E4A10";
const Unlocked kOne{kGame, "report_top_three", kRule, kBuild};

void Put(const std::string& path, std::string_view text) { std::ofstream(path, std::ios::binary | std::ios::trunc) << text; }
std::string List(int version, const std::string& game = R"({"0400C3F00006E000":{"homenx:a.1":{"rule":"00112233445566AA","builds":["BE0DAE7B2C1E4A10"]}}})") {
    return R"({"version":)" + std::to_string(version) + R"(,"confirmed":)" + game + "}\n";
}

struct Server {
    Client client;
    std::int64_t now = 1'800'000'000;
    bool on = true, may = true;
    int status = 200;
    long retry_after = 0;
    std::string list = List(2);
    std::vector<std::string> posts;
    int gets = 0;
    explicit Server(const std::string& state) {
        client.state = state;
        client.app_list = state + "/app.json";
        client.server = "https://confirm.test";
        client.now = [this] { return now; };
        client.wanted = [this] { return on; };
        client.may = [this] { return may; };
        client.ask = [this](const std::string& url, const std::string* post) -> Answer {
            if (post) {
                assert(url == "https://confirm.test/v1/earned");
                posts.push_back(*post);
            } else {
                assert(url == "https://confirm.test/v1/confirmed.json");
                ++gets;
            }
            return {status, retry_after, status == 200 && !post ? list : ""};
        };
    }
    int Asked() const { return static_cast<int>(posts.size()) + gets; }
};

void Lists() {
    assert(ListVersion(List(7)) == 7 && ListVersion(R"({"version":1,"confirmed":{}})") == 1);
    assert(ListVersion(R"({"version":3,"confirmed":{"0400C3F00006E000":{"a":{"rule":"00112233445566AA"}}}})") == 3); // (all builds)
    const std::string whole = List(7);
    for (std::size_t cut = 0; cut + 2 < whole.size(); ++cut) assert(ListVersion(whole.substr(0, cut)) == 0);
    for (const char* bad : {"", "null", "[]", "<html>", R"({"version":0,"confirmed":{}})", R"({"version":-4,"confirmed":{}})", R"({"version":2.5,"confirmed":{}})",
                            R"({"version":"2","confirmed":{}})", R"({"version":9000000000,"confirmed":{}})", R"({"version":2})", R"({"version":2,"confirmed":[]})"})
        assert(ListVersion(bad) == 0);
    for (const char* game : {R"({"abc":{}})", R"({"0400C3F00006E000":[]})", R"({"0400C3F00006E000":{"a b":{"rule":"00112233445566AA"}}})",
                             R"({"0400C3F00006E000":{"a":{}}})", R"({"0400C3F00006E000":{"a":{"rule":"xyz"}}})", R"({"0400C3F00006E000":{"a":{"rule":5}}})",
                             R"({"0400C3F00006E000":{"a":{"rule":"00112233445566AA","builds":[]}}})", // (that would be all builds)
                             R"({"0400C3F00006E000":{"a":{"rule":"00112233445566AA","builds":["1"]}}})",
                             R"({"0400C3F00006E000":{"a":{"rule":"00112233445566AA","builds":[7]}}})"})
        assert(ListVersion(List(2, game)) == 0);
    assert(ListVersion(List(2) + std::string(kMaxList, ' ')) == 0);
    assert(ListVersion(std::string(100'000, '[')) == 0);
}

void Queued(const std::string& state) {
    assert(Queue(state).empty() && Note(state, kOne) && !Note(state, kOne) && Queue(state).size() == 1);
    for (const Unlocked& bad : {Unlocked{"x", "a", kRule, kBuild}, Unlocked{kGame, "a b", kRule, kBuild}, Unlocked{kGame, "a", "", kBuild}, Unlocked{kGame, "a", kRule, ""}})
        assert(!Note(state, bad));
    // Damaged: what is still a line counts, and one noted after a line that was cut off too.
    Put(QueueFile(state), std::string("\0\xff\n", 3) + "nonsense\n" + Line(kOne) + Line(kOne) + "0400C3F00006E000 half");
    Unlocked other = kOne;
    other.id = "homenx:a.1";
    assert(Note(state, other) && Queue(state) == (std::vector{kOne, other}));
    Forget(state);
    for (int i = 0; i < 300; ++i) {
        other.id = "n" + std::to_string(i);
        assert(Note(state, other) == (i < static_cast<int>(kMaxQueue)));
    }
    assert(Queue(state).size() == kMaxQueue);
    Forget(state);
}

void Rounds(const std::string& state) {
    Server s(state);
    Put(s.client.app_list, List(1, "{}"));
    // No server: nothing at all. No game played and nothing earned: nothing to ask either.
    (void)Note(state, kOne);
    s.client.server.clear();
    assert(Round(s.client).empty() && s.Asked() == 0 && Queue(state).size() == 1);
    s.client.server = "https://confirm.test";
    // The player does not know of it yet, or a game is about to start: it waits.
    s.may = false;
    assert(Round(s.client).empty() && s.Asked() == 0 && Queue(state).size() == 1);
    s.may = true;
    // Sent once, this and nothing else.
    (void)Round(s.client);
    assert(s.posts == std::vector<std::string>{R"({"earned":[{"title":"0400C3F00006E000","id":"report_top_three","rule":"00112233445566AA","build":"BE0DAE7B2C1E4A10"}]})"});
    assert(Queue(state).empty() && s.gets == 0);
    (void)Round(s.client);
    assert(s.Asked() == 1);
    // The list, once a day.
    std::filesystem::create_directory(state + "/users");
    (void)Round(s.client);
    assert(s.gets == 1 && ReadUpTo(state + "/confirmed.json", kMaxList) == s.list);
    s.now += kDay - 1;
    (void)Round(s.client);
    assert(s.gets == 1);
    // An older or an equal one, and one that is damaged, take nothing's place.
    const std::string kept = s.list;
    for (const std::string& bad : {List(1), List(2, "{}"), kept.substr(0, 40), std::string("<html>busy</html>"), List(9, R"({"0400C3F00006E000":{"a":{"rule":"00112233445566AA","builds":[]}}})")}) {
        s.now += 2 * kDay;
        s.list = bad;
        const int before = s.gets;
        (void)Round(s.client);
        assert(s.gets == before + 1 && ReadUpTo(state + "/confirmed.json", kMaxList) == kept);
    }
    // The list on the disk is damaged: the next good one replaces it, unless the app's own is newer.
    Put(state + "/confirmed.json", kept.substr(0, 50));
    s.list = kept;
    s.now += 2 * kDay;
    (void)Round(s.client);
    assert(ReadUpTo(state + "/confirmed.json", kMaxList) == kept);
    Put(s.client.app_list, List(8, "{}"));
    s.now += 2 * kDay;
    s.list = List(5);
    (void)Round(s.client);
    assert(ReadUpTo(state + "/confirmed.json", kMaxList) == kept);
    // Offline or busy: it stays, and the waits grow to a day.
    (void)Note(state, kOne);
    s.posts.clear();
    const int before = s.gets;
    std::int64_t waited[5];
    for (int i = 0; i < 5; ++i) {
        s.status = i == 1 ? 500 : 0;
        const std::int64_t began = s.now;
        while (static_cast<int>(s.posts.size()) == i) {
            (void)Round(s.client);
            s.now += 1800;
        }
        waited[i] = s.now - 1800 - began;
    }
    assert(waited[0] == 0 && waited[1] == 1800 && waited[2] == 4 * 3600 - 1800 && waited[3] == 16 * 3600 - 1800 && waited[4] == kDay - 1800);
    assert(Queue(state).size() == 1 && s.gets == before);
    s.now += 2 * kDay;
    s.status = 429, s.retry_after = 1'000'000; // (never more than a day)
    (void)Round(s.client);
    s.now += kDay;
    s.status = 200, s.retry_after = 0;
    (void)Round(s.client);
    assert(Queue(state).empty() && s.posts.size() == 7);
    // A game starts while it asks: no failure is remembered, and it goes on at the next launcher.
    (void)Note(state, kOne);
    s.status = 0;
    const auto ask = s.client.ask;
    s.client.ask = [&](const std::string& url, const std::string* post) { s.may = false; return ask(url, post); };
    (void)Round(s.client);
    s.client.ask = ask;
    s.may = true, s.status = 200;
    (void)Round(s.client);
    assert(Queue(state).empty());
    // Many go in parts; what the server never takes is let go of.
    Unlocked other = kOne;
    for (int i = 0; i < 45; ++i) other.id = "n" + std::to_string(i), assert(Note(state, other));
    s.posts.clear();
    s.status = 400;
    s.now += kDay / 2; // (no list is due)
    (void)Round(s.client);
    assert(s.posts.size() == 3 && Queue(state).empty());
    // Turned off: nothing is sent or fetched, and what waited is gone.
    (void)Note(state, kOne);
    s.now += 9 * kDay;
    s.on = false;
    const int asked = s.Asked();
    assert(Round(s.client).empty() && s.Asked() == asked && Queue(state).empty());
    // A build without the secret: the list, but nothing is sent, and nothing waits.
    s.on = true, s.status = 200;
    s.client.can_send = false;
    (void)Note(state, kOne);
    const std::size_t sent = s.posts.size();
    (void)Round(s.client);
    assert(s.posts.size() == sent && s.Asked() == asked + 1 && Queue(state).empty());
    s.client.can_send = true;
    // A clock that was years ahead does not stop it for years.
    s.on = true, s.status = 200;
    WriteTimes(state, {s.now + 900 * kDay, s.now + 900 * kDay, 3});
    (void)Round(s.client);
    assert(s.Asked() == asked + 2);
}
} // namespace

// The server does not give the list: its mirror's is taken, under the same rules. Nothing is ever sent there.
void Mirrored(const std::string& state) {
    std::filesystem::create_directories(state + "/users");
    Server s(state);
    s.client.mirror = "https://mirror.test";
    int asked = 0, sent = 0;
    Answer server{503, 0, ""}, mirror{200, 0, List(5)};
    s.client.ask = [&](const std::string& url, const std::string* post) -> Answer {
        if (post) return ++sent, assert(url == "https://confirm.test/v1/earned"), Answer{503, 0, ""};
        if (url == "https://confirm.test/v1/confirmed.json") return server;
        assert(url == "https://mirror.test/v1/confirmed.json");
        return ++asked, mirror;
    };
    const auto kept = [&] { return ListVersion(ReadUpTo(state + "/confirmed.json", kMaxList)); };
    const auto next = [&] { s.now += 2 * kDay, (void)Round(s.client); };
    next();
    assert(asked == 1 && kept() == 5);
    mirror.body = List(4), next();
    assert(asked == 2 && kept() == 5);
    server = {200, 0, "<html>"}, mirror.body = List(6), next();
    assert(asked == 3 && kept() == 6);
    mirror = {404, 0, ""}, next();
    assert(asked == 4 && kept() == 6);
    server = {200, 0, List(7)}, next();
    assert(asked == 4 && kept() == 7);
    // What is to be sent waits for the server.
    (void)Note(state, kOne), next();
    assert(sent == 1 && Queue(state).size() == 1);
    Forget(state);
}

int main() {
    char folder[] = "/tmp/sharing-XXXXXX";
    assert(::mkdtemp(folder));
    Lists();
    Queued(folder);
    Rounds(folder);
    Mirrored(std::string(folder) + "/mirrored");
    std::filesystem::remove_all(folder);
    // The address: none, or https without a slash at its end.
    assert(kServer.empty() || (kServer.starts_with("https://") && !kServer.ends_with('/')));
    assert(kMirror.starts_with("https://") && !kMirror.ends_with('/'));
    std::puts("achievement sharing: ok");
}
