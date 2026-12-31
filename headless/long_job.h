// SPDX-License-Identifier: GPL-3.0-or-later
// A long job of the menu's (mods compressed, a game made smaller): planned, asked, done under a screen that leaves
// nothing else to do, and offered again when it was interrupted. What the job is comes from its Task, made by whoever
// added its kind (Runner::Add) from a short text, the target, so that it can be made anew at the next start.
//
//   Ask -> planning -> asking -> Start -> running -> ended -> Close
//                         |                  |
//                       Close             Cancel; the app ends: `interrupted` at its next start
//
// Everything runs on one thread of its own; Look only reads. The screen is pe/ui/job.cpp.
#pragma once
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "eglantineps5/pe/ui/job_data.hpp"
#include "space_gate.h"

namespace Eden::LongJob {

using pe::ui::JobStage;

// ---- how fast this console did it before ----

// Kept in a small file: "<what>\t<bytes a second>". A speed counts as measured after some time and bytes only.
class Speeds {
public:
    explicit Speeds(std::string file) : file_(std::move(file)) {
        std::FILE* in = file_.empty() ? nullptr : std::fopen(file_.c_str(), "rb");
        if (!in) return;
        char line[256], name[64];
        double rate = 0;
        while (std::fgets(line, sizeof(line), in))
            if (std::sscanf(line, "%63[^\t]\t%lf", name, &rate) == 2 && Sane(rate)) known_[name] = rate;
        std::fclose(in);
    }
    double Get(const std::string& what, double otherwise) const {
        const auto found = known_.find(what);
        return found == known_.end() ? otherwise : found->second;
    }
    void Learn(const std::string& what, std::uint64_t bytes, double seconds) {
        if (bytes < 50'000'000 || seconds < 3 || !Sane(static_cast<double>(bytes) / seconds)) return;
        const double rate = static_cast<double>(bytes) / seconds;
        const auto [at, fresh] = known_.try_emplace(what, rate);
        if (!fresh) at->second = at->second * 0.4 + rate * 0.6;
        Save();
    }

private:
    static bool Sane(double rate) { return rate > 1e5 && rate < 2e10; }
    void Save() const {
        if (file_.empty()) return;
        const std::string staged = file_ + ".new";
        std::FILE* out = std::fopen(staged.c_str(), "wb");
        if (!out) return;
        bool well = true;
        for (const auto& [name, rate] : known_) well = std::fprintf(out, "%s\t%.0f\n", name.c_str(), rate) > 0 && well;
        if (std::fclose(out) == 0 && well) (void)std::rename(staged.c_str(), file_.c_str());
    }
    std::string file_;
    std::map<std::string, double> known_;
};

// ---- how far it is ----

struct Step {
    std::string speed;       // what it is called among the speeds
    std::uint64_t bytes = 0; // to be read or written in it
    double rate = 0;         // bytes a second, when none was measured yet
};
inline double Seconds(const std::vector<Step>& steps, const Speeds& speeds) {
    double seconds = 0;
    for (const Step& step : steps) seconds += static_cast<double>(step.bytes) / speeds.Get(step.speed, step.rate);
    return seconds;
}

// The steps come one after the other. Safe from several threads.
class Progress {
public:
    using Clock = std::chrono::steady_clock;
    struct Now {
        std::uint64_t done = 0, total = 0;
        double part = 0;  // 0..1, by the time it takes; never goes back
        double speed = 0; // bytes a second, of late
        double left = 0;  // seconds: smoothed
        std::string item;
    };
    void Begin(const std::vector<Step>& steps, const Speeds& speeds, Clock::time_point now = Clock::now()) {
        const std::lock_guard lock(lock_);
        parts_.clear();
        for (const Step& step : steps) parts_.push_back({step.speed, step.bytes, 0, speeds.Get(step.speed, step.rate), 0});
        at_ = 0;
        since_ = looked_ = now;
        shown_ = -1;
        part_ = speed_ = 0;
        before_ = 0;
        item_.clear();
    }
    // How much of a step is done, and how much it is, when that is known better now.
    void Set(std::size_t step, std::uint64_t done, std::uint64_t total, Clock::time_point now = Clock::now()) {
        const std::lock_guard lock(lock_);
        if (step >= parts_.size()) return;
        if (step != at_) {
            Pass(now);
            at_ = step;
        }
        parts_[step].bytes = total;
        parts_[step].done = std::max(parts_[step].done, std::min(done, total));
    }
    void Item(const std::string& name) {
        const std::lock_guard lock(lock_);
        item_ = name;
    }
    Now Look(Clock::time_point now = Clock::now()) {
        const std::lock_guard lock(lock_);
        Now out;
        if (parts_.empty()) return out;
        Pass(now);
        double left = 0, all = 0, over = 0;
        for (std::size_t i = 0; i < parts_.size(); ++i) {
            const Part& part = parts_[i];
            const std::uint64_t done = i < at_ ? part.bytes : part.done; // (a step left behind is over)
            out.done += done;
            out.total += part.bytes;
            all += static_cast<double>(part.bytes) / part.rate;
            over += static_cast<double>(done) / part.rate;
            // What it was measured at before counts less the longer this one runs.
            const double real = part.seconds > 0 ? static_cast<double>(part.done) / part.seconds : 0;
            const double trust = std::min(1.0, part.seconds / 20);
            left += static_cast<double>(part.bytes - done) / std::max(1e4, real * trust + part.rate * (1 - trust));
        }
        const double passed = std::chrono::duration<double>(now - looked_).count();
        if (passed >= 0.5 || shown_ < 0) {
            const double most = std::max(passed, 0.001);
            if (shown_ < 0) {
                shown_ = left;
            } else {
                shown_ = std::max(0.0, shown_ - passed);
                shown_ += (left - shown_) * (1 - std::exp(-passed / 12));
                const double fresh = static_cast<double>(out.done - std::min(out.done, before_)) / most;
                speed_ += (fresh - speed_) * (speed_ == 0 ? 1 : 1 - std::exp(-passed / 4));
            }
            before_ = out.done;
            looked_ = now;
        }
        part_ = std::max(part_, all > 0 ? std::min(1.0, over / all) : 0);
        out.part = part_;
        out.speed = speed_;
        out.left = shown_;
        out.item = item_;
        return out;
    }
    // What each step came to, for the next time.
    void Learn(Speeds& speeds) {
        const std::lock_guard lock(lock_);
        for (const Part& part : parts_) speeds.Learn(part.speed, part.done, part.seconds);
    }

private:
    struct Part {
        std::string speed;
        std::uint64_t bytes = 0, done = 0;
        double rate = 1, seconds = 0;
    };
    void Pass(Clock::time_point now) {
        parts_[at_].seconds += std::chrono::duration<double>(now - since_).count();
        since_ = now;
    }
    std::mutex lock_;
    std::vector<Part> parts_;
    std::size_t at_ = 0;
    Clock::time_point since_{}, looked_{};
    double shown_ = -1, part_ = 0, speed_ = 0;
    std::uint64_t before_ = 0;
    std::string item_;
};

// ---- the job ----

enum class Fits { all, some, none };
struct Plan {
    bool nothing = false;     // there is nothing to do: `why` is said
    std::string why;
    std::uint64_t saving = 0; // about; grows: that much more is taken
    bool grows = false;
    Fits fits = Fits::all;
    std::uint64_t needed = 0;  // free, for all of it, with the spare
    std::uint64_t missing = 0; // Fits::none: how much more has to be free
    std::vector<Step> steps;
};
// `needs`: the files, `free`: SpaceGate::Free. all: only all of them will do.
inline void Fit(Plan& plan, const std::vector<SpaceGate::Item>& needs, std::uint64_t free, bool all) {
    const SpaceGate::Course course = SpaceGate::Try(needs, free);
    plan.needed = SpaceGate::Needed(needs) + Disk::kSpareSpace;
    plan.fits = course.done == needs.size() ? Fits::all : course.done == 0 || all ? Fits::none : Fits::some;
    if (plan.fits == Fits::none) plan.missing = all ? plan.needed - Disk::kSpareSpace - std::min(free, plan.needed - Disk::kSpareSpace) : course.missing;
}

struct Outcome {
    bool well = false;
    std::string message;
};
struct Control {
    std::function<bool()> stop; // it is to end: what is under way is dropped, what is finished stays
    Progress& progress;
};
struct Task {
    std::string title; // "Compress mods"
    std::string note;  // one more thing to know before
    std::function<Plan(const std::function<bool()>& stop)> plan; // reads only
    std::function<Outcome(Control&)> run;
};
// name: what it is about, as shown. Empty: nothing of that target is left.
using Maker = std::function<std::optional<Task>(const std::string& target, const std::string& name)>;

class Runner {
public:
    struct Setup {
        std::string note;   // the file that says what is under way
        std::string speeds; // the file of the measured speeds
        std::function<void()> before; // on the job's thread, before the first: what a stopped run left is gone
    };
    explicit Runner(Setup setup) : setup_(std::move(setup)), speeds_(setup_.speeds) { ReadNote(); }
    ~Runner() { Stop(); }
    // The menu ends: so does what is under way, offered again at the next start. Before what a Task uses goes.
    void Stop() {
        {
            const std::lock_guard lock(lock_);
            quit_ = true;
        }
        wake_.notify_all();
        if (thread_) pthread_join(*thread_, nullptr);
        const std::lock_guard lock(lock_);
        thread_.reset();
        stage_ = JobStage::none;
    }
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    // Before anything is asked.
    void Add(const std::string& kind, Maker maker) { makers_[kind] = std::move(maker); }

    // Plans it; the menu shows the question. automatic: begun without asking (a test's). False: one is there already.
    bool Ask(const std::string& kind, const std::string& target, const std::string& name, bool automatic = false) {
        const std::lock_guard lock(lock_);
        if (quit_ || (stage_ != JobStage::none && stage_ != JobStage::interrupted) || !makers_.contains(kind) ||
            (kind + target + name).find('\n') != std::string::npos || !Thread())
            return false;
        // (One that was interrupted stays offered in the menu until another begins.)
        offered_ = true;
        kind_ = kind;
        target_ = target;
        name_ = name;
        automatic_ = automatic;
        title_.clear();
        note_.clear();
        plan_ = {};
        stage_ = JobStage::planning;
        stop_ = false;
        ++number_;
        wake_.notify_all();
        return true;
    }
    void Start() {
        const std::lock_guard lock(lock_);
        if (stage_ != JobStage::asking || plan_.nothing || plan_.fits == Fits::none) return;
        stage_ = JobStage::running;
        progress_.Begin(plan_.steps, speeds_);
        wake_.notify_all();
    }
    void Cancel() { stop_ = true; }
    // The question or the end was seen. (While it is planned: no longer wanted.)
    void Close() {
        const std::lock_guard lock(lock_);
        if (stage_ == JobStage::running) return;
        if (stage_ == JobStage::planning) stop_ = true;
        if (stage_ == JobStage::interrupted) offered_ = true; // not now: again at the next start
        stage_ = JobStage::none;
    }
    // The one that was interrupted.
    bool Continue() {
        std::string kind, target, name;
        {
            const std::lock_guard lock(lock_);
            if (!kept_) return false;
            kind = kept_->kind, target = kept_->target, name = kept_->name;
            offered_ = true;
        }
        return Ask(kind, target, name, stage_ == JobStage::interrupted);
    }
    void Forget() {
        const std::lock_guard lock(lock_);
        kept_.reset();
        (void)::unlink(setup_.note.c_str());
        if (stage_ == JobStage::interrupted) stage_ = JobStage::none;
    }
    bool Running() const { return stage_ == JobStage::running; }
    // Something of it is on the screen or about to be.
    bool Open() const { return stage_ != JobStage::none && stage_ != JobStage::interrupted; }

    pe::ui::LongJob Look() {
        const std::lock_guard lock(lock_);
        pe::ui::LongJob out;
        if (stage_ == JobStage::none && kept_ && kept_->interrupted && !offered_ && makers_.contains(kept_->kind)) stage_ = JobStage::interrupted;
        out.stage = stage_;
        out.number = number_;
        out.can_continue = kept_.has_value() && !Open();
        if (stage_ == JobStage::interrupted || (stage_ == JobStage::none && kept_)) {
            out.name = kept_->name;
            return out;
        }
        if (stage_ == JobStage::none) return out;
        out.title = title_;
        out.name = name_;
        out.note = note_;
        out.automatic = automatic_;
        out.saving = plan_.saving;
        out.grows = plan_.grows;
        out.needed = plan_.needed;
        out.missing = plan_.missing;
        out.possible = !plan_.nothing && plan_.fits != Fits::none;
        out.partly = plan_.fits == Fits::some;
        out.message = plan_.nothing ? plan_.why : message_;
        out.well = well_;
        if (stage_ == JobStage::asking) out.left = seconds_;
        if (stage_ == JobStage::running) {
            const Progress::Now now = progress_.Look();
            out.item = now.item;
            out.done = now.done;
            out.total = now.total;
            out.part = now.part;
            out.speed = now.speed;
            out.left = now.left;
            out.stopping = stop_;
        }
        return out;
    }

private:
    struct Kept {
        std::string kind, target, name;
        bool interrupted = false; // else the player ended it
    };
    void ReadNote() {
        std::FILE* in = setup_.note.empty() ? nullptr : std::fopen(setup_.note.c_str(), "rb");
        if (!in) return;
        std::vector<std::string> lines(1);
        for (int c; (c = std::fgetc(in)) != EOF && lines.size() < 7 && lines.back().size() < 65536;)
            if (c == '\n') lines.emplace_back();
            else lines.back().push_back(static_cast<char>(c));
        std::fclose(in);
        // (Whole only with its last line.)
        if (lines.size() == 6 && lines[0] == "1" && (lines[4] == "running" || lines[4] == "cancelled"))
            kept_ = {lines[1], lines[2], lines[3], lines[4] == "running"};
    }
    // On the disk before the job begins.
    void WriteNote(const char* state) {
        if (setup_.note.empty()) return;
        const std::string staged = setup_.note + ".new";
        std::FILE* out = std::fopen(staged.c_str(), "wb");
        if (!out) return;
        const bool wrote = std::fprintf(out, "1\n%s\n%s\n%s\n%s\n", kind_.c_str(), target_.c_str(), name_.c_str(), state) > 0 &&
                           std::fflush(out) == 0 && ::fsync(fileno(out)) == 0;
        if (std::fclose(out) == 0 && wrote) (void)std::rename(staged.c_str(), setup_.note.c_str());
    }
    bool Thread() {
        if (thread_) return true;
        pthread_attr_t attributes;
        pthread_t thread{};
        if (pthread_attr_init(&attributes) != 0) return false;
        const bool made = pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
                          pthread_create(&thread, &attributes, [](void* self) -> void* {
                              static_cast<Runner*>(self)->Run();
                              return nullptr;
                          }, this) == 0;
        pthread_attr_destroy(&attributes);
        if (made) thread_ = thread;
        return made;
    }
    void Run() {
        if (setup_.before) setup_.before();
        std::unique_lock lock(lock_);
        std::optional<Task> task;
        unsigned planned = 0;
        for (;;) {
            wake_.wait(lock, [&] { return quit_ || (stage_ == JobStage::planning && planned != number_) || stage_ == JobStage::running; });
            if (quit_) return;
            const unsigned number = number_;
            if (stage_ == JobStage::planning) {
                planned = number;
                const std::string target = target_, name = name_;
                const Maker maker = makers_.at(kind_);
                lock.unlock();
                Plan plan;
                task.reset();
                try {
                    task = maker(target, name);
                    if (task) plan = task->plan([&] { return quit_ || stop_ || number_ != number; });
                    else plan.nothing = true;
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "[Tengu] job: %s\n", error.what());
                    plan.nothing = true;
                }
                lock.lock();
                if (number_ != number || stage_ != JobStage::planning) continue; // (closed meanwhile)
                if (task) title_ = task->title, note_ = task->note;
                plan_ = std::move(plan);
                seconds_ = Seconds(plan_.steps, speeds_);
                message_.clear();
                if (plan_.nothing && kept_ && kept_->kind == kind_ && kept_->target == target_) { // (it was done after all)
                    kept_.reset();
                    (void)::unlink(setup_.note.c_str());
                }
                stage_ = JobStage::asking;
                std::fprintf(stderr, "[Tengu] job: %s: saves %.1f MB, %.1f MB free needed, %s, about %.0f s\n", kind_.c_str(),
                             static_cast<double>(plan_.saving) / 1e6, static_cast<double>(plan_.needed) / 1e6,
                             plan_.nothing ? "nothing to do" : plan_.fits == Fits::all ? "all fits" : plan_.fits == Fits::some ? "some fits" : "no room", seconds_);
                continue;
            }
            // Running.
            kept_.reset();
            WriteNote("running");
            lock.unlock();
            const auto began = Progress::Clock::now();
            Outcome outcome;
            try {
                Control control{[this] { return quit_ || stop_; }, progress_};
                if (task) outcome = task->run(control);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[Tengu] job: %s\n", error.what());
            }
            const Progress::Now now = progress_.Look();
            lock.lock();
            if (quit_) return; // (the note stays: offered at the next start)
            std::fprintf(stderr, "[Tengu] job: %s: %s after %.0f s (about %.0f s were said), %.1f MB\n", kind_.c_str(),
                         stop_ ? "cancelled" : outcome.well ? "done" : "failed",
                         std::chrono::duration<double>(Progress::Clock::now() - began).count(), seconds_, static_cast<double>(now.done) / 1e6);
            progress_.Learn(speeds_);
            if (stop_ && !outcome.well) {
                WriteNote("cancelled");
                kept_ = {kind_, target_, name_, false};
            } else {
                (void)::unlink(setup_.note.c_str());
            }
            message_ = outcome.message;
            well_ = outcome.well;
            stage_ = JobStage::ended;
            task.reset();
        }
    }

    const Setup setup_;
    std::map<std::string, Maker> makers_;
    mutable std::mutex lock_;
    std::condition_variable wake_;
    std::optional<pthread_t> thread_;
    std::atomic<JobStage> stage_{JobStage::none};
    std::atomic<bool> quit_{false}, stop_{false};
    std::atomic<unsigned> number_{0};
    std::optional<Kept> kept_; // one that did not reach its end
    bool offered_ = false;     // ... and the player has answered in this start
    bool automatic_ = false, well_ = false;
    std::string kind_, target_, name_, title_, note_, message_;
    Plan plan_;
    double seconds_ = 0;
    Speeds speeds_;
    Progress progress_;
};

} // namespace Eden::LongJob
