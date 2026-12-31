// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for nup_join_job.cpp with the emulator's own readers and made-up packages (.nsp files of decrypted NCAs: no
// keys): a base game and two updates, each a patch on the base game's own layout, become one file; the originals are as
// they were; what must not be joined is refused; and an update that "came out later" still opens on the base game's
// program file as it is put together again from the one file (nup_base_layout.h). Encrypted packages are not made here.
#include "nup_join_job.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>

#define EDEN_JOIN_OPENSSL
#include "content_facts.h"
#include "nup_join_reader.h"

#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/fssystem/fssystem_bucket_tree.h"
#include "core/file_sys/fssystem/fssystem_indirect_storage.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"

#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))
namespace fs = std::filesystem;
namespace Join = Eden::NupJoin;
using namespace FileSys;
using Bytes = std::vector<u8>;
using Files = std::map<std::string, Bytes>;
using Error = Eden::NupSlim::Error;

// (metadata_bridge.cpp's, which needs all of the emulator.)
std::recursive_mutex& Eden::Compat::Opening() {
    static std::recursive_mutex opening;
    return opening;
}
Eden::Package::Kind Eden::Compat::PackageKind(const VirtualFile& file) { return file ? Eden::Package::ByName(file->GetName()) : Eden::Package::Kind::none; }
bool Eden::Compat::ReadMeta(const VirtualFile& meta, std::uint32_t* version, std::uint32_t*) {
    for (const auto& section : NCA(meta).GetSubdirectories())
        for (const auto& file : section->GetFiles()) return *version = CNMT(file).GetTitleVersion(), true;
    return false;
}
// (core/loader/loader.cpp's, the same; and what only compressed packages need.)
Loader::FileType Loader::IdentifyFile(VirtualFile file) {
    u32 magic = 0;
    return file->ReadObject(&magic) == sizeof(magic) && magic == 0x30534650 ? FileType::NSP : FileType::Unknown;
}
Loader::FileType Loader::GuessFromFilename(const std::string&) { return FileType::Unknown; }

namespace {
constexpr u64 kTitle = 0x0100ABCD12340000;
constexpr u32 kOld = 1245184, kNew = 1507328, kLater = 1900544;

std::mt19937_64 dice(5);
Bytes Made(std::size_t size, bool small = false) {
    Bytes out(size);
    for (u8& b : out) b = static_cast<u8>(small ? dice() & 0x0F : dice());
    return out;
}
template <class T> void Put(Bytes& to, std::size_t at, const T& value) {
    if (to.size() < at + sizeof(T)) to.resize(at + sizeof(T));
    std::memcpy(to.data() + at, &value, sizeof(T));
}
Bytes Pfs(const std::vector<std::pair<std::string, Bytes>>& files) {
    std::string names;
    for (const auto& file : files) names += file.first + '\0';
    names.resize((names.size() + 31) / 32 * 32);
    Bytes out(0x10 + files.size() * 0x18);
    std::memcpy(out.data(), "PFS0", 4);
    Put(out, 4, static_cast<u32>(files.size()));
    Put(out, 8, static_cast<u32>(names.size()));
    u64 offset = 0;
    u32 name = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x18 + i * 0x18, static_cast<u64>(files[i].second.size()));
        Put(out, 0x20 + i * 0x18, name);
        offset += files[i].second.size();
        name += static_cast<u32>(files[i].first.size() + 1);
    }
    out.insert(out.end(), names.begin(), names.end());
    for (const auto& file : files) out.insert(out.end(), file.second.begin(), file.second.end());
    return out;
}
VirtualDir Folder(const Files& files, const std::string& name = {}) {
    auto dir = std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{}, std::vector<VirtualDir>{}, name);
    std::map<std::string, Files> below;
    for (const auto& [path, bytes] : files)
        if (const auto slash = path.find('/'); slash != std::string::npos) below[path.substr(0, slash)][path.substr(slash + 1)] = bytes;
        else dir->AddFile(std::make_shared<VectorVfsFile>(bytes, path));
    for (const auto& [folder, inside] : below) dir->AddDirectory(Folder(inside, folder));
    return dir;
}
Files Content(const VirtualDir& dir, const std::string& at = {}) {
    Files out;
    if (!dir) return out;
    for (const auto& file : dir->GetFiles()) out[at + file->GetName()] = file->ReadAllBytes();
    for (const auto& folder : dir->GetSubdirectories()) out.merge(Content(folder, at + folder->GetName() + "/"));
    return out;
}

// A section of an NCA: the image behind its hashes, as the console's have it.
struct Section {
    NcaFsHeader header{};
    Bytes bytes;
};
Section Partition(const Bytes& image, std::size_t hashes = 0x4000) {
    Section out;
    out.header.version = 2;
    out.header.fs_type = NcaFsHeader::FsType::PartitionFs;
    out.header.hash_type = NcaFsHeader::HashType::HierarchicalSha256Hash;
    out.header.encryption_type = NcaFsHeader::EncryptionType::None;
    auto& sha = out.header.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x10000;
    sha.hash_layer_count = 2;
    sha.hash_layer_region[0].offset = 0;
    sha.hash_layer_region[0].size = 0x20;
    sha.hash_layer_region[1].offset = static_cast<s64>(hashes);
    sha.hash_layer_region[1].size = static_cast<s64>(image.size());
    out.bytes = Made(hashes);
    out.bytes.insert(out.bytes.end(), image.begin(), image.end());
    return out;
}
Section Game(const Files& files, std::size_t hashes) {
    const Bytes image = CreateRomFS(Folder(files))->ReadAllBytes();
    Section out;
    out.header.version = 2;
    out.header.fs_type = NcaFsHeader::FsType::RomFs;
    out.header.hash_type = NcaFsHeader::HashType::HierarchicalIntegrityHash;
    out.header.encryption_type = NcaFsHeader::EncryptionType::None;
    auto& levels = out.header.hash_data.integrity_meta_info.level_hash_info;
    levels.max_layers = 7;
    for (std::size_t i = 0; i < levels.info.size(); ++i) {
        const bool data = i + 1 == levels.info.size();
        levels.info[i].offset = static_cast<s64>(data ? hashes : i * 0x4000);
        levels.info[i].size = static_cast<s64>(data ? image.size() : 0x4000);
        levels.info[i].block_order = 14;
    }
    out.bytes = Made(hashes);
    out.bytes.insert(out.bytes.end(), image.begin(), image.end());
    return out;
}
// The same section as a patch on the base game's: long equal runs are taken from there.
Section Patch(const Section& all, const Section& base) {
    std::map<std::array<u8, 16>, std::size_t> known;
    const auto key = [](const Bytes& from, std::size_t at) { std::array<u8, 16> out; std::memcpy(out.data(), from.data() + at, 16); return out; };
    for (std::size_t at = 0; at + 16 <= base.bytes.size(); at += 16) known.try_emplace(key(base.bytes, at), at);
    std::vector<IndirectStorage::Entry> entries;
    Bytes own;
    const auto add = [&](std::size_t at, std::size_t from, s32 which) {
        IndirectStorage::Entry entry{};
        entry.SetVirtualOffset(static_cast<s64>(at));
        entry.SetPhysicalOffset(static_cast<s64>(from));
        entry.storage_index = which;
        entries.push_back(entry);
    };
    std::size_t start = 0, at = 0;
    const auto close = [&] {
        if (at == start) return;
        add(start, own.size(), 1);
        own.insert(own.end(), all.bytes.begin() + static_cast<std::ptrdiff_t>(start), all.bytes.begin() + static_cast<std::ptrdiff_t>(at));
        own.resize((own.size() + 15) / 16 * 16);
    };
    while (at < all.bytes.size()) {
        const auto found = at + 16 <= all.bytes.size() ? known.find(key(all.bytes, at)) : known.end();
        std::size_t run = 0;
        if (found != known.end())
            while (at + run < all.bytes.size() && found->second + run < base.bytes.size() && all.bytes[at + run] == base.bytes[found->second + run]) ++run;
        run = run / 16 * 16;
        if (run < 0x8000) {
            at = std::min(at + 16, all.bytes.size());
            continue;
        }
        close();
        add(at, found->second, 0);
        start = at += run;
    }
    close();
    CHECK(entries.size() > 2 && entries.size() < 700 && own.size() < all.bytes.size() / 2);
    Section out = all;
    out.bytes = own;
    out.bytes.resize((own.size() + 0x3FFF) / 0x4000 * 0x4000);
    const std::size_t table = out.bytes.size();
    const BucketTree::NodeHeader node{0, 1, static_cast<s64>(all.bytes.size())};
    Put(out.bytes, table, node);
    Put(out.bytes, table + sizeof(node), s64{0});
    Put(out.bytes, table + 0x4000, BucketTree::NodeHeader{0, static_cast<s32>(entries.size()), static_cast<s64>(all.bytes.size())});
    for (std::size_t i = 0; i < entries.size(); ++i) Put(out.bytes, table + 0x4000 + sizeof(node) + i * sizeof(entries[i]), entries[i]);
    out.bytes.resize(table + 0x8000);
    BucketTree::Header header;
    header.Format(static_cast<s32>(entries.size()));
    out.header.patch_info.indirect_offset = static_cast<s64>(table);
    out.header.patch_info.indirect_size = 0x8000;
    std::memcpy(out.header.patch_info.indirect_header.data(), &header, sizeof(header));
    return out;
}
Bytes Nca(u64 title, NcaHeader::ContentType type, const std::vector<Section>& sections) {
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = title;
    header.sdk_addon_version = 0x000C0000;
    Bytes out(0xC00);
    for (std::size_t i = 0; i < sections.size(); ++i) {
        out.resize((out.size() + 0x3FFF) / 0x4000 * 0x4000);
        header.fs_info[i].start_sector = static_cast<u32>(out.size() / 0x200);
        out.insert(out.end(), sections[i].bytes.begin(), sections[i].bytes.end());
        out.resize((out.size() + 0x1FF) / 0x200 * 0x200);
        header.fs_info[i].end_sector = static_cast<u32>(out.size() / 0x200);
        Put(out, NcaHeader::Size + i * NcaFsHeader::Size, sections[i].header);
    }
    header.content_size = out.size();
    Put(out, 0, header);
    return out;
}

struct Made_ {
    u32 version = 0;
    std::string label;
    Files exefs, romfs, control;
    Section image;
    Bytes program;
};
struct Content_ {
    u64 title;
    TitleType type;
    u32 version;
    std::vector<std::pair<ContentRecordType, Bytes>> ncas;
};
void Package(const std::string& path, const std::vector<Content_>& contents) {
    std::vector<std::pair<std::string, Bytes>> files;
    u8 number = 0x11;
    for (const Content_& content : contents) {
        CNMTHeader header{};
        header.title_id = content.title;
        header.title_version = content.version;
        header.type = content.type;
        header.table_offset = sizeof(OptionalHeader);
        header.number_content_entries = static_cast<u16>(content.ncas.size());
        std::vector<ContentRecord> records;
        std::vector<std::pair<std::string, Bytes>> own;
        for (const auto& [type, bytes] : content.ncas) {
            ContentRecord record{};
            record.nca_id.fill(number);
            record.type = type;
            records.push_back(record);
            char name[40];
            std::string hex;
            for (int i = 0; i < 16; ++i) std::snprintf(name, sizeof(name), "%02x", number), hex += name;
            own.emplace_back(hex + ".nca", bytes);
            number = static_cast<u8>(number + 0x11);
        }
        const CNMT meta{header, {}, records, {}};
        files.emplace_back("meta" + std::to_string(files.size()) + ".cnmt.nca",
                           Nca(content.title, NcaHeader::ContentType::Meta, {Partition(Pfs({{"title.cnmt", meta.Serialize()}}), 0x200)}));
        for (auto& one : own) files.push_back(std::move(one));
    }
    const Bytes all = Pfs(files);
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(all.data()), static_cast<std::streamsize>(all.size()));
}
Files Control_(const std::string& name, const std::string& version, u8 picture) {
    Bytes nacp(sizeof(RawNACP));
    for (int i = 0; i < 16; ++i) std::memcpy(nacp.data() + i * 0x300, name.data(), name.size());
    std::memcpy(nacp.data() + offsetof(RawNACP, version_string), version.data(), version.size());
    return {{"control.nacp", nacp}, {"icon_AmericanEnglish.dat", Bytes(3000, picture)}, {"icon_French.dat", Bytes(3000, 9)}};
}
Content_ Base(const Made_& game) {
    return {kTitle, TitleType::Application, game.version,
            {{ContentRecordType::Program, game.program}, {ContentRecordType::Control, Nca(kTitle, NcaHeader::ContentType::Control, {Game(game.control, 0x18000)})}}};
}
Content_ Update(const Made_& game) {
    return {kTitle + 0x800, TitleType::Update, game.version,
            {{ContentRecordType::Program, game.program}, {ContentRecordType::Control, Nca(kTitle, NcaHeader::ContentType::Control, {Game(game.control, 0x18000)})}}};
}
Bytes ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace

int main(int count, char** arguments) {
    CHECK(count == 2);
    const std::string work = arguments[1], roms = work + "/roms", updates = work + "/updates", keys = work + "/keys";
    for (const std::string& folder : {roms, updates, keys, work + "/data"}) fs::create_directories(folder);
    for (const char* place : {"XDG_CACHE_HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME"}) ::setenv(place, (work + "/data").c_str(), 1);

    Made_ base{0, "1.0.0", {}, {}, Control_("A game", "1.0.0", 1), {}, {}};
    Bytes npdm(0x400);
    std::memcpy(npdm.data(), "META", 4);
    base.exefs = {{"main", Made(500'000, true)}, {"main.npdm", npdm}, {"rtld", Made(3000)}, {"sdk", Made(200'000)}};
    base.romfs = {{"a/one.bin", Made(300'000)}, {"a/two.bin", Made(1'000'000, true)}, {"b/c/three", Made(17)}, {"b/none", {}}, {"stream", Made(20'000'000)}, {"z", Made(70'001)}};
    const auto partition = [](const Files& files) { return Partition(Pfs({files.begin(), files.end()})); };
    base.image = Game(base.romfs, 0x18000);
    base.program = Nca(kTitle, NcaHeader::ContentType::Program, {partition(base.exefs), base.image, Partition(Pfs({{"logo.png", Made(900)}}), 0x800)});
    const auto update = [&](u32 version, const std::string& label, const Files& romfs, bool patched = true) {
        Made_ out{version, label, base.exefs, romfs, Control_("A game", label, static_cast<u8>(version >> 16)), {}, {}};
        out.exefs["main"] = Made(500'100, true);
        std::vector<Section> sections{partition(out.exefs)};
        if (patched) sections.push_back(Patch(Game(romfs, 0x20000), base.image));
        out.program = Nca(kTitle, NcaHeader::ContentType::Program, sections);
        return out;
    };
    Files changed = base.romfs;
    changed["a/one.bin"] = Made(310'000);
    changed["b/new"] = Made(5000);
    const Made_ old = update(kOld, "3.0.3", changed);
    changed.erase("z");
    changed["stream"][7'000'000] ^= 1;
    const Made_ fresh = update(kNew, "4.0.1", changed);
    changed["b/later"] = Made(123'456);
    const Made_ later = update(kLater, "5.0.0", changed);

    const std::string game = roms + "/A game.nsp", first = updates + "/one.nsp", second = updates + "/two.nsp", dlc = updates + "/dlc.nsp", made = roms + "/A game.nup";
    Package(game, {Base(base)});
    Package(first, {Update(old)});
    Package(second, {Update(fresh)});
    Package(dlc, {{kTitle + 0x1001, TitleType::AOC, 0, {{ContentRecordType::Data, Nca(kTitle + 0x1001, NcaHeader::ContentType::PublicData, {Game({{"x", Made(50)}}, 0x18000)})}}}});
    const std::vector<std::string> all{game, second, dlc, first};
    std::map<std::string, Bytes> before;
    for (const std::string& path : all) before[path] = ReadFile(path);

    // What it would be, and what cannot be.
    const Join::Sources ahead = Join::Look(all, kTitle, keys, {});
    CHECK(ahead.why == Join::Why::none && ahead.files.size() == 3 && ahead.files[0].path == game && ahead.updates == (std::vector<u32>{kNew, kOld}));
    CHECK(ahead.later && ahead.apart == before[game].size() + before[first].size() + before[second].size());
    CHECK(Join::Look({game, dlc}, kTitle, keys, {}).why == Join::Why::alone);
    CHECK(Join::Look({first, second}, kTitle, keys, {}).why == Join::Why::unreadable);
    CHECK(Join::Look(all, kTitle + 0x10000, keys, {}).why != Join::Why::none);
    CHECK(Join::Look(all, kTitle, keys, [] { return true; }).why == Join::Why::stopped);
    const std::string mixed = work + "/mixed.nsp", twice = work + "/twice.nsp";
    Package(mixed, {Base(base), Update(old), {kTitle + 0x1001, TitleType::AOC, 0, {{ContentRecordType::Data, Nca(kTitle + 0x1001, NcaHeader::ContentType::PublicData, {Game({{"x", Made(50)}}, 0x18000)})}}}});
    CHECK(Join::Look({mixed}, kTitle, keys, {}).why == Join::Why::more);
    Package(twice, {Base(base), Update(old)});
    CHECK(Join::Look({twice}, kTitle, keys, {}).why == Join::Why::none);
    std::puts("looked at: base, updates and add-ons told apart, what cannot be joined refused");

    // Made; stopped in both halves; refused at the end; over a file that is there.
    int calls = 0;
    std::atomic<bool> stop{false}, compared{false};
    Join::Hooks hooks;
    hooks.threads = 3;
    hooks.stop = [&] { return stop.load(); };
    const auto settled = [&](const Join::Sources& from) { return ++calls, from.files.size() == 3 && fs::exists(made + ".join.part") && !fs::exists(made); };
    for (const bool half : {false, true}) {
        hooks.progress = [&](bool comparing, std::uint64_t done, std::uint64_t) { if (comparing == half && done > 0) stop = true; };
        CHECK(Join::Make(all, kTitle, keys, made, hooks, nullptr, settled) == Error::cancelled && calls == 0);
        CHECK(std::distance(fs::directory_iterator(roms), {}) == 1);
        stop = false;
    }
    hooks.progress = [&](bool comparing, std::uint64_t done, std::uint64_t total) { CHECK(done <= total); compared = compared || comparing; };
    CHECK(Join::Make(all, kTitle, keys, made, hooks, nullptr, [](const Join::Sources&) { return false; }) == Error::write && !fs::exists(made));
    CHECK(Join::Make(all, kTitle, keys, made, hooks, nullptr, settled) == Error::none && calls == 1 && compared);
    CHECK(Join::Make(all, kTitle, keys, made, hooks, nullptr, settled) == Error::nothing);
    for (const std::string& path : all) CHECK(ReadFile(path) == before[path]);
    std::printf("%zu of the base game, %llu apart, %llu if equal names and sizes were equal files, made %llu\n", before[game].size(), static_cast<unsigned long long>(ahead.apart),
                static_cast<unsigned long long>(ahead.most), static_cast<unsigned long long>(fs::file_size(made)));
    CHECK(std::distance(fs::directory_iterator(roms), {}) == 2 && ahead.most > before[game].size() && fs::file_size(made) < before[game].size() + 20'500'000);
    CHECK(Join::UpdatesIn(made).size() == 2 && Join::UpdatesIn(made)[0].version == kNew && Join::UpdatesIn(game).empty());
    std::puts("made: compared, the originals untouched; nothing left when it was stopped");

    RealVfsFilesystem vfs;
    {
        NupContainer nup(vfs.OpenFile(made, OpenMode::Read));
        const auto same = [&](const Made_& asked, u32 version) {
            nup.ChooseUpdate(version);
            const auto program = nup.SelectProgram();
            CHECK(program && program->program_id == kTitle && Content(program->exefs) == asked.exefs);
            CHECK(Content(nup.GetMergedRomFSDir(nup.FindUpdatePackage())) == asked.romfs);
        };
        same(base, 0);
        same(old, kOld);
        same(fresh, kNew);
        const auto& packages = nup.GetPackages();
        CHECK(packages[1].display_version == "3.0.3" && packages[2].display_version == "4.0.1" && packages[0].title_name == "A game");
        CHECK(packages[0].icon == Bytes(3000, 1) && packages[2].icon == Bytes(3000, static_cast<u8>(kNew >> 16)));

        // An update from after the originals were deleted: a patch on the base game as this file gives it back.
        const VirtualFile again = Join::BaseProgram::Open(nup);
        CHECK(again && again->ReadAllBytes() == base.program);
        const NCA whole(again);
        CHECK(whole.GetStatus() == Loader::ResultStatus::Success && Content(whole.GetExeFS()) == base.exefs);
        const NCA patched(std::make_shared<VectorVfsFile>(later.program, "later.nca"), &whole);
        CHECK(patched.GetStatus() == Loader::ResultStatus::Success && patched.GetRomFS());
        CHECK(Content(ExtractRomFS(patched.GetRomFS())) == later.romfs && Content(patched.GetExeFS()) == later.exefs);
    }
    std::puts("read back: every version whole; a later update opens on the base game put together from it");

    CHECK(Join::TakeOut(made, kOld, hooks, nullptr) == Error::none && Join::UpdatesIn(made).size() == 1);
    {
        NupContainer nup(vfs.OpenFile(made, OpenMode::Read));
        nup.ChooseUpdate(kNew);
        CHECK(Content(nup.GetMergedRomFSDir(nup.FindUpdatePackage())) == fresh.romfs && Join::BaseProgram::Open(nup)->ReadAllBytes() == base.program);
    }
    CHECK(Join::TakeOut(made, kNew, hooks, nullptr) == Error::nothing);

    // An original that changes while it is read, and an update that changes the code only.
    fs::remove(made);
    hooks.progress = [&](bool comparing, std::uint64_t, std::uint64_t) { if (comparing) fs::last_write_time(second, fs::file_time_type::clock::now() + std::chrono::hours(1)); };
    CHECK(Join::Make(all, kTitle, keys, made, hooks, nullptr, settled) == Error::changed && !fs::exists(made) && !fs::exists(made + ".join.part"));
    hooks.progress = {};
    const Made_ code = update(kNew, "4.0.1", base.romfs, false);
    Package(second, {Update(code)});
    CHECK(Join::Make(all, kTitle, keys, made, hooks, nullptr, settled) == Error::none);
    {
        NupContainer nup(vfs.OpenFile(made, OpenMode::Read));
        nup.ChooseUpdate(kNew);
        CHECK(Content(nup.GetMergedRomFSDir(nup.FindUpdatePackage())) == base.romfs && Content(nup.SelectProgram()->exefs) == code.exefs);
    }
    std::puts("nup_join_job PASS");
    return 0;
}
