// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for long_job.h and space_gate.h: which file is taken next with much, little and no room; the time that is
// said before and during a job; the job from its question to its end, cancelled, and offered again after the app was killed.
#include "long_job.h"

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <cstdlib>
#include <thread>

using namespace Eden;
using namespace std::chrono_literals;
using LongJob::JobStage;
#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))

static bool There(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0;
}
template <class Done> static void Until(const Done& done) {
    for (int i = 0; i < 2000 && !done(); ++i) std::this_thread::sleep_for(5ms);
    CHECK(done());
}

static void Gates() {
    using SpaceGate::Item;
    std::uint64_t free = 1000;
    const auto stop = [] { return false; };
    {   // Room for all: the largest first, several at a time.
        SpaceGate::Gate gate({100, 300, 200}, [&] { return free; });
        CHECK(gate.Take(false, stop) == 1u && gate.Take(false, stop) == 2u && gate.Take(false, stop) == 0u && !gate.Take(true, stop) && gate.left() == 0);
    }
    {   // For the largest alone: the next one waits until it is done.
        free = 350;
        SpaceGate::Gate gate({100, 300, 200}, [&] { return free; });
        CHECK(gate.Take(true, stop) == 1u && !gate.Take(false, stop) && gate.missing() == 50);
        std::thread other([&] { std::this_thread::sleep_for(50ms); gate.Done(1); });
        CHECK(gate.Take(true, stop) == 2u && gate.Take(true, stop) == 0u);
        other.join();
    }
    {   // Not for the largest: smaller ones first, each frees some; then it.
        free = 210;
        SpaceGate::Gate gate({100, 300, 200}, [&] { return free; });
        CHECK(gate.Take(true, stop) == 2u);
        free += 60, gate.Done(2);
        CHECK(gate.Take(true, stop) == 0u);
        free += 40, gate.Done(0);
        CHECK(gate.Take(true, stop) == 1u);
    }
    {   // For none; and stopped while waiting.
        free = 60;
        SpaceGate::Gate gate({100, 300}, [&] { return free; });
        CHECK(!gate.Take(true, stop) && gate.left() == 2 && gate.missing() == 40);
        CHECK(!gate.Take(true, [] { return true; }));
        free = SpaceGate::kUnknown;
        CHECK(gate.Take(true, stop) == 1u && gate.Take(true, stop) == 0u);
    }
    const std::vector<Item> items{{100, 40}, {300, 100}, {200, 60}};
    CHECK(SpaceGate::Try(items, 300).done == 3 && SpaceGate::Try(items, 200).done == 3); // 200 + 60 + 40
    CHECK(SpaceGate::Try(items, 199).done == 2 && SpaceGate::Try(items, 150).missing == 10);
    CHECK(SpaceGate::Try(items, 99).done == 0 && SpaceGate::Try(items, 99).missing == 1);
    CHECK(SpaceGate::Try({{100, -80}, {100, -80}}, 170).done == 1); // unpacking takes more
    std::vector<Item> large;
    for (const Item& item : items) large.push_back({item.need << 20, item.gives << 20});
    const std::uint64_t needed = SpaceGate::Needed(large);
    CHECK(needed >= 200u << 20 && needed <= 202u << 20 && SpaceGate::Try(large, needed).done == 3);
    LongJob::Plan plan;
    LongJob::Fit(plan, items, 99, false);
    CHECK(plan.fits == LongJob::Fits::none && plan.missing == 1);
    LongJob::Fit(plan, items, 150, false);
    CHECK(plan.fits == LongJob::Fits::some);
    LongJob::Fit(plan, items, 150, true);
    CHECK(plan.fits == LongJob::Fits::none && plan.missing > 0);
    LongJob::Fit(plan, items, 5000, true);
    CHECK(plan.fits == LongJob::Fits::all && plan.needed >= Disk::kSpareSpace + 200);
    std::puts("room for all, for one at a time, for the smaller ones first, for none");
}

static void Times(const std::string& folder) {
    const std::string file = folder + "/speeds.txt";
    using Clock = LongJob::Progress::Clock;
    const std::vector<LongJob::Step> steps{{"write", 6'000'000'000, 120e6}, {"compare", 6'000'000'000, 600e6}};
    {
        LongJob::Speeds speeds(file);
        CHECK(std::abs(LongJob::Seconds(steps, speeds) - 60.0) < 0.01); // 50 + 10
        speeds.Learn("write", 10'000'000, 1.0); // too little to tell
        CHECK(speeds.Get("write", 1) == 1);
        speeds.Learn("write", 600'000'000, 10.0);
        CHECK(speeds.Get("write", 1) == 60e6);
        speeds.Learn("write", 1'000'000'000, 10.0);
        CHECK(std::abs(speeds.Get("write", 1) - 84e6) < 1);
    }
    LongJob::Speeds speeds(file);
    CHECK(std::abs(speeds.Get("write", 1) - 84e6) < 1);
    std::FILE* broken = std::fopen(file.c_str(), "wb");
    std::fputs("write\t-5\nwrite\nnan\tnan\ncompare\t1e99\nread\t200000000\n", broken);
    std::fclose(broken);
    LongJob::Speeds sane(file);
    CHECK(sane.Get("write", 7) == 7 && sane.Get("compare", 7) == 7 && sane.Get("read", 7) == 2e8);

    // A drive half as fast as thought: the time left moves there without a jump, and the bar never goes back.
    LongJob::Progress progress;
    const Clock::time_point start = Clock::now();
    progress.Begin(steps, sane, start);
    double before = progress.Look(start).left, part = 0, worst = 0, said = 0;
    CHECK(std::abs(before - 60) < 1);
    const auto look = [&](double second, double real) {
        const auto now = progress.Look(start + std::chrono::milliseconds(static_cast<long>(second * 1000)));
        CHECK(now.part >= part && now.part <= 1 && now.left >= 0 && now.done <= now.total);
        worst = std::max(worst, std::abs(now.left - before));
        before = now.left, part = now.part;
        if (second > 40) said = std::max(said, std::abs(now.left - real) / std::max(real, 10.0));
        return now;
    };
    for (int i = 1; i <= 1000; ++i) { // 60 MB/s: 100 s
        progress.Set(0, static_cast<std::uint64_t>(i) * 6'000'000, 6'000'000'000, start + std::chrono::milliseconds(i * 100));
        const auto now = look(i * 0.1, 100 - i * 0.1 + 10);
        if (i == 500) CHECK(now.speed > 55e6 && now.speed < 65e6);
    }
    for (int i = 1; i <= 100; ++i) {
        progress.Set(1, static_cast<std::uint64_t>(i) * 60'000'000, 6'000'000'000, start + std::chrono::milliseconds(100'000 + i * 100));
        (void)look(100 + i * 0.1, 10 - i * 0.1);
    }
    std::printf("time left: the largest step %.1f s in 0.1 to 0.5 s, at most %.0f %% off after 40 s\n", worst, said * 100);
    CHECK(worst < 4 && said < 0.35 && before < 5 && part > 0.99);
    progress.Learn(sane);
    CHECK(std::abs(sane.Get("write", 1) - 60e6) < 2e6 && sane.Get("compare", 1) > 5e8);
}

struct Bench {
    std::atomic<bool> hold{true};
    std::atomic<int> planned{0}, ran{0};
    LongJob::Plan plan;
    LongJob::Runner runner;
    explicit Bench(const std::string& folder, bool known = true) : runner(LongJob::Runner::Setup{folder + "/note.txt", folder + "/speeds2.txt", {}}) {
        plan.saving = 5;
        plan.steps = {{"work", 1000, 100}};
        if (known) runner.Add("work", [this](const std::string& target, const std::string&) -> std::optional<LongJob::Task> {
            if (target == "gone") return std::nullopt;
            LongJob::Task task;
            task.title = "Work";
            task.plan = [this](const std::function<bool()>&) { return ++planned, plan; };
            task.run = [this, target](LongJob::Control& control) -> LongJob::Outcome {
                ++ran;
                if (target == "throws") throw std::runtime_error("no");
                control.progress.Set(0, 400, 1000);
                control.progress.Item("a file");
                while (hold && !control.stop()) std::this_thread::sleep_for(1ms);
                return {!control.stop(), control.stop() ? "stopped" : "done"};
            };
            return task;
        });
    }
    JobStage stage() { return runner.Look().stage; }
};

static void Course(const std::string& folder) {
    const std::string note = folder + "/note.txt";
    {
        Bench b(folder);
        CHECK(b.stage() == JobStage::none && !b.runner.Ask("other", "", "") && !b.runner.Ask("work", "a\nb", ""));
        CHECK(b.runner.Ask("work", "x", "A game") && !b.runner.Ask("work", "y", ""));
        Until([&] { return b.stage() == JobStage::asking; });
        const pe::ui::LongJob asked = b.runner.Look();
        CHECK(asked.possible && !asked.partly && asked.title == "Work" && asked.name == "A game" && asked.left == 10 && asked.saving == 5);
        CHECK(!b.runner.Running() && !There(note));
        b.runner.Close(); // not now
        CHECK(b.stage() == JobStage::none && b.ran == 0);
        // Begun: nothing but Cancel ends it.
        CHECK(b.runner.Ask("work", "x", "A game"));
        Until([&] { return b.stage() == JobStage::asking; });
        b.runner.Start();
        CHECK(b.runner.Running());
        b.runner.Close();
        b.runner.Start();
        CHECK(b.runner.Running() && !b.runner.Ask("work", "y", ""));
        Until([&] { return b.runner.Look().done == 400 && There(note); });
        CHECK(b.runner.Look().item == "a file" && b.runner.Look().total == 1000);
        b.runner.Cancel();
        Until([&] { return b.stage() == JobStage::ended; });
        CHECK(!b.runner.Look().well && b.runner.Look().message == "stopped" && There(note));
        b.runner.Close();
        CHECK(b.stage() == JobStage::none && b.runner.Look().can_continue);
    }
    {   // Cancelled: at the next start in the menu, not asked.
        Bench b(folder);
        CHECK(b.stage() == JobStage::none && b.runner.Look().can_continue && b.runner.Look().name == "A game");
        b.hold = false;
        CHECK(b.runner.Continue());
        Until([&] { return b.stage() == JobStage::asking; });
        CHECK(!b.runner.Look().automatic);
        b.runner.Start();
        Until([&] { return b.stage() == JobStage::ended; });
        CHECK(b.runner.Look().well && !There(note));
        b.runner.Close();
        CHECK(!b.runner.Look().can_continue);
        // One that fails with an exception; one without room; one with nothing to do; one whose thing is gone.
        CHECK(b.runner.Ask("work", "throws", ""));
        Until([&] { return b.stage() == JobStage::asking; });
        b.runner.Start();
        Until([&] { return b.stage() == JobStage::ended; });
        CHECK(!b.runner.Look().well);
        b.runner.Close();
        const int ran = b.ran;
        b.plan.fits = LongJob::Fits::none;
        CHECK(b.runner.Ask("work", "x", ""));
        Until([&] { return b.stage() == JobStage::asking; });
        b.runner.Start();
        CHECK(!b.runner.Look().possible && b.stage() == JobStage::asking);
        b.runner.Close();
        CHECK(b.runner.Ask("work", "gone", ""));
        Until([&] { return b.stage() == JobStage::asking; });
        b.runner.Start();
        CHECK(!b.runner.Look().possible && b.stage() == JobStage::asking && b.ran == ran);
    }
    // Killed while it runs, again and again: asked at the next start.
    const auto killed = [&] {
        const pid_t child = ::fork();
        if (child == 0) {
            Bench b(folder);
            (void)b.runner.Ask("work", "x", "A game");
            for (;;) {
                if (b.stage() == JobStage::asking) b.runner.Start();
                if (b.stage() == JobStage::running && b.ran == 1) ::kill(::getpid(), SIGKILL);
                std::this_thread::sleep_for(1ms);
            }
        }
        int status = 0;
        CHECK(::waitpid(child, &status, 0) == child && WIFSIGNALED(status) && There(note));
    };
    killed();
    {
        Bench b(folder);
        CHECK(b.stage() == JobStage::interrupted && b.runner.Look().name == "A game" && !b.runner.Running() && !b.runner.Open());
        b.runner.Close(); // not now
        CHECK(b.stage() == JobStage::none && b.runner.Look().can_continue);
    }
    {
        Bench b(folder); // ... so it is asked again; the menu ends while it runs: once more
        CHECK(b.stage() == JobStage::interrupted && b.runner.Continue());
        Until([&] { return b.stage() == JobStage::asking; });
        CHECK(b.runner.Look().automatic);
        b.runner.Start();
        Until([&] { return b.ran == 1; });
        b.runner.Stop();
        CHECK(!b.runner.Ask("work", "x", "") && !b.runner.Running());
    }
    {
        Bench unknown(folder, false); // (nothing that can do it: not offered)
        CHECK(unknown.stage() == JobStage::none);
    }
    {
        Bench b(folder);
        CHECK(b.stage() == JobStage::interrupted);
        b.runner.Forget();
        CHECK(b.stage() == JobStage::none && !There(note) && !b.runner.Look().can_continue);
    }
    // A note cut short, or not one, is none.
    for (const char* text : {"", "1\nwork\nx\nA game\nrunning", "1\nwork\nx\n", "2\nwork\nx\nA\nrunning\n", "1\nwork\nx\nA\nwhat\n"}) {
        std::FILE* out = std::fopen(note.c_str(), "wb");
        std::fputs(text, out);
        std::fclose(out);
        Bench b(folder);
        CHECK(b.stage() == JobStage::none && !b.runner.Look().can_continue);
    }
    ::unlink(note.c_str());
    std::puts("a job asked, begun, cancelled, killed, ended by the menu; and what the next start offers");
}

int main(int count, char** arguments) {
    CHECK(count == 2);
    (void)::mkdir(arguments[1], 0777);
    Gates();
    Times(arguments[1]);
    Course(arguments[1]);
    std::puts("long_job PASS");
    return 0;
}
