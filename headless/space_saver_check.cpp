// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for eglantineps5/space_saver.h: the thread behind the menu's rows. Games are looked at once and kept by
// name, size and time; mods are measured, compressed and unpacked by jobs (long_job.h), one of them cancelled, one
// ended with the menu and gone on with at the next start; the room there has to be. What the jobs do to the files is nup_slim_check.cpp's and mods_pack_check.cpp's.
#include "eglantineps5/space_saver.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

namespace fs = std::filesystem;
#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))

static std::string Course(std::size_t size, unsigned seed) {
    std::mt19937 dice(seed);
    std::string out(size, '\0');
    for (std::size_t i = 0; i < size; ++i) out[i] = static_cast<char>(i % 3 ? dice() % 90 : i / 700);
    return out;
}
static void Save(const std::string& path, const std::string& data) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << data;
}
template <class Done> static void Until(const Done& done) {
    for (int i = 0; i < 3000 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(done());
}

int main(int count, char** arguments) {
    CHECK(count == 2);
    const std::string folder = arguments[1], mods = folder + "/mods", kept = folder + "/doubled-games.txt";
    constexpr std::uint64_t kTitle = 0x0100ABCD0000F000ull;
    const std::string one = mods + "/0100ABCD0000F000/One", two = mods + "/0100ABCD0000F000/Two";
    const std::string shared = Course(2'000'000, 1);
    Save(one + "/romfs/a.szs", Course(3'000'000, 2));
    Save(one + "/romfs/both.szs", shared);
    Save(two + "/romfs/both.szs", shared);
    Save(folder + "/roms/broken.nup", "no such thing");
    int changes = 0;
    std::atomic<bool> slow{false};
    const auto setup = [&] {
        Eden::SpaceSaver::Setup from;
        from.roms = folder + "/roms";
        from.mods = mods;
        from.kept = kept;
        from.place = [&](const std::string& file) { return file.starts_with("Drive") ? folder + "/drive/deep/" + file : std::string{}; };
        from.game_mods = [&](std::uint64_t title) { return Eden::Mods::List(mods, title); };
        from.all_mods = [&] { return Eden::Mods::Scan(mods); };
        from.changed = [&] { ++changes; };
        from.one_file = [&](const std::string& path, std::uint64_t title, const std::function<bool(std::uint64_t, std::uint64_t)>& step,
                            std::uint64_t* apart, std::uint64_t* joined) {
            CHECK(path == folder + "/roms/broken.nup" && title == kTitle);
            const std::uint64_t steps = slow ? 2000 : 10;
            for (std::uint64_t i = 0; i <= steps; ++i) {
                if (step(i, steps)) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            *apart = 9'000'000;
            *joined = 6'000'000;
            return true;
        };
        from.join_look = [&](const std::string& path, std::uint64_t title, const std::function<bool()>&) {
            Eden::NupJoin::Sources sources;
            if (path != folder + "/roms/A game.nsp" && path != folder + "/drive/deep/Drive game.nsp") return sources;
            CHECK(title == kTitle);
            return sources.why = Eden::NupJoin::Why::none, sources.apart = 9'000'000, sources.bytes = 12'000'000, sources.most = 7'000'000, sources;
        };
        from.join = [&](const std::string& path, std::uint64_t title, const std::string& to, const Eden::NupJoin::Hooks& hooks, Eden::Disk::Writers* writers) {
            CHECK((path == folder + "/roms/A game.nsp" || path == folder + "/drive/deep/Drive game.nsp") && title == kTitle && writers && hooks.on_thread);
            for (std::uint64_t i = 0; i <= 20; ++i) {
                hooks.progress(i > 10, i > 10 ? i - 10 : i, 10);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (hooks.stop()) return Eden::NupSlim::Error::cancelled;
            }
            Save(to, "one");
            return Eden::NupSlim::Error::none;
        };
        from.updates_in = [&](const std::string& path) {
            using Inside = std::vector<Eden::NupJoin::Inside>;
            return path.ends_with("/A game (2).nup") && fs::exists(path) ? Inside{{1507328, 100}, {1245184, 1}} : Inside{};
        };
        from.take_out = [&](const std::string& path, std::uint32_t version, const Eden::NupJoin::Hooks&, Eden::Disk::Writers*) {
            CHECK(version == 1245184);
            fs::resize_file(path, 2);
            return Eden::NupSlim::Error::none;
        };
        return from;
    };
    using pe::ui::JobStage;
    const auto runner = [&] { return std::make_unique<Eden::LongJob::Runner>(Eden::LongJob::Runner::Setup{folder + "/job.txt", folder + "/speeds.txt", {}}); };
    pe::ui::LongJob seen;
    {
        auto jobs = runner();
        auto space_saver = std::make_unique<Eden::SpaceSaver>(setup(), *jobs);
        Eden::SpaceSaver& saver = *space_saver;
        // Planned, begun, and over; what it said is in `seen`.
        const auto asked = [&] {
            Until([&] { return jobs->Look().stage == JobStage::asking; });
            return seen = jobs->Look();
        };
        const auto run = [&] {
            (void)asked();
            CHECK(seen.possible);
            jobs->Start();
            Until([&] { return jobs->Look().stage == JobStage::ended; });
            seen = jobs->Look();
            jobs->Close();
        };
        // A game: what is no container is not offered, and is kept as looked at.
        saver.Look({"broken.nup", "gone.nup"});
        Until([&] { return fs::exists(kept); });
        CHECK(!saver.Game("broken.nup").offered && !saver.Game("gone.nup").offered);
        CHECK(!saver.Slim({}, "All"));
        CHECK(saver.Slim({"broken.nup"}, "Broken") && !saver.Slim({"broken.nup"}, "Broken"));
        CHECK(!asked().possible && !seen.message.empty());
        jobs->Close();
        CHECK(saver.Slim({"../outside.nup"}, "Broken") && !asked().possible);
        jobs->Close();

        // Its mods: measured, compressed, measured again, unpacked.
        CHECK(!saver.ModsOf(kTitle).known);
        Until([&] { return saver.ModsOf(kTitle).known; });
        pe::ui::ModsSpace space = saver.ModsOf(kTitle);
        CHECK(space.mods.size() == 2 && space.all.size == 7'000'000 && space.all.possible > 2'000'000 && space.all.saved == 0);
        CHECK(saver.Pack(kTitle, {}, false, "A game") && !saver.Pack(kTitle, {}, false, "A game") && !saver.MeasureJoined("broken.nup", "Broken", kTitle));
        CHECK(asked().possible && seen.name == "A game" && !seen.grows && seen.saving == space.all.possible && seen.left > 0 && changes == 0);
        CHECK(seen.needed > Eden::Disk::kSpareSpace + 1'900'000 && seen.needed < Eden::Disk::kSpareSpace + 9'000'000);
        run();
        CHECK(seen.well && seen.total == 0 && changes == 1);
        CHECK(!fs::exists(one + "/romfs/a.szs") && !fs::exists(two + "/romfs/both.szs"));
        Until([&] { return saver.ModsOf(kTitle).known; });
        space = saver.ModsOf(kTitle);
        CHECK(space.all.packed && space.all.saved > 2'000'000 && space.all.possible == 0);
        // Shared by both: once, beside mods/; gone when neither names it.
        const std::string store = Eden::Packed::SharedFolder(mods);
        CHECK(std::distance(fs::directory_iterator(store), {}) == 1);
        const std::string own = one + "/romfs/" + Eden::Packed::Make("a.szs", 3'000'000);
        CHECK(fs::exists(own));
        saver.Sweep();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(fs::exists(store));
        CHECK(saver.Pack(kTitle, {"One"}, true, "One") && asked().grows);
        run();
        CHECK(seen.well && saver.Pack(kTitle, {"Two"}, true, "Two"));
        run();
        CHECK(fs::file_size(one + "/romfs/a.szs") == 3'000'000 && fs::file_size(two + "/romfs/both.szs") == 2'000'000);

        CHECK(!fs::exists(store));
        Save(store + "/" + Eden::Packed::Make(std::string(64, 'a'), 9), "left");
        saver.Sweep();
        Until([&] { return !fs::exists(store); });

        // A game measured as one file: nothing counts as changed; and stopped.
        const int before = changes;
        CHECK(saver.Game("broken.nup").joined == 0 && saver.MeasureJoined("broken.nup", "Broken", kTitle));
        CHECK(saver.State().busy && !saver.Pack(kTitle, {}, false, "") && !saver.MeasureJoined("broken.nup", "Broken", kTitle));
        Until([&] { return !saver.State().busy; });
        CHECK(saver.State().well && changes == before);
        CHECK(saver.Game("broken.nup").apart == 9'000'000 && saver.Game("broken.nup").joined == 6'000'000);
        slow = true;
        CHECK(saver.MeasureJoined("broken.nup", "Broken", kTitle));
        Until([&] { return saver.State().percent > 0; });
        saver.Stop();
        Until([&] { return !saver.State().busy; });
        CHECK(!saver.State().well && saver.Game("broken.nup").joined == 6'000'000);

        // One file made of a game and its updates: stopped, then made beside another of its name; and an update taken out.
        Save(folder + "/roms/A game.nsp", "base");
        Save(folder + "/roms/A game.nup", "another");
        CHECK(!saver.Join("A game.nsp", "A game", 0) && saver.Join("sub/other.nsp", "Other", kTitle) && !asked().possible);
        jobs->Close();
        CHECK(saver.Join("A game.nsp", "A game", kTitle) && asked().possible && !seen.note.empty() && seen.saving == 2'000'000);
        CHECK(seen.needed >= Eden::Disk::kSpareSpace + 9'000'000); // (not measured: as much as the files take now)
        jobs->Start();
        Until([&] { return jobs->Look().part > 0; });
        jobs->Cancel();
        Until([&] { return jobs->Look().stage == JobStage::ended; });
        CHECK(!jobs->Look().well && saver.Joined().empty());
        jobs->Close();
        CHECK(saver.Joined().empty() && saver.Join("A game.nsp", "A game", kTitle));
        run();
        CHECK(seen.well && fs::exists(folder + "/roms/A game (2).nup") && saver.Joined() == "A game (2).nup" && saver.Joined().empty());
        // One that lies elsewhere: made beside it, by a name that is in neither place.
        Save(folder + "/drive/deep/Drive game.nsp", "game");
        Save(folder + "/roms/Drive game.nup", "another");
        CHECK(saver.Join("Drive game.nsp", "Drive game", kTitle));
        run();
        CHECK(seen.well && fs::exists(folder + "/drive/deep/Drive game (2).nup") && !fs::exists(folder + "/roms/Drive game (2).nup") && saver.Joined() == "Drive game (2).nup");
        saver.Look({"A game (2).nup"});
        Until([&] { return saver.Game("A game (2).nup").updates.size() == 2; });
        CHECK(saver.TakeOut("A game (2).nup", "3.0.3", 7) && !asked().possible);
        jobs->Close();
        CHECK(saver.TakeOut("A game (2).nup", "3.0.3", 1245184) && asked().possible && seen.saving == 1);
        run();
        CHECK(seen.well && fs::file_size(folder + "/roms/A game (2).nup") == 2);
        fs::remove(folder + "/roms/A game (2).nup");

        // Cancelled by the player: what is done stays, and it can be gone on with. (All games' mods; asked for later, as new ones are.)
        for (int i = 0; i < 20; ++i) Save(one + "/romfs/more" + std::to_string(i) + ".szs", Course(3'000'000, 10 + static_cast<unsigned>(i)));
        saver.PackLater(0, {}, "All mods");
        saver.Next();
        CHECK(asked().possible);
        jobs->Start();
        Until([&] { return jobs->Look().part > 0 && !jobs->Look().item.empty(); });
        CHECK(jobs->Look().total > 60'000'000 && jobs->Look().item == "One");
        jobs->Cancel();
        Until([&] { return jobs->Look().stage == JobStage::ended; });
        CHECK(!jobs->Look().well && fs::exists(folder + "/job.txt"));
        jobs->Close();
        CHECK(jobs->Look().can_continue && jobs->Continue() && asked().possible);
        // Under way as the menu ends: over in a moment, and nothing of the work is left.
        jobs->Start();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto start = std::chrono::steady_clock::now();
        space_saver.reset();
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
    }
    CHECK(!fs::exists(Eden::ModTemp::Root(mods)) || fs::is_empty(Eden::ModTemp::Root(mods)));
    {   // The next start: asked, gone on with, done.
        auto jobs = runner();
        Eden::SpaceSaver saver(setup(), *jobs);
        CHECK(jobs->Look().stage == JobStage::interrupted && jobs->Look().name == "All mods" && jobs->Continue());
        Until([&] { return jobs->Look().stage == JobStage::asking; });
        CHECK(jobs->Look().automatic);
        jobs->Start();
        Until([&] { return jobs->Look().stage == JobStage::ended; });
        CHECK(jobs->Look().well && !fs::exists(folder + "/job.txt"));
        for (const auto& entry : Eden::ModsPack::List(mods, {one, two})) CHECK(entry.packed);
        jobs->Close();
        // Without the menu.
        CHECK(!saver.Do("pack") && !saver.Do("what 1") && saver.Do("unpack 0100ABCD0000F000 Two"));
        Until([&] { return jobs->Look().stage == JobStage::asking; });
        CHECK(jobs->Look().automatic && jobs->Look().possible);
    }
    CHECK(!fs::exists(Eden::ModTemp::Root(mods)) || fs::is_empty(Eden::ModTemp::Root(mods)));
    for (const auto& entry : Eden::ModsPack::List(mods, {one, two})) CHECK(!entry.stale && Eden::ModsPack::Content(entry));
    // The next start knows the game without looking: a changed one is looked at again.
    std::ifstream in(kept);
    std::string line;
    while (std::getline(in, line) && !line.ends_with("\tbroken.nup")) {}
    CHECK(line.starts_with("2\t13\t") && line.ends_with("\tbroken.nup"));
    std::puts("space_saver PASS");
    {   // Mods on a USB drive are compressed there, with a mods-shared/ of their own; the console's stay as they are.
        Eden::DriveFolders::Drives() = folder + "/usb";
        const std::string drive = folder + "/usb2/mods/0100ABCD0000F000", away = drive + "/Away", far = drive + "/Far";
        const std::string alone = Course(3'000'000, 7), common = Course(2'000'000, 8);
        Save(away + "/romfs/x.szs", alone), Save(away + "/romfs/y.szs", common), Save(far + "/romfs/y.szs", common);
        auto jobs = runner();
        Eden::SpaceSaver saver(setup(), *jobs);
        const auto work = [&](bool unpack, const std::vector<std::string>& names) {
            CHECK(saver.Pack(kTitle, names, unpack, "Away"));
            Until([&] { return jobs->Look().stage == JobStage::asking; });
            CHECK(jobs->Look().possible);
            jobs->Start();
            Until([&] { return jobs->Look().stage == JobStage::ended; });
            CHECK(jobs->Look().well);
            jobs->Close();
        };
        work(false, {"Away", "Far"});
        CHECK(!fs::exists(away + "/romfs/x.szs") && !fs::exists(far + "/romfs/y.szs") && fs::exists(folder + "/usb2/mods-shared"));
        for (const auto& entry : Eden::ModsPack::List(mods, {away, far})) CHECK(entry.packed && (entry.sum.empty() || (entry.held != 0 && entry.shared.starts_with(folder + "/usb2/"))));
        (void)saver.ModsOf(kTitle);
        Until([&] { return saver.ModsOf(kTitle).known; });
        CHECK(saver.ModsOf(kTitle).mods.size() == 4);
        work(true, {}); // (the console's and the drive's)
        const auto read = [](const std::string& path) {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        CHECK(read(away + "/romfs/x.szs") == alone && read(away + "/romfs/y.szs") == common && read(far + "/romfs/y.szs") == common);
        CHECK(!fs::exists(folder + "/usb2/mods-shared") && fs::exists(one + "/romfs/a.szs") && read(two + "/romfs/both.szs") == shared);
        CHECK(!fs::exists(folder + "/usb2/mod-downloads") || fs::is_empty(folder + "/usb2/mod-downloads"));
    }
    return 0;
}
