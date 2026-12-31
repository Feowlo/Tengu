// SPDX-License-Identifier: GPL-3.0-or-later
// The clash check (clashes.h) on a thread of its own: asked with a game's mods, it answers later.
#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "clashes.h"

namespace Eden::Clashes {

class Worker {
public:
    struct State {
        std::uint64_t title = 0;
        bool checked = false, busy = false; // checked: found is of this title's mods as last asked
        std::vector<Clash> found;
    };

    ~Worker() {
        {
            const std::lock_guard lock(lock_);
            quit_ = true;
            checker_.stop = true;
        }
        changed_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    // The same question again within a few seconds is not looked at anew.
    void Ask(std::uint64_t title, std::vector<Input> inputs) {
        std::string question = std::to_string(title);
        for (const Input& input : inputs) {
            question += '\n' + input.mod + '\t' + input.folder + (input.on ? "+" : "-") + (input.run_cheats ? "" : "x");
            for (const auto& [name, on] : input.cheats) question += (on ? '+' : '-') + name;
        }
        const std::lock_guard lock(lock_);
        const bool same = question == question_;
        if (same && (next_ || running_ || std::chrono::steady_clock::now() - done_ < std::chrono::seconds(5))) return;
        if (state_.title != title) state_ = {title, false, false, {}};
        // Another question about the game: what was found belongs to the one before.
        if (!same) state_.checked = false;
        state_.busy = true;
        question_ = std::move(question);
        next_ = {title, std::move(inputs)};
        ++revision_;
        if (!thread_.joinable()) thread_ = std::thread([this] { Run(); });
        changed_.notify_all();
    }
    State Get() const {
        const std::lock_guard lock(lock_);
        return state_;
    }
    unsigned Revision() const {
        const std::lock_guard lock(lock_);
        return revision_;
    }

private:
    void Run() {
        std::unique_lock lock(lock_);
        while (true) {
            changed_.wait(lock, [this] { return quit_ || next_; });
            if (quit_) return;
            auto [title, inputs] = std::move(*next_);
            next_.reset();
            running_ = true;
            lock.unlock();
            std::vector<Clash> found;
            bool failed = false;
            try {
                found = checker_.Check(inputs);
            } catch (const std::exception&) {
                failed = true; // (a mod being removed meanwhile; nothing is said)
            }
            lock.lock();
            running_ = false;
            done_ = std::chrono::steady_clock::now();
            if (quit_) return;
            if (next_) continue; // asked anew meanwhile
            state_ = {title, !failed, false, std::move(found)};
            ++revision_;
        }
    }

    mutable std::mutex lock_;
    std::condition_variable changed_;
    std::thread thread_;
    Checker checker_; // the worker's alone, but for stop
    std::optional<std::pair<std::uint64_t, std::vector<Input>>> next_;
    std::string question_;
    State state_;
    unsigned revision_ = 0;
    bool running_ = false, quit_ = false;
    std::chrono::steady_clock::time_point done_{};
};

} // namespace Eden::Clashes
