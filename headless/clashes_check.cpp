// SPDX-License-Identifier: GPL-3.0-or-later
// Host test of clashes.h (tools/check-clashes.py): each kind of clash, and what only looks like one.
// argv[1]: an empty folder of its own.
#include <chrono>
#include <cstdio>
#include <fstream>

#include "clash_worker.h"

namespace fs = std::filesystem;
using namespace Eden;
using Clashes::Kind;

static int failures;
#define CHECK(what) \
    do { if (!(what)) { std::printf("FAIL line %d: %s\n", __LINE__, #what); ++failures; } } while (0)

static fs::path root;
static int number;
static const std::string kBuild = "00112233445566AA";

static void Put(const fs::path& file, const std::string& data) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << data;
}
// A mod in a folder of its own, from {path, content}.
static Clashes::Input Mod(const std::string& name, std::vector<std::pair<std::string, std::string>> files, bool on,
                          std::vector<std::pair<std::string, bool>> cheats = {}) {
    const fs::path folder = root / std::to_string(++number) / name;
    for (const auto& [path, data] : files) Put(folder / path, data);
    return {name, folder.string(), {}, on, std::move(cheats)};
}
static const Clashes::Clash* Find(const std::vector<Clashes::Clash>& all, const std::string& mod,
                                  const std::string& cheat = {}) {
    for (const auto& clash : all)
        if (clash.mod == mod && clash.cheat == cheat) return &clash;
    return nullptr;
}
static std::vector<Clashes::Clash> Run(const std::vector<Clashes::Input>& inputs) {
    return Clashes::Checker{}.Check(inputs);
}

static std::string Ips(std::uint32_t at, const std::string& bytes) {
    std::string out = "PATCH";
    out += static_cast<char>(at >> 16), out += static_cast<char>(at >> 8), out += static_cast<char>(at);
    out += static_cast<char>(0), out += static_cast<char>(bytes.size());
    return out + bytes + "EOF";
}
static std::string Pchtxt(const std::string& records, const std::string& build = kBuild) {
    return "@nsobid-" + build + "\n@enabled\n" + records + "@stop\n";
}
static std::string Ips_path(const std::string& build = kBuild) { return "exefs/" + build + ".ips"; }
static std::string Txt_path(const std::string& build = kBuild) { return "cheats/" + build + ".txt"; }

static void FileCases() {
    auto a = Mod("A", {{"romfs/x/Data.bin", "one"}}, true);
    auto b = Mod("B", {{"romfs/x/data.bin", "two"}}, false);
    auto found = Run({a, b});
    // Only the one that is off is told: what is on has nothing else on against it.
    CHECK(found.size() == 1);
    const auto* clash = Find(found, "B");
    CHECK(clash && clash->certain && clash->kind == Kind::file && clash->other_mod == "A" && clash->other_wins);
    b.on = true;
    found = Run({b, a});
    CHECK(found.size() == 2 && Find(found, "A") && !Find(found, "A")->other_wins && Find(found, "B")->other_wins);
    // The same content, another path, romfs_ext beside romfs, or both off: no clash.
    CHECK(Run({a, Mod("C", {{"romfs/x/data.bin", "one"}}, true)}).empty());
    // Everything on that it is against is named, to be switched off.
    found = Run({a, Mod("B2", {{"romfs/x/data.bin", "six"}}, true), Mod("C", {{"romfs/x/data.bin", "ten"}}, false)});
    CHECK(Find(found, "C") && Find(found, "C")->others.size() >= 1 && Find(found, "C")->others[0].first == "A");
    CHECK(Run({a, Mod("C", {{"romfs/y/data.bin", "two"}}, true)}).empty());
    CHECK(Run({a, Mod("C", {{"romfs_ext/x/data.bin", "two"}}, true)}).empty());
    a.on = b.on = false;
    CHECK(Run({a, b}).empty());
    // romfslite and romfs are one tree; the same size with other bytes differs.
    CHECK(Run({Mod("A", {{"romfs/a", "abc"}}, true), Mod("B", {{"romfslite/a", "abd"}}, true)}).size() == 2);
}

static void Programs() {
    auto a = Mod("A", {{"exefs/subsdk0", "one"}, {"exefs/main.npdm", "n"}}, true);
    auto found = Run({a, Mod("B", {{"exefs/subsdk0", "two"}}, false)});
    CHECK(Find(found, "B") && Find(found, "B")->kind == Kind::program && Find(found, "B")->detail == "subsdk0");
    CHECK(Run({a, Mod("B", {{"exefs/subsdk1", "two"}}, true)}).empty());
    CHECK(Run({a, Mod("B", {{"exefs/subsdk0", "one"}}, true)}).empty());
}

static void Patch() {
    const auto a = Mod("A", {{Ips_path(), Ips(0x1000, "abcd")}}, true);
    auto found = Run({a, Mod("B", {{Ips_path(), Ips(0x1002, "zz")}}, false)});
    CHECK(Find(found, "B") && Find(found, "B")->certain && Find(found, "B")->kind == Kind::patch);
    CHECK(Find(found, "B")->detail == "0x1002" && !Find(found, "B")->other_wins); // the later by name wins
    // The same bytes there, bytes beside it, or another build: no clash.
    CHECK(Run({a, Mod("B", {{Ips_path(), Ips(0x1002, "cd")}}, true)}).empty());
    CHECK(Run({a, Mod("B", {{Ips_path(), Ips(0x1004, "zz")}}, true)}).empty());
    CHECK(Run({a, Mod("B", {{Ips_path("FFEEDDCCBBAA0099"), Ips(0x1000, "zzzz")}}, true)}).empty());
    // A pchtxt against an IPS, with offset_shift, comments, a switched-off part and credits.
    const std::string pch = Pchtxt("@flag offset_shift 0x100\n00000F00 61626364 // same\n");
    CHECK(Run({a, Mod("B", {{"exefs/p.pchtxt", pch}}, true)}).empty());
    CHECK(Run({a, Mod("B", {{"exefs/p.pchtxt", Pchtxt("00001000 \"abXY\"\n")}}, true)}).size() == 2);
    CHECK(Run({a, Mod("B", {{"exefs/p.pchtxt", Pchtxt("@disabled\n00001000 FFFFFFFF\n")}}, true)}).empty());
    CHECK(Run({a, Mod("B", {{"exefs/p.pchtxt", Pchtxt("// 00001000 FFFFFFFF\n2024 by someone\n")}}, true)}).empty());
    // A patch given from elsewhere (mods.h Mod::patches).
    auto b = Mod("B", {}, true);
    const fs::path extra = root / "extra" / (kBuild + ".ips");
    Put(extra, Ips(0x1000, "zz"));
    b.patches = {extra.string()};
    CHECK(Run({a, b}).size() == 2);
}

static std::string Store(std::uint32_t address, std::uint32_t value, const char* width = "04") {
    char line[64];
    std::snprintf(line, sizeof(line), "%s000000 %08X %08X\n", width, address, value);
    return line;
}
static std::string Held(std::uint32_t buttons, const std::string& body) {
    char line[16];
    std::snprintf(line, sizeof(line), "8%07X\n", buttons);
    return line + body + "20000000\n";
}
static std::string IfValue(std::uint32_t equals, const std::string& body) {
    char line[64];
    std::snprintf(line, sizeof(line), "14050000 00002000 %08X\n", equals);
    return line + body + "20000000\n";
}
static std::string Pointer(std::uint32_t second, std::uint32_t value) {
    char line[128];
    std::snprintf(line, sizeof(line), "580F0000 01000000\n580F1000 %08X\n780F0000 00000020\n640F0000 00000000 %08X\n",
                  second, value);
    return line;
}

// Two cheats of two mods; whether the second (off) is told.
static const Clashes::Clash* Two(const std::string& first, const std::string& second) {
    static std::vector<Clashes::Clash> found;
    found = Run({Mod("A", {{Txt_path(), "[one]\n" + first}}, true),
                 Mod("B", {{Txt_path(), "[two]\n" + second}}, false)});
    return Find(found, "B");
}

static void CheatCheat() {
    const auto* clash = Two(Store(0x1000, 99), Store(0x1000, 1));
    CHECK(clash && clash->certain && clash->kind == Kind::cheat_write && clash->other_mod == "A" &&
          clash->detail == "main+0x1000");
    CHECK(Two(Store(0x1000, 99), Store(0x1002, 1, "02")));       // overlapping widths
    CHECK(!Two(Store(0x1000, 99), Store(0x1000, 99)));           // the same value
    CHECK(!Two(Store(0x1000, 0x00630000), Store(0x1002, 0x63, "02"))); // the same bytes
    CHECK(!Two(Store(0x1000, 99), Store(0x1004, 1)));            // beside it
    CHECK(!Two(Store(0x1000, 99), "04100000 00001000 00000001\n")); // the heap, not main
    // Held buttons: it may happen, not always.
    clash = Two(Store(0x1000, 99), Held(0x40, Store(0x1000, 1)));
    CHECK(clash && !clash->certain);
    clash = Two(Held(0x40, Store(0x1000, 99)), Held(0x80, Store(0x1000, 1)));
    CHECK(clash && !clash->certain);
    // A value in memory asked for two ways never both.
    CHECK(!Two(IfValue(1, Store(0x1000, 99)), IfValue(2, Store(0x1000, 1))));
    CHECK(Two(IfValue(1, Store(0x1000, 99)), IfValue(1, Store(0x1000, 1))));
    // The same pointer chain; another chain to the same last offset is not.
    clash = Two(Pointer(0x10, 999), Pointer(0x10, 5));
    CHECK(clash && clash->certain && clash->detail == "main+0x1000000 > +0x10 > +0x20");
    CHECK(!Two(Pointer(0x10, 999), Pointer(0x18, 5)));
    CHECK(!Two(Pointer(0x10, 999), Pointer(0x10, 999)));
    // The master code's registers reach the cheats of its file.
    const std::string with_master = "{m}\n580F0000 01000000\n580F1000 00000010\n[one]\n780F0000 00000020\n640F0000 00000000 00000001\n";
    auto found = Run({Mod("A", {{Txt_path(), with_master}}, true),
                      Mod("B", {{Txt_path(), "[two]\n" + Pointer(0x10, 2)}}, false)});
    CHECK(Find(found, "B") && Find(found, "B")->certain);
    // Another build's file, or two cheats of one file: not told.
    CHECK(Run({Mod("A", {{Txt_path(), "[one]\n" + Store(0x1000, 1)}}, true),
               Mod("B", {{Txt_path("FFEEDDCCBBAA0099"), "[two]\n" + Store(0x1000, 2)}}, true)}).empty());
    CHECK(Run({Mod("A", {{Txt_path(), "[one]\n" + Store(0x1000, 1) + "[two]\n" + Store(0x1000, 2)}}, true,
                   {{"one", true}, {"two", true}})}).empty());
    // The downloaded file's master code runs only with a chosen cheat of its own.
    const std::string database = "{m}\n" + Store(0x1000, 5) + "[one]\n" + Store(0x5000, 1);
    const auto other = Mod("B", {{Txt_path(), "[two]\n" + Store(0x1000, 2)}}, false);
    CHECK(Run({Mod("switch-cheats-db", {{Txt_path(), database}}, true, {{"one", false}}), other}).empty());
    CHECK(Find(Run({Mod("switch-cheats-db", {{Txt_path(), database}}, true, {{"one", true}}), other}), "B"));
    // Only the chosen cheats of a mod count, and each is told on its own.
    found = Run({Mod("A", {{Txt_path(), "[one]\n" + Store(0x1000, 1) + "[two]\n" + Store(0x3000, 2)}}, true,
                     {{"one", false}, {"two", true}}),
                 Mod("B", {{Txt_path(), "[x]\n" + Store(0x1000, 7) + "[y]\n" + Store(0x3000, 7)}}, true,
                     {{"x", false}, {"y", false}})});
    CHECK(Find(found, "B", "y") && !Find(found, "B", "x") && Find(found, "B", "y")->other_cheat == "two");
    CHECK(!Find(found, "A", "two"));
    // What the VM computes is not known: "may" at most.
    clash = Two(Store(0x1000, 99), "580F0000 00005000\n400E0000 00000000 00001000\nA4FE0300\n");
    CHECK(!clash || !clash->certain);
    // Broken words are read as far as the VM would, without harm.
    CHECK(!Two(Store(0x1000, 99), "04000000\n"));
    CHECK(!Two(Store(0x1000, 99), "F1234567 00000000\n"));
}

static void CheatAndPatch() {
    // main+0x1000 is 0x1100 in the file a patch changes.
    const auto patch = Mod("P", {{Ips_path(), Ips(0x1100, "\x1f\x20\x03\xd5")}}, true);
    auto cheat = Mod("C", {{Txt_path(), "[c]\n" + Store(0x1000, 0)}}, false);
    auto found = Run({patch, cheat});
    CHECK(Find(found, "C") && Find(found, "C")->certain && Find(found, "C")->kind == Kind::cheat_patch);
    CHECK(Run({patch, Mod("C", {{Txt_path(), "[c]\n" + Store(0x1000, 0xD503201F)}}, true)}).empty()); // the same
    CHECK(Run({patch, Mod("C", {{Txt_path(), "[c]\n" + Store(0x1100, 0)}}, true)}).empty());
    cheat = Mod("C", {{Txt_path(), "[c]\n" + Held(1, Store(0x1000, 0))}}, true);
    found = Run({patch, cheat});
    CHECK(found.size() == 2 && !Find(found, "C")->certain && !Find(found, "P")->certain);
    // A mod that replaces the program the codes were made for.
    found = Run({Mod("M", {{"exefs/main", "new"}}, true), Mod("C", {{Txt_path(), "[c]\n" + Store(0x10, 1)}}, false)});
    CHECK(Find(found, "C") && !Find(found, "C")->certain && Find(found, "C")->kind == Kind::replaced_program);
}

// A changed file is read again; a large cheat file is read once and quickly.
static void Kept() {
    Clashes::Checker checker;
    auto a = Mod("A", {{"romfs/a", "1"}}, true), b = Mod("B", {{"romfs/a", "1"}}, true);
    CHECK(checker.Check({a, b}).empty());
    Put(fs::path(b.folder) / "romfs/a", "22");
    CHECK(checker.Check({a, b}).size() == 2);
    // Two that name a shared file (packed_name.h): the same by its name; against a plain one by what it holds.
    const std::string sum(64, 'a'), text(300'000, 'x');
    std::string stored;
    const Packed::Write write = [&](const void* data, std::size_t size) { return stored.append(static_cast<const char*>(data), size), true; };
    Packed::Writer writer(3);
    for (std::size_t at = 0; at < text.size(); at += Packed::kFrame)
        CHECK(writer.Frame(text.data() + at, std::min(Packed::kFrame, text.size() - at), write) != 0);
    CHECK(writer.Finish(write));
    const fs::path shared = root / "mods-shared";
    Put(shared / Packed::Make(sum, text.size()), stored);
    const std::string named = "romfs/" + Packed::Make("a", text.size(), sum);
    auto one = Mod("One", {{named, "t"}}, true), two = Mod("Two", {{named, "t"}}, true), plain = Mod("Plain", {{"romfs/a", text}}, true);
    auto changed = Mod("Changed", {{"romfs/a", std::string(300'000, 'y')}}, true);
    one.shared = two.shared = plain.shared = changed.shared = shared.string();
    CHECK(Clashes::Checker{}.Check({one, two, plain}).empty());
    CHECK(Clashes::Checker{}.Check({one, changed}).size() == 2);
    std::string big, other;
    for (int i = 0; i < 16000; ++i) {
        big += "[c" + std::to_string(i) + "]\n" + Store(0x100000 + 4 * i, 1);
        other += "[d" + std::to_string(i) + "]\n" + Store(0x100000 + 4 * i, 2);
    }
    std::vector<std::pair<std::string, bool>> names;
    for (int i = 0; i < 16000; ++i) names.push_back({"c" + std::to_string(i), true});
    auto x = Mod("X", {{Txt_path(), big}}, true, names);
    auto y = Mod("Y", {{Txt_path(), other}}, false);
    const auto start = std::chrono::steady_clock::now();
    const auto found = checker.Check({x, y});
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    CHECK(Find(found, "Y"));
    std::printf("two cheat files of %zu KB: %lld ms\n", big.size() / 1024, static_cast<long long>(ms.count()));
}

// The thread: asked, it answers; the same again is not looked at anew; it stops with the object.
static void Threaded() {
    Clashes::Worker worker;
    auto a = Mod("A", {{"romfs/a", "1"}}, true), b = Mod("B", {{"romfs/a", "2"}}, false);
    const auto answer = [&] {
        for (int i = 0; i < 2000 && worker.Get().busy; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return worker.Get();
    };
    worker.Ask(1, {a, b});
    auto state = answer();
    CHECK(state.checked && state.title == 1 && state.found.size() == 1);
    const unsigned revision = worker.Revision();
    worker.Ask(1, {a, b});
    CHECK(worker.Revision() == revision && !worker.Get().busy);
    b.on = true;
    worker.Ask(1, {a, b});
    state = answer();
    CHECK(state.checked && state.found.size() == 2);
    b.on = false;
    worker.Ask(2, {a, b}); // and left while it works
}

int main(int, char** argv) {
    root = argv[1];
    FileCases();
    Programs();
    Patch();
    CheatCheat();
    CheatAndPatch();
    Kept();
    Threaded();
    std::printf(failures ? "FAIL: %d\n" : "PASS: clashes\n", failures);
    return failures ? 1 : 0;
}
