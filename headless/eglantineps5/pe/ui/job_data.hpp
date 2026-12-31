// Tengu - What the launcher shows of a long job (headless/long_job.h, job.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>

namespace pe::ui
{

enum class JobStage : std::uint8_t
{
    none,
    planning,    // how much, how long, is there room
    asking,      // the question before it
    running,     // nothing else can be done
    ended,       // done, cancelled or failed: `message`
    interrupted, // one from before this start of the app: go on with it?
};

struct LongJob
{
    JobStage stage = JobStage::none;
    unsigned number = 0;       // another one: another number
    bool automatic = false;    // begun without asking
    bool can_continue = false; // one that did not reach its end is there: the menu offers it
    std::string title;         // "Compress mods"
    std::string name;          // the game, or its mod
    // asking
    std::string note; // one more thing to know
    bool possible = false;
    bool partly = false; // not all of it fits now
    std::uint64_t saving = 0, needed = 0, missing = 0;
    bool grows = false; // `saving` is what it takes more
    // running
    std::string item; // the file or mod it is at
    std::uint64_t done = 0, total = 0;
    double part = 0.0;  // 0..1
    double speed = 0.0; // bytes a second
    double left = 0.0;  // seconds; while asking: all of it
    bool stopping = false;
    // ended, or asking when nothing is to be done
    std::string message;
    bool well = true;
};

// The launcher's side of it (part of Services): one at a time, under a screen of their own.
class LongJobServices
{
  public:
    virtual ~LongJobServices() = default;
    virtual LongJob long_job() // cheap enough for every frame
    {
        return {};
    }
    // Looked at right before a game would start.
    virtual bool long_job_running()
    {
        return false;
    }
    virtual void start_long_job() {}
    virtual void cancel_long_job() {}
    virtual void close_long_job() {}    // its question or its end was seen; not now
    virtual void continue_long_job() {} // the one that did not reach its end
    virtual void forget_long_job() {}   // ... never
};

} // namespace pe::ui
