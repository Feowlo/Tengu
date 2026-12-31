// SPDX-License-Identifier: GPL-3.0-or-later
// For host checks: the console's ELF loader, starting the real helper program for each connection as that one does, with
// the connection cut wherever the check wants it.
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

class LoaderStandIn {
public:
    static constexpr long kNever = 1l << 60;
    std::atomic<long> to_helper{kNever}, to_app{kNever}; // the connection is cut after so many bytes (the program not counted)
    std::atomic<long> passed_helper{0}, passed_app{0};   // of the last connection
    std::atomic<bool> dead{false};                       // takes connections and does nothing
    std::atomic<int> started{0};
    std::atomic<pid_t> helper{0}; // the last
    int port = 0;

    LoaderStandIn(std::string program, std::uint64_t size) : program_(std::move(program)), size_(size) {
        listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(at);
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&at), sizeof(at)) != 0 || ::listen(listener_, 16) != 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&at), &length) != 0)
            std::abort();
        port = ntohs(at.sin_port);
        thread_ = std::thread([this] { Run(); });
    }
    ~LoaderStandIn() {
        over_ = true;
        ::shutdown(listener_, SHUT_RDWR);
        thread_.join();
        for (std::thread& thread : threads_) thread.join();
        ::close(listener_);
    }
    // The helper has ended by itself, without a fault.
    bool Gone(int ms) {
        for (int i = 0; i < ms / 5; ++i) {
            if (helper == 0 && running_ == 0) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

private:
    void Run() {
        for (;;) {
            const int app = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
            if (app < 0) return;
            ++running_;
            threads_.emplace_back([this, app] {
                Serve(app);
                ::close(app);
                --running_;
            });
        }
    }
    void Serve(int app) {
        char buffer[65536];
        for (std::uint64_t left = size_; left > 0;) {
            const ssize_t got = ::read(app, buffer, left < sizeof(buffer) ? left : sizeof(buffer));
            if (got <= 0) return;
            left -= static_cast<std::uint64_t>(got);
        }
        if (dead) {
            while (!over_ && dead && ::poll(nullptr, 0, 10) == 0) {}
            return;
        }
        int pair[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) std::abort();
        const pid_t child = ::fork();
        if (child == 0) {
            for (int to = 0; to < 3; ++to) ::dup2(pair[1], to);
            ::execl(program_.c_str(), program_.c_str(), nullptr);
            ::_exit(127);
        }
        ::close(pair[1]);
        ++started;
        helper = child;
        long passed[2] = {0, 0};
        bool open_app = true;
        for (;;) {
            pollfd wait[2] = {{open_app ? app : -1, POLLIN, 0}, {pair[0], POLLIN, 0}};
            if (::poll(wait, 2, 1000) < 0) break;
            bool cut = false;
            const auto pass = [&](int from, int to, long& passed, std::atomic<long>& told, long limit) {
                const long most = std::min<long>(static_cast<long>(sizeof(buffer)), limit - passed);
                const ssize_t got = most > 0 ? ::read(from, buffer, static_cast<std::size_t>(most)) : 0;
                for (ssize_t at = 0; at < got;) {
                    const ssize_t put = ::send(to, buffer + at, static_cast<std::size_t>(got - at), MSG_NOSIGNAL);
                    if (put <= 0) return cut = true, false;
                    at += put;
                }
                if (got > 0) told = passed += got;
                cut = passed >= limit;
                return got > 0;
            };
            if (wait[1].revents && !pass(pair[0], app, passed[1], passed_app, to_app)) break;
            if (!cut && wait[0].revents && !pass(app, pair[0], passed[0], passed_helper, to_helper)) {
                if (cut) break;
                open_app = false;
                ::shutdown(pair[0], SHUT_WR);
            }
            if (cut) break;
        }
        ::close(pair[0]);
        ::shutdown(app, SHUT_RDWR);
        int status = 0;
        if (::waitpid(child, &status, 0) != child || !((WIFEXITED(status) && WEXITSTATUS(status) == 0) || (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL))) {
            std::fprintf(stderr, "FAIL the helper ended with %d\n", status);
            std::_Exit(1);
        }
        pid_t mine = child;
        helper.compare_exchange_strong(mine, 0);
    }

    const std::string program_;
    const std::uint64_t size_;
    int listener_ = -1;
    std::atomic<bool> over_{false};
    std::thread thread_;
    std::vector<std::thread> threads_;
    std::atomic<int> running_{0};
};
