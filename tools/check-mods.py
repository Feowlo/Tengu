#!/usr/bin/env python3
"""Host check of the mods browser's pieces: GameBanana's answers read (headless/gamebanana.h),
MD5 (headless/md5.h), and a downloaded zip looked at, unpacked, installed, updated and removed
(headless/mod_install.h, mod_archive.h: zip, 7z, rar). The samples are made up, but for libarchive's. Then headless/mods_check.cpp with just the parts
of Eden it covers.
NLOHMANN_INCLUDE names a folder holding nlohmann/json.hpp when the compiler has none of its own.
CPM_SOURCE_CACHE names a build's package folder (.cache/cpm) for Eden's headers (fmt, boost, ...);
without it mods_check.cpp is not run."""
from pathlib import Path
import binascii, hashlib, os, stat, subprocess, sys, tempfile, zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import libarchive_host

root = Path(__file__).resolve().parents[1]
TITLE = '0100ABCD0000F000'
BUILD = '00112233445566AA'


def make(path, files, link=None):
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as archive:
        for name, data in files.items():
            info = zipfile.ZipInfo(name)
            info.compress_type = zipfile.ZIP_DEFLATED
            archive.writestr(info, data)
        if link:
            info = zipfile.ZipInfo(link)
            info.create_system = 3
            info.external_attr = (stat.S_IFLNK | 0o777) << 16
            archive.writestr(info, '/etc')


def samples(where):
    pchtxt = f'@nsobid-{BUILD}{"0" * 24}\n@enabled\n00000010 1F2003D5\n@stop\n'
    make(where / 'plain.zip', {'Cool Mod/romfs/a.bin': 'one', 'Cool Mod/exefs/x.pchtxt': pchtxt,
                               'Cool Mod/memory-size.txt': '8', 'Cool Mod/readme.txt': 'hi',
                               '__MACOSX/Cool Mod/romfs/a.bin': 'junk'})
    make(where / 'update.zip', {'romfs/a.bin': 'two', 'romfs/b/c.bin': 'three'})
    make(where / 'atmosphere.zip', {f'atmosphere/contents/{TITLE}/romfs/a.bin': 'x',
                                    f'atmosphere/exefs_patches/fix/{BUILD}.ips': 'PATCHEOF',
                                    f'atmosphere/contents/{TITLE}/cheats/{BUILD}.txt': '[c]\n'})
    make(where / 'options.zip', {'Blue/romfs/a.bin': 'b', 'Red/romfs/a.bin': 'r', 'Red/shot.png': 'p'})
    make(where / 'other.zip', {'contents/0100000000010000/romfs/a.bin': 'x'})
    make(where / 'program.zip', {'Tool/tool.exe': 'MZ', 'Tool/tool.dll': 'MZ'})
    make(where / 'files.zip', {'textures/a.png': 'x'})
    for name, entry in (('dotdot', 'romfs/../../evil'), ('absolute', '/romfs/evil'), ('drive', 'C:/romfs/evil'),
                        ('backslash', 'romfs\\..\\..\\evil'), ('control', 'romfs/a\nb')):
        make(where / f'{name}.zip', {'romfs/ok': 'x', entry: 'x'})
    make(where / 'link.zip', {'romfs/ok': 'x'}, link='romfs/link')
    (where / 'broken.zip').write_bytes(b'not a zip at all')
    damaged = bytearray((where / 'update.zip').read_bytes())
    damaged[30 + len('romfs/a.bin') + 1] ^= 0xFF  # inside the first file's packed bytes
    (where / 'damaged.zip').write_bytes(damaged)
    make(where / 'nested.zip', {'pack/inner.zip': (where / 'plain.zip').read_bytes(), 'readme.txt': 'hi'})
    (where / 'sum').write_text(hashlib.md5((where / 'plain.zip').read_bytes()).hexdigest())
    seven_samples(where)
    for packed in (root / 'third_party' / 'libarchive' / 'test').glob('*.uu'):
        lines = packed.read_bytes().splitlines(keepends=True)
        first = next(n for n, line in enumerate(lines) if line.startswith(b'begin '))
        data = b''.join(binascii.a2b_uu(line) for line in lines[first + 1:] if line.strip() not in (b'', b'`', b'end'))
        (where / packed.name[:-3]).write_bytes(data)


def seven_samples(where):
    pchtxt = f'@nsobid-{BUILD}{"0" * 24}\n@enabled\n00000010 1F2003D5\n@stop\n'
    for name, files in (('mod.7z', {'Cool Mod/romfs/a.bin': 'one', 'Cool Mod/romfs/b \u00e9\u6771.bin': 'e' * 70000,
                                    'Cool Mod/exefs/x.pchtxt': pchtxt, 'Cool Mod/memory-size.txt': '8'}),
                        ('program.7z', {'Tool/tool.exe': 'MZ'})):
        folder = where / name[:-3]
        for path, text in files.items():
            (folder / path).parent.mkdir(parents=True, exist_ok=True)
            (folder / path).write_text(text, encoding='utf-8')
        subprocess.run(['cmake', '-E', 'tar', 'cf', str(where / name), '--format=7zip', '.'], cwd=folder, check=True)
    linked = where / 'linked'
    (linked / 'romfs').mkdir(parents=True)
    (linked / 'romfs' / 'ok').write_text('x')
    (linked / 'romfs' / 'link').symlink_to('/etc')
    subprocess.run(['cmake', '-E', 'tar', 'cf', str(where / 'link.7z'), '--format=7zip', '.'], cwd=linked, check=True)
    whole = (where / 'mod.7z').read_bytes()
    (where / 'short.7z').write_bytes(whole[:len(whole) // 2])
    holder = where / 'holder'
    holder.mkdir()
    (holder / 'inner.7z').write_bytes(whole)
    subprocess.run(['cmake', '-E', 'tar', 'cf', str(where / 'nested.7z'), '--format=7zip', '.'], cwd=holder, check=True)


code = r"""
#include "gamebanana.h"
#include "md5.h"
#include "mod_install.h"
#include "mod_parts.h"
#include <cassert>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
using namespace Eden;
namespace GB = Eden::Gamebanana;
namespace MI = Eden::ModInstall;
namespace fs = std::filesystem;

static std::string read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static void write(const std::string& path, const std::string& text) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

static void parsing(const std::string& tmp) {
    for (const char* bad : {"", "nonsense", "[]", "{\"_aRecords\":5}"}) {
        GB::List list;
        std::vector<GB::Game> games;
        assert(!GB::ParseList(bad, &list) && !GB::ParseSearch(bad, &games));
    }
    GB::List list;
    assert(GB::ParseList(R"j({"_aMetadata":{"_nRecordCount":31},"_aRecords":[
      {"_idRow":7,"_sName":"Big\nHat","_aSubmitter":{"_sName":"someone"},"_sVersion":"1.2",
       "_aPreviewMedia":{"_aImages":[{"_sBaseUrl":"https://images.gamebanana.com/img/ss/mods","_sFile":"a.jpg",
                                      "_sFile220":"220-90_a.jpg","_sFile530":"530-90_a.jpg"}]}},
      {"_idRow":8,"_sName":"Rated","_bHasContentRatings":true,
       "_aPreviewMedia":{"_aImages":[{"_sBaseUrl":"http://elsewhere.example","_sFile":"a.jpg"},
                                     {"_sBaseUrl":"https://images.gamebanana.com/img","_sFile":"../x.jpg"}]}},
      {"_idRow":"9","_sName":"text id"},{"_sName":"no id"},5]})j", &list));
    assert(list.total == 31 && list.mods.size() == 2);
    assert(list.mods[0].name == "Big Hat" && list.mods[0].author == "someone" && !list.mods[0].rated);
    assert(list.mods[0].picture.small == "https://images.gamebanana.com/img/ss/mods/220-90_a.jpg");
    assert(list.mods[1].rated && list.mods[1].picture.small.empty());

    std::vector<GB::Game> games;
    assert(GB::ParseSearch(R"j({"_aRecords":[{"_idRow":1,"_sName":"Legend of Play (Switch)"},
      {"_idRow":2,"_sName":"Legend of Play (WiiU)"},{"_idRow":3,"_sName":"Legend of Play (Switch 2)"}]})j", &games));
    assert(GB::ExactGame(games, 0x0100ABCD0000F000ull, "Legend of Play\xE2\x84\xA2") == 1);
    assert(GB::ExactGame(games, 0x0400ABCD0000F000ull, "Legend of Play") == 3);
    assert(GB::ExactGame(games, 0x0100ABCD0000F000ull, "Legend") == 0);
    assert(GB::ExactGame({{4, "Kart"}, {5, "Kart 2"}}, 0x0400ABCD0000F000ull, "Kart") == 0);
    assert(GB::ExactGame({{4, "Kart"}}, 0x0400ABCD0000F000ull, "Kart") == 4);
    assert(GB::KnownGame(0x0400C3F00006E000ull, "anything") == 22152);
    assert(GB::KnownGame(1, "DONKEY KONG Bananza") == 23092 && GB::KnownGame(1, "Mario Kart World") == 0);
    assert(GB::SearchUrl("A & B\xC2\xAE") == std::string(GB::kApi) + "/Util/Game/NameMatch?_sName=A%20%26%20B&_nPerpage=5");
    assert(GB::ListUrl(5, GB::Sort::newest, 0).find("_nPage=1&_sSort=Generic_Newest&") != std::string::npos);

    assert(GB::PlainText("<p>Hi&nbsp;there &amp; you</p><ul><li>one</li><li>two</li></ul>"
                         "<script>alert(1)</script>  end<br/>x") == "Hi there & you\n- one\n- two\nend\nx");
    assert(GB::PlainText("a < b") == "a" && GB::PlainText("<") == "" && GB::PlainText("&#60;&#999999;") == "<");
    assert(GB::PlainText(std::string(100, 'a'), 10).size() == 10);

    GB::Page page;
    assert(!GB::ParsePage("{}", &page) && !GB::ParsePage(R"j({"_idRow":1,"_bIsWithheld":true})j", &page));
    assert(GB::ParsePage(R"j({"_idRow":7,"_sName":"Hat","_sVersion":"2","_sText":"<b>Hat</b>","_aFiles":[
      {"_idRow":11,"_sFile":"hat.ZIP","_nFilesize":10,"_sDownloadUrl":"https://gamebanana.com/dl/11",
       "_sMd5Checksum":"0123456789ABCDEF0123456789abcdef","_sAnalysisResult":"ok","_sAvResult":"clean"},
      {"_idRow":12,"_sFile":"hat.rar","_nFilesize":10,"_sDownloadUrl":"https://gamebanana.com/dl/12",
       "_sMd5Checksum":"0123456789abcdef0123456789abcdef","_sAnalysisResult":"ok","_sAvResult":"clean"},
      {"_idRow":13,"_sFile":"a.zip","_nFilesize":10,"_sDownloadUrl":"https://gamebanana.com/dl/13",
       "_sMd5Checksum":"0123456789abcdef0123456789abcdef","_sAnalysisResult":"ok","_sAvResult":"infected"},
      {"_idRow":14,"_sFile":"old.zip","_bIsArchived":true},
      {"_idRow":15,"_sFile":"b.zip","_nFilesize":10,"_sDownloadUrl":"https://elsewhere.example/15",
       "_sMd5Checksum":"0123456789abcdef0123456789abcdef","_sAnalysisResult":"ok","_sAvResult":"clean"}]})j", &page));
    assert(page.text == "Hat" && page.files.size() == 5 && page.files[4].archived);
    assert(GB::Refused(page.files[0]) == GB::Refusal::none && GB::Refused(page.files[1]) == GB::Refusal::none);
    GB::File tar = page.files[1];
    tar.name = "hat.tar";
    assert(GB::Refused(tar) == GB::Refusal::not_zip);
    assert(GB::Refused(page.files[2]) == GB::Refusal::unchecked && GB::Refused(page.files[3]) == GB::Refusal::unchecked);
    // Versions a file says it is for: a hint only; an update is a newer file saying the same.
    assert(GB::Hint("hat.zip", "For 1.1.1") == "1.1.1" && GB::Hint("hat.zip", "v1.2 for 1.1") == "1.1");
    assert(GB::Hint("hat [1.4.3].zip", "") == "1.4.3" && GB::Hint("hat.zip", "v3.0.0 to v4.0.1") == "3.0.0 to 4.0.1");
    assert(GB::Hint("hat_v1.2.0.zip", "Version 1.2.0, fixes") == "1.2.0"); // (a bare a.b.c in the text is taken)
    assert(GB::Hint("hat_v1.2.0.zip", "new colours v1.2.0") == "" && GB::Hint("hat (2.0).zip", "60 FPS") == "");
    assert(GB::HintCovers("3.0.0 to 4.0.1", "3.5.0") && !GB::HintCovers("3.0.0 to 4.0.1", "4.1.0"));
    assert(GB::HintCovers("1.0.0, 1.1", "1.1.0") && !GB::HintCovers("", "1.0.0") && !GB::HintCovers("1.1.1", "1.1.0"));
    GB::Page releases;
    releases.files = {{3, 1, 0, 300, "c", "", "", true, false, "", "1.1.1"},
                      {2, 1, 0, 200, "b", "", "", true, false, "", "1.0.0"},
                      {1, 1, 0, 100, "a", "", "", true, true, "", "1.0.0"}};
    assert(GB::Newer(releases, 1, 0, "1.0.0") && !GB::Newer(releases, 2, 200, "1.0.0"));
    assert(!GB::Newer(releases, 3, 300, "1.1.1") && GB::Newer(releases, 9, 100, "1.1.1") && !GB::Newer(releases, 9, 0, "1.1.1"));
    std::vector<GB::Category> categories;
    assert(GB::ParseCategories(R"j({"_idRow":1,"_aModRootCategories":[{"_idRow":38107,"_sName":"Skins","_nItemCount":5}]})j",
                               &categories) && categories.size() == 1 && categories[0].count == 5);
    assert(GB::LastNumber("https://gamebanana.com/mods/cats/38107") == 38107 && GB::LastNumber("x") == 0);
    GB::ListFilter filter{"big hat", 38107, true};
    const std::string url = GB::ListUrl(5, GB::Sort::by_name, 2, filter);
    assert(url.find("contains%2Cbig%20hat") != std::string::npos && url.find("Category%5D=38107") != std::string::npos);
    assert(url.find("WasFeatured%5D=true") != std::string::npos && url.find("Alphabetically") != std::string::npos);

    const std::string choices = tmp + "/gamebanana.json";
    assert(GB::Chosen(choices, "A") == 0 && GB::Choose(choices, "A", 5) && GB::Choose(choices, "B", 6));
    assert(GB::Chosen(choices, "A") == 5 && GB::Choose(choices, "A", 0) && GB::Chosen(choices, "A") == 0);
    write(choices, "garbage");
    assert(GB::Chosen(choices, "B") == 0 && GB::Choose(choices, "B", 6) && GB::Chosen(choices, "B") == 6);
}

static void sums(const std::string& zips) {
    Md5 empty, abc, whole;
    assert(empty.Hex() == "d41d8cd98f00b204e9800998ecf8427e");
    abc.Add("a", 1);
    abc.Add("bc", 2);
    assert(abc.Hex() == "900150983cd24fb0d6963f7d28e17f72");
    const std::string bytes = read(zips + "/plain.zip");
    for (std::size_t at = 0; at < bytes.size(); at += 37) whole.Add(bytes.data() + at, std::min<std::size_t>(37, bytes.size() - at));
    assert(whole.Hex() == read(zips + "/sum"));
}

static void installing(const std::string& zips, const std::string& tmp) {
    const std::uint64_t title = 0x0100ABCD0000F000ull;
    const std::string mods = tmp + "/mods", staging = tmp + "/mods.download";
    const auto never = [] { return false; };
    const std::string game = mods + "/0100ABCD0000F000";

    for (const char* name : {"dotdot", "absolute", "drive", "backslash", "control", "link"})
        assert(MI::Inspect(zips + "/" + name + ".zip", title).error == MI::Error::unsafe);
    assert(MI::Inspect(zips + "/broken.zip", title).error == MI::Error::bad_archive);
    assert(MI::Inspect(zips + "/missing.zip", title).error == MI::Error::bad_archive);
    assert(MI::Inspect(zips + "/other.zip", title).error == MI::Error::other_game);
    assert(MI::Inspect(zips + "/other.zip", 0x0100000000010000ull).error == MI::Error::none);
    assert(MI::Inspect(zips + "/program.zip", title).error == MI::Error::not_console);
    assert(MI::Inspect(zips + "/files.zip", title).error == MI::Error::not_recognised);
    const auto damaged = MI::Inspect(zips + "/damaged.zip", title);
    assert(damaged.error == MI::Error::none);
    assert(MI::Unpack(zips + "/damaged.zip", damaged, staging, never) == MI::Error::bad_archive);
    assert(MI::RemoveTree(staging) && !fs::exists(mods));

    const auto plain = MI::Inspect(zips + "/plain.zip", title);
    assert(plain.error == MI::Error::none && plain.variants.size() == 1 && plain.variants[0].key == "Cool Mod");
    assert(plain.variants[0].files.size() == 3 && plain.patch_ids.size() == 1);
    const std::vector<std::string> same{"00112233445566AA" + std::string(48, '0')}, newer{std::string(64, 'B')};
    assert(!MI::OtherVersion(plain, {}) && !MI::OtherVersion(plain, same) && MI::OtherVersion(plain, newer));
    assert(MI::Unpack(zips + "/plain.zip", plain, staging, [] { return true; }) == MI::Error::cancelled);
    assert(MI::RemoveTree(staging));
    std::uint64_t written = 0;
    assert(MI::Unpack(zips + "/plain.zip", plain, staging, never, [&](std::uint64_t done) { written = done; }) == MI::Error::none);
    assert(written == plain.unpacked);

    // The player's own mod of the same name stays; ours gets a name of its own.
    write(game + "/Cool/romfs/own.bin", "own");
    const MI::Source source{7, 11, "1", std::string(32, 'a'), ""};
    auto done = MI::Commit(mods, title, staging, plain, source, "Cool");
    assert(done.error == MI::Error::none && done.names == std::vector<std::string>{"Cool (2)"} && done.added == done.names);
    assert(read(game + "/Cool (2)/romfs/a.bin") == "one" && read(game + "/Cool (2)/memory-size.txt") == "8");
    assert(!fs::exists(game + "/Cool (2)/readme.txt") && read(game + "/Cool/romfs/own.bin") == "own");
    const auto installed = MI::Installed(mods, title);
    assert(installed.size() == 1 && installed.at("Cool (2)").file == 11 && installed.at("Cool (2)").variant == "Cool Mod");
    assert(MI::RemoveTree(staging));
    const auto listed = Mods::List(mods, title);
    assert(listed.size() == 2);

    // Newer files of the same mod replace it under the same name.
    const auto update = MI::Inspect(zips + "/update.zip", title);
    assert(update.error == MI::Error::none && MI::Unpack(zips + "/update.zip", update, staging, never) == MI::Error::none);
    MI::Source second = source;
    second.file = 12;
    done = MI::Commit(mods, title, staging, update, second, "Cool renamed");
    // (its folder in the archive changed, so the old one goes and the new name is taken)
    assert(done.error == MI::Error::none && done.names == std::vector<std::string>{"Cool renamed"});
    assert(!fs::exists(game + "/Cool (2)") && read(game + "/Cool renamed/romfs/b/c.bin") == "three");
    assert(MI::RemoveTree(staging) && MI::Unpack(zips + "/update.zip", update, staging, never) == MI::Error::none);
    done = MI::Commit(mods, title, staging, update, second, "Another name");
    assert(done.names == std::vector<std::string>{"Cool renamed"} && done.added.empty());
    assert(MI::RemoveTree(staging));

    // Remove: ours only.
    assert(!MI::Remove(mods, title, "Cool") && !MI::Remove(mods, title, "..") && !MI::Remove(mods, title, "none"));
    assert(MI::Remove(mods, title, "Cool renamed") && !fs::exists(game + "/Cool renamed") && fs::exists(game + "/Cool"));
    // A link inside one of ours is removed, not followed.
    write(tmp + "/keep/file", "keep");
    write(game + "/Linked/romfs/x", "x");
    assert(MI::WriteSource(game + "/Linked", source));
    fs::create_directory_symlink(tmp + "/keep", game + "/Linked/romfs/link");
    assert(MI::Remove(mods, title, "Linked") && read(tmp + "/keep/file") == "keep");

    const auto atmosphere = MI::Inspect(zips + "/atmosphere.zip", title);
    assert(atmosphere.error == MI::Error::none && atmosphere.variants.size() == 1 && atmosphere.variants[0].key.empty());
    assert(atmosphere.patch_ids.size() == 1 && atmosphere.cheat_ids == std::vector<std::string>{"00112233445566AA"});
    assert(MI::Unpack(zips + "/atmosphere.zip", atmosphere, staging, never) == MI::Error::none);
    done = MI::Commit(mods, title, staging, atmosphere, source, "../Air: \"mod\"");
    assert(done.error == MI::Error::none && done.names.size() == 1 && done.names[0].find('/') == std::string::npos);
    assert(fs::exists(game + "/" + done.names[0] + "/exefs/00112233445566AA.ips"));
    assert(fs::exists(game + "/" + done.names[0] + "/cheats/00112233445566AA.txt"));
    assert(MI::Remove(mods, title, done.names[0]) && MI::RemoveTree(staging));

    const auto options = MI::Inspect(zips + "/options.zip", title);
    assert(options.error == MI::Error::none && options.variants.size() == 2);
    assert(MI::Unpack(zips + "/options.zip", options, staging, never) == MI::Error::none);
    MI::Source colours{9, 1, "", std::string(32, 'b'), ""};
    done = MI::Commit(mods, title, staging, options, colours, "Hat");
    assert(done.error == MI::Error::none && done.names == (std::vector<std::string>{"Hat - Blue", "Hat - Red"}));
    assert(MI::Installed(mods, title, 9).size() == 2 && MI::RemoveTree(staging));

    // From a site that gives no number: an own mod like the player's, and none of the others is taken for its old one.
    assert(MI::Unpack(zips + "/update.zip", update, staging, never) == MI::Error::none);
    done = MI::Commit(mods, title, staging, update, MI::Source{0, 0, "", "", ""}, "Elsewhere");
    assert(done.error == MI::Error::none && done.added == std::vector<std::string>{"Elsewhere"});
    assert(MI::Installed(mods, title, 9).size() == 2 && !fs::exists(game + "/Elsewhere/" + MI::kSource));
    assert(MI::RemoveTree(game + "/Elsewhere") && MI::RemoveTree(staging));

    // Releases for two game versions stand side by side; only one runs with a version.
    const auto release = MI::Inspect(zips + "/update.zip", title);
    MI::Source old_release{5, 1, "1", std::string(32, 'c'), "", "1.0.0", {0}, 100};
    MI::Source new_release{5, 2, "2", std::string(32, 'd'), "", "1.1.1", {65536}, 200};
    for (const MI::Source& one : {old_release, new_release}) {
        assert(MI::Unpack(zips + "/update.zip", release, staging, never) == MI::Error::none);
        assert(MI::Commit(mods, title, staging, release, one, "Map").error == MI::Error::none && MI::RemoveTree(staging));
    }
    const auto both = MI::Installed(mods, title, 5);
    assert(both.size() == 2 && both.contains("Map") && both.contains("Map (for 1.1.1)"));
    assert(both.at("Map (for 1.1.1)").updates == std::vector<std::uint32_t>{65536});
    assert(MI::OtherReleases(both, {}, 0) == std::set<std::string>{"Map (for 1.1.1)"});
    assert(MI::OtherReleases(both, {}, 65536) == std::set<std::string>{"Map"});
    assert(MI::OtherReleases(both, {}, 7) == std::set<std::string>{"Map"}); // neither: the newest file
    assert(MI::OtherReleases(both, {"Map (for 1.1.1)"}, 65536).empty());

    // A later update: a release is looked at again by the build IDs its patches name.
    write(game + "/Later/exefs/00112233445566AA.ips", "PATCH");
    MI::Source early{21, 1, "1", std::string(32, 'f'), "", "", {0}, 1};
    assert(MI::WriteSource(game + "/Later", early));
    Eden::Compat::Build one{65536, 65536, "1.0.1", {}}, two{131072, 131072, "1.0.2", {}};
    one.ids = {std::string(64, 'B')};
    two.ids = same;
    MI::Refit(mods, title, {one, two});
    MI::Source after;
    assert(MI::ReadSource(game + "/Later", &after) && after.updates == (std::vector<std::uint32_t>{0, 131072}));
    assert(!fs::exists(game + "/Later/gamebanana.txt.new"));
    // A collection's programs: all their IDs count, and the ones that fit are told.
    Eden::Compat::Build all;
    Eden::Compat::AddProgram(all, 0, {std::string(64, 'A')});
    assert(!Eden::Compat::Collection(all) && Eden::Compat::PartsFitting(all, {std::string(64, 'A')}, {}).empty());
    Eden::Compat::AddProgram(all, 1, same);
    Eden::Compat::AddProgram(all, 1, {std::string(64, 'C')}); // the first read stays
    assert(all.ids.size() == 2 && Eden::Compat::Collection(all));
    assert(Eden::Compat::PartsFitting(all, {}, {"00112233445566AA"}) == std::set<int>{1});
    assert(!MI::OtherVersion(plain, all.ids));
    assert(Eden::Compat::PartName(0x010049900F546000ull, 1) == "Super Mario 64" && Eden::Compat::PartName(1, 1).empty());

    assert(MI::FolderName("..") == "Mod" && MI::FolderName("a/b\\c?") == "a b c");
    assert(MI::FolderName("switch-cheats-db") == "switch-cheats-db mod");
    assert(MI::RoomFor(tmp, 1) && !MI::RoomFor(tmp, 1ull << 62));
}

// Every ending leaves nothing behind, a kill too: mods/ holds the old mod or the new one, whole.
static void endings(const std::string& zips, const std::string& tmp) {
    namespace MT = Eden::ModTemp;
    const std::uint64_t title = 0x0100ABCD0000F000ull;
    const std::string mods = tmp + "/killed", game = mods + "/0100ABCD0000F000", root = MT::Root(mods);
    const auto never = [] { return false; };
    const auto jobs = [&] {
        std::error_code error;
        int count = 0;
        for (fs::directory_iterator it{root, error}, end; !error && it != end; it.increment(error)) ++count;
        return count;
    };
    const auto plan = MI::Inspect(zips + "/options.zip", title);
    const auto install = [&](std::uint64_t file) {
        const std::string job = MT::NewJob(mods);
        assert(!job.empty() && MI::Unpack(zips + "/options.zip", plan, job + "/unpacked", never) == MI::Error::none);
        MI::Source source{9, file, "", std::string(32, 'b'), ""};
        assert(MI::Commit(mods, title, job + "/unpacked", plan, source, "Hat").error == MI::Error::none);
        MT::EndJob(job);
    };
    const auto whole = [&] {
        const auto found = MI::Installed(mods, title, 9);
        assert(found.size() == 2 && found.contains("Hat - Blue") && found.contains("Hat - Red"));
        assert(found.at("Hat - Blue").file == found.at("Hat - Red").file);
        for (const auto& [name, source] : found) assert(MI::fs::exists(game + "/" + name + "/romfs"));
        assert(Mods::List(mods, title).size() == 2);
    };
    install(1);
    whole();
    assert(jobs() == 0);

    // Ended between the renames: the old ones come back.
    const std::string job = MT::NewJob(mods), unpacked = job + "/unpacked";
    assert(MI::Unpack(zips + "/options.zip", plan, unpacked, never) == MI::Error::none);
    assert(MT::Note(unpacked, "old-0", game + "/Hat - Blue"));
    fs::rename(game + "/Hat - Blue", unpacked + "/old-0");
    fs::rename(unpacked + "/0", game + "/Hat - Blue");
    assert(MT::Note(unpacked, "old-1", game + "/Hat - Red"));
    fs::rename(game + "/Hat - Red", unpacked + "/old-1"); // (killed here: Red is out of mods/)
    MT::CleanAll(mods);
    whole();
    assert(jobs() == 0 && !fs::exists(root) && MI::Installed(mods, title, 9).at("Hat - Blue").file == 1);

    // Really killed, wherever it happens to be.
    std::uint64_t file = 1;
    for (int round = 0; round < 60; ++round) {
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            for (std::uint64_t next = file + 1;; ++next) install(next);
        }
        usleep(static_cast<useconds_t>(200 + (round * 977) % 9000));
        kill(child, SIGKILL);
        assert(waitpid(child, nullptr, 0) == child);
        MT::CleanAll(mods);
        whole();
        assert(jobs() == 0);
        file = MI::Installed(mods, title, 9).at("Hat - Red").file;
    }

    // A link in our place is left alone; a job's links are removed, not followed.
    write(tmp + "/outside/file", "keep");
    const std::string linked = MT::NewJob(mods);
    fs::create_directory_symlink(tmp + "/outside", linked + "/link");
    write(root + "/not-a-job/x", "x");
    MT::CleanAll(mods);
    assert(!fs::exists(linked) && read(tmp + "/outside/file") == "keep" && fs::exists(root + "/not-a-job/x"));
    fs::remove_all(root);
    fs::create_directory_symlink(tmp + "/outside", root);
    MT::CleanAll(mods);
    assert(fs::exists(root + "/file"));

    // An archive holding only another archive is told.
    assert(MI::ArchiveInside(zips + "/nested.zip") >= 0 && MI::ArchiveInside(zips + "/plain.zip") < 0);
    const std::string inner = tmp + "/inner.zip";
    assert(MI::TakeOut(zips + "/nested.zip", MI::ArchiveInside(zips + "/nested.zip"), inner, never) == MI::Error::none);
    assert(MI::Inspect(inner, title).error == MI::Error::none);
}

// 7z and rar beside zip: the same checks, a plain answer for what cannot be unpacked.
// Where else a mod can be had (mod_links.h) and archives in several parts (mod_parts.h).
static void elsewhere() {
    namespace ML = Eden::ModLinks;
    namespace MP = Eden::ModParts;
    assert(ML::ModName("Clear Water-118-1-2-1700000000.zip") == "Clear Water" && ML::ModName("Hat-2.7z") == "Hat-2");
    assert(ML::ModName("a.b.rar") == "a.b" && ML::ModName("7-1700000000.zip") == "7" && ML::ModName("x") == "x");
    assert(ML::OnPhone("https://www.nexusmods.com/x/mods/1") && ML::OnPhone("https://users.nexusmods.com/x") &&
           !ML::OnPhone("https://nexusmods.com.evil.example/") && !ML::OnPhone("https://example.org/"));
    std::vector<ML::Link> links;
    ML::Collect("<p><a href=\"https://discord.gg/x\">Discord</a> <img src=\"https://i.imgur.com/a.png\">"
                "<a href='http://www.mediafire.com/file/q/pack.zip/file'>Mirror 1</a> "
                "<a href=\"https://github.com/a/b/releases/download/v1/Pack.zip?x=1&amp;y=2\">GitHub</a></p>"
                " or https://mega.nz/file/ab#secret_key, and https://example.org/page.",
                links);
    ML::Add(links, "https://user@evil.example/x.zip", "");
    ML::Add(links, "file:///etc/passwd", "");
    ML::Add(links, "javascript:alert(1)", "");
    ML::Add(links, "https://discord.gg/x", "again");
    ML::Order(links);
    assert(links.size() == 5);
    assert(links[0].kind == ML::Kind::direct && links[0].label == "GitHub" &&
           links[0].url == "https://github.com/a/b/releases/download/v1/Pack.zip?x=1&y=2");
    assert(links[1].kind == ML::Kind::mega && links[1].url == "https://mega.nz/file/ab#secret_key");
    assert(links[2].kind == ML::Kind::file_page && links[2].host == "mediafire.com" && links[2].label == "Mirror 1");
    assert(links[3].kind == ML::Kind::web_page && links[3].url == "https://example.org/page");
    assert(links[4].kind == ML::Kind::other && links[4].label == "Discord");
    assert(ML::IsLinkFile("A/read me.URL") && ML::IsLinkFile("x.lnk") && !ML::IsLinkFile("x.bin"));
    std::vector<ML::Link> short_cut;
    std::string wide("\x4c\0\0\0", 4);
    for (const char c : std::string("https://gofile.io/d/Zz")) wide += c, wide += '\0';
    ML::FromFile("there.lnk", wide, short_cut);
    assert(short_cut.size() == 1 && short_cut[0].url == "https://gofile.io/d/Zz");

    const std::vector<std::string> names{"m.part2.rar", "m.part1.rar", "other.zip", "n.z01",     "n.zip",
                                         "o.7z.001",    "o.7z.003",    "p.rar",     "p.r00",     "q.z02",
                                         "q.zip"};
    const auto set = [&](std::size_t at) { return MP::SetOf(names, at); };
    assert(set(0).scheme == MP::Scheme::rar && set(0).files == (std::vector<std::size_t>{1, 0}) && set(0).missing.empty());
    assert(set(2).scheme == MP::Scheme::none && set(2).files == std::vector<std::size_t>{2});
    assert(set(4).scheme == MP::Scheme::joined && set(3).files == (std::vector<std::size_t>{3, 4}) && set(4).missing.empty());
    assert(set(5).missing == "o.7z.002");
    assert(set(7).files == (std::vector<std::size_t>{7, 8}) && set(8).missing.empty());
    assert(set(9).missing == "q.z01");
    assert(MP::SetOf({"q.z01"}, 0).missing == "q.zip");
    assert(MP::SetOf({"m.part2.rar"}, 0).missing == "m.part1.rar");
}

static void formats(const std::string& zips, const std::string& tmp) {
    namespace MA = Eden::ModArchive;
    const std::uint64_t title = 0x0100ABCD0000F000ull;
    const auto never = [] { return false; };
    const auto plan = MI::Inspect(zips + "/mod.7z", title);
    assert(plan.error == MI::Error::none && plan.variants.size() == 1 && plan.variants[0].files.size() == 4);
    assert(plan.patch_ids == MI::Inspect(zips + "/plain.zip", title).patch_ids && plan.patch_ids.size() == 1);
    const std::string staging = tmp + "/seven";
    assert(MI::Unpack(zips + "/mod.7z", plan, staging, never) == MI::Error::none);
    assert(read(staging + "/0/romfs/a.bin") == "one" && read(staging + "/0/memory-size.txt") == "8");
    assert(read(staging + "/0/romfs/b \xc3\xa9\xe6\x9d\xb1.bin").size() == 70000);
    assert(MI::Inspect(zips + "/program.7z", title).error == MI::Error::not_console);
    assert(MI::Inspect(zips + "/link.7z", title).error == MI::Error::unsafe);
    assert(MI::Inspect(zips + "/short.7z", title).error == MI::Error::bad_archive);
    const int inner = MI::ArchiveInside(zips + "/nested.7z");
    assert(inner >= 0 && MI::TakeOut(zips + "/nested.7z", inner, tmp + "/inner.archive", never) == MI::Error::none);
    assert(MI::Inspect(tmp + "/inner.archive", title).error == MI::Error::none);
    // libarchive's own samples: every file is read to its end, or the reason is told.
    const auto whole = [&](const char* name, MA::Problem expected) {
        MA::Reader reader(zips + "/" + name);
        MA::Entry entry;
        std::uint64_t bytes = 0;
        int files = 0;
        while (reader.Next(&entry))
            if (!entry.folder && !entry.link) {
                ++files;
                if (!reader.Read([&](const void*, std::size_t size) { return bytes += size, true; })) break;
            }
        if (reader.problem() != expected || (expected == MA::Problem::none && (files == 0 || bytes == 0))) {
            std::fprintf(stderr, "%s: problem %d, %d files\n", name, static_cast<int>(reader.problem()), files);
            std::abort();
        }
    };
    whole("test_read_format_rar.rar", MA::Problem::none);
    whole("test_read_format_rar5_compressed.rar", MA::Problem::none);
    whole("test_read_format_rar5_encrypted.rar", MA::Problem::encrypted);
    whole("test_read_format_rar5_encrypted_filenames.rar", MA::Problem::encrypted);
    whole("test_read_format_rar4_encrypted.rar", MA::Problem::encrypted);
    whole("test_read_format_rar4_encrypted_filenames.rar", MA::Problem::encrypted);
    whole("test_read_format_7zip_encryption.7z", MA::Problem::encrypted);
    whole("test_read_format_7zip_encryption_header.7z", MA::Problem::encrypted);
    whole("test_rar_multivolume_single_file.part1.rar", MA::Problem::multi_part);
    whole("test_read_format_rar5_multiarchive_solid.part01.rar", MA::Problem::multi_part);
}

int main(int, char** argv) {
    parsing(argv[1]);
    sums(argv[2]);
    installing(argv[2], argv[1]);
    endings(argv[2], argv[1]);
    formats(argv[2], argv[1]);
    elsewhere();
    return 0;
}
"""
include = os.environ.get('NLOHMANN_INCLUDE')
miniz = root / 'third_party' / 'miniz'
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    zips, work, obj = tmp / 'zips', tmp / 'work', tmp / 'obj'
    for folder in (zips, work, obj):
        folder.mkdir()
    samples(zips)
    objects = []
    for part in ('miniz', 'miniz_tdef', 'miniz_tinfl', 'miniz_zip'):
        objects.append(str(obj / f'{part}.o'))
        subprocess.run(['cc', '-O1', '-w', '-I', str(miniz), '-c', str(miniz / f'{part}.c'), '-o', objects[-1]], check=True)
    flags, archive = libarchive_host.build(obj)
    source = obj / 'mods.cpp'
    source.write_text(code, encoding='utf-8')
    exe = obj / 'mods'
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I', str(root / 'headless'), '-isystem', str(miniz), *(['-isystem', include] if include else []),
                    str(source), *flags, *objects, *archive, '-o', str(exe)], check=True)
    subprocess.run([str(exe), str(work), str(zips)], check=True)
print('mods browser: answers read, checksums, unsafe archives refused, install/update/remove PASS')


# mod_browser.cpp: its threads, with the site played by a table of answers.
browser_code = r"""
#include "mod_browser.h"
#include "md5.h"
#include "remote/http.h"
#include <cassert>
#include <cstring>
#include <unistd.h>
namespace pe {
const char *tr(const char *english) { return english; }
std::string tr(const std::string &english) { return english; }
std::string fill(std::string_view pattern, std::initializer_list<std::string_view>) { return std::string{pattern}; }
}
using namespace Eden;
namespace fs = std::filesystem;
using Stage = pe::ui::ModInstall::Stage;
static std::map<std::string, std::string> site; // by a part of the address
static std::atomic<int> lists{0};               // list requests made
static std::map<std::string, std::string> nexus;
extern "C" int remote_http_run(const remote_http_request* request, remote_http_result* result) {
    *result = {};
    const std::string url = request->url;
    if (url.find("/Mod/Index") != std::string::npos) ++lists;
    if (request->method && std::string{request->method} == "POST") { // the other site: by a part of the question
        for (const auto& [part, body] : nexus)
            if (std::string(request->body, request->body_size).find(part) != std::string::npos) {
                result->status = 200;
                return request->sink(request->user, body.data(), body.size()) ? 0 : -1;
            }
        result->status = 503;
        return 0;
    }
    for (const auto& [part, body] : site)
        if (url.find(part) != std::string::npos && (part != "/Mod/Index" || url.find("WasFeatured") == std::string::npos)) {
            result->status = 200;
            result->received = body.size();
            return request->sink(request->user, body.data(), body.size()) ? 0 : -1;
        }
    result->status = 404;
    return 0;
}
static pe::ui::BrowseQuery sorted(int sort) {
    pe::ui::BrowseQuery query;
    query.sort = sort;
    return query;
}
// The installed game: one version, whose code is or is not the one the sample's patch names.
static ModBrowser::Versions versions(bool same) {
    ModBrowser::Versions out;
    out.builds.push_back({0, 0, "1.0.0", {same ? "00112233445566AA" + std::string(48, '0') : std::string(64, 'B')}});
    return out;
}
// Job folders still there.
static int left(const std::string& mods) {
    std::error_code error;
    int count = 0;
    for (fs::directory_iterator it{ModTemp::Root(mods), error}, end; !error && it != end; it.increment(error)) ++count;
    return count;
}
template <typename F> static void until(F ready) {
    for (int i = 0; i < 1000 && !ready(); ++i) usleep(10000);
    assert(ready());
}
static std::string read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
// Another source than GameBanana: the files it has, each a file on this disk.
struct Played final : Fetcher {
    std::mutex lock;
    std::vector<std::pair<std::string, std::string>> files; // name -> bytes
    Status status;
    std::string where;
    bool hang = false, fail = false;
    int drops = 0; // how often the connection breaks off
    int cancels = 0, done = 0, starts = 0;
    bool Start(const std::string&, const std::string& work, const std::string&) override {
        const std::lock_guard guard(lock);
        ++starts;
        where = work;
        status = {};
        if (fail) status.state = State::failed, status.message = "gone";
        else {
            status.state = State::found;
            for (const auto& [name, bytes] : files) status.found.push_back({"host.example", name, bytes.size()});
        }
        return true;
    }
    Status Get() override { const std::lock_guard guard(lock); return status; }
    bool Choose(std::size_t index) override {
        const std::lock_guard guard(lock);
        if ((status.state != State::found && !status.retry) || index >= files.size()) return false;
        status.retry = false;
        if (drops > 0) return --drops, status.state = State::failed, status.retry = true, status.message = "broke", true;
        if (hang) return status.state = State::downloading, true;
        status.file = where + "/played-download";
        std::ofstream(status.file, std::ios::binary) << files[index].second;
        status.state = State::finished;
        return true;
    }
    void Again() override { const std::lock_guard guard(lock); status.state = State::found; }
    void Pause() override { const std::lock_guard guard(lock); status.state = State::paused; }
    void Reopen() override {}
    std::string Explain(const std::string&) override { return "the browser opens"; }
    void Cancel() override { const std::lock_guard guard(lock); ++cancels; status.state = State::cancelled; }
    void Done() override { const std::lock_guard guard(lock); ++done; status.state = State::idle; }
    std::vector<Paused> List(const std::string&) override { return {{"job-1", "a.zip", "host.example", 10, 5}}; }
    bool Delete(const std::string&, const std::string& id) override { return id == "job-1"; }
};

static void other_sources(const std::string& tmp, const std::string& zips) {
    const std::uint64_t title = 0x0100000000010000ull;
    const std::string zip = read(zips + "/browser.zip");
    site["/Mod/9/ProfilePage"] = R"j({"_idRow":9,"_sName":"Cape","_sText":"<a href=\"https://mediafire.com/f\">here</a>",
      "_aAlternateFileSources":[{"url":"https://example.org/cape.zip","description":"Mirror"}],"_aFiles":[]})j";
    const auto fetcher = std::make_shared<Played>();
    ModBrowser::Setup setup;
    setup.cache = tmp + "/other-cache";
    setup.mods = tmp + "/other/mods";
    setup.choices = tmp + "/other-choices.json";
    setup.keep_picture = [](const std::string&, const std::string&, int, int) { return false; };
    setup.show_sensitive = [] { return false; };
    setup.fetcher = fetcher;
    fs::create_directories(setup.mods);
    ModBrowser browser(std::move(setup));
    browser.open(title, "Super Harbor Odyssey", sorted(0), versions(true));
    until([&] { return !browser.list().busy; });
    browser.mod(9);
    until([&] { return !browser.page().busy; });
    auto page = browser.page();
    assert(page.sources.size() == 2 && page.sources[0].url == "https://example.org/cape.zip" &&
           page.sources[0].label == "Mirror" && page.sources[1].host == "mediafire.com");
    const std::string url = page.sources[0].url, mods = tmp + "/other/mods";
    const auto asked = [&] {
        assert(browser.install_source(url));
        until([&] { return browser.state().stage == Stage::confirm; });
    };
    const auto ends = [&](Stage stage) {
        until([&] { const Stage now = browser.state().stage; return now == Stage::done || now == Stage::failed; });
        assert(browser.state().stage == stage);
        assert(left(mods) == 0);
    };
    // Refused at the warning: nothing is asked of the source.
    fetcher->files = {{"cape.zip", zip}};
    asked();
    browser.confirm(false);
    ends(Stage::failed);
    assert(fetcher->starts == 0);
    // The source fails: it is marked with why.
    fetcher->fail = true;
    asked();
    browser.confirm(true);
    ends(Stage::failed);
    assert(browser.page().sources[0].note == "gone" && browser.page().sources[1].note.empty());
    fetcher->fail = false;
    // One file: taken at once.
    asked();
    browser.confirm(true);
    ends(Stage::done);
    assert(fetcher->done == 1 && fs::exists(mods + "/0100000000010000/Cape/romfs/a.bin"));
    assert(ModInstall::Installed(mods, title).at("Cape").file == 0);
    assert(ModInstall::Remove(mods, title, "Cape"));
    // Two files: the player says which; in parts, all of them are fetched and put together.
    fetcher->files = {{"cape.zip.002", zip.substr(zip.size() / 2)}, {"other.zip", "x"},
                      {"cape.zip.001", zip.substr(0, zip.size() / 2)}};
    asked();
    browser.confirm(true);
    until([&] { return browser.state().stage == Stage::choose; });
    assert(browser.state().choices.size() == 3);
    browser.choose(0);
    ends(Stage::done);
    assert(fs::exists(mods + "/0100000000010000/Cape/romfs/a.bin"));
    assert(ModInstall::Remove(mods, title, "Cape"));
    // A part is not there: it is named, and nothing is fetched.
    fetcher->files = {{"cape.zip.002", "x"}, {"other.zip", "x"}};
    asked();
    browser.confirm(true);
    until([&] { return browser.state().stage == Stage::choose; });
    browser.choose(0);
    ends(Stage::failed);
    // None of them.
    asked();
    browser.confirm(true);
    until([&] { return browser.state().stage == Stage::choose; });
    browser.choose(-1);
    ends(Stage::failed);
    // Paused, then cancelled, while the file comes.
    fetcher->files = {{"cape.zip", zip}};
    fetcher->hang = true;
    asked();
    browser.confirm(true);
    until([&] { return browser.state().pausable; });
    const int cancels = fetcher->cancels;
    browser.pause();
    ends(Stage::failed);
    assert(fetcher->cancels == cancels); // (a cancel would delete what is kept)
    assert(browser.paused().size() == 1 && browser.delete_paused("job-1"));
    asked();
    browser.confirm(true);
    until([&] { return browser.state().pausable; });
    browser.cancel();
    ends(Stage::failed);
    assert(fetcher->cancels > cancels);
    fetcher->hang = false;
    // The connection breaks off: tried again while the page is open, and goes through.
    fetcher->drops = 1;
    asked();
    assert(browser.state().warning.find("the browser opens") != std::string::npos);
    browser.confirm(true);
    until([&] { return browser.state().stage == Stage::confirm && browser.state().warning == "broke"; });
    browser.confirm(true);
    ends(Stage::done);
    assert(ModInstall::Remove(mods, title, "Cape"));
    // Left instead: the page is closed, and nothing of it is kept.
    fetcher->drops = 1;
    asked();
    browser.confirm(true);
    until([&] { return browser.state().stage == Stage::confirm && browser.state().warning == "broke"; });
    const int before_leaving = fetcher->cancels;
    browser.mod(0);
    ends(Stage::failed);
    assert(fetcher->cancels > before_leaving);
    browser.mod(9);
    until([&] { return !browser.page().busy; });
    // A download with only a link in it: the link joins the sources.
    fetcher->files = {{"cape.zip", read(zips + "/links.zip")}};
    asked();
    browser.confirm(true);
    ends(Stage::failed);
    page = browser.page();
    assert(page.sources.size() == 3 && page.sources[1].url == "https://mega.nz/file/ab#key");
    assert(!fs::exists(mods + "/0100000000010000/Cape"));
}

// The other site's mods stand in the same list; its files come from a phone.
static void other_site(const std::string& tmp) {
    site["/Mod/Index"] = R"j({"_aMetadata":{"_nRecordCount":1},"_aRecords":[{"_idRow":7,"_sName":"Hat"}]})j";
    const std::string mod = R"j("modId":3,"name":"Lamp","author":"a","status":"published","downloads":5,"endorsements":2,"game":{"id":64,"domainName":"harbor"})j";
    ModBrowser::Setup setup;
    setup.cache = tmp + "/nexus-cache";
    setup.mods = tmp + "/nexus/mods";
    setup.choices = tmp + "/nexus-choices.json";
    ModBrowser browser(std::move(setup));
    const auto open = [&] {
        browser.open(0x0100000000010000ull, "Super Harbor Odyssey", sorted(0), versions(true));
        until([&] { return !browser.list().busy; });
        return browser.list().mods;
    };
    // It does not answer: the first site's mods all the same, as often as it is asked.
    for (int i = 0; i < 4; ++i) assert(open().size() == 1 && browser.list().error.empty());
    nexus["games("] = R"j({"data":{"games":{"nodes":[{"id":64,"name":"Super Harbor Odyssey","domainName":"harbor"}]}}})j";
    nexus["mods("] = R"j({"data":{"mods":{"totalCount":1,"nodes":[{)j" + mod + "}]}}}";
    nexus["modFiles("] = R"j({"data":{"mod":{"description":"Shines.",)j" + mod + R"j(},"modFiles":[{"fileId":9,"name":"Lamp","uri":"lamp.zip","category":"MAIN","date":5,"sizeInBytes":"30","scannedV2":"VERIFIED"}]}})j";
    const auto both = open();
    assert(both.size() == 2 && both[0].site.empty() && both[1].site == "Nexus Mods" && both[1].name == "Lamp" && both[1].downloads == 5);
    browser.mod(both[1].id);
    until([&] { return !browser.page().busy; });
    const pe::ui::BrowsePage page = browser.page();
    assert(page.site == "Nexus Mods" && page.text == "Shines." && page.files.size() == 1 && page.files[0].refusal.empty());
    // Its file: a page for the phone, which ends when it is cancelled.
    assert(browser.install(9));
    until([&] { return !browser.state().phone.empty() || browser.state().stage == Stage::failed; });
    assert(browser.state().stage == Stage::downloading && browser.state().phone.find('#') != std::string::npos && browser.state().total == 30);
    browser.cancel();
    until([&] { return browser.state().stage == Stage::failed; });
    assert(browser.state().phone.empty() && left(tmp + "/nexus/mods") == 0);
    nexus.clear();
    site.clear();
}

int main(int, char** argv) {
    const std::string tmp = argv[1], zips = argv[2];
    const std::uint64_t title = 0x0100000000010000ull; // a title with a known page
    fs::create_directories(tmp + "/nexus/mods");
    other_site(tmp);
    other_sources(tmp, zips);
    const std::string zip = read(zips + "/browser.zip");
    Md5 sum;
    sum.Add(zip.data(), zip.size());
    const std::string md5 = sum.Hex();
    site["/Mod/Index"] = R"j({"_aMetadata":{"_nRecordCount":40},"_aRecords":[{"_idRow":7,"_sName":"Hat",
      "_aPreviewMedia":{"_aImages":[{"_sBaseUrl":"https://images.gamebanana.com/img","_sFile":"a.jpg"}]}},
      {"_idRow":8,"_sName":"Rated","_bHasContentRatings":true}]})j";
    const auto page = [&](const std::string& sum_text) {
        return R"j({"_idRow":7,"_sName":"Hat","_sVersion":"1","_aFiles":[{"_idRow":11,"_sFile":"hat.zip","_nFilesize":)j" +
               std::to_string(zip.size()) + R"j(,"_sDownloadUrl":"https://gamebanana.com/dl/11","_sMd5Checksum":")j" + sum_text +
               R"j(","_sAnalysisResult":"ok","_sAvResult":"clean"}]})j";
    };
    site["/Mod/7/ProfilePage"] = page(md5);
    site["images.gamebanana.com"] = "picture";
    site["/dl/11"] = zip;
    ModBrowser::Setup setup;
    setup.cache = tmp + "/browser-cache";
    setup.mods = tmp + "/browser-mods";
    setup.choices = tmp + "/browser-choices.json";
    setup.keep_picture = [](const std::string& bytes, const std::string& path, int, int) {
        std::ofstream(path) << bytes;
        return true;
    };
    bool sensitive = false;
    setup.show_sensitive = [&] { return sensitive; };
    ModBrowser browser(std::move(setup));
    browser.open(title, "Super Harbor Odyssey", sorted(0), versions(true));
    until([&] { return !browser.list().busy; });
    assert(browser.list().mods.size() == 1 && !browser.list().more && !browser.list().mods[0].installed); // (short of a screen: to the end)
    bool waits = false; // (it says whether a picture can still come)
    until([&] { return !browser.thumbnail(7, &waits).empty(); });
    sensitive = true;
    browser.open(title, "Super Harbor Odyssey", sorted(0), versions(true));
    until([&] { return !browser.list().busy; });
    assert(browser.list().mods.size() == 2 && browser.list().mods[1].sensitive);

    browser.mod(7);
    until([&] { return !browser.page().busy; });
    assert(browser.page().files.size() == 1 && browser.page().files[0].refusal.empty() && !browser.page().installed);
    assert(!browser.install(99) && browser.install(11));
    until([&] { const Stage now = browser.state().stage; return now == Stage::done || now == Stage::failed; });
    assert(browser.state().stage == Stage::done);
    const auto installed = browser.take_installed();
    assert(installed && installed->added == std::vector<std::string>{"Hat"} && !browser.take_installed());
    assert(browser.page().installed && browser.list().mods[0].installed);
    assert(fs::exists(tmp + "/browser-mods/0100000000010000/Hat/romfs/a.bin"));
    assert(left(tmp + "/browser-mods") == 0);

    // The patch names the build of 1.0.0: it is for that version, for certain.
    const auto kept = ModInstall::Installed(tmp + "/browser-mods", title);
    assert(kept.at("Hat").updates == std::vector<std::uint32_t>{0});
    // Filters: every kind has to match, or any; a category is asked of the site.
    pe::ui::BrowseQuery query;
    query.installed = true;
    query.featured = true;
    site["WasFeatured"] = R"j({"_aMetadata":{"_nRecordCount":1},"_aRecords":[{"_idRow":9,"_sName":"Star","_bWasFeatured":true}]})j";
    site["WasFeatured"].shrink_to_fit();
    browser.open(title, "Super Harbor Odyssey", query, versions(true));
    until([&] { return !browser.list().busy; });
    assert(browser.list().mods.empty()); // featured and installed: none is both
    query.any = true;
    browser.open(title, "Super Harbor Odyssey", query, versions(true));
    until([&] { return !browser.list().busy; });
    assert(browser.list().mods.size() == 2); // the featured one and the installed one

    // Installed is answered from the console: no list is asked, and one the site does not answer
    // for is listed by what its folder says.
    ModInstall::Source gone{55, 1, "3", std::string(32, 'e'), ""};
    fs::create_directories(tmp + "/browser-mods/0100000000010000/Offline Mod/romfs");
    assert(ModInstall::WriteSource(tmp + "/browser-mods/0100000000010000/Offline Mod", gone));
    pe::ui::BrowseQuery mine;
    mine.installed = true;
    mine.sort = 5; // by name
    const int before = lists;
    browser.open(title, "Super Harbor Odyssey", mine, versions(true));
    until([&] { return !browser.list().busy; });
    assert(lists == before && !browser.list().more && browser.list().mods.size() == 2);
    assert(browser.list().mods[0].name == "Hat" && browser.list().mods[1].name == "Offline Mod");
    assert(browser.list().mods[0].installed && browser.list().mods[0].fits == false);
    mine.name = "off";
    browser.open(title, "Super Harbor Odyssey", mine, versions(true));
    until([&] { return !browser.list().busy; });
    assert(browser.list().mods.size() == 1);
    assert(ModInstall::Remove(tmp + "/browser-mods", title, "Offline Mod"));

    // A filter that leaves less than a screen asks for further pages by itself, so many and no
    // more; Show more asks again.
    const std::string usual = site["/Mod/Index"];
    site["/Mod/Index"] = R"j({"_aMetadata":{"_nRecordCount":1000},"_aRecords":[{"_idRow":8,"_sName":"Bare"}]})j";
    pe::ui::BrowseQuery files;
    files.has_file = true;
    files.sort = 2; // (an address not asked before)
    const int asked = lists;
    browser.open(title, "Super Harbor Odyssey", files, versions(true));
    until([&] { return !browser.list().busy; });
    assert(browser.list().mods.empty() && browser.list().more && lists - asked == 1 + ModBrowser::kAutoPages);
    browser.more();
    until([&] { return !browser.list().busy; });
    assert(lists - asked == 2 * (1 + ModBrowser::kAutoPages));
    site["/Mod/Index"] = usual;

    // Patches for another version than the one that launches: asked first, and "no" leaves nothing.
    assert(ModInstall::Remove(tmp + "/browser-mods", title, "Hat"));
    browser.open(title, "Super Harbor Odyssey", sorted(0), versions(false));
    browser.mod(7);
    until([&] { return !browser.page().busy; });
    assert(browser.install(11));
    until([&] { return browser.state().stage == Stage::confirm; });
    browser.confirm(false);
    until([&] { return browser.state().stage == Stage::failed; });
    assert(!fs::exists(tmp + "/browser-mods/0100000000010000/Hat") && left(tmp + "/browser-mods") == 0);
    // Cancelled while asking; and the browser can be destroyed while it asks.
    assert(browser.install(11));
    until([&] { return browser.state().stage == Stage::confirm; });
    browser.cancel();
    until([&] { return browser.state().stage == Stage::failed; });

    // A file that is not what the page's checksum says: nothing is installed.
    site["/Mod/7/ProfilePage"] = page(std::string(32, '0'));
    browser.open(title, "Super Harbor Odyssey", sorted(1), versions(true)); // (the page's answer is kept for the session)
    browser.mod(7);
    until([&] { return !browser.page().busy; });
    site["/dl/11"] = std::string(zip.size(), 'x');
    assert(browser.install(11));
    until([&] { return browser.state().stage == Stage::failed; });
    assert(!fs::exists(tmp + "/browser-mods/0100000000010000/Hat") && left(tmp + "/browser-mods") == 0);
    site["/dl/11"] = zip;
    // Not for the version that starts, but for another one that is installed: nothing to ask, and it is said.
    ModBrowser::Versions two = versions(false);
    two.builds.push_back({65536, 0, "1.1.0", versions(true).builds[0].ids});
    browser.open(title, "Super Harbor Odyssey", sorted(0), two);
    browser.mod(7);
    until([&] { return !browser.page().busy; });
    assert(browser.install(11));
    until([&] { return browser.state().stage == Stage::confirm || browser.state().stage == Stage::done || browser.state().stage == Stage::failed; });
    assert(browser.state().stage == Stage::done && browser.state().message.find("It is for") != std::string::npos);
    browser.open(title, "Super Harbor Odyssey", sorted(0), versions(false));
    browser.mod(7);
    until([&] { return !browser.page().busy; });
    assert(browser.install(11));
    until([&] { return browser.state().stage == Stage::confirm; });
    assert(browser.state().warning.find("built for another version") != std::string::npos);
    return 0; // the destructor ends the thread that waits
}
"""


def browser_check():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        zips, work, obj = tmp / 'zips', tmp / 'work', tmp / 'obj'
        for folder in (zips, work, obj):
            folder.mkdir()
        pchtxt = f'@nsobid-{BUILD}{"0" * 24}\n@enabled\n00000010 1F2003D5\n@stop\n'
        make(zips / 'browser.zip', {'romfs/a.bin': 'one', 'exefs/x.pchtxt': pchtxt})
        make(zips / 'links.zip', {'get it.url': '[InternetShortcut]\r\nURL=https://mega.nz/file/ab#key\r\n'})
        objects = []
        for part in ('miniz', 'miniz_tdef', 'miniz_tinfl', 'miniz_zip'):
            objects.append(str(obj / f'{part}.o'))
            subprocess.run(['cc', '-O1', '-w', '-I', str(miniz), '-c', str(miniz / f'{part}.c'), '-o', objects[-1]], check=True)
        objects.append(str(obj / 'sha256.o'))
        subprocess.run(['cc', '-O1', '-c', str(root / 'headless/update_check/self_update_sha256.c'), '-o', objects[-1]], check=True)
        flags, archive = libarchive_host.build(obj)
        source = obj / 'browser.cpp'
        source.write_text(browser_code, encoding='utf-8')
        exe = obj / 'browser'
        port = root / 'headless' / 'eglantineps5'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Wno-missing-field-initializers', '-pthread',
                        '-fsanitize=address,undefined', '-I', str(root / 'headless'), '-I', str(port),
                        '-isystem', str(miniz), *(['-isystem', include] if include else []), str(source),
                        str(port / 'mod_browser.cpp'), str(port / 'phone_file.cpp'), str(port / 'art_upload.cpp'), *flags, *objects, *archive, '-o', str(exe)], check=True)
        subprocess.run([str(exe), str(work), str(zips)], check=True)
    print('mods browser: lists, pictures, install, confirm, cancel, bad download on its threads PASS')


browser_check()


def mods_check(cache):
    src = root / 'Eglantine' / 'src'
    # One folder per package and version, its headers in include/ or at the top.
    headers = [include] if include else []
    for package in sorted(Path(cache).iterdir()):
        for version in sorted(package.iterdir()):
            headers += [str(path) for path in (version / 'include', version) if path.is_dir()][:1]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        # Boost keeps a folder per library: seen here as one (that many paths do not fit).
        boost = tmp / 'boost'
        for part in sorted(Path(cache).glob('boost/*/libs/**/include')):
            for folder, _, names in os.walk(part):
                there = boost / Path(folder).relative_to(part)
                there.mkdir(parents=True, exist_ok=True)
                for name in names:
                    if not (there / name).exists():
                        os.symlink(os.path.join(folder, name), there / name)
        flags = ['-std=c++20', '-O1', '-w', '-fno-rtti', '-ffunction-sections', '-fdata-sections',
                 '-I', str(root / 'headless'), '-I', str(src), '-isystem', str(boost)]
        for path in headers:
            flags += ['-isystem', path]
        zstd_headers, zstd = libarchive_host.zstd(tmp)
        flags += zstd_headers
        # Eden's text cheat parser, without the engine around it.
        engine = (src / 'core/memory/cheat_engine.cpp').read_text(encoding='utf-8')

        def piece(start, end):
            return engine[engine.index(start):engine.index(end)]

        parser = tmp / 'parser.cpp'
        parser.write_text('\n'.join([
            '#include <algorithm>', '#include <cstring>', '#include <optional>',
            '#include "core/memory/cheat_engine.h"', 'namespace Core::Memory {', 'namespace {',
            piece('std::string_view ExtractName', '} // Anonymous namespace') + '}',
            piece('CheatParser::~CheatParser', 'CheatEngine::CheatEngine(') + '}', '']), encoding='utf-8')
        # The log is not part of the check.
        silent = tmp / 'log.cpp'
        silent.write_text('\n'.join([
            '#include "common/logging.h"', 'namespace Common::Log {',
            'void FmtLogMessageImpl(Class, Level, const char*, unsigned int, const char*, fmt::string_view,',
            '                       const fmt::format_args&) {}', '}', 'void AssertFailSoftImpl() {}', '']),
            encoding='utf-8')
        units = [root / 'headless/mods_check.cpp', parser, silent, src / 'core/file_sys/ips_layer.cpp',
                 src / 'core/file_sys/vfs/vfs.cpp', src / 'core/file_sys/vfs/vfs_vector.cpp',
                 src / 'common/hex_util.cpp', src / 'common/fs/path_util.cpp']
        objects = []
        for unit in units:
            if not unit.exists():
                continue
            objects.append(str(tmp / f'{len(objects)}.o'))
            subprocess.run(['c++', *flags, '-c', str(unit), '-o', objects[-1]], check=True)
        fmt = sorted(Path(cache).glob('fmt/*/src/format.cc'))
        if fmt:
            objects.append(str(tmp / 'fmt.o'))
            subprocess.run(['c++', *flags, '-c', str(fmt[-1]), '-o', objects[-1]], check=True)
        exe = tmp / 'mods_check'
        subprocess.run(['c++', '-Wl,--gc-sections', *objects, *zstd, '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


cache = os.environ.get('CPM_SOURCE_CACHE')
if cache:
    mods_check(cache)
else:
    print('mods_check.cpp not run: CPM_SOURCE_CACHE is not set')
