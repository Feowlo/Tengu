// The app's side of the page helper's other errand (page_helper/page_protocol.h, PAGE_ART): the
// helper is sent to the console's ELF loader, which starts it outside the sandbox, and copies the
// staged home screen pictures into /user (home_art.h). No wait in here is without a limit, and the
// launcher closing ends any of them within a tenth of a second.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "page_helper/page_protocol.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace Eden::HomeArt {

// One file in one place, as the helper says it: errno (0: written), the copy's size and time.
struct Copy {
    std::string path;
    int error = 0;
    std::uint32_t size = 0, mtime = 0;
};

struct Answer {
    // no_loader: the helper never started. failed: it may have, and did not finish.
    enum class Status { done, no_loader, failed, stopped };
    Status status = Status::failed;
    std::string why; // for the log, when not done
    std::vector<Copy> copies;
};

// One errand: `request` in a frame of its `type`, then what the helper says, frame by frame, to `said`: 0 to go on, 1 when
// that was the last one, -1 for one that does not belong there.
using Said = std::function<int(char type, const unsigned char* payload, std::uint32_t length, Answer& answer)>;
inline Answer Errand(const std::string& program, int port, char errand, const std::string& request,
                     const std::function<bool()>& stopping, const Said& said) {
    using Clock = std::chrono::steady_clock;
    constexpr int kConnectMs = 3000, kSendMs = 5000, kStartMs = 10000, kAllMs = 30000;
    Answer answer;
    const auto end = [&](Answer::Status status, std::string why) {
        answer.status = status;
        answer.why = std::move(why);
        return answer;
    };
    const auto number = [](int error) { return " (errno " + std::to_string(error) + ": " + std::strerror(error) + ")"; };

    std::string elf;
    errno = 0;
    if (std::FILE* file = std::fopen(program.c_str(), "rb")) {
        char chunk[16384];
        for (std::size_t got; (got = std::fread(chunk, 1, sizeof(chunk), file)) > 0 && elf.size() < (4u << 20);)
            elf.append(chunk, got);
        std::fclose(file);
    }
    if (elf.empty()) return end(Answer::Status::no_loader, "the helper program could not be read: " + program + number(errno));

    struct Socket {
        int fd;
        ~Socket() {
            if (fd >= 0) ::close(fd);
        }
    } connection{::socket(AF_INET, SOCK_STREAM, 0)};
    const int fd = connection.fd;
    if (fd < 0) return end(Answer::Status::no_loader, "no socket" + number(errno));
#ifdef SO_NOSIGPIPE
    const int on = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    (void)::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);

    // Until `events` or `deadline`: 1 ready, 0 too late, -1 the launcher is closing.
    const auto wait = [&](short events, Clock::time_point deadline) {
        for (;;) {
            if (stopping && stopping()) return -1;
            pollfd ready{fd, events, 0};
            const int got = ::poll(&ready, 1, 100);
            if (got > 0) return 1;
            if ((got < 0 && errno != EINTR) || Clock::now() >= deadline) return 0;
        }
    };
    const auto in = [](int ms) { return Clock::now() + std::chrono::milliseconds(ms); };
    const std::string closing = "the launcher is closing";

    sockaddr_in loader{};
    loader.sin_family = AF_INET;
    loader.sin_port = htons(static_cast<std::uint16_t>(port));
    loader.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const std::string no_loader = "no ELF loader on port " + std::to_string(port);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&loader), sizeof(loader)) != 0) {
        if (errno != EINPROGRESS) return end(Answer::Status::no_loader, no_loader + number(errno));
        const int ready = wait(POLLOUT, in(kConnectMs));
        if (ready < 0) return end(Answer::Status::stopped, closing);
        int error = ETIMEDOUT;
        socklen_t size = sizeof(error);
        if (ready > 0) (void)::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size);
        if (error != 0) return end(Answer::Status::no_loader, no_loader + number(error));
    }

    // The program (the loader reads it to the end of its section table), then the request.
    unsigned char header[PAGE_FRAME_HEADER];
    page_pack(header, errand, static_cast<std::uint32_t>(request.size()));
    const std::string out = elf + std::string(reinterpret_cast<const char*>(header), sizeof(header)) + request;
    const auto sent_by = in(kSendMs);
    for (std::size_t at = 0; at < out.size();) {
        const int ready = wait(POLLOUT, sent_by);
        if (ready < 0) return end(Answer::Status::stopped, closing);
#ifdef MSG_NOSIGNAL
        const ssize_t count = ready ? ::send(fd, out.data() + at, out.size() - at, MSG_NOSIGNAL) : -1;
#else
        const ssize_t count = ready ? ::send(fd, out.data() + at, out.size() - at, 0) : -1;
#endif
        if (count <= 0) return end(Answer::Status::no_loader, "the ELF loader did not take the helper" + number(errno));
        at += static_cast<std::size_t>(count);
    }

    const auto all_by = in(kAllMs);
    bool heard = false; // a frame has come: the helper is running
    const auto take = [&](void* data, std::size_t size) {
        char* to = static_cast<char*>(data);
        const auto by = heard ? all_by : in(kStartMs);
        while (size > 0) {
            const int ready = wait(POLLIN, by);
            if (ready <= 0) return ready;
            const ssize_t count = ::recv(fd, to, size, 0);
            if (count <= 0) return 0;
            to += count;
            size -= static_cast<std::size_t>(count);
        }
        return 1;
    };
    for (;;) {
        char type = 0;
        std::uint32_t length = 0;
        unsigned char payload[PAGE_FRAME_MAX];
        int got = take(header, sizeof(header));
        bool frame = got > 0 && page_unpack(header, &type, &length) && length <= sizeof(payload);
        if (frame) {
            got = take(payload, length);
            frame = got > 0;
        }
        if (got < 0) return end(Answer::Status::stopped, closing);
        const int last = frame && type != PAGE_FAILED ? said(type, payload, length, answer) : -1;
        if (last >= 0) {
            heard = true;
            if (last > 0) return end(Answer::Status::done, {});
        } else if (frame && type == PAGE_FAILED && length == 4) {
            return end(Answer::Status::failed, "the helper refused" + number(static_cast<int>(page_get(payload, 4))));
        } else {
            // Not a word from it: the loader did not start it.
            return heard ? end(Answer::Status::failed, "the helper did not finish")
                         : end(Answer::Status::no_loader, "the helper did not answer");
        }
    }
}

inline Answer AskHelper(const std::string& program, int port, const std::string& staging,
                        const std::function<bool()>& stopping) {
    return Errand(program, port, PAGE_ART, std::string(PAGE_ART_MAGIC, PAGE_ART_MAGIC_SIZE) + staging, stopping,
                  [](char type, const unsigned char* payload, std::uint32_t length, Answer& answer) {
        if (type == PAGE_WRITTEN && length > PAGE_ART_WRITTEN_HEAD && length <= 1024 && answer.copies.size() < 32) {
            answer.copies.push_back({std::string(reinterpret_cast<const char*>(payload) + PAGE_ART_WRITTEN_HEAD,
                                                 length - PAGE_ART_WRITTEN_HEAD),
                                     static_cast<int>(page_get(payload, 4)), page_get(payload + 4, 4),
                                     page_get(payload + 8, 4)});
            return 0;
        }
        return type == PAGE_ART_DONE && length == 8 && page_get(payload, 4) == answer.copies.size() ? 1 : -1;
    });
}

// The console's interface sounds as they stand in its file (page_protocol.h, PAGE_SOUNDS), into `data`.
inline Answer ReadSounds(const std::string& program, int port, std::string& data, const std::function<bool()>& stopping) {
    return Errand(program, port, PAGE_SOUNDS, std::string(PAGE_SOUNDS_MAGIC, PAGE_SOUNDS_MAGIC_SIZE), stopping,
                  [&data](char type, const unsigned char* payload, std::uint32_t length, Answer&) {
        if (type == PAGE_DATA && data.size() + length <= PAGE_SOUNDS_MAX) {
            data.append(reinterpret_cast<const char*>(payload), length);
            return 0;
        }
        return type == PAGE_END && length == 0 && !data.empty() ? 1 : -1;
    });
}

} // namespace Eden::HomeArt
