// SPDX-License-Identifier: GPL-3.0-or-later
#include "sensors.h"

#ifdef PS5_NATIVE
#include "hud.h"
#include "log_caps.h"
#include "sensor_helper/sensor_protocol.h"
#include "storage_paths.h"
#include "common/thread.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

namespace Eden::Sensors {
namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::seconds;
constexpr std::uint64_t kLogCap = 2 * LogCaps::kMiB;
constexpr int kLogEvery = 5; // s
constexpr auto kStartAfter = seconds(8);    // the helper: not among the app's first steps
constexpr auto kAskedFor = seconds(10);     // a field counts as shown for so long after it last asked
constexpr auto kFresh = seconds(3);         // an older reading is not known any more
constexpr auto kFirstReading = seconds(10); // the loader starting the helper
constexpr auto kBetween = seconds(SENSOR_SILENT_MS / 1000 + 2); // the last helper is gone by then
constexpr auto kLasted = seconds(60);       // a helper that ran this long did not fail at once
constexpr int kShortRuns = 3;               // in a row, and no more are sent
constexpr int kLoaderPort = 9021;
constexpr std::size_t kMaxHelper = 4u << 20;
constexpr const char* kHeader = "time,where,fps,cpu_c,chip_c,watts,fan_percent,cpu_mhz\n";

struct Shared {
    std::mutex mutex; // held for a copy only
    Reading reading;
    Clock::time_point read{};
    std::string place = "start";
    double fps = -1.0;
    Clock::time_point placed{};
    std::atomic<Clock::rep> asked{0}; // when a field last asked for the readings
};
// (Never destroyed: the thread runs until the process is gone.)
Shared& Of() {
    static Shared& shared = *new Shared;
    return shared;
}

// EDEN_HEAT_LOG, EDEN_SENSOR_HELPER.
bool Switch(const char* name, bool otherwise) {
    const char* value = std::getenv(name);
    return value == nullptr || value[0] == '\0' ? otherwise : value[0] != '0';
}

// The connection to the helper (sensor_helper/sensor_protocol.h). Closing it ends the helper, and so does the app's end.
class Helper {
public:
    // Sends the program to the console's loader. Empty, or why it could not.
    std::string Start() {
        const std::string program = Program(AppFile("sensor-helper.elf"));
        if (program.empty()) return "sensor-helper.elf could not be read from the app's folder";
        socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (socket_ < 0) return "no socket, errno " + std::to_string(errno);
        const timeval limit{5, 0};
        (void)::setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
#ifdef SO_NOSIGPIPE
        const int on = 1;
        (void)::setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        sockaddr_in loader{};
        loader.sin_family = AF_INET;
        loader.sin_port = htons(kLoaderPort);
        loader.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(socket_, reinterpret_cast<const sockaddr*>(&loader), sizeof(loader)) != 0) {
            const int error = errno;
            Close();
            return "the ELF loader (port 9021) does not take a connection, errno " + std::to_string(error);
        }
        if (!Send(program.data(), program.size()) || !Send(SENSOR_HELLO, SENSOR_HELLO_SIZE)) {
            const int error = errno;
            Close();
            return "the ELF loader did not take the helper, errno " + std::to_string(error);
        }
        have_ = 0;
        return {};
    }

    // Says it is still wanted and takes what has arrived, without waiting. False when the helper is gone.
    bool Step(Reading& newest, bool& arrived) {
        arrived = false;
        if (!Send("+", 1)) return false;
        for (;;) {
            const ssize_t got = ::recv(socket_, buffer_ + have_, sizeof(buffer_) - have_, MSG_DONTWAIT);
            if (got < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
            if (got == 0) return false;
            have_ += static_cast<std::size_t>(got);
            if (have_ < sizeof(buffer_)) continue;
            have_ = 0;
            sensor_record record;
            std::memcpy(&record, buffer_, sizeof(record));
            if (record.magic != SENSOR_MAGIC) return false;
            newest = {record.cpu, record.chip, record.milliwatts,
                      record.duty < 0 || record.duty > 255 ? -1 : (record.duty * 100 + 127) / 255, record.mhz};
            arrived = true;
        }
    }

    void Close() {
        if (socket_ >= 0) ::close(socket_);
        socket_ = -1;
    }
    bool Open() const { return socket_ >= 0; }

private:
    static std::string Program(const std::string& path) {
        std::string program;
        const int file = ::open(path.c_str(), O_RDONLY);
        if (file < 0) return {};
        char buffer[16384];
        ssize_t got = 0;
        while (program.size() <= kMaxHelper && (got = ::read(file, buffer, sizeof(buffer))) > 0)
            program.append(buffer, static_cast<std::size_t>(got));
        ::close(file);
        return got != 0 || program.size() > kMaxHelper ? std::string{} : program;
    }

    bool Send(const char* from, std::size_t size) const {
#ifdef MSG_NOSIGNAL
        constexpr int kFlags = MSG_NOSIGNAL;
#else
        constexpr int kFlags = 0;
#endif
        while (size > 0) {
            const ssize_t now = ::send(socket_, from, size, kFlags);
            if (now <= 0) return false;
            from += now;
            size -= static_cast<std::size_t>(now);
        }
        return true;
    }

    int socket_ = -1;
    char buffer_[sizeof(sensor_record)]{};
    std::size_t have_ = 0;
};

// When the helper runs: while wanted, once; after a failure to start, not again in this run of the app.
class Keeper {
public:
    // Once a second. A line for the log when something went wrong, else empty.
    std::string Step(bool wanted, Clock::time_point now) {
        if (!helper_.Open()) {
            if (!wanted || given_up_ || now < earliest_) return {};
            const std::string why = helper_.Start();
            if (!why.empty()) return GiveUp(why);
            began_ = now;
            heard_ = false;
            return {};
        }
        if (!wanted) {
            Stop(now);
            return {};
        }
        Reading newest;
        bool arrived = false;
        const bool there = helper_.Step(newest, arrived);
        if (arrived) {
            heard_ = true;
            Shared& of = Of();
            std::scoped_lock lock{of.mutex};
            of.reading = newest;
            of.read = now;
        }
        if (there && (heard_ || now - began_ < kFirstReading)) return {};
        Stop(now);
        if (!heard_) return GiveUp("the helper did not answer");
        short_runs_ = now - began_ < kLasted ? short_runs_ + 1 : 0;
        if (short_runs_ >= kShortRuns) return GiveUp("the helper keeps ending");
        return {};
    }

private:
    void Stop(Clock::time_point now) {
        helper_.Close();
        earliest_ = now + kBetween;
    }
    std::string GiveUp(const std::string& why) {
        given_up_ = true;
        return "no readings in this run: " + why;
    }

    Helper helper_;
    Clock::time_point began_{}, earliest_{};
    bool heard_ = false, given_up_ = false;
    int short_runs_ = 0;
};

// The helper's last reading, while it is fresh.
Reading Latest() {
    Shared& of = Of();
    std::scoped_lock lock{of.mutex};
    return Clock::now() - of.read < kFresh ? of.reading : Reading{};
}

std::string Line(const Reading& now) {
    std::string where;
    double fps = -1.0;
    {
        Shared& of = Of();
        std::scoped_lock lock{of.mutex};
        where = of.place;
        if (Clock::now() - of.placed < std::chrono::seconds(3)) fps = of.fps;  // (else nothing is being drawn)
    }
    std::replace(where.begin(), where.end(), ',', ' ');
    const std::time_t clock = std::time(nullptr);
    std::tm local{};
    (void)localtime_r(&clock, &local);
    char text[32];
    (void)std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
    std::string line = text;
    const auto add = [&](bool known, const char* format, double value) {
        text[0] = '\0';
        if (known) std::snprintf(text, sizeof(text), format, value);
        line += ',';
        line += text;
    };
    line += ',' + where;
    add(fps >= 0, "%.1f", fps);
    add(now.cpu >= 0, "%.0f", now.cpu);
    add(now.chip >= 0, "%.0f", now.chip);
    add(now.milliwatts >= 0, "%.1f", now.milliwatts / 1000.0);
    add(now.fan >= 0, "%.0f", now.fan);
    add(now.mhz >= 0, "%.0f", now.mhz);
    return line + '\n';
}

// One more line (or lines starting with '#'). The file is open only for it: it lives through every session.
void Append(const std::string& text) {
    const std::string path = LogFile("heat-log.txt");
    std::FILE* file = std::fopen(path.c_str(), "a");
    if (file == nullptr) return;
    (void)std::fseek(file, 0, SEEK_END);
    long size = std::ftell(file);
    if (size == 0) std::fputs(kHeader, file);
    std::fwrite(text.data(), 1, text.size(), file);
    size = std::ftell(file);
    std::fclose(file);
    // (Cut well under the cap, so that it is not cut again at the next line.)
    LogCaps::Summary summary;
    if (size > 0 && static_cast<std::uint64_t>(size) > kLogCap) (void)LogCaps::TrimToTail(path, kLogCap * 3 / 4, summary);
}

void Run() {
    Common::SetCurrentThreadName("Sensors");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    const bool log = Switch("EDEN_HEAT_LOG", kHeatByDefault);
    const bool send = Switch("EDEN_SENSOR_HELPER", true);
    const auto started = Clock::now();
    Keeper keeper;
    for (unsigned second = 0;; ++second) {
        const auto now = Clock::now();
        const Clock::time_point asked{Clock::duration{Of().asked.load(std::memory_order_relaxed)}};
        const bool wanted = log || (asked != Clock::time_point{} && now - asked < kAskedFor);
        if (send && now - started >= kStartAfter) {
            if (const std::string trouble = keeper.Step(wanted, now); !trouble.empty()) {
                std::fprintf(stderr, "EDEN_SENSORS %s\n", trouble.c_str());
                if (log) Append("# sensors: " + trouble + "\n");
            }
        }
        if (log && second % kLogEvery == kLogEvery - 1) Append(Line(Latest()));
        std::this_thread::sleep_for(seconds(1));
    }
}
} // namespace

void Start() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(Run).detach(); });
}

Reading Now() {
    Of().asked.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    return Latest();
}

void Place(const char* where, double fps) {
    Shared& of = Of();
    std::scoped_lock lock{of.mutex};
    of.place = where;
    of.fps = fps;
    of.placed = Clock::now();
}
} // namespace Eden::Sensors

#else

namespace Eden::Sensors {
void Start() {}
Reading Now() { return {}; }
void Place(const char*, double) {}
} // namespace Eden::Sensors

#endif
