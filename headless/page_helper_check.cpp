// Host check of the launcher's local web page (eglantineps5/art_upload.cpp) and its helper
// (page_helper/page_helper.c), run by tools/check-page-helper.sh. The app's bind is refused as the
// console refuses it; a stand-in for the console's ELF loader starts the real helper program the
// way that one does, and small HTTP clients take the phone's part.
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "eglantineps5/art_upload.h"
#include "page_helper/page_protocol.h"

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using Eden::PictureUpload;
using State = PictureUpload::State;

namespace {
std::atomic<int> refuse_bind{0}; // the errno the app's bind gets; 0: let it through
int loader = -1;
int loader_port = 0;
std::atomic<pid_t> helper{0};
std::string helper_path;

sockaddr_in At(const char* host, int port) {
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(static_cast<std::uint16_t>(port));
    assert(inet_pton(AF_INET, host, &at.sin_addr) == 1);
    return at;
}
} // namespace

extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __wrap_bind(int fd, const sockaddr* address, socklen_t size) {
    if (const int error = refuse_bind) {
        errno = error;
        return -1;
    }
    return __real_bind(fd, address, size);
}

namespace {
bool ReadExactly(int fd, std::string* to, std::size_t size) {
    while (to->size() < size) {
        char buffer[4096];
        const ssize_t got = read(fd, buffer, std::min(sizeof(buffer), size - to->size()));
        if (got <= 0) return false;
        to->append(buffer, static_cast<std::size_t>(got));
    }
    return true;
}

// As the console's: one ELF up to the end of its section table, then the program gets the
// connection as its standard input, output and errors.
void Loader() {
    for (;;) {
        const int fd = accept4(loader, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) return;
        std::string elf;
        std::uint64_t sections = 0;
        std::uint16_t count = 0;
        if (ReadExactly(fd, &elf, 64)) {
            std::memcpy(&sections, elf.data() + 40, 8);
            std::memcpy(&count, elf.data() + 60, 2);
            if (ReadExactly(fd, &elf, sections + count * 64u)) {
                const std::string path = helper_path + ".sent";
                (void)unlink(path.c_str());
                const int file = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0700);
                assert(write(file, elf.data(), elf.size()) == static_cast<ssize_t>(elf.size()));
                close(file);
                const pid_t child = fork();
                if (child == 0) {
                    for (int to = 0; to < 3; ++to) dup2(fd, to);
                    for (int other = 3; other < 256; ++other) close(other); // the app is another process there
                    execl(path.c_str(), path.c_str(), nullptr);
                    _exit(127);
                }
                helper = child;
            }
        }
        close(fd);
    }
}

long Milliseconds(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

template <typename Done> bool Within(int ms, Done done) {
    const auto began = std::chrono::steady_clock::now();
    while (!done()) {
        if (Milliseconds(began) > ms) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

bool HelperGone(int ms) {
    const pid_t child = helper;
    assert(child > 0);
    const bool gone = Within(ms, [&] {
        int status = 0;
        if (waitpid(child, &status, WNOHANG) != child) return false;
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        return true;
    });
    if (gone) helper = 0;
    return gone;
}

struct Url {
    std::string host, path;
    int port = 0;
};

Url Parse(const std::string& url) {
    assert(url.starts_with("http://"));
    const std::size_t colon = url.find(':', 7), slash = url.find('/', 7);
    return {url.substr(7, colon - 7), url.substr(slash), std::atoi(url.c_str() + colon + 1)};
}

int Connect(const Url& at) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const sockaddr_in to = At(at.host.c_str(), at.port);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == 0) return fd;
    close(fd);
    return -1;
}

// One request; the whole answer. A server that stops taking the body does not stop the reading.
std::string Ask(const Url& at, const std::string& request) {
    const int fd = Connect(at);
    assert(fd >= 0);
    for (std::size_t sent = 0; sent < request.size();) {
        pollfd ready{fd, POLLIN | POLLOUT, 0};
        poll(&ready, 1, 5000);
        if (ready.revents & POLLIN) break; // answered already
        const ssize_t now = send(fd, request.data() + sent, std::min<std::size_t>(request.size() - sent, 65536), MSG_NOSIGNAL);
        if (now <= 0) break;
        sent += static_cast<std::size_t>(now);
    }
    std::string answer;
    char buffer[4096];
    for (ssize_t got; (got = recv(fd, buffer, sizeof(buffer), 0)) > 0;) answer.append(buffer, static_cast<std::size_t>(got));
    close(fd);
    return answer;
}

std::string Get(const Url& at, const std::string& path) {
    return Ask(at, "GET " + path + " HTTP/1.1\r\nHost: x\r\n\r\n");
}

std::string Post(const Url& at, const std::string& path, const std::string& body, const std::string& type = "text/plain") {
    return Ask(at, "POST " + path + " HTTP/1.1\r\nHost: x\r\nContent-Type: " + type + "\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body);
}

bool Code(const std::string& answer, int code) {
    return answer.starts_with("HTTP/1.1 " + std::to_string(code) + " ");
}

Url Opened(PictureUpload& page) {
    assert(Within(5000, [&] { return !page.Get().url.empty() || page.Get().state == State::failed; }));
    assert(page.Get().state == State::waiting);
    assert(page.LocalUrl() == page.Get().url);
    return Parse(page.Get().url);
}

std::string Contents(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 4); // the helper, one that waits a second for visitors, the log's file
    helper_path = argv[1];
    const std::string log = argv[3];
    assert(std::freopen(log.c_str(), "a", stderr) != nullptr);
    setvbuf(stderr, nullptr, _IONBF, 0);
    loader = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in at = At("127.0.0.1", 0);
    socklen_t size = sizeof(at);
    assert(__real_bind(loader, reinterpret_cast<sockaddr*>(&at), size) == 0);
    assert(getsockname(loader, reinterpret_cast<sockaddr*>(&at), &size) == 0);
    loader_port = ntohs(at.sin_port);

    const std::string key = "0123456789abcdef0123456789abcdef";
    std::string kept;
    const PictureUpload::Taker take_key = [&](const std::string& text) -> std::string {
        if (text != key) return "That does not look like an API key.";
        kept = text;
        return {};
    };
    const PictureUpload::Taker take_picture = [&](const std::string& bytes) -> std::string {
        kept = bytes;
        return {};
    };
    const auto failed = [](PictureUpload& page, const char* says) {
        assert(Within(5000, [&] { return page.Get().state == State::failed; }));
        assert(page.Get().url.empty() && page.LocalUrl().empty());
        if (page.Get().message.find(says) == std::string::npos) {
            std::printf("said: %s\n", page.Get().message.c_str());
            assert(false);
        }
    };

    // The app may listen itself (a console that lets it): no helper.
    {
        PictureUpload page;
        assert(page.StartKey(take_key));
        const Url url = Opened(page);
        assert(Code(Get(url, url.path), 200) && Code(Post(url, url.path + "/key", key), 200));
        assert(page.Get().state == State::done && kept == key && helper == 0);
    }
    // Every port in use is said as such, and only then.
    {
        refuse_bind = EADDRINUSE;
        PictureUpload page;
        page.StartKey(take_key);
        failed(page, "no port is free");
    }
    refuse_bind = EACCES;
    // No helper in the package; no loader.
    {
        PictureUpload page;
        page.SetHelper(helper_path + ".none", loader_port);
        page.StartKey(take_key);
        failed(page, "missing from the app's folder");
        page.SetHelper(helper_path, loader_port); // bound, does not listen yet: refused
        page.StartKey(take_key);
        failed(page, "ELF loader");
        assert(page.Get().message.find("Type it") != std::string::npos);
    }
    assert(listen(loader, 4) == 0);
    std::thread(Loader).detach();

    PictureUpload page;
    page.SetHelper(helper_path, loader_port);
    // The key's page.
    {
        kept.clear();
        assert(page.StartKey(take_key));
        const Url url = Opened(page);
        const int ahead = Connect(url); // a connection a browser opened ahead: it says nothing
        const std::string shown = Get(url, url.path);
        close(ahead);
        assert(Code(shown, 200) && shown.find("Paste your key here") != std::string::npos &&
               shown.ends_with("</html>"));
        assert(Code(Get(url, "/"), 404) && Code(Get(url, "/favicon.ico"), 404));
        assert(Code(Post(url, "/00000000000000000000000000000000/key", key), 404));
        assert(Code(Post(url, url.path + "/picture", key), 404)); // one purpose at a time
        assert(Code(Post(url, url.path + "/key", "not a key"), 422) && kept.empty());
        assert(Code(Post(url, url.path + "/key", std::string(2000, 'a')), 413) && kept.empty());
        assert(Code(Ask(url, std::string(40000, 'x')), 431));
        assert(Code(Ask(url, "\x01\x02\r\n\r\n"), 404));
        assert(page.Get().state == State::waiting);
        assert(Code(Post(url, url.path + "/key", "  " + key + "\n"), 200) && kept == key);
        assert(page.Get().state == State::done);
        assert(HelperGone(2000) && Connect(url) < 0);
        page.Stop();
    }
    // A second opening, for a picture: another address, another helper.
    {
        kept.clear();
        assert(page.Start("A \"game\" <1>", "card", take_picture));
        const Url url = Opened(page);
        const std::string shown = Get(url, url.path);
        assert(Code(shown, 200) && shown.find("A &quot;game&quot; &lt;1&gt;") != std::string::npos);
        // Refused by its size alone, and the answer arrives although it was still being sent.
        const std::string large(static_cast<std::size_t>(PictureUpload::kMaxBytes) + 1, 'p');
        assert(Code(Post(url, url.path + "/picture", large, "image/png"), 413) && kept.empty());
        assert(Code(Post(url, url.path + "/picture", "GIF89a", "image/gif"), 415) && kept.empty());
        std::string picture(7'654'321, '\0');
        std::uint32_t random = 1;
        for (char& byte : picture) byte = static_cast<char>((random = random * 1664525u + 1013904223u) >> 24);
        assert(Code(Post(url, url.path + "/picture", picture, "image/png"), 200) && kept == picture);
        assert(HelperGone(2000) && Connect(url) < 0);
    }
    // Closed with a browser in the middle of sending: at once.
    {
        page.StartKey(take_key);
        const Url url = Opened(page);
        const int fd = Connect(url);
        const std::string half = "POST " + url.path + "/key HTTP/1.1\r\nContent-Length: 32\r\n\r\nabc";
        assert(send(fd, half.data(), half.size(), 0) == static_cast<ssize_t>(half.size()));
        assert(Within(2000, [&] { return page.Get().state == State::receiving; }));
        const auto began = std::chrono::steady_clock::now();
        page.Stop();
        assert(Milliseconds(began) < 1000 && HelperGone(2000) && Connect(url) < 0);
        close(fd);
        assert(page.Get().state == State::off);
    }
    // Opened and closed before it was ready.
    {
        page.StartKey(take_key);
        page.Stop();
        if (Within(500, [] { return helper != 0; })) assert(HelperGone(2000));
    }
    // The first ports are another app's.
    {
        const int taken = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        const int on = 1; // the visitors of the page before
        assert(setsockopt(taken, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0);
        const sockaddr_in first = At("0.0.0.0", 47815);
        assert(__real_bind(taken, reinterpret_cast<const sockaddr*>(&first), sizeof(first)) == 0 && listen(taken, 1) == 0);
        page.StartKey(take_key);
        const Url url = Opened(page);
        assert(url.port == 47816 && Code(Get(url, url.path), 200));
        page.Stop();
        assert(HelperGone(2000));
        close(taken);
    }
    // The helper dies: the screen says so, and can open again.
    {
        page.StartKey(take_key);
        (void)Opened(page);
        const pid_t child = helper;
        kill(child, SIGKILL);
        waitpid(child, nullptr, 0);
        failed(page, "helper stopped");
        helper = 0;
        page.StartKey(take_key);
        const Url url = Opened(page);
        assert(Code(Get(url, url.path), 200));
        page.Stop();
        assert(HelperGone(2000));
    }
    // The app's side, spoken by hand: it dies, or says what it must not.
    const auto by_hand = [&](bool hello) {
        const std::string elf = Contents(helper_path);
        const int fd = Connect({"127.0.0.1", "", loader_port});
        std::string all = elf;
        if (hello) {
            unsigned char frame[PAGE_FRAME_HEADER + PAGE_HELLO_SIZE] = {};
            page_pack(frame, PAGE_HELLO, PAGE_HELLO_SIZE);
            std::memcpy(frame + 8, PAGE_HELLO_MAGIC, 8);
            page_put(frame + 16, 47815, 2);
            page_put(frame + 18, 8, 2);
            all.append(reinterpret_cast<const char*>(frame), sizeof(frame));
        }
        for (std::size_t sent = 0; sent < all.size();) sent += static_cast<std::size_t>(send(fd, all.data() + sent, all.size() - sent, 0));
        if (hello) {
            std::string answer;
            assert(ReadExactly(fd, &answer, 10) && answer[0] == PAGE_LISTENING);
        }
        assert(Within(2000, [] { return helper != 0; }));
        return fd;
    };
    {
        close(by_hand(true));
        assert(HelperGone(2000));
        close(by_hand(false));
        assert(HelperGone(2000));
        int fd = by_hand(true);
        assert(send(fd, "C\0\0\0\0\0\0\0", 8, 0) == 8); // nobody is there to be closed
        assert(HelperGone(2000));
        close(fd);
        fd = by_hand(true);
        const Url url{"127.0.0.1", "/", 47815};
        const int visitor = Connect(url);
        assert(send(visitor, "GET", 3, 0) == 3);
        std::string frames;
        assert(ReadExactly(fd, &frames, 12 + 11) && frames[0] == PAGE_OPEN && frames.substr(12, 1) == "D");
        assert(send(fd, "D\0\0\0\xff\xff\xff\xff", 8, 0) == 8); // more than a frame holds
        assert(HelperGone(2000));
        close(visitor);
        close(fd);
    }
    // Nobody comes: it closes by itself.
    {
        page.SetHelper(argv[2], loader_port);
        page.StartKey(take_key);
        const Url url = Opened(page);
        failed(page, "Nobody opened the page");
        assert(HelperGone(2000) && Connect(url) < 0);
    }
    // The key is in no line of either log; the reasons are.
    std::fflush(stderr);
    const std::string said = Contents(log);
    assert(said.find(key) == std::string::npos && said.find("not a key") == std::string::npos);
    assert(said.find("port 47815: bind failed, errno 13") != std::string::npos);
    assert(said.find("[eglantine-page] listening on port 47815") != std::string::npos);
    std::puts("The launcher's page and its helper PASS");
    return 0;
}
