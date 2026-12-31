// SPDX-License-Identifier: GPL-3.0-or-later
// Large files written fast on the console. It slows down what one process writes, the more it has written since it
// started: 72 MB/s for the first 1.8 GB or so, then 26, 10 and 2, whatever the size of the writes, the number of threads,
// O_DIRECT or room set aside before; a rest of 20 s hardly helps. A new process starts afresh, and another one writes
// 111 MB/s at the same moment. So a job's files are filled by a process of their own: the page helper
// (page_helper/file_protocol.h), sent to the ELF loader. The app makes each file and does all that comes after.
//
// Without it (no loader, refused, gone in the middle) the app writes by itself: a file under way fails, says so
// (BlockWriter::lost), and is made again.
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "disk_files.h"
#include "page_helper/file_protocol.h"

namespace Eden::Disk {

// Bytes, and the time in which at least one thread was writing.
class Meter {
public:
    class Running {
    public:
        explicit Running(Meter& meter) : meter_(meter) {
            const std::lock_guard lock(meter_.lock_);
            if (meter_.running_++ == 0) meter_.since_ = Clock::now();
        }
        ~Running() {
            const std::lock_guard lock(meter_.lock_);
            if (--meter_.running_ == 0) meter_.time_ += Clock::now() - meter_.since_;
        }
        Running(const Running&) = delete;
        Running& operator=(const Running&) = delete;

    private:
        Meter& meter_;
    };
    // Says the speed of each GB: whether it falls the longer it goes on.
    void Add(std::uint64_t bytes, const char* who) {
        bytes_ += bytes;
        const std::lock_guard lock(lock_);
        if (bytes_ < told_ + kTold) return;
        const auto time = time_ + (running_ > 0 ? Clock::now() - since_ : Clock::duration{});
        std::fprintf(stderr, "[Tengu] writing: %.1f GB by the %s, the last at %.1f MB/s\n", static_cast<double>(bytes_) / 1e9, who,
                     static_cast<double>(bytes_ - told_) / 1e6 / std::max(std::chrono::duration<double>(time - told_time_).count(), 0.001));
        told_ = bytes_;
        told_time_ = time;
    }
    std::uint64_t bytes() const { return bytes_; }
    // "812 MB in 9.1 s (89.2 MB/s)"
    std::string Text() const {
        const std::lock_guard lock(lock_);
        const double seconds = std::chrono::duration<double>(time_).count(), megabytes = static_cast<double>(bytes_) / 1e6;
        char text[96];
        std::snprintf(text, sizeof(text), "%.0f MB in %.1f s (%.1f MB/s)", megabytes, seconds, megabytes / std::max(seconds, 0.001));
        return text;
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::uint64_t kTold = 1'000'000'000;
    mutable std::mutex lock_;
    int running_ = 0;
    Clock::time_point since_{};
    Clock::duration time_{}, told_time_{};
    std::uint64_t told_ = 0;
    std::atomic<std::uint64_t> bytes_{0};
};

struct WriterSetup {
    std::string program;      // page-helper.elf; empty: the app writes by itself
    int port = PAGE_LOADER_PORT;
    std::string place, games; // the folder mod-downloads/ is in, the folder of the games
    std::function<bool()> stopping; // ends any wait
};

// One helper process and the connection to it. Safe from several threads. off: shared by all of a job's; when one is
// lost, the app writes.
class Helper {
public:
    Helper(const WriterSetup& setup, Meter& meter, std::atomic<bool>& off) : setup_(setup), by_helper(meter), off_(off) {}
    ~Helper() {
        if (started_) {
            if (!off_) {
                const std::lock_guard lock(send_);
                (void)Send({FILES_BYE, 0, 0, 0}, nullptr);
            }
            (void)::shutdown(fd_, SHUT_WR);
            // Its end is waited for, not for long: the next job's is not to be there beside it.
            char rest[256];
            for (const auto by = In(1000); Clock::now() < by;) {
                pollfd ready{fd_, POLLIN, 0};
                if (::poll(&ready, 1, 100) > 0 && ::recv(fd_, rest, sizeof(rest), 0) <= 0) break;
            }
        }
        if (fd_ >= 0) ::close(fd_);
    }
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;

    // A file the app has just made. Its number, or 0: the app has to write it.
    std::uint32_t Open(const std::string& path, std::uint64_t inode) {
        if (off_) return 0;
        std::vector<unsigned char> request(8 + path.size());
        files_put64(request.data(), inode);
        std::memcpy(request.data() + 8, path.data(), path.size());
        const std::uint32_t file = ++files_;
        const std::lock_guard lock(send_);
        return Send({FILES_OPEN_ONE, file, static_cast<std::uint32_t>(request.size()), 0}, request.data()) ? file : 0;
    }
    bool Write(std::uint32_t file, const void* data, std::size_t size, std::uint64_t place) {
        const Meter::Running running(by_helper);
        const auto* from = static_cast<const unsigned char*>(data);
        while (size > 0) {
            const std::size_t now = std::min<std::size_t>(size, FILES_DATA_MAX);
            {
                const std::lock_guard lock(send_);
                if (!Send({FILES_DATA, file, static_cast<std::uint32_t>(now), place}, from)) return false;
            }
            by_helper.Add(now, "helper");
            from += now;
            place += now;
            size -= now;
        }
        return true;
    }
    // Whether all `bytes` handed over for the file are on the disk. shut: it was the last of it.
    bool Sync(std::uint32_t file, std::uint64_t bytes, bool shut) { return AskSync(file, shut) && Answer(file, bytes); }
    bool AskSync(std::uint32_t file, bool shut) {
        const std::lock_guard lock(send_);
        return Send({static_cast<char>(shut ? FILES_SHUT : FILES_SYNC), file, 0, 0}, nullptr);
    }
    bool Answer(std::uint32_t file, std::uint64_t bytes) {
        const Meter::Running running(by_helper);
        const auto answer = Reply(file);
        return answer && ((answer->first == 0 && answer->second == bytes) || Lost("the helper could not write a file", answer->first));
    }
    // What is free where the games (else mod-downloads/) are; nothing when it cannot be told.
    std::optional<std::uint64_t> Room(bool games) {
        const std::uint32_t number = games ? FILES_ROOM_GAMES : FILES_ROOM_PLACE;
        const std::lock_guard one(room_);
        {
            const std::lock_guard lock(send_);
            if (!Send({FILES_ROOM, number, 0, 0}, nullptr)) return std::nullopt;
        }
        const auto answer = Reply(number);
        return answer && answer->first == 0 ? std::optional(answer->second) : std::nullopt;
    }
    void Drop(std::uint32_t file) {
        const std::lock_guard lock(send_);
        (void)Send({FILES_DROP, file, 0, 0}, nullptr);
    }
    // From now on the app writes.
    bool Lost(const char* why, int error) {
        if (!off_.exchange(true)) {
            if (setup_.stopping && setup_.stopping()) std::fprintf(stderr, "[Tengu] writing: stopped\n");
            else std::fprintf(stderr, "[Tengu] writing: by the app itself from now on, %s (errno %d)\n", why, error);
        }
        (void)::shutdown(fd_, SHUT_WR); // (it ends; whoever waits for it, waits no more: Wait)
        return false;
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr int kConnectMs = 3000, kStartMs = 10000, kSendMs = 60000, kAnswerMs = 180000;

    // The answer about a file: errno, and the bytes written. Whoever waits reads, for all of them.
    std::optional<std::pair<int, std::uint64_t>> Reply(std::uint32_t file) {
        const auto lost = [this](const char* why, int error) {
            (void)Lost(why, error);
            return std::nullopt;
        };
        for (;;) {
            const std::lock_guard lock(receive_);
            if (const auto found = answers_.find(file); found != answers_.end()) {
                const auto answer = found->second;
                answers_.erase(found);
                return answer;
            }
            unsigned char answer[FILES_HEADER + 4];
            files_frame frame{};
            if (!Receive(answer, sizeof(answer), kAnswerMs)) return lost("the helper is gone", errno);
            if (!files_unpack(answer, &frame) || frame.type != FILES_DONE || frame.length != 4) return lost("the helper said something unexpected", 0);
            answers_[frame.file] = {static_cast<int>(page_get(answer + FILES_HEADER, 4)), frame.place};
        }
    }
    // 1: ready, 0: too late, -1: it is to stop.
    int Wait(short events, Clock::time_point deadline) {
        for (;;) {
            if ((setup_.stopping && setup_.stopping()) || off_) return -1;
            pollfd ready{fd_, events, 0};
            const int got = ::poll(&ready, 1, 100);
            if (got > 0) return 1;
            if ((got < 0 && errno != EINTR) || Clock::now() >= deadline) return errno = ETIMEDOUT, 0;
        }
    }
    static Clock::time_point In(int ms) { return Clock::now() + std::chrono::milliseconds(ms); }
    bool SendAll(const void* data, std::size_t size) {
        const char* from = static_cast<const char*>(data);
        while (size > 0) {
            if (Wait(POLLOUT, In(kSendMs)) <= 0) return false;
#ifdef MSG_NOSIGNAL
            const ssize_t count = ::send(fd_, from, size, MSG_NOSIGNAL);
#else
            const ssize_t count = ::send(fd_, from, size, 0);
#endif
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (count <= 0) return false;
            from += count;
            size -= static_cast<std::size_t>(count);
        }
        return true;
    }
    // A frame, with send_ held.
    bool Send(files_frame frame, const unsigned char* data) {
        if (off_) return false;
        unsigned char header[FILES_HEADER];
        files_pack(header, frame);
        return (SendAll(header, sizeof(header)) && SendAll(data, frame.length)) || Lost("the helper is gone", errno);
    }
    bool Receive(unsigned char* to, std::size_t size, int ms) {
        for (const auto by = In(ms); size > 0;) {
            if (Wait(POLLIN, by) <= 0) return false;
            const ssize_t count = ::recv(fd_, to, size, 0);
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (count <= 0) return false;
            to += count;
            size -= static_cast<std::size_t>(count);
        }
        return true;
    }
    friend class Writers;
    // Empty: it is there and listens. Else why not.
    std::string Start() {
        if (setup_.program.empty()) return "no helper is set";
        const auto number = [](int error) { return " (errno " + std::to_string(error) + ")"; };
        std::string elf;
        if (std::FILE* file = std::fopen(setup_.program.c_str(), "rb")) {
            char chunk[16384];
            for (std::size_t got; (got = std::fread(chunk, 1, sizeof(chunk), file)) > 0 && elf.size() < (4u << 20);) elf.append(chunk, got);
            std::fclose(file);
        }
        if (elf.empty()) return "the helper program could not be read" + number(errno);
        std::string request(FILES_MAGIC, FILES_MAGIC_SIZE);
        request += setup_.place + '\0' + setup_.games + '\0';
        if (request.size() > PAGE_FRAME_MAX) return "its folders are too long to tell";
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return "no socket" + number(errno);
        const int on = 1;
#ifdef SO_NOSIGPIPE
        (void)::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        (void)on;
        const int buffer = files_buffer(fd_, SO_SNDBUF);
        (void)::fcntl(fd_, F_SETFL, ::fcntl(fd_, F_GETFL) | O_NONBLOCK);
        sockaddr_in loader{};
        loader.sin_family = AF_INET;
        loader.sin_port = htons(static_cast<std::uint16_t>(setup_.port));
        loader.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int error = 0;
        if (::connect(fd_, reinterpret_cast<const sockaddr*>(&loader), sizeof(loader)) != 0) {
            error = errno;
            if (error == EINPROGRESS) {
                error = ETIMEDOUT;
                socklen_t length = sizeof(error);
                if (Wait(POLLOUT, In(kConnectMs)) > 0) (void)::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &length);
            }
        }
        if (error != 0) return "no ELF loader on port " + std::to_string(setup_.port) + number(error);
        // The program (the loader reads it to the end of its section table), then the request.
        unsigned char header[PAGE_FRAME_HEADER], answer[FILES_HEADER + 4];
        page_pack(header, PAGE_FILES, static_cast<std::uint32_t>(request.size()));
        if (!SendAll(elf.data(), elf.size()) || !SendAll(header, sizeof(header)) || !SendAll(request.data(), request.size()))
            return "the ELF loader did not take the helper" + number(errno);
        started_ = true;
        files_frame frame{};
        if (!Receive(answer, sizeof(answer), kStartMs) || !files_unpack(answer, &frame) || frame.type != FILES_READY || frame.length != 4)
            return "the helper did not answer";
        std::fprintf(stderr, "[Tengu] writing: a helper is there, the buffer to it is %d KiB\n", buffer / 1024);
        return {};
    }

    const WriterSetup& setup_;
    Meter& by_helper;
    std::atomic<bool>& off_;
    int fd_ = -1;
    bool started_ = false; // the loader has it
    std::atomic<std::uint32_t> files_{0};
    std::mutex send_, receive_, room_;
    std::map<std::uint32_t, std::pair<int, std::uint64_t>> answers_; // by file: errno, bytes written
};

// Who writes a job's files: one or more helpers, started with the first file and ended with the object, or the app.
class Writers {
public:
    explicit Writers(WriterSetup setup, int count = 1) : setup_(std::move(setup)) {
        for (int i = 0; i < std::clamp(count, 1, 8); ++i) lanes_.push_back(std::make_unique<Helper>(setup_, by_helper, off_));
    }
    // Whether a helper writes; the first question starts them.
    bool Ready() {
        const std::lock_guard lock(start_);
        if (std::exchange(asked_, true)) return !off_;
        for (std::size_t i = 0; i < lanes_.size(); ++i) {
            const std::string why = lanes_[i]->Start();
            if (why.empty()) continue;
            if (i == 0) off_ = true;
            std::fprintf(stderr, "[Tengu] writing: %s, %s\n", i == 0 ? "by the app itself" : "with fewer helpers", why.c_str());
            lanes_.resize(std::max<std::size_t>(i, 1));
            break;
        }
        if (!off_) std::fprintf(stderr, "[Tengu] writing: by %zu helper%s\n", lanes_.size(), lanes_.size() == 1 ? "" : "s");
        return !off_;
    }
    bool on() const { return !off_ && asked_; }
    // What is free, as the helper is told, asked again after a second; nothing without one.
    std::optional<std::uint64_t> Room(bool games) {
        if (!Ready()) return std::nullopt;
        const std::lock_guard lock(room_);
        Known& known = rooms_[games ? 1 : 0];
        if (const auto now = std::chrono::steady_clock::now(); !known.bytes || now - known.at > std::chrono::seconds(1)) known = {lanes_.front()->Room(games), now};
        return known.bytes;
    }
    std::size_t count() const { return lanes_.size(); } // after Ready
    Helper& lane(std::size_t i) { return *lanes_[i % lanes_.size()]; }
    std::size_t Next() { return next_++; }

    Meter by_helper, by_app;

private:
    const WriterSetup setup_;
    std::atomic<bool> off_{false};
    std::mutex start_;
    bool asked_ = false;
    std::vector<std::unique_ptr<Helper>> lanes_;
    std::atomic<std::size_t> next_{0};
    struct Known {
        std::optional<std::uint64_t> bytes;
        std::chrono::steady_clock::time_point at;
    };
    std::mutex room_;
    Known rooms_[2];
};

// A new file, written from its start in blocks of kBlock: by a helper if there is one, else here. large: its blocks go
// to all of them in turn.
class BlockWriter {
public:
    static constexpr std::size_t kBlock = 4u << 20;
    BlockWriter(const std::string& path, Writers* writers, bool large = false) : writers_(writers), file_(New(path)) {
        struct stat info {};
        if (!writers_ || !file_ || ::fstat(file_.get(), &info) != 0 || !writers_->Ready()) return;
        // (All of them now: a helper takes only an empty file.)
        const std::size_t first = writers_->Next(), count = large ? writers_->count() : 1;
        for (std::size_t i = 0; i < count; ++i) {
            Helper& helper = writers_->lane(first + i);
            const std::uint32_t number = helper.Open(path, static_cast<std::uint64_t>(info.st_ino));
            if (number == 0) {
                (void)Told(false);
                return;
            }
            parts_.push_back({&helper, number, 0});
        }
        bool ready = true;
        if (count > 1)
            for (Part& part : parts_) ready = ready && part.helper->Sync(part.number, 0, false);
        if (!ready) (void)Told(false);
    }
    ~BlockWriter() { Drop(); }
    BlockWriter(const BlockWriter&) = delete;
    BlockWriter& operator=(const BlockWriter&) = delete;
    explicit operator bool() const { return static_cast<bool>(file_); }

    bool Write(const void* data, std::size_t size) {
        const char* from = static_cast<const char*>(data);
        while (size > 0) {
            if (waiting_.empty() && size >= kBlock) { // (as it is)
                const std::uint64_t place = std::exchange(place_, place_ + kBlock);
                if (!Put(place, from, kBlock)) return false;
                from += kBlock;
                size -= kBlock;
                continue;
            }
            const std::size_t now = std::min(size, kBlock - waiting_.size());
            waiting_.insert(waiting_.end(), from, from + now);
            from += now;
            size -= now;
            if (waiting_.size() == kBlock && !Flush()) return false;
        }
        return true;
    }
    // Over what is there already; Write goes on at its own place.
    bool WriteAt(std::uint64_t place, const void* data, std::size_t size) { return Settled() && Put(place, data, size); }
    // What was written is on the disk.
    bool Sync() { return parts_.empty() ? Flush() && ::fsync(file_.get()) == 0 : Settled(); }
    // The end of it, in two: asked for, while others go on; and waited for: all of it is on the disk.
    bool Shut() {
        if (!Flush()) return false;
        waiting_ = {}; // (many may wait for the disk)
        for (Part& part : parts_)
            if (!part.helper->AskSync(part.number, true)) return Told(false);
        shut_ = true;
        return true;
    }
    bool Close() {
        if (!shut_ && !Shut()) return false;
        if (parts_.empty()) return !lost_ && ::fsync(file_.get()) == 0 && file_.Close();
        for (const Part& part : std::exchange(parts_, {}))
            if (!part.helper->Answer(part.number, part.handed)) return Told(false);
        struct stat info {};
        return ::fstat(file_.get(), &info) == 0 && static_cast<std::uint64_t>(info.st_size) == end_ && file_.Close();
    }
    // It failed because of the helper: made again, it is written here.
    bool lost() const { return lost_; }
    std::uint64_t size() const { return end_ + waiting_.size(); }

private:
    struct Part {
        Helper* helper;
        std::uint32_t number;
        std::uint64_t handed;
    };
    // Never one that is there already: a helper given up may still be filling that.
    static int New(const std::string& path) {
        (void)::unlink(path.c_str());
        return ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0666);
    }
    void Drop() {
        if (!shut_)
            for (const Part& part : parts_) part.helper->Drop(part.number);
        parts_.clear();
    }
    bool Flush() {
        const std::uint64_t place = std::exchange(place_, place_ + waiting_.size());
        const bool well = Put(place, waiting_.data(), waiting_.size());
        waiting_.clear();
        return well;
    }
    // Everything handed over is written: what comes over it now is not overtaken.
    bool Settled() {
        if (!Flush()) return false;
        for (Part& part : parts_)
            if (!part.helper->AskSync(part.number, false)) return Told(false);
        for (Part& part : parts_)
            if (!part.helper->Answer(part.number, part.handed)) return Told(false);
        return true;
    }
    bool Put(std::uint64_t place, const void* data, std::size_t size) {
        if (size == 0) return !lost_;
        end_ = std::max(end_, place + size);
        if (!parts_.empty()) {
            Part& part = parts_[blocks_++ % parts_.size()];
            part.handed += size;
            return Told(part.helper->Write(part.number, data, size, place));
        }
        if (lost_) return false;
        if (!writers_) return Here(place, data, size);
        const Meter::Running running(writers_->by_app);
        const bool well = Here(place, data, size);
        writers_->by_app.Add(size, "app");
        return well;
    }
    bool Here(std::uint64_t place, const void* data, std::size_t size) {
        const char* from = static_cast<const char*>(data);
        while (size > 0) {
            const ssize_t put = ::pwrite(file_.get(), from, size, static_cast<off_t>(place));
            if (put <= 0) return false;
            from += put;
            place += static_cast<std::uint64_t>(put);
            size -= static_cast<std::size_t>(put);
        }
        return true;
    }
    bool Told(bool well) {
        if (well) return true;
        lost_ = true;
        parts_.clear();
        return false;
    }

    Writers* const writers_;
    Handle file_;
    std::vector<Part> parts_; // the helpers that write it; none: written here
    std::size_t blocks_ = 0;
    bool lost_ = false, shut_ = false;
    std::vector<char> waiting_;
    std::uint64_t place_ = 0, end_ = 0;
};

} // namespace Eden::Disk
