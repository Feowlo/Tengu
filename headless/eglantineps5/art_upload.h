// EglantinePS5 - A picture sent to the console from a phone or a PC (Game settings > Art > Upload),
// or the SteamGridDB API key pasted there instead of typed with the controller.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// While the upload screen is open, a tiny HTTP server on the console's LAN address serves one page
// at a random one-time address (http://<console>:<port>/<token>): the game's name, the kind of
// picture, and a file field. The page sends the picture's bytes as they are (a JPEG or a PNG, at
// most kMaxBytes) to <token>/picture; the server hands them to its owner, which converts and keeps
// them. After a picture is taken, or when the screen closes (stop), the server closes. Nothing
// else is served: any other address answers 404, a second picture is refused. Everything is logged.
// The key's page (StartKey) is the same server with a paste field: the key comes in a POST body to
// <token>/key (never in an address) and is never logged. The console's own browser can open either
// page at LocalUrl(); the server runs on while the app is in the background.
//
// The console refuses to let the app listen on a port (bind: EACCES), its elevation included. The
// app tries, and otherwise sends a small helper (headless/page_helper, page-helper.elf) to the
// console's ELF loader, which listens in its place and passes bytes over the connection the app
// has to it. The page, the token, the limits and the key stay here; the helper ends, and the port
// closes, when the app closes that connection.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <pthread.h>

namespace Eden {

// Another page on the same small server (phone_file.h): it answers each request itself. Its words
// and what it was sent are not logged, and the server wipes its copies of them.
struct PageRequest {
    std::string method, path, host, origin, body;
    std::uint32_t from = 0;   // the visitor's IPv4 address, the first number highest
    std::uint64_t length = 0; // what Content-Length said; the body is only read up to MostBytes
};
struct PageReply {
    int code = 404;
    const char* reason = "Not Found";
    std::string type = "text/plain; charset=utf-8";
    std::string body;
};
class PageSite {
public:
    virtual ~PageSite() = default;
    virtual std::size_t MostBytes() const = 0;
    virtual bool Secret() const { return true; } // what it is sent is wiped from memory
    virtual PageReply Answer(const PageRequest& request) = 0; // on the server's thread, as Tick
    virtual void Tick() = 0; // several times a second
};
// Overwrites a string's memory, all it has, and empties it.
void WipeText(std::string& text);

class PageLink; // one browser's connection (art_upload.cpp)

class PictureUpload {
public:
    static constexpr std::uint64_t kMaxBytes = 20ull << 20;
    static constexpr std::uint64_t kMaxKeyBytes = 1024;
    enum class State : std::uint8_t { off, waiting, receiving, done, failed };
    struct Status {
        State state = State::off;
        std::string url;
        std::string message;
        std::uint64_t received = 0;
    };
    // Takes the picture's bytes; "" when it was kept, else why not (said to the page and the
    // screen: the page may send another).
    using Taker = std::function<std::string(const std::string& bytes)>;

    PictureUpload() = default;
    PictureUpload(const PictureUpload&) = delete;
    PictureUpload& operator=(const PictureUpload&) = delete;
    ~PictureUpload() { Stop(); }

    // The helper's program and the port of the console's ELF loader. Before Start.
    void SetHelper(const std::string& program, int loader_port) {
        helper_ = program;
        loader_port_ = loader_port;
    }

    // Serves the page for `title` and `kind` ("background", "card"). false when the console's
    // address cannot be found. The port opens on the server's own thread: Status has the page's
    // address when it did, and says why when it did not (State::failed).
    bool Start(const std::string& title, const std::string& kind, Taker taker);
    // Serves the API key's page: `taker` gets what was pasted, trimmed.
    bool StartKey(Taker taker);
    // Serves another page, whose first address is /<Token()>; it must outlive Stop.
    bool StartSite(PageSite* site);
    static std::string Token(); // 32 hex digits no one can guess
    void Stop();
    Status Get() const;
    // The page's address for a browser on this console; "" while nothing is served.
    std::string LocalUrl() const;

private:
    enum class Purpose : std::uint8_t { picture, key, site };
    bool Open(Purpose purpose, const std::string& title, const std::string& kind, Taker taker);
    void Run();
    void Published(int port);
    void Serve(int listener);
    void ServeThroughHelper();
    void Answer(PageLink& link);
    void AnswerSite(PageLink& link, std::uint32_t from);
    void Set(State state, const std::string& message);

    mutable std::mutex lock_;
    Status status_;
    std::string token_;
    std::string title_;
    std::string kind_;
    Purpose purpose_ = Purpose::picture;
    std::string address_;
    std::string helper_;
    int loader_port_ = 0;
    Taker taker_;
    PageSite* site_ = nullptr; // set before the thread starts
    std::atomic<bool> stop_{false};
    pthread_t thread_{};
    bool running_ = false; // thread_ was started and not yet joined
};

// The console's address on its network (the one a packet to the internet would leave from);
// "" when it has none.
std::string LanAddress();

} // namespace Eden
