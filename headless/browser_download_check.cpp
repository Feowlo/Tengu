// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of the browser and Mega downloads; tools/check-browser-download.py builds it, plays
// the console's ELF loader and all file hosts, and runs it. All names, links and files are made up.
#include "browser_download/fetch.h"
#include "browser_download/link.h"
#include "eglantineps5/browser_download.h"

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/syscall.h>

using namespace Eden;
using State = BrowserDownload::State;
using Reason = BrowserDownload::Reason;
namespace fs = std::filesystem;

// Linux's directory records have the shape struct dirent has here.
extern "C" int sceKernelGetdents(int fd, char* buffer, int size) {
    return static_cast<int>(::syscall(SYS_getdents64, fd, buffer, size));
}

#define CHECK(what) \
    do { \
        if (!(what)) { \
            std::cerr << "FAILED line " << __LINE__ << ": " #what << "\n"; \
            std::_Exit(1); \
        } \
    } while (0)

static std::string fake, work, helper;
static int loader_port;

static std::string Env(const char* name) { return std::getenv(name) ? std::getenv(name) : ""; }
static bool There(const std::string& path) { return fs::exists(fs::symlink_status(path)); }
static std::string Read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static void Write(const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

// ---- the rules -------------------------------------------------------------------------------------

static std::string Wide(const std::string& text) {
    std::string out;
    for (const char c : text) (out += c) += '\0';
    return out;
}

static std::vector<std::string> Scan(const std::string& memory) {
    std::vector<std::string> found;
    (void)link_scan(reinterpret_cast<const unsigned char*>(memory.data()), memory.size(), [](void* to, const char* url) {
        static_cast<std::vector<std::string>*>(to)->push_back(url);
        return 0;
    }, &found);
    return found;
}

static int Kind(const std::string& url) { return link_kind_of(url.c_str(), "zip,7z,rar", 1000000000); } // 2001-09-09 01:46:40

static void Links() {
    using Found = std::vector<std::string>;
    const std::string plain = "https://download2.mediafire.com/abc/def/Big+Mod.zip";
    CHECK(Scan("x \"" + plain + "\" y") == Found{plain});
    CHECK(Scan(plain + std::string(1, '\0')) == Found{plain});
    CHECK(Scan("\xF3\x91" + plain + "\n") == Found{plain}); // right behind a string's header
    CHECK(Scan(Wide(" " + plain + "'")) == Found{plain});
    CHECK(Scan("\x81" + Wide(plain + " ")) == Found{plain}); // at an odd place
    CHECK(Scan(R"({"u":"https:\/\/download2.mediafire.com\/abc\/def\/Big+Mod.zip"})") == Found{plain});
    CHECK(Scan(Wide(R"("https:\/\/download2.mediafire.com\/abc\/def\/Big+Mod.zip")")) == Found{plain});
    CHECK(Scan(R"("https:\/\/a.example.com\/x.zip?a=1&b=2")") == Found{"https://a.example.com/x.zip?a=1&b=2"});
    CHECK(Scan(Wide(R"("https:\/\/a.example.com\/x.zip?a=1&b=2")")) == Found{"https://a.example.com/x.zip?a=1&b=2"});
    CHECK(Scan(R"({\"u\":\"https://a.example.com/x.zip\"})") == Found{"https://a.example.com/x.zip"});
    CHECK(Scan("<a href='https://a.example.com/x.zip?a=1&amp;b=2'>") == Found{"https://a.example.com/x.zip?a=1&b=2"});
    CHECK(Scan("<a href='https://a.example.com/x.zip?a=1&amp;amp;b=2'>").empty());
    CHECK(Scan("\"https://a.example.com/x.zip#top\"") == Found{"https://a.example.com/x.zip"});
    CHECK(Scan("\"" + plain).empty());                     // cut off: not whole
    CHECK(Scan("u=" + plain + " ").empty());               // inside another address
    CHECK(Scan("\"http://a.example.com/x.zip\"").empty()); // not secure
    CHECK(Scan("\"https://a.example.com/" + std::string(5000, 'a') + ".zip\"").empty());
    CHECK(Scan("\"" + plain + "\" \"https://a.example.com/x.7z\"").size() == 2);
    CHECK(Scan("\"blob:https://a.example.com/1234\"") == Found{"blob:"});
    CHECK(Scan(Wide("\"blob:https://a.example.com/1234\"")) == Found{"blob:"});
    for (std::size_t cut = 0; cut < 60; ++cut) (void)Scan(Wide(R"("https:\/\/a.example.com\/x&.zip")").substr(cut, 40)); // no read outside

    CHECK(Kind(plain) == LINK_NAMED && Kind("https://a.example.com/x.RAR?token=1") == LINK_NAMED);
    CHECK(Kind("https://a.example.com/x.zip.html") == LINK_NOT && Kind("https://a.example.com/x.exe") == LINK_NOT);
    CHECK(Kind("https://www.mediafire.com/file/abc/Big_Mod.zip/file") == LINK_NOT);
    CHECK(Kind("https://objects.example.com/f/8a1b?response-content-disposition=attachment%3B%20filename%3D%22Big%20Mod.zip%22") == LINK_NAMED);
    CHECK(Kind("https://release-assets.githubusercontent.com/x/1?rscd=attachment%3B+filename%3DBig.7z&sig=a") == LINK_NAMED);
    CHECK(Kind("https://a.example.com/get?filename=Big.zip") == LINK_NAMED);
    CHECK(Kind("https://drive.usercontent.google.com/download?id=1AbCdEfGhIjK&confirm=t") == LINK_UNNAMED);
    CHECK(Kind("https://uc1.dl.dropboxusercontent.com/cd/0/get/AbCdEfGhIjKlMnOp/file") == LINK_UNNAMED);
    CHECK(Kind("https://me-my.sharepoint.com/personal/me/_layouts/15/download.aspx?UniqueId=1&tempauth=eyJ0eXAiOiJKV1Qi123") == LINK_UNNAMED);
    CHECK(Kind("https://gamebanana.com/dl/123456") == LINK_UNNAMED);
    // Look-alikes, addresses at home, and what is no plain https address.
    for (const char* bad : {"https://drive.usercontent.google.com.evil.net/download?id=1AbCdEfGhIjK",
                            "https://evil-gamebanana.com/dl/123456", "https://gamebanana.com.evil.net/dl/1",
                            "https://user@a.example.com/x.zip", "https://192.168.1.4/x.zip", "https://127.0.0.1/x.zip",
                            "https://0x7f.1/x.zip", "https://[::1]/x.zip", "https://localhost/x.zip", "https://nas/x.zip",
                            "https://nas.local/x.zip", "https://router.home.arpa/x.zip", "https://a.example.com:8080/x.zip",
                            "https://a..example.com/x.zip", "http://a.example.com/x.zip", "https:///x.zip"})
        CHECK(Kind(bad) == LINK_NOT);
    CHECK(Kind("https://a.example.com:443/x.zip") == LINK_NAMED);
    // Links that ran out.
    CHECK(Kind("https://a.example.com/x.zip?Expires=0999999999&Signature=a") == LINK_NOT);
    CHECK(Kind("https://a.example.com/x.zip?Expires=1000000100&Signature=a") == LINK_NAMED);
    CHECK(Kind("https://a.example.com/x.zip?X-Amz-Date=20010909T010000Z&X-Amz-Expires=600") == LINK_NOT);
    CHECK(Kind("https://a.example.com/x.zip?X-Amz-Date=20010909T014000Z&X-Amz-Expires=600") == LINK_NAMED);
    CHECK(Kind("https://a.example.com/x.zip?se=2001-09-09T01%3A00%3A00Z&sig=a") == LINK_NOT);
    CHECK(Kind("https://a.example.com/x.zip?se=2001-09-09T02%3A00%3A00Z&sig=a") == LINK_NAMED);
    // Several parts, names, sites.
    int part = -1;
    CHECK(link_extension("Big.zip", "zip,7z,rar", &part) && part == 0);
    CHECK(link_extension("Big.part02.rar", "zip,7z,rar", &part) && part == 2);
    CHECK(link_extension("Big.7z.001", "zip,7z,rar", &part) && part == 1);
    CHECK(!link_extension("Big.exe.001", "zip,7z,rar", &part) && !link_extension("zip", "zip", &part));
    CHECK(link_same_name("Big Mod (v1.2).zip", "big_mod_v1.2.ZIP") && !link_same_name("Big Mod v1.zip", "Big Mod v2.zip"));
    CHECK(!link_same_name("..", "--"));
    char name[LINK_NAME];
    CHECK(link_disposition("attachment; filename=\"a \\\"b\\\".zip\"", name, sizeof(name)) && std::string(name) == "a \"b\".zip");
    CHECK(link_disposition("attachment; filename=x.zip; filename*=UTF-8''%C3%A4.zip", name, sizeof(name)) &&
          std::string(name) == "\xC3\xA4.zip");
    CHECK(link_disposition("attachment; filename=\"../../etc/x.zip\"", name, sizeof(name)) && std::string(name) == "x.zip");
    CHECK(!link_disposition("inline", name, sizeof(name)));
    CHECK(std::string(link_site("cdn.files.example.com")) == "example.com" && std::string(link_site("example.com")) == "example.com" &&
          std::string(link_site("a.example.co.uk")) == "example.co.uk");
    CHECK(link_own_files("example.com", "cdn.example.com") && !link_own_files("example.com", "example.net") &&
          link_own_files("nexusmods.com", "files.nexus-cdn.com") && link_own_files("nexusmods.com", "www.nexusmods.com") &&
          !link_own_files("example.com", "files.nexus-cdn.com") && !link_own_files("nexusmods.com", "nexus-cdn.com.bad.net"));
}

static void Addresses() {
    const auto v4 = [](int a, int b, int c, int d) {
        const unsigned char at[4] = {static_cast<unsigned char>(a), static_cast<unsigned char>(b), static_cast<unsigned char>(c),
                                     static_cast<unsigned char>(d)};
        return fetch_public_address(at, 4);
    };
    CHECK(v4(8, 8, 8, 8) && v4(172, 32, 0, 1) && v4(100, 128, 0, 1));
    CHECK(!v4(0, 0, 0, 0) && !v4(10, 1, 1, 1) && !v4(127, 0, 0, 1) && !v4(192, 168, 1, 199) && !v4(172, 16, 0, 1) &&
          !v4(169, 254, 1, 1) && !v4(100, 64, 0, 1) && !v4(224, 0, 0, 1) && !v4(255, 255, 255, 255));
    const unsigned char open[16] = {0x2a, 0x00, 0x14, 0x50}, own[16] = {0xfd, 1}, link[16] = {0xfe, 0x80};
    const unsigned char mapped[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 8, 8, 8, 8};
    unsigned char me[16] = {}, nat[16] = {0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0, 192, 168, 1, 1};
    me[15] = 1;
    CHECK(fetch_public_address(open, 16) && !fetch_public_address(own, 16) && !fetch_public_address(link, 16) &&
          !fetch_public_address(me, 16) && !fetch_public_address(mapped, 16) && !fetch_public_address(nat, 16));
    nat[12] = 8;
    CHECK(fetch_public_address(nat, 16));
}

static void MegaLinks() {
    using LinkKind = Mega::Link::Kind;
    const std::string key(43, 'A'), folder(22, 'A');
    for (const std::string& url : {"https://mega.nz/file/AbCdEf12#" + key, "https://mega.nz/#!AbCdEf12!" + key,
                                   "https://mega.co.nz/#!AbCdEf12!" + key, "https://www.mega.nz/file/AbCdEf12#" + key}) {
        const Mega::Link link = Mega::Parse(url);
        CHECK(link.kind == LinkKind::file && link.id == "AbCdEf12");
        CHECK(Mega::ApiUrl(link, 7).find(key) == std::string::npos && Mega::AskFile(link, "").find(key) == std::string::npos);
    }
    for (const std::string& url : {"https://mega.nz/folder/AbCdEf12#" + folder, "https://mega.nz/#F!AbCdEf12!" + folder})
        CHECK(Mega::Parse(url).kind == LinkKind::folder && Mega::Parse(url).node.empty());
    for (const std::string& url :
         {"https://mega.nz/folder/AbCdEf12#" + folder + "/file/ZyXwVu98", "https://mega.nz/#F!AbCdEf12!" + folder + "?ZyXwVu98",
          "https://mega.nz/folder/AbCdEf12#" + folder + "/folder/ZyXwVu98", "https://mega.nz/#F!AbCdEf12!" + folder + "!ZyXwVu98"})
        CHECK(Mega::Parse(url).kind == LinkKind::folder && Mega::Parse(url).node == "ZyXwVu98");
    for (const std::string& url :
         {std::string{"https://mega.nz/file/AbCdEf12"}, "https://mega.nz/file/AbCdEf12#" + folder,
          std::string{"https://mega.nz/file/AbCdEf12#short"}, "https://mega.nz/file/Ab#" + key, std::string{"https://mega.nz/"},
          "https://mega.nz/file/AbCdEf12#" + key.substr(1) + "%"})
        CHECK(Mega::Parse(url).kind == LinkKind::broken);
    CHECK(Mega::Parse("https://mega.nz.evil.net/file/AbCdEf12#" + key).kind == LinkKind::none && !Mega::IsMega("https://omega.nz/x"));
    CHECK(Mega::Meaning(-17) == Mega::Trouble::limit && Mega::Meaning(-9) == Mega::Trouble::gone &&
          Mega::Meaning(1) == Mega::Trouble::not_understood);
    std::uint64_t pieces = 0, border = 0;
    for (int i = 0; i < 8; ++i) border = Mega::NextBorder(border, &pieces);
    CHECK(border == 4608 * 1024 && Mega::NextBorder(border, &pieces) == border + 1048576 && Mega::NextBorder(5, &pieces) == 0);
}

// ---- whole downloads --------------------------------------------------------------------------------

static std::string Jobs() { return work + "/browser-downloads"; }

static int JobCount() {
    int count = 0;
    if (There(Jobs()))
        for (const auto& entry : fs::directory_iterator(Jobs())) count += entry.path().filename().string().compare(0, 4, "job-") == 0;
    return count;
}

static const std::string kPage = "https://www.modhost.com/mod/1";

struct Player {
    std::string memory;                   // what the browser has once the page is open
    std::atomic<bool> front_known{true};
    std::atomic<bool> comes_back{false};  // the player gives up
    std::atomic<int> opened{0};
    std::string opened_page;              // the last one
    std::string first;                    // opened before the page, when there is one
    int seconds = 0;
    std::atomic<int> front{1};
    BrowserDownload download;             // last: its thread asks for the ones above

    explicit Player(int port = loader_port) {
        for (const char* name : {"memory", "twice", "closed", "back"}) fs::remove(fake + "/" + name);
        BrowserDownload::Setup setup;
        setup.helper = helper;
        setup.loader_port = port;
        setup.open = [this](const std::string& page) {
            opened_page = page;
            ++opened;
            Write(fake + "/memory.new", std::string(200000, '\0') + memory + std::string(1000, '\0'));
            fs::rename(fake + "/memory.new", fake + "/memory");
            front = 0;
            return true;
        };
        setup.front = [this] {
            if (!front_known) return -1;
            if (comes_back || There(fake + "/closed")) front = 1;
            return front.load();
        };
        download.Configure(setup);
    }

    BrowserDownload::Status Until(std::initializer_list<State> wanted, int seconds = 40) {
        BrowserDownload::Status status;
        for (int i = 0; i < seconds * 100; ++i) {
            status = download.Get();
            for (const State state : wanted)
                if (status.state == state) return status;
            ::usleep(10000);
        }
        std::cerr << "FAILED: stuck in state " << static_cast<int>(status.state) << " " << status.message << "\n";
        std::_Exit(1);
    }
    bool Start(const std::string& page, const std::string& name = {}, std::uint64_t most = 100u << 20) {
        BrowserDownload::Want want;
        want.page = page;
        want.file_name = name;
        want.max_bytes = most;
        want.work_folder = work;
        want.tag = "test";
        want.first = [this] { return first; };
        want.seconds = seconds;
        return download.Start(want);
    }
    BrowserDownload::Status Look(const std::string& page, const std::string& name = {}, std::uint64_t most = 100u << 20) {
        CHECK(Start(page, name, most));
        return Until({State::found, State::failed, State::cancelled});
    }
    BrowserDownload::Status Take(std::size_t index = 0) {
        CHECK(download.Choose(index));
        return Until({State::finished, State::failed, State::paused, State::cancelled});
    }
    void Reach(std::uint64_t bytes) {
        while (download.Get().received < bytes) {
            CHECK(download.Get().state == State::downloading);
            ::usleep(1000);
        }
    }
};

static void InBrowser() {
    { // The usual: after the wait a script makes the link. A picture and an advertisement are not it.
        Player p;
        p.memory = "\"https://www.modhost.com/style.css\" \"https://ads.other.net/Setup.zip\" " +
                   Wide("\"https://cdn.modhost.com/get/Big%20Mod.zip?token=SECRET\" ");
        const auto found = p.Look(kPage);
        CHECK(found.state == State::found && found.found.size() == 1 && p.opened == 1 && !found.by_hand);
        CHECK(found.found[0].name == "Big Mod.zip" && found.found[0].host == "cdn.modhost.com" && found.found[0].size == 3000000 &&
              found.found[0].own_site);
        CHECK(There(fake + "/closed") && !There(fake + "/memory") && Read(fake + "/back") == "1\n" && JobCount() == 0);
        const auto done = p.Take();
        CHECK(done.state == State::finished && done.received == 3000000 && Read(done.file) == Read(Env("DATA") + "/plain.zip"));
        CHECK(fs::path(done.file).filename() == "Big Mod.zip" && JobCount() == 1);
        p.download.Done();
        CHECK(JobCount() == 0 && p.download.Get().state == State::idle);
    }
    { // A site where the player signs in: our own page first, a long watch, the site's file host.
        Player p;
        p.first = "http://console:47815/abc";
        p.seconds = 100000; // no more than the helper takes
        p.memory = "\"https://files.nexus-cdn.com/get/Big%20Mod.zip?expires=99999999999\" ";
        const auto found = p.Look("https://www.nexusmods.com/");
        CHECK(p.opened_page == p.first);
        CHECK(found.state == State::found && found.found.size() == 1 && found.found[0].own_site);
        p.download.Cancel();
    }
    { // Several: all are given, the same one once. Refused: nothing stays.
        Player p;
        p.memory = "\"https://cdn.modhost.com/get/Big%20Mod.zip\" \"https://cdn.modhost.com/get/Other.7z\" "
                   "\"https://cdn.modhost.com/get/Big%20Mod.zip?again=1\" ";
        CHECK(p.Look(kPage).found.size() == 2);
        p.download.Cancel();
        CHECK(p.download.Get().state == State::cancelled && p.download.Get().found.empty() && JobCount() == 0);
        CHECK(!p.download.Choose(0));
    }
    { // With a name known, only what has it; also from a mirror elsewhere.
        Player p;
        p.memory = "\"https://cdn.modhost.com/get/Other.7z\" \"https://mirror.other.net/f/Big_Mod.zip\" ";
        const auto found = p.Look(kPage, "Big Mod.zip");
        CHECK(found.found.size() == 1 && found.found[0].expected && !found.found[0].own_site && found.found[0].name == "Big_Mod.zip");
    }
    { // From elsewhere and no name known: the wait goes on, and it is offered once the player is back.
        Player p;
        p.memory = "\"https://ads.other.net/Setup.zip\" ";
        CHECK(p.Start(kPage));
        (void)p.Until({State::waiting});
        ::usleep(2500000);
        CHECK(p.download.Get().state == State::waiting && p.download.Reopen());
        ::usleep(500000);
        CHECK(p.opened == 2);
        p.comes_back = true;
        const auto found = p.Until({State::found, State::failed});
        CHECK(found.found.size() == 1 && !found.found[0].own_site);
    }
    { // Google Drive's page before a large file: a route without a name.
        Player p;
        p.memory = "\"https://drive.usercontent.google.com/download?id=1AbCdEfGhIjK\" "
                   "\"https://drive.usercontent.google.com/download?id=1AbCdEfGhIjK&amp;confirm=t\" ";
        const auto found = p.Look("https://drive.google.com/file/d/1AbCdEfGhIjK/view");
        CHECK(found.found.size() == 1 && found.found[0].name == "From Drive.zip" && found.found[0].own_site);
        CHECK(p.Take().state == State::finished && JobCount() == 1);
        p.download.Cancel();
        CHECK(JobCount() == 0);
    }
    const auto fails = [](const std::string& memory, Reason reason) {
        Player p;
        p.memory = memory;
        CHECK(p.Start(kPage));
        (void)p.Until({State::waiting});
        ::usleep(1500000);
        p.comes_back = true;
        const auto status = p.Until({State::failed, State::found}, 20);
        if (status.reason != reason) std::cerr << memory << ": reason " << static_cast<int>(status.reason) << ", " << status.message << "\n";
        CHECK(status.state == State::failed && status.reason == reason && !status.message.empty() && JobCount() == 0);
        CHECK(There(fake + "/closed"));
    };
    fails("nothing here ", Reason::nothing);
    fails("\"blob:https://www.modhost.com/1-2-3\" ", Reason::built_in_page);
    fails("\"https://cdn.modhost.com/signin/Big.zip\" ", Reason::needs_browser);
    fails("\"https://cdn.modhost.com/form/Big.zip\" ", Reason::needs_browser);
    fails("\"https://cdn.modhost.com/page/Big.zip\" ", Reason::nothing);
    fails("\"https://cdn.modhost.com/fake/Big.zip\" ", Reason::not_archive);
    fails("\"https://cdn.modhost.com/gone/Big.zip\" ", Reason::gone);
    fails("\"https://cdn.modhost.com/tohttp/Big.zip\" ", Reason::nothing);
    fails("\"https://cdn.modhost.com/tohome/Big.zip\" ", Reason::nothing);
    fails("\"https://cdn.modhost.com/loop/Big.zip\" ", Reason::nothing);
    fails("\"https://cdn.modhost.com/huge/Big.zip\" ", Reason::too_large);
    { // A refusal by the site ends the wait soon, without the player.
        Player p;
        p.memory = "\"https://cdn.modhost.com/signin/Big.zip\" ";
        CHECK(p.Look(kPage).reason == Reason::needs_browser);
    }
    { // A link from before the page opened is another file's. The browser was open before: it is left
      // alone, the other ways are tried, and the player is told.
        Player p;
        Write(fake + "/memory", "\"https://cdn.modhost.com/get/Other.7z\" ");
        p.memory = "\"https://cdn.modhost.com/get/Other.7z\" \"https://cdn.modhost.com/get/Big%20Mod.zip\" ";
        const auto found = p.Look(kPage);
        CHECK(found.found.size() == 1 && found.found[0].name == "Big Mod.zip");
        CHECK(!There(fake + "/closed") && Read(fake + "/back") == "1\n2\n3\n" && found.by_hand);
    }
    { // The console never says where the launcher is: with the browser closed that is enough.
        Player p;
        p.front_known = false;
        p.memory = "\"https://cdn.modhost.com/get/Big%20Mod.zip\" ";
        const auto found = p.Look(kPage);
        CHECK(found.state == State::found && Read(fake + "/back") == "1\n" && !found.by_hand);
    }
    { // Cancelled while waiting.
        Player p;
        p.memory = "nothing ";
        CHECK(p.Start(kPage) && !p.Start(kPage));
        (void)p.Until({State::waiting});
        p.download.Cancel();
        CHECK(p.Until({State::cancelled, State::failed}).state == State::cancelled && There(fake + "/closed") && JobCount() == 0);
    }
    { // Two network processes: neither is read.
        Player p;
        Write(fake + "/twice", "");
        p.memory = "\"https://cdn.modhost.com/get/Big%20Mod.zip\" ";
        CHECK(p.Look(kPage).reason == Reason::not_opened);
    }
    { // The page is the file, two redirects away: no browser. No secure page, no page, no loader.
        Player p;
        const auto found = p.Look("https://cdn.modhost.com/hop/Big%20Mod.zip");
        CHECK(found.state == State::found && p.opened == 0 && found.found[0].size == 3000000);
        CHECK(p.Look("http://www.modhost.com/mod/1").reason == Reason::bad_page && p.Look("https://192.168.1.1/").reason == Reason::bad_page);
        CHECK(p.Look("https://cdn.modhost.com/gone/").reason == Reason::gone);
        Player q(1);
        CHECK(q.Look(kPage).reason == Reason::no_loader && q.opened == 0);
    }
}

static void Loading() {
    const std::string data = Read(Env("DATA") + "/plain.zip");
    for (const char* path : {"drops", "drops-norange"}) { // breaks off; the second server cannot go on
        Player p;
        CHECK(p.Look(std::string{"https://cdn.modhost.com/"} + path + "/Big%20Mod.zip").state == State::found);
        const auto done = p.Take();
        CHECK(done.state == State::finished && Read(done.file) == data);
        p.download.Done();
    }
    const std::string page = "https://cdn.modhost.com/slow/Big%20Mod.zip?token=SECRET";
    { // Paused, and the app closed.
        Player p;
        CHECK(p.Look(page).state == State::found && p.download.Choose(0));
        p.Reach(300000);
        p.download.Pause();
        const auto paused = p.Until({State::paused, State::finished});
        CHECK(paused.state == State::paused && paused.received >= 300000 && JobCount() == 1);
    }
    { // Gone on with at the next start. The state file has no address.
        Player p;
        const auto kept = p.download.CleanUp(work);
        CHECK(kept.size() == 1 && kept[0].name == "Big Mod.zip" && kept[0].tag == "test" && kept[0].size == data.size() && kept[0].done >= 300000);
        const std::string state = Read(Jobs() + "/" + kept[0].id + "/state.txt");
        CHECK(state.find("SECRET") == std::string::npos && state.find("https://") == std::string::npos && state.find("modhost.com/") == std::string::npos);
        CHECK(p.Look(page).state == State::found && p.download.Choose(0));
        const auto done = p.Until({State::finished, State::failed, State::paused});
        CHECK(done.state == State::finished && Read(done.file) == data && fs::path(done.file).parent_path().filename() == kept[0].id);
        p.download.Done();
        CHECK(JobCount() == 0);
    }
    { // Paused, then deleted by the player; cancelled in the middle.
        Player p;
        CHECK(p.Look(page).state == State::found && p.download.Choose(0));
        p.Reach(300000);
        p.download.Pause();
        (void)p.Until({State::paused});
        const auto kept = p.download.CleanUp(work);
        CHECK(kept.size() == 1 && !p.download.DeletePaused(work, "../x") && p.download.DeletePaused(work, kept[0].id) && JobCount() == 0);
        CHECK(p.Look(page).state == State::found && p.download.Choose(0));
        p.Reach(300000);
        p.download.Cancel();
        CHECK(p.Until({State::cancelled}).state == State::cancelled && JobCount() == 0);
    }
    { // More than allowed without saying so; a page instead of the file the second time.
        Player p;
        const auto endless = p.Look("https://cdn.modhost.com/endless/Big.zip", {}, 1000000);
        CHECK(endless.state == State::found && endless.found[0].size == 0);
        CHECK(p.Take().reason == Reason::too_large && JobCount() == 0);
        CHECK(p.Look("https://cdn.modhost.com/once/Big.zip").state == State::found);
        CHECK(p.Take().reason == Reason::needs_browser && JobCount() == 0);
    }
}

static void Cleaning() {
    // What must stay: everything that is not a job of ours, and what links point at.
    fs::create_directories(work + "/precious");
    Write(work + "/precious/save.bin", "save");
    fs::create_directories(Jobs() + "/my own");
    Write(Jobs() + "/my own/x", "x");
    const auto job = [](char digit) { return Jobs() + "/job-" + std::string(16, digit); };
    fs::create_directories(job('1'));
    fs::create_directory_symlink(work + "/precious", job('1') + "/inside");
    fs::create_symlink(work + "/precious/save.bin", job('1') + "/state.txt");
    fs::create_symlink(work + "/nowhere", job('1') + "/dangling");
    fs::create_directory_symlink(work + "/precious", job('2'));
    fs::create_directories(job('3') + "/deep/er");
    Write(job('3') + "/deep/er/x", "x");
    const auto paused = [&](char digit, std::int64_t age, std::size_t size) {
        fs::create_directories(job(digit));
        Write(job(digit) + "/file.part", std::string(size, 'x'));
        Write(job(digit) + "/state.txt", "state=paused\nname=a.zip\nhost=h\ntag=t\nkind=https\npage=1\nsize=100\ndone=50\nwhen=" +
                                             std::to_string(std::time(nullptr) - age) + "\n");
    };
    paused('4', 2 * 86400, 60);  // stays
    paused('5', 4 * 86400, 60);  // too old
    paused('6', 60, 40);         // shorter than it says
    paused('7', -5 * 86400, 60); // from the future: the clock was wrong
    Player p;
    const auto kept = p.download.CleanUp(work);
    CHECK(kept.size() == 1 && kept[0].id == "job-4444444444444444" && JobCount() == 1);
    CHECK(Read(work + "/precious/save.bin") == "save" && Read(Jobs() + "/my own/x") == "x");
    CHECK(p.download.DeletePaused(work, kept[0].id));
    fs::remove_all(Jobs());
    // The folder itself a link: nothing behind it is touched.
    fs::create_directories(work + "/precious/job-1111111111111111");
    fs::create_directory_symlink(work + "/precious", Jobs());
    CHECK(p.download.CleanUp(work).empty() && There(work + "/precious/job-1111111111111111"));
    CHECK(p.Look("https://cdn.modhost.com/get/Big%20Mod.zip").state == State::found && p.Take().reason == Reason::write);
    CHECK(Read(work + "/precious/save.bin") == "save" && There(work + "/precious/job-1111111111111111"));
    fs::remove(Jobs());
    fs::remove_all(work + "/precious");
}

static void MegaFiles() {
    const std::string data = Read(Env("DATA") + "/mega.zip"), file = Env("MEGA_FILE"), folder = Env("MEGA_FOLDER");
    CHECK(data.size() > 5000000 && !BrowserDownload::UsesBrowser(file) && BrowserDownload::UsesBrowser(kPage));
    { // Decrypting in odd amounts, from a border on, and a damaged byte.
        const std::string sealed = Read(Env("DATA") + "/mega.sealed");
        const Mega::Link link = Mega::Parse(file);
        const auto feed = [](Mega::Decryptor& open, std::string& text) { return open.Feed(reinterpret_cast<std::uint8_t*>(text.data()), text.size()); };
        Mega::Decryptor open(link.file_key);
        std::string text = sealed;
        for (std::size_t at = 0, step = 1; at < text.size(); at += step, step = step * 7 % 99991 + 1) {
            step = std::min(step, text.size() - at);
            CHECK(open.Feed(reinterpret_cast<std::uint8_t*>(text.data() + at), step));
        }
        CHECK(text == data && open.Whole());
        Mega::Decryptor first(link.file_key), second(link.file_key), wrong(link.file_key);
        text = sealed.substr(0, 1000000);
        CHECK(feed(first, text) && first.border() == 768 * 1024 && second.GoOn(first.border(), first.mark()));
        text = sealed.substr(first.border());
        CHECK(feed(second, text) && second.Whole());
        text = sealed;
        text[2000000] = static_cast<char>(text[2000000] ^ 1);
        CHECK(feed(wrong, text) && !wrong.Whole());
    }
    { // The server breaks off once in the middle. A wrong key, and none.
        Player p;
        const auto found = p.Look(file);
        CHECK(found.state == State::found && found.found.size() == 1 && found.found[0].name == "M\xC3\xA4 Mod.zip" &&
              found.found[0].size == data.size() && p.opened == 0);
        const auto done = p.Take();
        CHECK(done.state == State::finished && Read(done.file) == data);
        p.download.Done();
        CHECK(JobCount() == 0);
        std::string other = file;
        other[file.find('#') + 3] = file[file.find('#') + 3] == 'A' ? 'B' : 'A';
        CHECK(p.Look(other).reason == Reason::bad_page && p.Look("https://mega.nz/file/AbCdEf12").reason == Reason::bad_page);
    }
    { // A folder: its archives, for the player to pick; one file or folder of it by the link.
        Player p;
        const auto found = p.Look(folder);
        CHECK(found.found.size() == 2 && found.found[0].name == "One.zip" && found.found[1].name == "Two.7z");
        const auto done = p.Take(0);
        CHECK(done.state == State::finished && Read(done.file) == data);
        p.download.Done();
        CHECK(p.Look(folder + "/file/NODE0001").found.size() == 1);
        const auto below = p.Look(folder + "/folder/SUBF0001");
        CHECK(below.found.size() == 1 && below.found[0].name == "Two.7z");
    }
    { // Gone; the limit, told by the API and by the server in the middle; damaged; not secure.
        Player p;
        const auto with = [&](const std::string& id) { return "https://mega.nz/file/" + id + file.substr(file.find('#')); };
        CHECK(p.Look(with("GONE0001")).reason == Reason::gone);
        const auto limit = p.Look(with("LIMIT001"));
        CHECK(limit.reason == Reason::limit && limit.wait == 3000 && limit.message.find("50 minutes") != std::string::npos);
        CHECK(p.Look(with("LIMIT002")).state == State::found);
        const auto broken = p.Take();
        CHECK(broken.state == State::failed && broken.retry && broken.reason == Reason::limit && broken.wait == 7200 && JobCount() == 1);
        CHECK(p.download.CleanUp(work).empty() && JobCount() == 1); // not a pause: kept only while this goes on
        std::string state;
        for (const auto& entry : fs::directory_iterator(Jobs())) state = Read(entry.path().string() + "/state.txt");
        CHECK(state.find("state=running") != std::string::npos);
        CHECK(state.find("mega.nz/") == std::string::npos && state.find(file.substr(file.find('#') + 1)) == std::string::npos);
        const auto done = p.Take(); // the limit is over
        CHECK(done.state == State::finished && Read(done.file) == data);
        p.download.Done();
        CHECK(p.Look(with("LIMIT003")).state == State::found && p.Take().retry && JobCount() == 1);
        CHECK(p.Look(with("GONE0001")).reason == Reason::gone && JobCount() == 0);
        CHECK(p.Look(with("LIMIT003")).state == State::found && p.Take().retry && JobCount() == 1);
        p.download.Cancel();
        CHECK(JobCount() == 0);
        { Player other; CHECK(other.Look(with("LIMIT003")).state == State::found && other.Take().retry && JobCount() == 1); }
        CHECK(JobCount() == 0);
        CHECK(p.Look(with("DAMAGED1")).state == State::found && p.Take().reason == Reason::damaged && JobCount() == 0);
        CHECK(p.Look(with("PLAIN001")).state == State::found && p.Take().state == State::failed && JobCount() == 0);
    }
}

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    fake = Env("BROWSER_FAKE");
    work = Env("WORK");
    helper = Env("HELPER");
    loader_port = std::atoi(Env("LOADER_PORT").c_str());
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "rules") {
        Links();
        Addresses();
        MegaLinks();
    } else if (mode == "browser") {
        InBrowser();
    } else if (mode == "loading") {
        Loading();
        Cleaning();
    } else if (mode == "mega") {
        MegaFiles();
    } else if (mode == "guard") { // a public name that leads home: the connection is refused
        fetch_answer answer;
        fetch_request request{};
        request.url = "https://cdn.modhost.com/get/Big%20Mod.zip";
        CHECK(fetch_run(&request, &answer) == FETCH_FORBIDDEN && answer.status == 0);
    } else if (mode == "kill-loading") { // killed by the script in the middle
        Player p;
        CHECK(p.Look("https://cdn.modhost.com/slow/Big%20Mod.zip").state == State::found && p.download.Choose(0));
        p.Reach(300000);
        std::cout << "now" << std::endl;
        ::pause();
    } else if (mode == "after-kill") {
        CHECK(JobCount() == 1);
        Player p;
        CHECK(p.download.CleanUp(work).empty() && JobCount() == 0);
    } else if (mode == "kill-waiting") {
        Player p;
        p.memory = "nothing ";
        CHECK(p.Start(kPage));
        (void)p.Until({State::waiting});
        ::usleep(500000);
        std::cout << "now" << std::endl;
        ::pause();
    } else {
        return 2;
    }
    std::cout << "browser_download_check " << mode << ": passed" << std::endl;
}
