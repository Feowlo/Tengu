// SPDX-License-Identifier: GPL-3.0-or-later
// The report to share (share_logs.h). With files as arguments: `check NAME,NAME FILE` prints the file cleaned.
#include "share_logs.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace Eden;
static int failed = 0;
static void Same(const std::string& got, const std::string& want) {
    if (got == want) return;
    ++failed;
    std::cerr << "got  " << got << "\nwant " << want << "\n";
}
static void Write(const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }
static std::string Read(const std::string& path) {
    std::stringstream text;
    text << std::ifstream(path, std::ios::binary).rdbuf();
    return text.str();
}

int main(int argc, char** argv) {
    if (argc == 3) {
        ShareLogs::Cleaner cleaner;
        std::stringstream names(argv[1]);
        for (std::string name; std::getline(names, name, ',');) cleaner.Game(name);
        std::ifstream in(argv[2]);
        for (std::string line; std::getline(in, line);) std::cout << cleaner.Line(line) << '\n';
        return 0;
    }
    ShareLogs::Cleaner c;
    c.Game("Brave Fox\xE2\x84\xA2 2");
    c.Game("Brave Fox");
    c.User("Ann");
    c.User("J");
    Same(c.Line("launch: Profile: Ann (1 of 1)"), "launch: Profile: <user> (1 of 1)");
    Same(c.Line("Annual Annex, ANN's cannon"), "Annual Annex, <user>'s cannon");
    Same(c.Line("writing /data/homebrew/PPSA96075 - Brave Fox 2: folders"), "writing /data/homebrew/PPSA96075 - <game>: folders");
    Same(c.Line("brave fox, Brave Foxes"), "<game>, Brave Foxes");
    Same(c.Line("home tiles: Odd Game (Base) [v2].nsp: as it was"), "home tiles: <file>.nsp: as it was");
    Same(c.Line("save usual, file Odd Game v3.2.0.NUP"), "save usual, file <file>.NUP");
    Same(c.Line("read \"/mnt/usb0/roms/A, B.xci\" and /data/x/C d.nsp"), "read \"/mnt/usb0/roms/<file>.xci\" and /data/x/<file>.nsp");
    Same(c.Line("a .nup file of 12 bytes, *.nsp"), "a .nup file of 12 bytes, *.nsp");
    Same(c.Line("title=0100aaaa00002000 0100AAAA00002800 0100AAAA00003001 0400BBBB00004000 0x0100AAAA00002000"),
         "title=<title 1> <title 1+800> <title 1+001> <title 2> 0x<title 1>");
    Same(c.Line("eth0 192.168.1.20 (automatic), 10.0.0.7:9021, 127.0.0.1"), "eth0 <address> (automatic), <address>:9021, 127.0.0.1");
    Same(c.Line("version 1.2.3, 1.2.3.4.5, 999.1.1.1, 0.123456"), "version 1.2.3, 1.2.3.4.5, 999.1.1.1, 0.123456");
    Same(c.Line("fe80::a1b2:c3ff:fe00:1%eth0 at 02:56:11, aa:bb:cc:dd:ee:01"), "<address>%eth0 at 02:56:11, <address>");
    Same(c.Line("Kernel::Fade std::abc, a::b"), "Kernel::Fade std::abc, a::b");
    Same(c.Line("GET https://my.nas.example:8080/api/roms?id=1 (200)"), "GET https://<server>/api/roms?id=1 (200)");
    Same(c.Line("from ann.b@mail.example now"), "from <mail> now");
    Same(c.Line("user 0123456789abcdef0123456789ABCDEF, 0x00000040112000ff"), "user <id>, 0x00000040112000ff");
    Same(c.Line("build 0123456789abcdef0123456789abcdef01234567", true), "build 0123456789abcdef0123456789abcdef01234567");
    Same(c.Line("PLAY_REPORT n=8 title=0400 {\"Course\":\"x\"}"), "(a play report, left out)");
    Same(c.Line("0 localized titles, title 'Fox's Den', version '1.0'"), "0 localized titles, title '<game>', version '1.0'");
    Same(c.Line("reader=byml build=B1BE22A3E44D55AA, title ''"), "reader=byml build=<id>, title ''");
    Same(c.Line(""), "");
    Same(c.Line(".nsp"), ".nsp");

    char base[] = "/tmp/share-logs-XXXXXX";
    const std::string logs = mkdtemp(base), user = logs + "/user";
    std::filesystem::create_directories(user);
    if (ShareLogs::Make(logs, user, "v1", c).logs || std::filesystem::exists(logs + "/report-to-share.txt.part")) ++failed, std::cerr << "made of nothing\n";
    Write(logs + "/crash-20260101-000000.txt", "old\n");
    Write(logs + "/crash-20260102-000000.txt", "what: new, build 0123456789abcdef0123456789abcdef01234567\n");
    Write(logs + "/crash-index.txt", "crash-20260102-000000\n");
    std::string big = "Ann starts\n";
    while (big.size() < 4 * 1024 * 1024) big += "a line of Brave Fox and no more\n";
    Write(user + "/eden_log.txt", big + "the end, Ann");
    const ShareLogs::Made made = ShareLogs::Make(logs, user, "v1", c);
    const std::string text = Read(made.file);
    const auto has = [&](const char* what) { return text.find(what) != std::string::npos; };
    if (made.file != logs + "/report-to-share.txt" || !has("what: new, build 0123456789abcdef") || has("old\n") || !has("<user> starts") ||
        !has("the end, <user>") || !has("the middle is left out") || has("Ann") || has("Fox") || text.size() > 3 * 1024 * 1024)
        ++failed, std::cerr << "the report is not as it should be\n";
    std::filesystem::remove_all(logs);
    std::puts(failed ? "share-logs: FAILED" : "share-logs: ok");
    return failed != 0;
}
