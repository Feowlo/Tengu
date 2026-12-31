// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for eglantineps5/file_checker.h and what it looks with (whole_file.h, byaml_lists.h, track_objects.h), with
// made-up files: whole and damaged ones of each kind; a track that lacks an object, among right ones, mended,
// also from a file shared by two mods; stopped and gone on with; what is kept; the files of a crash.
//
//   check <work folder>             the check
//   check --tracks <folder>..       what is said of real tracks: <folder>/<course>__<name>_muunt.byaml, a folder a mod
#include "eglantineps5/file_checker.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

#include "track_objects.h"

namespace fs = std::filesystem;
using namespace Eden;
using Verdict = WholeFile::State;
#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))

static void Save(const std::string& path, const std::string& data, bool old = true) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << data;
    if (old) fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::hours(1));
}
static std::string Load(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
template <class Done> static void Until(const Done& done) {
    for (int i = 0; i < 2000 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(done());
}
static std::string Little(std::uint64_t value, int size) {
    std::string out;
    for (int i = 0; i < size; ++i) out += static_cast<char>(value >> 8 * i);
    return out;
}
static std::string Big(std::uint64_t value, int size) {
    const std::string little = Little(value, size);
    return {little.rbegin(), little.rend()};
}

// ---- BYAML, either way round ----

struct Value {
    int type = 0xD1; // a number, a text, a list, a dictionary
    std::uint32_t number = 0;
    std::string text{};
    std::vector<Value> list{};
    std::map<std::string, Value> of{};
};
static Value Number(std::uint32_t number) { return {0xD1, number, {}, {}, {}}; }
static Value Text(const std::string& text) { return {0xA0, 0, text, {}, {}}; }
static Value List(std::vector<Value> list) { return {0xC0, 0, {}, std::move(list), {}}; }
static Value Of(std::map<std::string, Value> of) { return {0xC1, 0, {}, {}, std::move(of)}; }
class Writer {
public:
    explicit Writer(bool little) : little_(little) {}
    std::string Make(const Value& top) {
        Names(top);
        out_ = little_ ? "YB" : "BY";
        out_ += N(1, 2) + std::string(16, '\0');
        const std::size_t keys = Table(keys_), texts = Table(texts_), at = Put(top);
        out_.replace(4, 16, N(keys, 4) + N(texts, 4) + N(0, 4) + N(at, 4));
        return out_;
    }

private:
    std::string N(std::uint64_t value, int size) const { return little_ ? Little(value, size) : Big(value, size); }
    void Names(const Value& value) {
        if (value.type == 0xA0) texts_[value.text] = 0;
        for (const Value& one : value.list) Names(one);
        for (const auto& [key, one] : value.of) keys_[key] = 0, Names(one);
    }
    std::size_t Table(std::map<std::string, std::uint32_t>& names) {
        const std::size_t at = out_.size();
        std::string offsets, data;
        std::uint32_t index = 0;
        for (auto& [name, number] : names) {
            number = index++;
            offsets += N(8 + 4 * names.size() + data.size(), 4);
            data += name + '\0';
        }
        out_ += '\xC2' + N(names.size(), 3) + offsets + N(8 + 4 * names.size() + data.size(), 4) + data;
        out_.resize((out_.size() + 3) / 4 * 4);
        return at;
    }
    std::size_t Put(const Value& value) {
        std::vector<std::uint32_t> values;
        const auto one = [&](const Value& child) {
            values.push_back(child.type == 0xA0 ? texts_.at(child.text) : child.type >= 0xC0 && child.type < 0xD0 ? static_cast<std::uint32_t>(Put(child)) : child.number);
        };
        for (const Value& child : value.list) one(child);
        for (const auto& [key, child] : value.of) one(child);
        const std::size_t at = out_.size();
        out_ += static_cast<char>(value.type) + N(values.size(), 3);
        std::size_t i = 0;
        for (const auto& [key, child] : value.of) out_ += N(keys_.at(key), 3) + static_cast<char>(child.type) + N(values[i++], 4);
        for (const Value& child : value.list) out_ += static_cast<char>(child.type);
        out_.resize((out_.size() + 3) / 4 * 4);
        if (value.type == 0xC0)
            for (const std::uint32_t number : values) out_ += N(number, 4);
        return at;
    }
    bool little_;
    std::string out_;
    std::map<std::string, std::uint32_t> keys_, texts_;
};
static std::string Track(const std::vector<std::uint32_t>& placed, const std::vector<std::string>& names, bool little = true, std::uint32_t unlisted = 0) {
    std::vector<Value> objects, numbers{Number(9007)}, texts;
    for (const std::uint32_t number : placed) {
        objects.push_back(Of({{"ObjId", Number(number)}, {"Name", Text("placed")}}));
        if (number != unlisted) numbers.push_back(Number(number));
    }
    for (const std::string& name : names) texts.push_back(Text(name));
    return Writer(little).Make(Of({{"Obj", List(objects)}, {"MapObjIdList", List(numbers)}, {"MapObjResList", List(texts)}, {"LapNumber", Number(3)}}));
}
static Byaml::Bytes Raw(const std::string& text) { return {text.begin(), text.end()}; }
static std::set<std::string> NamesOf(const std::string& track) { return Tracks::Read(Byaml::File(Raw(track)), "").value().names; }

// ---- the kinds of files ----

static Verdict Look(const std::string& data, const char* name) {
    const WholeFile::Source from{data.size(), [&](void* to, std::size_t size, std::uint64_t at) {
                                     return at + size <= data.size() && (std::memcpy(to, data.data() + at, size), true);
                                 }};
    return WholeFile::Content(from, name);
}
// Never cut is bad, and good again; every shorter one is damaged (from `least` on it is known for what it is).
static void Cuts(const std::string& whole, const char* name, std::size_t least = 4) {
    CHECK(Look(whole, name) == Verdict::good && Look(whole + "tail", name) == Verdict::good);
    for (std::size_t size = least; size < whole.size(); ++size)
        if (Look(whole.substr(0, size), name) != Verdict::damaged) {
            std::fprintf(stderr, "FAIL: %s cut at %zu of %zu is taken as whole\n", name, size, whole.size());
            std::exit(1);
        }
}
static std::string Yaz0() {
    // "abcabcabc", "x" 40 times: plain bytes, a short and a long repeat.
    std::string packed = "Yaz0" + Big(3 + 6 + 1 + 39, 4) + std::string(8, '\0');
    return packed + "\xE8" "abc" + "\x40\x02" + "x" + std::string("\x00\x00\x15", 3);
}
static std::string Zstd(const std::string& data, int level) {
    std::string out(ZSTD_compressBound(data.size()), '\0');
    out.resize(ZSTD_compress(out.data(), out.size(), data.data(), data.size(), level));
    return out;
}
static std::string Sarc() {
    return "SARC" + Little(0x14, 2) + "\xFF\xFE" + Little(0x40, 4) + Little(0x38, 4) + Little(0x100, 4) + "SFAT" + Little(12, 2) + Little(1, 2) +
           Little(0x65, 4) + Little(1, 4) + Little(0, 4) + Little(0, 4) + Little(8, 4) + std::string(4, '\0') + "SFNT8bytes..";
}
static std::string Digits(const std::string& data) {
    unsigned char digest[32];
    char text[65];
    self_update_sha256 hash;
    self_update_sha256_start(&hash);
    self_update_sha256_add(&hash, data.data(), data.size());
    self_update_sha256_finish(&hash, digest);
    self_update_sha256_hex(digest, text);
    return text;
}
static std::string Parts(const std::vector<std::pair<std::string, std::string>>& parts, bool hashed) {
    std::string entries, names, data;
    for (const auto& [name, content] : parts) {
        entries += Little(data.size(), 8) + Little(content.size(), 8) + Little(names.size(), 4) + std::string(hashed ? 0x40 - 20 : 4, '\0');
        names += name + '\0';
        data += content;
    }
    return (hashed ? "HFS0" : "PFS0") + Little(parts.size(), 4) + Little(names.size(), 4) + std::string(4, '\0') + entries + names + data;
}
static std::string Card(const std::string& secure) {
    std::string head(0x200, '\0');
    head.replace(0x100, 4, "HEAD").replace(0x130, 8, Little(0x200, 8));
    return head + Parts({{"update", ""}, {"secure", secure}}, true);
}

// A .nup: `content` as it is, and with a "2" behind it compressed; stored for them: `plain`, `packed`.
static std::string Nup(const std::string& content, const std::string& plain, const std::string& packed) {
    NupSlim::Superblock super{};
    NupSlim::TocHeader header{0x01434F54, 1, 1, 2, 0, 5, 0};
    NupSlim::Package package{};
    package.exefs_dir = package.romfs_dir = NupSlim::kNone;
    NupSlim::Dir dir{0, 1, 0, 2, 0};
    const std::uint32_t children[] = {1, 2};
    std::string toc;
    const auto put = [&](const void* data, std::size_t size) { toc.append(static_cast<const char*>(data), size); };
    header.pool_offset = sizeof(header) + sizeof(package) + sizeof(dir) + 2 * sizeof(NupSlim::File) + sizeof(children);
    super.toc_offset = sizeof(super);
    super.blob_offset = (sizeof(super) + header.pool_offset + header.pool_size + 15) / 16 * 16;
    NupSlim::File files[2]{};
    const std::string contents[] = {content, content + "2"}, stored[] = {plain, packed};
    std::string blob;
    for (int i = 0; i < 2; ++i) {
        files[i].name_length = 1;
        files[i].size = contents[i].size();
        files[i].extent_offset = super.blob_offset + blob.size();
        files[i].extent_size = stored[i].size();
        files[i].codec = static_cast<std::uint8_t>(i);
        const std::string digits = Digits(contents[i]);
        for (std::size_t d = 0; d < 32; ++d) files[i].sha256[d] = static_cast<std::uint8_t>(std::stoi(digits.substr(2 * d, 2), nullptr, 16));
        blob += stored[i];
        blob.resize((blob.size() + 15) / 16 * 16);
    }
    put(&header, sizeof(header)), put(&package, sizeof(package)), put(&dir, sizeof(dir)), put(files, sizeof(files)), put(children, sizeof(children)), put("names", 5);
    std::memcpy(super.magic, "NUP\1", 4);
    super.header_size = sizeof(super);
    super.toc_size = toc.size();
    super.package_count = 1;
    super.file_size = super.blob_offset + blob.size();
    NupSlim::Toc::Digest({toc.begin(), toc.end()}, super.toc_sha256);
    std::string out(reinterpret_cast<const char*>(&super), sizeof(super));
    out += toc;
    out.resize(super.blob_offset);
    return out + blob;
}

static void Kinds(const std::string& folder) {
    Cuts(Yaz0(), "a.szs", 5);
    Cuts(Zstd(std::string(300'000, 'a') + Yaz0(), 3), "a.zs");
    Cuts(Zstd("short", 19) + Zstd("another", 1), "a.zs", 14 + 5);
    Cuts(Sarc(), "a.sarc");
    Cuts(Track({1, 2}, {"One"}), "a.byaml", 4);
    CHECK(Look(Track({1, 2}, {"One"}, false), "a.byaml") == Verdict::good);
    CHECK(Look("", "a.szs") == Verdict::damaged && Look("", "a.txt") == Verdict::good && Look("no kind", "a.szs") == Verdict::good);
    CHECK(Look(std::string(100, '\0'), "a.szs") == Verdict::damaged && Look(std::string(100, '\0'), "a.bin") == Verdict::good);

    const std::string content(3'000'000, 'n'), named = std::string(32, '0') + ".nca";
    std::string spoilt = content;
    spoilt[1'500'000] = 'm';
    const auto look = [&](const std::string& data, const char* ending, bool sums) {
        Save(folder + "/one" + ending, data);
        return WholeFile::Container(folder + "/one" + ending, sums);
    };
    for (const bool card : {false, true}) {
        const auto pack = [&](const std::string& data) {
            const std::string parts = Parts({{"a.cnmt.nca", "meta"}, {named, data}, {"x.tik", "ticket"}}, card);
            return card ? Card(parts) : parts;
        };
        const char* const ending = card ? ".xci" : ".nsp";
        CHECK(look(pack(content), ending, false) == Verdict::good && look(pack(content), ending, true) == Verdict::good);
        CHECK(look(pack(content) + "padding", ending, true) == Verdict::good);
        CHECK(look(pack(content).substr(0, 2'000'000), ending, false) == Verdict::damaged);
        CHECK(look(pack(content).substr(0, card ? 0x230 : 0x20), ending, false) == Verdict::damaged);
    }
    CHECK(look("", ".nsp", false) == Verdict::damaged && look("something else altogether", ".nsp", true) == Verdict::good);
    const std::string packed = Zstd(content + "2", 3);
    CHECK(look(Nup(content, content, packed), ".nup", true) == Verdict::good && look(Nup(content, content, packed), ".nup", false) == Verdict::good);
    CHECK(look(Nup(content, spoilt, packed), ".nup", true) == Verdict::damaged && look(Nup(content, spoilt, packed), ".nup", false) == Verdict::good);
    CHECK(look(Nup(content, content, Zstd(spoilt + "2", 3)), ".nup", true) == Verdict::damaged);
    CHECK(look(Nup(content, content, packed).substr(0, 1'000'000), ".nup", false) == Verdict::damaged);
    Save(folder + "/one.nup", Nup(content, content, packed));
    CHECK(WholeFile::Container(folder + "/one.nup", true, [] { return true; }) == Verdict::stopped);
}

// ---- tracks ----

static void Learning() {
    // The object 1224 needs "Chain"; everything has 1 and "Common"; 5100 is scenery.
    std::vector<Tracks::Track> tracks;
    const auto add = [&](const std::string& course, std::set<std::uint32_t> placed, std::set<std::string> names) {
        placed.insert(1001), names.insert("Common");
        tracks.push_back({course, placed, placed, names});
    };
    add("bad", {1224, 5100, 1300}, {"Grass"});
    add("a", {1224, 1300}, {"Chain"});
    add("b", {1224, 1002}, {"Chain", "Two"});
    add("c", {1224, 1003, 5200}, {"Chain", "Three", "Sky"});
    add("d", {1300, 5200}, {"Sky"});
    add("e", {5200}, {}); // (scenery that is not loaded)
    std::vector<Tracks::Missing> found = Tracks::Suspects(tracks);
    CHECK(found.size() == 1 && found[0].track == 0 && found[0].number == 1224 && found[0].name == "Chain" && found[0].courses == 3);
    const auto none = [](std::size_t) -> const Tracks::Table* { return nullptr; };
    CHECK(Tracks::Certain(tracks, found, none).empty()); // (too few to go by without the game's table)
    Tracks::Table table{{1224, {"Chain", "Area"}}};
    CHECK(Tracks::Certain(tracks, found, [&](std::size_t) { return &table; }).size() == 1);
    table = {{1224, {"Other"}}};
    CHECK(Tracks::Certain(tracks, found, [&](std::size_t) { return &table; }).empty());
    table = {{1, {"Chain"}}};
    CHECK(Tracks::Certain(tracks, found, [&](std::size_t) { return &table; }).empty());
    for (std::uint32_t i = 0; i < 100; ++i) add("more" + std::to_string(i), {3000 + i}, {});
    CHECK(Tracks::Certain(tracks, Tracks::Suspects(tracks), none).size() == 1);
    // With the table one other track is enough; not where a second lacks it, nor by a table that most tracks differ from.
    std::vector<Tracks::Track> few(tracks.begin(), tracks.begin() + 2);
    for (std::uint32_t i = 0; i < 20; ++i) few.push_back({"few" + std::to_string(i), {1400, 3000 + i}, {1400}, {"Common"}});
    table = {{1224, {"Chain"}}, {1300, {"Grass"}}, {1400, {"Common"}}, {5100, {"Scenery"}}};
    few[1].names.insert("Grass");
    const auto the = [&](std::size_t) { return &table; };
    CHECK(Tracks::ByTable(few, the).size() == 1 && Tracks::ByTable(few, the)[0].name == "Chain" && Tracks::ByTable(few, none).empty());
    few.push_back({"more", {1224}, {1224}, {}});
    CHECK(Tracks::ByTable(few, the).empty());
    few.pop_back();
    table[1400] = {"Unknown"};
    CHECK(Tracks::ByTable(few, the).empty());
    // The same mod twice: both are told of. A second that lacks it in its own way: nothing is certain any more.
    tracks.push_back(tracks[0]);
    CHECK(Tracks::Suspects(tracks).size() == 2);
    tracks.pop_back();
    add("other", {1224, 1777}, {});
    CHECK(Tracks::Suspects(tracks).empty());
    tracks.pop_back();
    // Something else on all of those tracks that the bad one has not: that may be the reason.
    for (std::size_t i = 1; i < 4; ++i) tracks[i].placed.insert(5555);
    CHECK(Tracks::Suspects(tracks).empty());

    for (const bool little : {true, false}) {
        const Byaml::File before(Raw(Track({1500, 1224, 1001}, {"Common", "Zebra"}, little, 1224)));
        const Byaml::Bytes made = Tracks::Mended(before, {"Chain", "Zebra 2"}, {1224});
        const auto after = Tracks::Read(Byaml::File(made), "");
        CHECK(after && after->names == std::set<std::string>({"Common", "Zebra", "Chain", "Zebra 2"}) && after->numbers == std::set<std::uint32_t>({9007, 1500, 1224, 1001}));
        const Byaml::File result(made);
        // (The table of texts stays in order, which a game asks for, and every other text is the one it was.)
        CHECK(before.Sorted() && result.Sorted() && Byaml::File::Same(before, result, {Tracks::kNames, Tracks::kNumbers}));
        const auto numbers = result.Get(result.Root(), Tracks::kNumbers);
        CHECK(numbers && result.At(*numbers, 0).value == 9007 && result.At(*numbers, 1).value == 1500 && result.At(*numbers, 2).value == 1224);
        CHECK(result.Get(result.Root(), "LapNumber")->value == 3 && Tracks::Mended(before, {}, {1224}).empty());
    }
    // A name that is among its texts already is not put there twice.
    const Byaml::File has(Raw(Track({1224}, {"Common"})));
    CHECK(Tracks::Read(Byaml::File(Tracks::Mended(has, {"placed"}, {1224})), "")->names.contains("placed"));
    const std::string table_file = Writer(true).Make(List({Of({{"ObjId", Number(1224)}, {"ResName", List({Text("Chain")})}}), Of({{"ObjId", Number(3)}, {"ResName", List({})}})}));
    CHECK(Tracks::ReadTable(Byaml::File(Raw(table_file)))->at(1224) == std::set<std::string>{"Chain"} && !Tracks::ReadTable(has));
}

// ---- the whole of it ----

static void Whole(const std::string& folder) {
    constexpr std::uint64_t kTitle = 0x0100ABCD0000F000ull;
    const std::string mods = folder + "/mods", roms = folder + "/roms", kept = folder + "/check.txt";
    const std::string game = mods + "/0100ABCD0000F000", one = game + "/One", packed = mods + "/Pack/atmosphere/contents/0100ABCD0000F000";
    const auto course = [](const std::string& mod, const std::string& name) { return mod + "/romfs/Course/" + name + "/course_muunt.byaml"; };
    const std::string bad = Track({1224, 5100}, {"Common"}), good = Track({1224, 1002}, {"Common", "Chain"});
    Save(course(one, "Bad"), bad);
    Save(course(one, "Good"), good);
    Save(course(packed, "Deep"), Track({1003}, {"Common"}));
    for (std::uint32_t i = 0; i < 40; ++i) Save(course(packed, "More" + std::to_string(i)), Track({3000 + i}, {"Common"}));
    Save(one + "/romfs/fine.szs", Yaz0());
    Save(roms + "/fine.nsp", Parts({{"a.nca", "content"}}, false));
    Save(roms + "/sub/cut.nsp", Parts({{"a.nca", "content"}}, false).substr(0, 50));
    fs::create_directories(folder + "/updates");
    const std::string table = Writer(true).Make(List({Of({{"ObjId", Number(1224)}, {"ResName", List({Text("Chain")})}})}));
    std::atomic<bool> busy{false};
    int tables = 0, changes = 0;
    const auto setup = [&] {
        FileChecker::Setup from;
        from.roms = roms, from.updates = folder + "/updates", from.mods = mods, from.kept = kept, from.delay = 0;
        from.all_mods = [&] { return Mods::Scan(mods); };
        from.used_mods = [&](std::uint64_t title) { return Mods::List(mods, title); };
        from.game_name = [&](std::uint64_t title) { return title == kTitle ? std::string{"A game"} : std::string{}; };
        from.game_files = [&](const FileChecker::Crashed& crashed) { return std::vector<std::string>{roms + "/" + crashed.file}; };
        from.table = [&](std::uint64_t, const std::function<bool()>&) { return ++tables, std::optional(Raw(table)); };
        from.busy = [&] { return busy.load(); };
        from.changed = [&] { ++changes; };
        return from;
    };
    const auto over = [](const FileChecker& checker) { return checker.State().checked && !checker.State().running; };
    const auto find = [](const FileChecker& checker, const std::string& name) {
        for (const pe::ui::FileFault& fault : checker.State().faults)
            if (fault.name == name) return fault;
        return pe::ui::FileFault{};
    };
    {
        FileChecker checker(setup());
        busy = true; // (a long job)
        checker.Look();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(!checker.State().checked);
        busy = false;
        Until([&] { return over(checker); });
        const auto fault = find(checker, "One");
        CHECK(checker.State().faults.size() == 2 && fault.fixable && fault.tell && fault.game == "A game");
        CHECK(fault.what.find("Bad") != std::string::npos && find(checker, "cut.nsp").tell && !find(checker, "cut.nsp").fixable);
        checker.Told({find(checker, "cut.nsp").key}, true);
        CHECK(!find(checker, "cut.nsp").tell && find(checker, "One").tell);
        // Mended: everything else is as it was.
        checker.Fix({fault.key});
        Until([&] { return checker.State().answered == 1 && over(checker); });
        CHECK(checker.State().well && changes == 1 && NamesOf(Load(course(one, "Bad"))) == std::set<std::string>({"Common", "Chain"}));
        CHECK(find(checker, "One").key.empty() && checker.State().message.find("One") != std::string::npos && Load(course(one, "Good")) == good);
        CHECK(!fs::exists(ModTemp::Root(mods)) || fs::is_empty(ModTemp::Root(mods)));
    }
    const std::string notes = Load(kept);
    CHECK(notes.find("muted\t") != std::string::npos);
    {   // The next start: nothing that is unchanged is opened (it would be said to be whole).
        const auto time = fs::last_write_time(roms + "/fine.nsp");
        const std::string whole = Load(roms + "/fine.nsp");
        Save(roms + "/fine.nsp", std::string(whole.size(), '\0').replace(0, 4, "PFS0").replace(4, 1, "\x40"));
        fs::last_write_time(roms + "/fine.nsp", time);
        FileChecker checker(setup());
        checker.Look();
        Until([&] { return over(checker); });
        CHECK(find(checker, "fine.nsp").key.empty() && !find(checker, "cut.nsp").tell && find(checker, "One").key.empty());
        // The mod installed again as it was: told again.
        Save(course(one, "Bad"), bad);
        fs::last_write_time(course(one, "Bad"), fs::file_time_type::clock::now() - std::chrono::hours(2));
        checker.CheckNow();
        Until([&] { return over(checker); });
        CHECK(find(checker, "One").fixable);
        // Changed: looked at again.
        Save(roms + "/fine.nsp", whole.substr(0, 45));
        checker.CheckNow();
        Until([&] { return over(checker); });
        CHECK(find(checker, "fine.nsp").tell);
        Save(roms + "/fine.nsp", whole);
        Save(roms + "/late.nsp", whole.substr(0, 45), false); // (being copied right now)
        checker.CheckNow();
        Until([&] { return over(checker); });
        CHECK(find(checker, "fine.nsp").key.empty() && find(checker, "late.nsp").key.empty());
        fs::remove(roms + "/late.nsp");
    }
    {   // Compressed, and shared with another mod: each gets a file of its own, the shared one stays.
        const std::string two = game + "/Two", store = Packed::SharedFolder(mods), sum(64, 'a');
        const std::string shared = store + "/" + Packed::Make(sum, bad.size());
        std::string stored;
        Packed::Writer writer(3);
        const Packed::Write put = [&](const void* data, std::size_t size) { return stored.append(static_cast<const char*>(data), size), true; };
        CHECK(writer.Frame(bad.data(), bad.size(), put) != 0 && writer.Finish(put));
        Save(shared, stored);
        fs::remove(course(one, "Bad"));
        for (const std::string& mod : {one, two}) {
            Save(mod + "/" + Packed::kMark, "mark");
            Save(mod + "/romfs/Course/Bad/" + Packed::Make("course_muunt.byaml", bad.size(), sum), "");
        }
        Save(two + "/romfs/own.szs." + "9.tzs", "not such a file");
        fs::remove(kept);
        FileChecker checker(setup());
        checker.CheckNow();
        Until([&] { return over(checker); });
        CHECK(find(checker, "One").fixable && find(checker, "Two").key.starts_with("mod "));
        std::vector<std::string> keys;
        for (const pe::ui::FileFault& fault : checker.State().faults)
            if (fault.fixable) keys.push_back(fault.key);
        CHECK(keys.size() == 2);
        checker.Fix(keys);
        Until([&] { return checker.State().answered == 1 && over(checker); });
        CHECK(checker.State().well && Load(shared) == stored);
        for (const std::string& mod : {one, two}) CHECK(NamesOf(Load(course(mod, "Bad"))).contains("Chain") && !fs::exists(mod + "/romfs/Course/Bad/" + Packed::Make("course_muunt.byaml", bad.size(), sum)));
        // What a mod shares is gone.
        fs::remove_all(store);
        Save(one + "/romfs/" + Packed::Make("gone.szs", 9, sum), "");
        checker.CheckNow();
        Until([&] { return over(checker); });
        CHECK(find(checker, "One").what.find("gone.szs") != std::string::npos);
        fs::remove_all(two);
        fs::remove(one + "/romfs/" + Packed::Make("gone.szs", 9, sum));
    }
    {   // After a crash: the game's contents are looked at by their checksums, whatever is kept; and not when switched off.
        const std::string content = "content";
        Save(roms + "/crashed.nup", Nup(content, "Content", Zstd(content + "2", 3)));
        {
            FileChecker checker(setup());
            checker.CheckNow();
            Until([&] { return over(checker); });
            CHECK(find(checker, "crashed.nup").key.empty());
        }
        auto from = setup();
        from.crashed = FileChecker::Crashed{"crashed.nup", kTitle};
        from.automatic = false;
        FileChecker checker(from);
        checker.Look();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(!checker.State().running && !checker.State().checked && !checker.State().automatic);
        checker.Automatic(true);
        Until([&] { return over(checker); });
        CHECK(find(checker, "crashed.nup").tell);
    }
    {   // Ended in the middle: over in a moment; the crash is still to be looked into at the next start, and is.
        const std::string content(150'000'000, 'x');
        Save(roms + "/large.nup", Nup(content, content.substr(1) + "y", Zstd(content + "2", 1)));
        auto from = setup();
        from.crashed = FileChecker::Crashed{"large.nup", kTitle};
        auto checker = std::make_unique<FileChecker>(from);
        checker->Look();
        Until([&] { return checker->State().running && checker->State().percent > 0; });
        const auto start = std::chrono::steady_clock::now();
        checker.reset();
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
        CHECK(Load(kept).find("crashed\t0100abcd0000f000\tlarge.nup") != std::string::npos);
        FileChecker next(setup());
        next.Look();
        Until([&] { return over(next); });
        CHECK(find(next, "large.nup").tell);
    }
    CHECK(Load(kept).find("crashed\t") == std::string::npos && tables > 0);
}

static int Real(int count, char** folders) {
    std::vector<Tracks::Track> tracks;
    std::vector<std::string> names;
    for (int i = 0; i < count; ++i)
        for (const auto& file : fs::directory_iterator(folders[i])) {
            const std::string name = file.path().filename().string();
            if (!Tracks::IsTrack(Mods::Lower(name))) continue;
            const std::string data = Load(file.path().string());
            const Byaml::File byaml(Raw(data));
            auto track = Tracks::Read(byaml, Mods::Lower(name.substr(0, name.find("__"))));
            if (!track) {
                std::printf("NOT READ: %s\n", name.c_str());
                continue;
            }
            tracks.push_back(std::move(*track));
            names.push_back(fs::path(folders[i]).filename().string() + "/" + name);
        }
    const auto suspects = Tracks::Suspects(tracks);
    const auto certain = Tracks::Certain(tracks, suspects, [](std::size_t) { return nullptr; });
    std::printf("%zu tracks; %zu suspects (to be confirmed by the game's table), %zu certain without it\n", tracks.size(), suspects.size(), certain.size());
    for (const auto& one : suspects) {
        const bool sure = std::any_of(certain.begin(), certain.end(), [&](const auto& other) { return other.track == one.track && other.name == one.name; });
        const std::string path = names[one.track];
        std::string full;
        for (int i = 0; i < count; ++i)
            if (fs::path(folders[i]).filename().string() == path.substr(0, path.find('/'))) full = std::string(folders[i]) + path.substr(path.find('/'));
        const bool mended = !Tracks::Mended(Byaml::File(Raw(Load(full))), {one.name}, {one.number}).empty();
        std::printf("%s %s: %u %s, by %zu courses; mends: %s\n", sure ? "certain" : "suspect", path.c_str(), one.number, one.name.c_str(), one.courses, mended ? "yes" : "NO");
    }
    return 0;
}

int main(int count, char** arguments) {
    if (count > 2 && std::string(arguments[1]) == "--tracks") return Real(count - 2, arguments + 2);
    if (count > 4 && std::string(arguments[1]) == "--mend") { // a track, the new one, names
        const Byaml::Bytes made = Tracks::Mended(Byaml::File(Raw(Load(arguments[2]))), {arguments + 4, arguments + count}, {});
        std::ofstream(arguments[3], std::ios::binary).write(reinterpret_cast<const char*>(made.data()), static_cast<std::streamsize>(made.size()));
        return made.empty();
    }
    if (count > 2 && std::string(arguments[1]) == "--file") return std::printf("%d\n", static_cast<int>(Look(Load(arguments[2]), "a.szs"))), 0;
    CHECK(count == 2);
    const std::string folder = arguments[1];
    Kinds(folder + "/kinds");
    Learning();
    Whole(folder + "/whole");
    std::puts("file_checker PASS");
    return 0;
}
