// EglantinePS5 - A file that is behind a web page, downloaded to this console: with the player's own
// steps in the PS5's browser, or straight from a public Mega link.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// It knows nothing of mods: the caller gives a page and what it expects, and gets a file. The course:
//
//   Start      opening    the page itself is asked first: when it is the file, no browser opens
//              waiting    the browser is open; the player does what the page asks for
//              returning  the browser closes, the launcher comes to the front
//              found      the files there are (host, name, size): the caller shows them, always,
//                         also a single one, and calls Choose or Cancel
//   Choose     downloading, then finished: Status::file is the whole file. Done() when it was used.
//              paused     Pause(), or the connection went: Choose goes on, in this session; later,
//                         Start with the same page and Choose go on where it stopped
//   failed     Status::reason says what to offer next (another source, the code for a phone)
//   cancelled  Cancel(), and everything of it is gone
//
// The browser is watched by a small helper (../browser_download/helper.c), which runs only from
// Start to the result. It needs the console's ELF loader; Mega and plain links do not. While the
// browser is open the launcher keeps running behind it. Addresses are never logged or saved.
#pragma once

#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../browser_download/jobs.h"
#include "../browser_download/mega.h"

namespace Eden {

class BrowserDownload {
public:
    enum class State : std::uint8_t { idle, opening, waiting, returning, found, downloading, paused, finished, failed, cancelled };
    enum class Reason : std::uint8_t {
        none,
        bad_page,      // no https page on the internet, or a Mega link without its key
        no_loader,     // the console's ELF loader does not answer
        not_opened,    // the browser did not open, or cannot be read
        nothing,       // the player came back, or everything was looked at, and there was no file
        timed_out,
        built_in_page, // the page makes the file itself (blob:), there is no address
        needs_browser, // the host gives the file only to the browser: its sign-in, cookies, or a form
        gone,          // the file is not there any more, or the link ran out
        limit,         // Mega's transfer limit; Status::wait has the seconds when it said so
        not_archive,
        too_large,
        no_space,
        damaged,
        network,
        write,
    };
    struct Candidate {
        std::string host, name;
        std::uint64_t size = 0; // 0: the host does not say
        int part = 0;           // of a file in several parts: which one; the others are needed too
        bool expected = false;  // the name asked for
        bool own_site = false;  // from the page's own site or a known file host
    };
    struct Status {
        State state = State::idle;
        Reason reason = Reason::none;
        std::string message;            // for the screen, in English; empty when there is nothing to say
        bool by_hand = false;           // the launcher could not be brought to the front: the PS button
        bool builds_file = false;       // while waiting: this page probably makes the file itself
        long wait = 0;                  // seconds
        std::vector<Candidate> found;
        std::uint64_t received = 0, size = 0;
        std::string file;               // finished
        // failed, and Choose tries again where it stopped: the part is kept until Cancel, the next
        // Start or the end. Not a pause: nothing of it outlives the app.
        bool retry = false;
    };
    struct Want {
        std::string page;
        std::string file_name;                    // when it is known
        std::string extensions = "zip,7z,rar";
        std::uint64_t max_bytes = 2ull << 30;
        std::string work_folder;                  // on the drive the file will go to
        // The address to open first in the page's place, asked for each time ("": the page itself):
        // one of ours that leads on to it.
        std::function<std::string()> first{};
        int seconds = 0;                          // to watch the browser for; 0: as long as usual
        std::string tag;                          // the caller's word, to know a paused one again
    };
    struct Setup {
        std::string helper; // browser-helper.elf
        int loader_port = 9021;
        std::function<bool(const std::string&)> open; // opens the PS5's browser
        std::function<int()> front;                   // 1: the launcher is in front, 0: not, -1: unknown
    };

    BrowserDownload() = default;
    BrowserDownload(const BrowserDownload&) = delete;
    BrowserDownload& operator=(const BrowserDownload&) = delete;
    ~BrowserDownload();

    void Configure(Setup setup);
    // Deletes what earlier downloads left in a drive's work folder; the paused ones that can go on
    // are returned (kKeepDays). Call it when the app starts; Start does it as well.
    std::vector<BrowserJobs::Job> CleanUp(const std::string& work_folder);
    bool DeletePaused(const std::string& work_folder, const std::string& id);

    // Whether this page opens the browser (the caller then shows Explain first and waits for the
    // player's press). Mega's links do not.
    static bool UsesBrowser(const std::string& page);
    static const char* Explain();

    // false while one is running.
    bool Start(const Want& want);
    bool Reopen(); // the page again, while waiting
    bool Choose(std::size_t index);
    void Pause();
    void Cancel();
    void Done();
    // The finished file was taken (moved away): back to found, for another file of the same list.
    bool Again();
    Status Get() const;

private:
    struct Source {
        std::string url;
        bool mega = false;
        Mega::File file;
        std::string etag;
    };
    struct Probed;
    class Line;

    bool Run(void (BrowserDownload::*work)());
    void Join();
    void Forget();
    void Look();
    void LookAtMega(const Mega::Link& link);
    void LookInBrowser(const std::string& host);
    void Return(Line& line, bool seen_behind);
    void Load();
    void LoadPlain(const Source& source, BrowserJobs::Job& job);
    void LoadMega(const Source& source, BrowserJobs::Job& job);
    Probed Probe(const std::string& url);
    std::string AskMega(const Mega::Link& link, const std::string& question);
    void Fail(Reason reason, const std::string& message, long wait = 0);
    void Stopped(BrowserJobs::Job& job, Reason reason, const std::string& message, long wait = 0);
    void Finish(BrowserJobs::Job& job);
    void Add(const Probed& probed);
    bool Busy() const;
    bool Roomy(std::uint64_t bytes) const;
    void Set(State state);
    bool Sleep(int ms);

    Setup setup_;
    Want want_;
    mutable std::mutex lock_;
    Status status_;
    std::vector<Source> sources_; // beside status_.found; their addresses stay in here
    std::size_t chosen_ = 0;
    std::string job_id_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> pause_{false};
    std::atomic<bool> reopen_{false};
    pthread_t thread_{};
    bool running_ = false;
};

// For Configure, on the console (browser_download_ps5.cpp).
BrowserDownload::Setup ConsoleBrowser();

} // namespace Eden
