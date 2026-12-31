// SPDX-License-Identifier: GPL-3.0-or-later
// The signature of what the app sends (app_signature.h) on a PC: as the confirming server (not in this repository) expects it, another
// number each time, and a console whose clock is wrong.
#undef NDEBUG
#include "app_signature.h"

#include <cassert>
#include <cstdio>
#include <vector>

int main() {
    using namespace Eden::AppSignature;
    const std::string secret = "00112233445566778899aabbccddeeff", url = "https://market.test/v1/taken", body = R"({"code":"K7Q2"})";
    assert(Authorization(secret, url, body, "0123456789abcdef0123456789abcdef", 500000) ==
           "EgApp id=0123456789abcdef0123456789abcdef, hour=500000, sig=367185a00686af3eeb133f623d027f2426b696338e3623ab895305777f2966fd");
    assert(Wanted(url) && Wanted("https://confirm.test/v1/earned"));
    const std::string games{Eden::GameReports::kServer};
    assert(Wanted(games + "/v1/crash") && Wanted(games + "/v1/report") && !Wanted(games + "/v1/notice.json") && !Wanted(games + ".test/v1/crash"));
    for (const char* other : {"https://market.test/v1/report", "https://market.test/v1/crash", "https://market.test/v1/publish", "https://market.test", "http://market.test/v1/taken", "https://market.test/v1/taken?x", ""})
        assert(!Wanted(other));

    struct Answer {
        int status;
        std::string body;
    };
    std::vector<std::string> asked;
    std::vector<Answer> answers;
    const auto send = [&](std::vector<Answer> said) {
        asked.clear(), answers = std::move(said);
        return Send(secret, url, body, 500000 * 3600ll + 59, [&](const std::string& authorization) {
            asked.push_back(authorization);
            return answers[asked.size() - 1];
        }).status;
    };
    const auto hour = [&](std::size_t i) { return asked[i].substr(asked[i].find("hour=") + 5, asked[i].find(", sig") - asked[i].find("hour=") - 5); };
    assert(send({{200, ""}}) == 200 && asked.size() == 1 && hour(0) == "500000");
    const std::string first = asked[0];
    assert(send({{200, ""}}) == 200 && asked[0] != first && asked[0].size() == first.size());
    // The clock is wrong: once more, with the server's hour. Refused again, that is it.
    assert(send({{403, R"({"ok":false,"hour":499000})"}, {200, ""}}) == 200 && asked.size() == 2 && hour(1) == "499000" && asked[0].substr(0, 41) != asked[1].substr(0, 41));
    assert(send({{403, R"({"hour":499000})"}, {403, R"({"hour":499000})"}}) == 403 && asked.size() == 2);
    for (const char* said : {"", "x", "[]", "{}", R"({"hour":500000})", R"({"hour":-4})", R"({"hour":"499000"})", R"({"hour":99999999999})"})
        assert(send({{403, said}}) == 403 && asked.size() == 1);
    assert(send({{0, ""}}) == 0 && send({{500, R"({"hour":1})"}}) == 500 && asked.size() == 1);
    std::puts("app signature: ok");
}
