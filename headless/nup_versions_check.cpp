// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for a .nup file with several updates, read with the emulator's own reader (nup_container.cpp) and made-up
// content: each update chosen in turn, none, one that is not there; files that hold one update read as ever.
#include "nup_make.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>

#include "common/settings.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_vector.h"

#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))
namespace fs = std::filesystem;
namespace Make = Eden::NupMake;
using FileSys::NupContainer;

namespace {
constexpr u64 kGame = 0x0100ABCD12340000;
std::string work;

void Walk(const FileSys::VirtualDir& dir, const std::string& at, Make::Files& out) {
    if (!dir) return;
    for (const auto& file : dir->GetFiles()) out[at + file->GetName()] = file->ReadAllBytes();
    for (const auto& folder : dir->GetSubdirectories()) Walk(folder, at + folder->GetName() + "/", out);
}
Make::Files Content(const FileSys::VirtualDir& dir) {
    Make::Files out;
    Walk(dir, "", out);
    return out;
}
FileSys::VirtualFile File(const Make::Bytes& bytes) { return std::make_shared<FileSys::VectorVfsFile>(bytes, "a game.nup"); }
NupContainer Open(const Make::Bytes& bytes) { return NupContainer{File(bytes), 64u << 20, work + "/spill"}; }

struct Start {
    Make::Files exefs, romfs;
    Make::Bytes image; // the RomFS image the game is given
    std::optional<std::size_t> update;
    bool runs = false;
};
Start Begin(const Make::Bytes& bytes, const std::vector<std::string>& disabled) {
    Settings::values.disabled_addons.clear();
    if (!disabled.empty()) Settings::values.disabled_addons[kGame] = disabled;
    NupContainer nup = Open(bytes);
    CHECK(nup.GetStatus() == Loader::ResultStatus::Success);
    nup.UseChosenUpdate();
    Start start;
    start.update = nup.FindUpdatePackage();
    const auto program = nup.SelectProgram();
    start.runs = program.has_value();
    if (!program) return start;
    CHECK(program->program_id == kGame);
    start.exefs = Content(program->exefs);
    const auto romfs = nup.GetMergedRomFSDir(start.update);
    start.romfs = Content(romfs);
    if (const auto image = FileSys::CreateRomFS(romfs)) start.image = image->ReadAllBytes();
    return start;
}
// As it was before a start could choose: the newest update over the base.
Start Before(const Make::Bytes& bytes) {
    NupContainer nup = Open(bytes);
    const auto base = nup.FindBasePackage(), update = nup.FindBestUpdatePackage();
    Start start;
    start.update = update;
    start.exefs = Content(nup.GetExeFSDir(update ? *update : *base));
    const auto romfs = NupContainer::MergeShadowDirs(nup.GetRomFSDir(*base), update ? nup.GetRomFSDir(*update) : nullptr);
    start.romfs = Content(romfs);
    if (const auto image = FileSys::CreateRomFS(romfs)) start.image = image->ReadAllBytes();
    return start;
}
Make::Files Over(Make::Files base, const Make::Files& update) {
    for (const auto& [name, data] : update) base[name] = data;
    return base;
}
} // namespace

int main(int count, char** arguments) {
    CHECK(count == 2);
    work = arguments[1];
    // (The smallest that is taken for an ExeFS: main, main.npdm.)
    const auto code = [](std::size_t size) { return Make::Files{{"main", Make::Random(size)}, {"main.npdm", Make::Random(0x400)}, {"rtld", Make::Random(99)}}; };
    const Make::Bytes same = Make::Random(70'000);
    const Make::Part base{0, 0, code(9000), {{"a/data.arc", Make::Random(50'001)}, {"a/b/same", same}, {"only", Make::Random(333)}, {"empty", {}}, {"z", Make::Random(5)}}, kGame};
    const Make::Part older{1, 1245184, code(9100), {{"a/data.arc", Make::Random(40'000)}, {"a/old only", Make::Random(500)}}, kGame};
    const Make::Part newer{1, 1507328, code(9200), {{"a/data.arc", Make::Random(50'001)}, {"new/one", Make::Random(77)}}, kGame};
    const auto built = [](const std::vector<Make::Part>& parts, bool joined = false) {
        Make::Make(work + "/made.nup", parts, joined);
        return Make::ReadFile(work + "/made.nup");
    };
    const std::string only_old = "Update!1245184", only_new = "Update!1507328";
    const std::vector<std::string> none{"Update", "Update (NAND)", "Update (SDMC)"};

    // One update, or none: the same whatever the disabled list says, and nothing to choose from.
    for (const auto& parts : {std::vector{base}, std::vector{base, newer}, std::vector{newer, base}}) {
        const Make::Bytes file = built(parts);
        CHECK(!Open(file).HoldsVersions());
        const Start before = Before(file);
        for (const auto& disabled : {std::vector<std::string>{}, {only_old}, {only_new}, none, {"A mod"}}) {
            const Start now = Begin(file, disabled);
            CHECK(now.runs && now.update == before.update && now.exefs == before.exefs && now.romfs == before.romfs && now.image == before.image);
        }
    }
    // An update alone (a standalone one) as well.
    {
        const Make::Bytes file = built({newer});
        const Start now = Begin(file, {only_old});
        CHECK(!Open(file).HoldsVersions() && now.runs && now.exefs == newer.exefs && now.romfs == newer.romfs);
    }
    std::puts("one update or none: as ever");

    // Two updates, in any order: each in turn, none, and the newest when nobody chose.
    for (const auto& parts : {std::vector{base, older, newer}, std::vector{newer, base, older}}) {
        const Make::Bytes file = built(parts);
        CHECK(Open(file).HoldsVersions() && !Open(file).IsJoined());
        const Start old = Begin(file, {"A mod", only_old}), fresh = Begin(file, {only_new}), bare = Begin(file, none), any = Begin(file, {"A mod"});
        CHECK(old.runs && old.exefs == older.exefs && old.romfs == Over(base.romfs, older.romfs));
        CHECK(fresh.runs && fresh.exefs == newer.exefs && fresh.romfs == Over(base.romfs, newer.romfs));
        CHECK(bare.runs && !bare.update && bare.exefs == base.exefs && bare.romfs == base.romfs);
        const Start before = Before(file);
        CHECK(any.runs && any.update == before.update && any.exefs == before.exefs && any.image == before.image && any.image == fresh.image);
        // One that is not in the file: no start, rather than another update with that version's save data.
        CHECK(!Begin(file, {"Update!65536"}).runs);
    }
    std::puts("two updates: each in turn, none, the newest, one that is not there");

    // One whose old files were taken out (nup_slim.h of an earlier build): its older update is not whole, so it is not offered.
    {
        Make::Part gone = base;
        gone.romfs["a/data.arc"] = newer.romfs.at("a/data.arc");
        Make::Make(work + "/made.nup", {gone, older, newer});
        Make::Bytes file = Make::ReadFile(work + "/made.nup");
        Make::Toc toc;
        const Eden::Disk::Handle in(::open((work + "/made.nup").c_str(), O_RDONLY));
        CHECK(toc.Load(in.get(), file.size()));
        const auto a = Make::Tree(toc, toc.packages[0].romfs_dir).at("a/data.arc"), b = Make::Tree(toc, toc.packages[2].romfs_dir).at("a/data.arc");
        toc.files[a].extent_offset = toc.files[b].extent_offset;
        std::memcpy(toc.bytes.data() + toc.FileAt(a), &toc.files[a], sizeof(toc.files[a]));
        Make::Toc::Digest(toc.bytes, toc.super.toc_sha256);
        std::memcpy(file.data(), &toc.super, sizeof(toc.super));
        std::memcpy(file.data() + toc.super.toc_offset, toc.bytes.data(), toc.bytes.size());
        const Start before = Before(file), now = Begin(file, {only_old});
        CHECK(!Open(file).HoldsVersions() && now.runs && now.update == before.update && now.image == before.image && now.exefs == newer.exefs);
    }
    std::puts("an older update that is no longer whole: not offered");

    // A joined file: each update has its whole tree, so what it removed is gone; one update left is still listed.
    {
        Make::Part whole = newer;
        whole.romfs = Over(base.romfs, newer.romfs);
        whole.romfs.erase("only");
        const Make::Bytes file = built({base, whole}, true);
        CHECK(Open(file).IsJoined() && Open(file).HoldsVersions());
        const Start now = Begin(file, {}), bare = Begin(file, none);
        CHECK(now.runs && now.romfs == whole.romfs && !now.romfs.contains("only") && bare.romfs == base.romfs && bare.exefs == base.exefs);
        CHECK(!Begin(file, {only_old}).runs);
    }
    std::puts("a joined file: what an update removed is gone");

    std::puts("nup_versions PASS");
    return 0;
}
