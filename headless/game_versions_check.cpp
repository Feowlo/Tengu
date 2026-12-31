// SPDX-License-Identifier: GPL-3.0-or-later
// Checks game_versions.h on a PC: the versions made from the installed updates, how they are kept,
// which one a start uses and what Eden is told for it; and the rules of content_compat.h on which
// mods and DLC go with which update.
#include "game_versions.h"
#include "content_compat.h"
#include "package_kind.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {
namespace C = Eden::Compat;
namespace fs = std::filesystem;

void Write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// The rules of content_compat.h, on a mods folder made here and builds made up.
void CheckCompatibility(std::uint32_t v4, std::uint32_t v3) {
    // Build IDs as the patch manager compares them.
    assert(C::BuildId("a1b2") == "A1B2" + std::string(60, '0'));
    assert(C::BuildId("xyz").empty() && C::BuildId("").empty() && C::BuildId(std::string(65, 'A')).empty());
    assert(C::PchtxtBuildId("@nsobid-0F1e\n@enabled\n") == C::BuildId("0F1E"));
    assert(C::PchtxtBuildId("no id here").empty());
    const std::string main4 = C::BuildId("4444AAAA4444AAAA4444AAAA4444AAAA");
    const std::string main3 = C::BuildId("3333BBBB3333BBBB3333BBBB3333BBBB");
    const std::string main0 = C::BuildId("0000CCCC0000CCCC");
    const std::string sdk = C::BuildId("5D105D105D105D10");

    // A mods folder: a 60 FPS patch for v3 (IPS) and for v4 (pchtxt), cheats for v3, a course mod
    // of game files only (no version), one that says it is for 3.0.3 in works-with.txt, and one
    // whose patch is for the SDK every update shares.
    const fs::path root = fs::temp_directory_path() / "content-compat-check";
    fs::remove_all(root);
    const fs::path title = root / "0100000000010000";
    Write(title / "Fps v3" / "exefs" / "3333BBBB3333BBBB3333BBBB3333BBBB.ips", "PATCHEOF");
    Write(title / "Fps v4" / "exefs" / "fps.pchtxt", "@nsobid-4444aaaa4444aaaa4444aaaa4444aaaa\n@enabled\n");
    Write(title / "Cheats v3" / "cheats" / "3333BBBB3333BBBB.txt", "[Moon jump]\n04000000 00000000 00000000\n");
    Write(title / "Course A" / "romfs" / "Course" / "a.bin", "x");
    Write(title / "Course B" / "romfs" / "Course" / "b.bin", "x");
    Write(title / "Course B" / "works-with.txt", "# for the old update\nv3.0.3\n");
    Write(title / "Sdk fix" / "exefs" / "5D105D105D105D10.ips", "PATCHEOF");
    C::Facts facts;
    facts.builds = {{v4, v4, "4.0.1", {main4, sdk}}, {v3, v3, "3.0.3", {main3, sdk}}, {0, 0, "", {main0, sdk}}};
    facts.mods = C::ReadMods(root.string(), 0x0100000000010000ULL, {{"Course A", {"any"}}});
    assert(facts.mods.size() == 6);
    const C::ModFacts* fps3 = facts.FindMod("Fps v3");
    const C::ModFacts* fps4 = facts.FindMod("Fps v4");
    const C::ModFacts* cheats3 = facts.FindMod("Cheats v3");
    const C::ModFacts* course_a = facts.FindMod("Course A");
    const C::ModFacts* course_b = facts.FindMod("Course B");
    const C::ModFacts* sdk_fix = facts.FindMod("Sdk fix");
    assert(fps3 && fps3->ids == std::vector<std::string>{main3} && fps3->Keyed());
    assert(fps4 && fps4->ids == std::vector<std::string>{main4});
    assert(cheats3 && cheats3->cheat_ids == std::vector<std::string>{"3333BBBB3333BBBB"});
    assert(course_a && !course_a->Keyed() && course_a->stated.any);
    assert(course_b && !course_b->Keyed() && course_b->stated.labels == std::vector<std::string>{"3.0.3"});

    // Patches and cheats fit the update whose code they name, and no other.
    assert(C::FitOf(facts, *fps3, v3).fit == C::Fit::yes && C::FitOf(facts, *fps3, v4).fit == C::Fit::no);
    assert(C::FitOf(facts, *fps3, v4).detected && C::FitOf(facts, *fps3, v4).fits == std::vector<std::uint32_t>{v3});
    assert(C::FitOf(facts, *fps4, v4).fit == C::Fit::yes && C::FitOf(facts, *fps4, 0).fit == C::Fit::no);
    assert(C::FitOf(facts, *cheats3, v3).fit == C::Fit::yes && C::FitOf(facts, *cheats3, v4).fit == C::Fit::no);
    // A build ID every update shares tells nothing: such a patch fits them all.
    assert(C::FitOf(facts, *sdk_fix, v4).fit == C::Fit::yes && C::FitOf(facts, *sdk_fix, v3).fit == C::Fit::yes);
    // Game files only: what the player or works-with.txt says, else nobody knows.
    assert(C::FitOf(facts, *course_a, v4).fit == C::Fit::yes && !C::FitOf(facts, *course_a, v4).detected);
    assert(C::FitOf(facts, *course_b, v3).fit == C::Fit::yes && C::FitOf(facts, *course_b, v4).fit == C::Fit::no);
    C::ModFacts unset = *course_a;
    unset.stated = {};
    facts.mods.push_back(unset);
    facts.mods.back().name = "Course C";
    assert(C::FitOf(facts, facts.mods.back(), v4).fit == C::Fit::unknown);
    // The update's code could not be read: a patch's fit is not known, and it is not refused.
    C::Facts unread = facts;
    unread.builds[0].ids.clear();
    assert(C::FitOf(unread, *unread.FindMod("Fps v3"), v4).fit == C::Fit::unknown);

    // Works with as the settings keep it.
    const C::WorksWith said = C::ParseWorksWith({"196608", "0", "x", "any"});
    assert(said.any && said.updates == (std::vector<std::uint32_t>{196608, 0}));
    assert(C::WorksWithTokens(said) == std::vector<std::string>{"any"});
    assert(C::ParseWorksWithFile("base\r\n# x\nV4.0.1\n").updates == std::vector<std::uint32_t>{0});
    assert(C::ParseWorksWithFile("base\r\n# x\nV4.0.1\n").labels == std::vector<std::string>{"4.0.1"});

    // The known case: the version of the newest update follows the game's Mods settings (every mod
    // on). It never takes the course mod nobody set, nor the v3 patch and cheats.
    std::vector<std::string> every;
    for (const C::ModFacts& mod : facts.mods) every.push_back(mod.name);
    C::Choice newest;
    newest.update = v4;
    newest.game_mods = every;
    newest.versions = true;
    C::Plan plan = C::Resolve(facts, newest);
    assert(plan.Starts());
    const auto uses = [](const C::Plan& p, const std::string& name) {
        return std::find(p.mods.begin(), p.mods.end(), name) != p.mods.end();
    };
    assert(uses(plan, "Fps v4") && uses(plan, "Course A") && uses(plan, "Sdk fix"));
    assert(!uses(plan, "Fps v3") && !uses(plan, "Cheats v3") && !uses(plan, "Course B") && !uses(plan, "Course C"));
    assert(plan.left.size() == 4);
    // A game without versions keeps a mod nobody set (as before), marked.
    newest.versions = false;
    plan = C::Resolve(facts, newest);
    assert(uses(plan, "Course C") && plan.unset == std::vector<std::string>{"Course C"});
    // The version of 3.0.3 with the course pack of its own: it starts; with 4.0.1 it does not.
    C::Choice course;
    course.update = v3;
    course.own_mods = true;
    course.mods = {"Course B", "Fps v3", "Course C"};
    course.versions = true;
    plan = C::Resolve(facts, course);
    assert(plan.Starts() && plan.mods.size() == 3 && plan.unset == std::vector<std::string>{"Course C"});
    course.update = v4;
    plan = C::Resolve(facts, course);
    assert(!plan.Starts() && plan.blocking.size() == 2 && plan.blocking[0].mod == "Course B");
    assert(C::Describe(facts, plan.blocking[0]) == "Mod Course B works with 3.0.3");
    assert(C::Describe(facts, plan.blocking[1]) == "Mod Fps v3 is made for 3.0.3");

    // DLC: one that needs 4.0.0 is left out of 3.0.3 and of no update, and fits 4.0.1.
    const std::uint32_t v400 = 4u << 26;
    facts.dlc = {{0x0100000000011001ULL, v400}, {0x0100000000011002ULL, 0}};
    C::Choice old;
    old.update = v3;
    plan = C::Resolve(facts, old);
    assert(plan.dlc == std::vector<std::uint64_t>{0x0100000000011002ULL} && plan.left.size() == 1 &&
           plan.left[0].dlc == 0x0100000000011001ULL && plan.left[0].why == C::Why::needs_newer);
    assert(C::Describe(facts, plan.left[0]) == "DLC 0100000000011001 needs update 4.0.0 or newer");
    old.update = 0;
    assert(C::Resolve(facts, old).dlc.size() == 1);
    old.update = v4;
    assert(C::Resolve(facts, old).dlc.size() == 2);
    // A DLC left out by the version is not counted against it.
    old.update = v3;
    old.dlc_off = {0x0100000000011001ULL};
    assert(C::Resolve(facts, old).left.empty());

    // Switching the 3.0.3 course version to 4.0.1: the course pack and the v3 patch are what the
    // editor asks to turn off (the DLC fits 4.0.1).
    course.update = v3;
    course.dlc_off.clear();
    std::vector<C::Item> conflicts = C::Conflicts(facts, course, v4);
    assert(conflicts.size() == 2 && conflicts[0].mod == "Course B" && conflicts[1].mod == "Fps v3");
    conflicts = C::Conflicts(facts, course, 0);
    // To no update: the course pack (said for 3.0.3), the v3 patch, and the DLC that needs 4.0.0.
    assert(conflicts.size() == 3 && conflicts[2].dlc == 0x0100000000011001ULL);

    // The game's mods that are on: none with its Mods switch off.
    assert(C::GameModsOn(facts.mods, {"Fps v3"}, true).size() == facts.mods.size() - 1);
    assert(C::GameModsOn(facts.mods, {}, false).empty());

    // Works with kept in the settings file, per game and mod.
    const std::string settings = (fs::temp_directory_path() / "content-compat-settings.json").string();
    std::remove(settings.c_str());
    assert(Eden::SaveModWorksWith(0x0100000000010000ULL, "Course C", {"196608"}, settings));
    auto stored = Eden::LoadModWorksWith(0x0100000000010000ULL, settings);
    assert(stored.size() == 1 && stored["Course C"] == std::vector<std::string>{"196608"});
    assert(Eden::SaveModWorksWith(0x0100000000010000ULL, "Course C", {}, settings));
    assert(Eden::LoadModWorksWith(0x0100000000010000ULL, settings).empty());
    std::remove(settings.c_str());
    fs::remove_all(root);
}
// Mods packed for other loaders (mods.h), as one player's mods for an older racing game came: an
// Atmosphere pack replacing code, one shipping the same IPS in exefs/ and exefs_patches/, and one
// naming no game, found by its patch's build ID; and package files told by their first bytes.
void CheckLayouts() {
    namespace M = Eden::Mods;
    const std::uint64_t kc8d = 0x0100152000022000ULL, other = 0x0100000000010000ULL;
    const std::uint32_t v4 = (4u << 26) | (0u << 20) | (1u << 16), v3 = (3u << 26) | (0u << 20) | (3u << 16);
    const fs::path root = fs::temp_directory_path() / "mods-layouts-check";
    fs::remove_all(root);
    const std::string ips = "6A85262F21B903649BD7C62628D26E43";
    const fs::path ctgp = root / "CTGPDX v1.1.1" / "atmosphere" / "contents" / "0100152000022000";
    Write(ctgp / "exefs" / "main.npdm", "META");
    Write(ctgp / "exefs" / "subsdk1", "NSO0" + std::string(0x3C, '\0') + std::string(0x20, '\x11'));
    Write(ctgp / "romfs" / "skyline" / "plugins" / "ctgp.nro", "NRO0");
    Write(ctgp / "romfs" / "Course" / "a.szs", "x");
    const fs::path sitbar = root / "KC8D SitBar's CT Pack" / "atmosphere";
    Write(sitbar / "contents" / "0100152000022000" / "config.ini", "[x]");
    Write(sitbar / "contents" / "0100152000022000" / "icon.jpg", "x");
    Write(sitbar / "contents" / "0100152000022000" / "exefs" / (ips + ".ips"), "PATCHEOF");
    Write(sitbar / "contents" / "0100152000022000" / "romfs" / "Course" / "b.szs", "x");
    Write(sitbar / "exefs_patches" / "SitBar's CT Pack" / (ips + ".ips"), "PATCHEOF");
    const fs::path omega = root / "Kart Carnival Omega (KC8D)";
    Write(omega / "exefs" / (ips + ".ips"), "PATCHEOF");
    Write(omega / "romfs" / "Course" / "c.szs", "x");
    // A pack unpacked one folder deeper, a mod for nobody, the usual layout, and a pure patch set.
    Write(root / "Deep pack" / "Deep" / "atmosphere" / "contents" / "0100152000022000" / "romfs" / "d.bin", "x");
    Write(root / "Mystery" / "romfs" / "e.bin", "x");
    Write(root / "0100152000022000" / "Usual" / "romfs" / "f.bin", "x");
    Write(root / "Fps set" / "atmosphere" / "exefs_patches" / "fps" / "3333BBBB3333BBBB3333BBBB3333BBBB.ips", "PATCHEOF");

    const M::Index index = M::Scan(root.string());
    const auto titled = index.titled.at(kc8d);
    assert(titled.size() == 4); // CTGPDX, SitBar, Deep pack, Usual
    const auto find = [](const std::vector<M::Mod>& mods, const std::string& name) -> const M::Mod* {
        for (const M::Mod& mod : mods)
            if (mod.name == name) return &mod;
        return nullptr;
    };
    const M::Mod* ctgp_mod = find(titled, "CTGPDX v1.1.1");
    assert(ctgp_mod && ctgp_mod->layout == M::Layout::contents && ctgp_mod->kinds == (M::kCode | M::kFiles) &&
           ctgp_mod->patches.empty());
    const M::Mod* sitbar_mod = find(titled, "KC8D SitBar's CT Pack");
    // The same IPS in exefs/ and exefs_patches/: once.
    assert(sitbar_mod && sitbar_mod->patches.empty() && sitbar_mod->kinds == (M::kCode | M::kFiles));
    assert(find(titled, "Deep pack") && find(titled, "Usual"));
    assert(index.loose.size() == 3); // Omega, Mystery, Fps set
    const M::Mod* omega_mod = find(index.loose, "Kart Carnival Omega (KC8D)");
    assert(omega_mod && omega_mod->kinds == (M::kCode | M::kFiles) && omega_mod->folder == omega.string());
    const M::Mod* fps = find(index.loose, "Fps set");
    assert(fps && fps->folder.empty() && fps->patches.size() == 1 && fps->kinds == M::kCode);

    // Omega's patch names the build of an older racing game's (3.0.3) code: it is that game's; the others stay without a game.
    namespace C = Eden::Compat;
    std::map<std::uint64_t, std::vector<C::Build>> games;
    games[kc8d] = {{v4, v4, "4.0.1", {C::BuildId("7F7F7F7F7F7F7F7F")}}, {v3, v3, "3.0.3", {C::BuildId(ips)}},
                   {0, 0, "", {C::BuildId("0000AAAA")}}};
    games[other] = {{0, 0, "", {C::BuildId("3333BBBB3333BBBB3333BBBC")}}};
    const auto matched = C::MatchLoose(index.loose, games);
    assert(matched.size() == 1 && matched.at("Kart Carnival Omega (KC8D)") == kc8d);
    std::map<std::string, M::Assignment> assigned{{"Kart Carnival Omega (KC8D)", {kc8d, false}}, {"Mystery", {other, true}}};
    const auto mods = M::List(index, kc8d, assigned);
    assert(mods.size() == 5 && mods[0].name == "CTGPDX v1.1.1" && mods[2].name == "KC8D SitBar's CT Pack" &&
           mods[3].name == "Kart Carnival Omega (KC8D)" && !mods[3].given);
    assert(M::List(index, other, assigned).size() == 1 && M::List(index, other, assigned)[0].given);
    const auto unassigned = M::Unassigned(index, assigned);
    assert(unassigned.size() == 1 && unassigned[0].name == "Fps set");

    // What each works with: SitBar and Omega by their IPS (3.0.3); CTGPDX replaces code with its own
    // (a plugin loader whose build ID is no installed build's): not set until the player says.
    C::Facts facts;
    facts.builds = games[kc8d];
    facts.mods = C::ReadMods(mods);
    const C::ModFacts* sit = facts.FindMod("KC8D SitBar's CT Pack");
    const C::ModFacts* ome = facts.FindMod("Kart Carnival Omega (KC8D)");
    const C::ModFacts* ctg = facts.FindMod("CTGPDX v1.1.1");
    assert(sit && sit->ids == std::vector<std::string>{C::BuildId(ips)});
    assert(C::FitOf(facts, *sit, v3).fit == C::Fit::yes && C::FitOf(facts, *sit, v4).fit == C::Fit::no);
    assert(C::FitOf(facts, *ome, v3).fit == C::Fit::yes && C::FitOf(facts, *ome, v4).fit == C::Fit::no);
    assert(ctg && !ctg->Keyed() && ctg->code_ids.size() == 1 && C::FitOf(facts, *ctg, v3).fit == C::Fit::unknown);
    // A replacement main whose build ID is an installed update's is for that update.
    C::ModFacts edited = *ctg;
    edited.code_ids = {C::BuildId(ips)};
    assert(C::FitOf(facts, edited, v3).fit == C::Fit::yes && C::FitOf(facts, edited, v4).fit == C::Fit::no);
    // A pure exefs_patches set keeps its patch's build ID.
    assert(C::ReadMod(*fps).ids == std::vector<std::string>{C::BuildId("3333BBBB3333BBBB3333BBBB3333BBBB")});

    // A name taken by the game's own folder: the packed one gets a number.
    Write(root / "0100152000022000" / "CTGPDX v1.1.1" / "romfs" / "g.bin", "x");
    const auto twice = M::List(M::Scan(root.string()), kc8d, {});
    assert(twice.size() == 5 && twice[0].name == "CTGPDX v1.1.1" && twice[0].layout == M::Layout::title_folder &&
           twice[1].name == "CTGPDX v1.1.1 (2)" && twice[1].layout == M::Layout::contents);

    // Package files by their first bytes.
    namespace P = Eden::Package;
    const fs::path updates = root / "updates";
    Write(updates / "KC8D DLC unlocker", "PFS0" + std::string(60, '\0'));
    Write(updates / "KC8D v3.0.3 update", std::string(0x100, '\0') + "HEAD" + std::string(16, '\0'));
    Write(updates / "notes.txt", "PFS0");
    Write(updates / "Game.NSP", "");
    assert(P::Of((updates / "KC8D DLC unlocker").string()) == P::Kind::nsp);
    assert(P::Of((updates / "KC8D v3.0.3 update").string()) == P::Kind::xci);
    assert(P::Of((updates / "notes.txt").string()) == P::Kind::none);
    assert(P::Of((updates / "Game.NSP").string()) == P::Kind::nsp);
    assert(Eden::ValidRomFilename("KC8D DLC unlocker") && !Eden::ValidRomFilename("a.txt") &&
           Eden::ValidRomFilename("Game.nsp"));
    fs::remove_all(root);
}
} // namespace

int main() {
    namespace V = Eden::GameVersions;
    const std::string file = (std::filesystem::temp_directory_path() / "game-versions-check.json").string();
    std::remove(file.c_str());
    constexpr std::uint64_t kTitle = 0x0100000000010000ULL;
    const std::uint32_t newest = (4u << 26) | (1u << 16), older = (3u << 26) | (3u << 16);
    assert(V::Label(newest) == "4.0.1" && V::Label(older) == "3.0.3");

    // One update or none: no versions, the game starts as it always did.
    bool changed = true;
    assert(V::Current(V::Load(kTitle, file), {{newest, "4.0.1", ""}}, &changed).versions.empty() && !changed);

    // Two: one per update, newest first; the newest keeps the usual save. Both follow the game's Mods
    // settings, which the rules of content_compat.h narrow to the mods that fit each update.
    const std::vector<V::Installed> two{{newest, "4.0.1", ""}, {older, "3.0.3", "Game v3.xci"}};
    V::Title now = V::Current(V::Load(kTitle, file), two, &changed);
    assert(changed && now.automatic && now.versions.size() == 2);
    assert(now.versions[0].save == V::kMainSave && !now.versions[0].own_mods && V::SaveSuffix(now.versions[0]).empty());
    assert(now.versions[1].save == now.versions[1].id && !now.versions[1].own_mods);
    assert(V::SaveSuffix(now.versions[1]) == ".version-" + now.versions[1].id);
    // The same game as one .nup with both updates in it: the same versions, saves and labels. One of them also in the
    // updates folder, and a newer one there that cannot be put over a .nup: the file's own count.
    {
        const auto seen = [](const V::Title& title) {
            std::string all;
            for (const V::Version& version : title.versions)
                all += version.id + "/" + std::to_string(version.update) + "/" + version.update_label + "/" + version.save + "/" + V::SaveSuffix(version) + ";";
            return all;
        };
        const std::uint32_t later = 5u << 26;
        std::vector<V::Installed> joined{{older, "3.0.3", ""}, {later, "5.0.0", ""}, {older, "3.0.3", "Game.nup"}, {newest, "4.0.1", "Game.nup"}};
        V::SettleUpdates(joined, "Game.nup");
        assert(joined.size() == 2 && joined[0].version == newest && joined[1].version == older && joined[0].file == "Game.nup" && joined[1].file == "Game.nup");
        V::Title stored = now;
        stored.last = now.versions[1].id;
        stored.versions[1].tile = true;
        const V::Title after = V::Current(stored, joined, &changed);
        assert(!changed && seen(after) == seen(now) && after.last == stored.last && after.versions[1].tile);
        // The player's own versions are not touched at all.
        stored.own = true, stored.automatic = false;
        assert(seen(V::Current(stored, joined, &changed)) == seen(now) && !changed);
        // Any other file: every update there is, newest first, each once, the folder's before the file's.
        for (const char* game : {"Game.nsp", "Other.nup"}) {
            std::vector<V::Installed> all{{older, "3.0.3", "Game.nup"}, {older, "3.0.3", ""}, {later, "5.0.0", ""}, {newest, "4.0.1", "Game.nup"}};
            V::SettleUpdates(all, game);
            assert(all.size() == 3 && all[0].version == later && all[1].version == newest && all[2].version == older && all[2].file.empty());
        }
    }
    // The saves of versions made from the updates: those with something known of them, by their update.
    const auto names = [](const V::Title& title, const std::vector<std::string>& kept) {
        std::string all;
        for (const V::ShownSave& save : V::ShownSaves(title, kept, "No update")) all += save.suffix + "=" + save.name + ";";
        return all;
    };
    const std::string old = V::SaveSuffix(now.versions[1]);
    assert(names(now, {"", old}) == "=v4.0.1;" + old + "=v3.0.3;" && names(now, {""}) == "=;" && names(now, {old}) == old + "=;");
    assert(names(V::Title{}, {"", ".version-2"}) == "=;"); // no versions any more: the game's one save
    // The player's: one entry a save, never one a version, by the player's own names and order.
    {
        V::Title mine;
        mine.own = true;
        const auto add = [&](const char* id, const char* name, const char* save) {
            V::Version& version = mine.versions.emplace_back();
            version.id = id, version.name = name, version.save = save, version.update = newest, version.update_label = "4.0.1";
        };
        add("1", "KC8D v4 no mods", V::kMainSave);
        add("2", "KC8D v4 mod X", V::kMainSave);
        add("3", "KC8D v4 mod C", "3");
        add("4", "KC8D v3 mod Y", "4");
        const std::string three = "=KC8D v4 no mods;.version-3=KC8D v4 mod C;.version-4=KC8D v3 mod Y;";
        assert(names(mine, {"", ".version-3", ".version-4"}) == three);
        assert(names(mine, {""}) == three && names(mine, {"", ".version-3", ".version-9"}) == three); // (9: of a version that is gone)
        assert(V::Store(kTitle, mine, file) && names(V::Load(kTitle, file), {}) == three);
        std::swap(mine.versions[0], mine.versions[1]); // another order, another name: at once
        mine.versions[2].name = "Time trials";
        assert(names(mine, {}) == "=KC8D v4 mod X;.version-3=Time trials;.version-4=KC8D v3 mod Y;");
        mine.versions.erase(mine.versions.begin(), mine.versions.begin() + 2); // no version uses the usual save
        assert(names(mine, {"", ".version-3"}) == ".version-3=Time trials;.version-4=KC8D v3 mod Y;");
        mine.versions[1].save = "3";
        assert(names(mine, {""}) == ".version-3=;");
        mine.versions[1].save = "4", mine.versions[1].name.clear(); // a version of the player's without a name
        assert(names(mine, {}) == ".version-3=Time trials;.version-4=v4.0.1;");
    }
    now.last = now.versions[1].id;
    assert(V::Store(kTitle, now, file));
    V::Title read = V::Load(kTitle, file);
    assert(read.automatic && !read.own && read.versions.size() == 2 && read.last == now.versions[1].id);
    V::Current(read, two, &changed);
    assert(!changed);
    assert(V::Chosen(read, {})->id == read.last && V::Chosen(read, read.versions[0].id)->id == read.versions[0].id);

    // An update removed: automatic versions follow, down to none.
    assert(V::Current(read, {{newest, "4.0.1", ""}}, &changed).versions.empty() && changed);

    // The player's own list stays as it is, even empty, whatever the updates.
    V::Title own = read;
    own.automatic = false;
    own.own = true;
    V::Version course;
    course.id = "1";
    course.name = "Course pack";
    course.update = older;
    course.update_label = "3.0.3";
    course.own_mods = true;
    course.mods = {"Course A"};
    course.dlc_off = {0x0100000000011001ULL};
    course.save = "1";
    course.tile = true;
    own.versions.push_back(course);
    assert(V::Store(kTitle, own, file));
    read = V::Load(kTitle, file);
    assert(read.own && !read.automatic && read.versions.size() == 3);
    assert(V::Current(read, {}, &changed).versions.size() == 3 && !changed);
    const V::Version* stored = read.Find("1");
    assert(stored && stored->name == "Course pack" && stored->mods == std::vector<std::string>{"Course A"} &&
           stored->dlc_off.size() == 1 && stored->dlc_off[0] == 0x0100000000011001ULL && stored->tile);
    const auto keys = V::DisabledAddOns(*stored);
    assert(keys.size() == 2 && keys[0] == "Update!" + std::to_string(older) && keys[1] == "DLC@0100000000011001");
    V::Version none;
    none.update = 0;
    assert(V::DisabledAddOns(none).size() == 3 && V::DisabledAddOns(none)[0] == "Update");
    V::Title empty;
    empty.own = true;
    assert(V::Store(kTitle, empty, file));
    read = V::Load(kTitle, file);
    assert(read.own && read.versions.empty() && V::Current(read, two, &changed).versions.empty());

    // A tile of one version: its --rom.
    const auto [rom, id] = V::SplitTileRom(V::TileRom("/data/Tengu/roms/Game.nsp", "u65536"));
    assert(rom == "/data/Tengu/roms/Game.nsp" && id == "u65536");
    assert(V::SplitTileRom("/data/roms/Plain.nsp").second.empty());
    assert(V::SplitTileRom("/data/roms/Odd.nsp?version=../x").second.empty());

    // The version shown: the newest update of a game without versions, the chosen version's own, the base's as it was.
    std::string shown = "1.0.0";
    V::ShowUpdate(V::Title{}, two, &shown);
    assert(shown == two.front().label && shown != "1.0.0");
    V::Title one;
    one.versions.resize(1);
    one.versions[0].update = two.back().version;
    V::ShowUpdate(one, two, &shown);
    assert(shown == two.back().label);
    one.versions[0].update = 0;
    shown = "1.0.0";
    V::ShowUpdate(one, two, &shown);
    V::ShowUpdate(V::Title{}, std::vector<std::decay_t<decltype(two.front())>>{}, &shown);
    assert(shown == "1.0.0");

    std::remove(file.c_str());
    std::puts("game versions: ok");
    CheckCompatibility(newest, older);
    std::puts("content compatibility: ok");
    CheckLayouts();
    std::puts("mod layouts: ok");
    return 0;
}
