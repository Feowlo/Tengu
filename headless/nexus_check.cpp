// Host check of what Nexus Mods answers (nexus.h); the samples are made up in its shape. "ask <address>": prints what is
// sent for a question. SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "nexus.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace Eden;

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "ask") == 0) return std::puts(Nexus::Body(argv[2]).c_str()) < 0;
    const std::uint64_t id = Nexus::Id(6404, 3);
    assert(Nexus::Is(id) && !Nexus::Is(613370) && Nexus::GameOf(id) == 6404 && Nexus::ModOf(id) == 3);
    assert(Nexus::Id(0, 3) == 0 && Nexus::Id(1ull << 40, 3) == 0);
    assert(static_cast<std::uint64_t>(Nexus::Json::parse(Nexus::Json(id).dump())) == id);
    assert(Nexus::SearchWords("The Tale of Lamps: Oil of the Valley \xE2\x80\x93 Nintendo Switch 2 Edition") == "Oil of the Valley");
    assert(Nexus::SearchWords("Kart Carnival\xE2\x84\xA2 8 Deluxe") == "Kart Carnival 8 Deluxe");
    assert(Nexus::FileUrl("lamps", id, 4) == "https://www.nexusmods.com/lamps/mods/3?tab=files&file_id=4");

    // The questions: what the player typed stays a value.
    const auto list = Nexus::Json::parse(Nexus::Body(Nexus::ListUrl("lamps", Gamebanana::Sort::most_liked, 2, "a:b\"}){x")));
    assert(list["variables"]["n"] == "a:b\"}){x" && list["variables"]["o"] == Gamebanana::kPerPage && list["variables"]["d"] == "lamps");
    assert(list["query"].get<std::string>().find("endorsements:{direction:DESC}") != std::string::npos);
    assert(list["query"].get<std::string>().find("a:b") == std::string::npos);
    assert(!Nexus::Json::parse(Nexus::Body(Nexus::ListUrl("lamps", Gamebanana::Sort::newest, 1, "")))["variables"].contains("n"));
    assert(Nexus::Body("nexus:list:x").empty() && Nexus::Body("nexus:other:x").empty());

    Nexus::Game game;
    const char* games = R"({"data":{"games":{"nodes":[{"id":9,"name":"Kart Carnival 8","domainName":"kart8"},{"id":6404,"name":"Kart Carnival 8 Deluxe","domainName":"kart8deluxe"}]}}})";
    assert(Nexus::ParseGame(games, "Kart Carnival\xE2\x84\xA2 8 Deluxe", &game) && game.id == 6404 && game.domain == "kart8deluxe");
    game = {};
    assert(Nexus::ParseGame(games, "Kart Carnival World", &game) && game.id == 0);
    assert(!Nexus::ParseGame(R"({"errors":[]})", "x", &game) && !Nexus::ParseGame("nonsense", "x", &game));

    const std::string mod = R"("modId":3,"name":"First","summary":"Short.","version":"1.0","author":"","uploader":{"name":"someone"},"downloads":567,
      "endorsements":16,"createdAt":"2024-05-09T14:20:19Z","updatedAt":"2024-05-10T00:00:00Z","adultContent":true,"status":"published",
      "pictureUrl":"https://staticdelivery.nexusmods.com/mods/1/a.png","thumbnailUrl":"https://elsewhere.example/a.png",
      "game":{"id":6404,"domainName":"kart8deluxe"})";
    Gamebanana::List mods;
    assert(Nexus::ParseList(R"({"data":{"mods":{"totalCount":53,"nodes":[{)" + mod + R"(},{"modId":4,"name":"Hidden","status":"hidden","game":{"id":6404,"domainName":"kart8deluxe"}}]}}})", &mods));
    assert(mods.total == 53 && mods.mods.size() == 1);
    const Gamebanana::Mod& one = mods.mods[0];
    assert(one.id == id && one.author == "someone" && one.likes == 16 && one.downloads == 567 && one.rated && one.added == 1715264419);
    assert(one.picture.small == one.picture.large && one.picture.large.ends_with("/a.png")); // (only the site's own pictures)

    Gamebanana::Page page;
    const std::string files = R"("modFiles":[
      {"fileId":4,"name":"Main","uri":"First-3-1-0.zip","version":"1.0","category":"MAIN","date":1715264396,"sizeInBytes":"475","totalDownloads":567,"description":"","scannedV2":"VERIFIED"},
      {"fileId":2,"name":"Old","uri":"First-3-0-9.zip","version":"0.9","category":"OLD_VERSION","date":1715264999,"sizeInBytes":"400","scannedV2":"VERIFIED"},
      {"fileId":5,"name":"Odd","uri":"tool.exe","category":"MAIN","date":1,"sizeInBytes":"9","scannedV2":"VERIFIED"},
      {"fileId":6,"name":"New","uri":"new.7z","category":"MAIN","date":2,"sizeInBytes":"9","scannedV2":"PENDING"}])";
    std::string domain;
    assert(Nexus::ParsePage(R"({"data":{"mod":{"description":"[b]Bold[/b] and [url=https://a.example]a link[/url].\n<br />[img]https://p.example/x.png[/img][list][*]one[*]two[/list] [1.0] stays",)" + mod + "}," + files + "}}", &page, &domain));
    assert(domain == "kart8deluxe" && page.mod.id == id && page.files.size() == 4 && page.links.empty());
    assert(page.files[0].id == 4 && page.files[0].size == 475 && page.files.back().id == 2 && page.files.back().archived);
    using Gamebanana::Refusal;
    for (const Gamebanana::File& file : page.files)
        assert(Nexus::Refused(file) == (file.id == 5 ? Refusal::not_zip : file.id == 6 ? Refusal::unchecked : Refusal::none));
    assert(page.text.find("Bold and a link.") == 0 && page.text.find("- one") != std::string::npos && page.text.find("[1.0] stays") != std::string::npos);
    assert(page.text.find("x.png") == std::string::npos && page.text.find("[/") == std::string::npos);
    assert(!Nexus::ParsePage(R"({"data":{"mod":null,"modFiles":[]}})", &page));
    std::puts("nexus: ok");
    return 0;
}
