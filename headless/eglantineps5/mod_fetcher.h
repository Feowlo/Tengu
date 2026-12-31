// SPDX-License-Identifier: GPL-3.0-or-later
// A file from a source that is not GameBanana's own, as the mods browser asks for it: the
// console's is browser_download.h (eden_services.cpp), the host tests play their own.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Eden {

struct Fetcher {
    enum class State : std::uint8_t { idle, opening, waiting, returning, found, downloading, paused, finished, failed, cancelled };
    struct Found {
        std::string host, name;
        std::uint64_t size = 0; // 0: not said
    };
    struct Status {
        State state = State::idle;
        std::string message; // for the screen, translated; "" when there is nothing to say
        std::vector<Found> found;
        std::uint64_t received = 0;
        std::string file; // finished
        bool retry = false; // failed: Choose tries again where it stopped
    };
    struct Paused {
        std::string id, name, host;
        std::uint64_t size = 0, done = 0;
    };
    virtual ~Fetcher() = default;
    // work: the folder the download's own folder is made in (on the drive of mods/).
    virtual bool Start(const std::string& page, const std::string& work, const std::string& tag) = 0;
    virtual Status Get() = 0;
    virtual bool Choose(std::size_t index) = 0;
    virtual void Again() = 0; // the finished file was moved away: back to the list, for the next part
    virtual void Pause() = 0;
    virtual void Reopen() = 0; // the browser again, while waiting
    // What to tell before a page is opened in the browser, translated; "" when none will be.
    virtual std::string Explain(const std::string& page) = 0;
    virtual void Cancel() = 0;
    virtual void Done() = 0; // the finished file was used
    // The downloads the player paused (kept for a few days); not while one is under way.
    virtual std::vector<Paused> List(const std::string& work) = 0;
    virtual bool Delete(const std::string& work, const std::string& id) = 0;
};

// Made of browser_download.h (mod_fetcher.cpp).
std::shared_ptr<Fetcher> ConsoleFetcher();

} // namespace Eden
