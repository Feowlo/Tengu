// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <regex>
#include <thread>

#if defined(__ANDROID__)
#include <android/log.h>
#endif
#ifdef _WIN32
#include <windows.h> // For OutputDebugStringW
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <boost/algorithm/string/replace.hpp>
#include <fmt/ranges.h>

#include "common/fs/file.h"
#include "common/fs/file_lock.h"
#include "common/fs/fs.h"
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/literals.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"

#include "common/logging.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "common/bounded_threadsafe_queue.h"

#if defined(__PROSPERO__)
extern "C" void eden_storage_wrote(const char* who, unsigned long long bytes, unsigned writes, unsigned long long ns) __attribute__((weak)); // (EglantinePS5: headless/storage_writes.h)
#endif

namespace Common::Log {

/// @brief A log entry. Log entries are store in a structured format to permit more varied output
/// formatting on different frontends, as well as facilitating filtering and aggregation.
struct Entry {
    char const* message = nullptr;
    size_t message_len = 0;
    std::chrono::microseconds timestamp;
    Class log_class{};
    Level log_level{};
    const char* filename = nullptr;
    const char* function = nullptr;
    uint32_t line_num = 0;
};

namespace {

/// @brief Returns the name of the passed log class as a C-string. Subclasses are separated by periods
/// instead of underscores as in the enumeration.
/// @note GetClassName is a macro defined by Windows.h, grrr...
const char* GetLogClassName(Class log_class) {
    switch (log_class) {
#define CLS(x) case Class::x: return #x;
#define SUB(x, y) case Class::x##_##y: return #x "." #y;
#include "common/log_classes.inc"
#undef CLS
#undef SUB
    default: return "?";
    }
}

/// @brief Returns the name of the passed log level as a C-string.
const char* GetLevelName(Level log_level) {
    switch (log_level) {
#define LVL(x) case Level::x: return #x;
    LVL(Trace)
    LVL(Debug)
    LVL(Info)
    LVL(Warning)
    LVL(Error)
    LVL(Critical)
#undef LVL
    default: return "?";
    }
}

// Some IDEs prefer <file>:<line> instead, so let's just do that :)
std::string FormatLogMessage(const Entry& entry) noexcept {
    if (!entry.filename) return "";
    auto const time_seconds = uint32_t(entry.timestamp.count() / 1000000);
    auto const time_fractional = uint32_t(entry.timestamp.count() % 1000000);
    auto const class_name = GetLogClassName(entry.log_class);
    auto const level_name = GetLevelName(entry.log_level);
    return fmt::format("[{:4d}.{:06d}] {} <{}> {}:{}:{}: {}\n", time_seconds, time_fractional, class_name, level_name, entry.filename, entry.line_num, entry.function, entry.message);
}

template <typename It>
Level GetLevelByName(const It begin, const It end) {
    for (u32 i = 0; i < u32(Level::Count); ++i) {
        const char* level_name = GetLevelName(Level(i));
        if (Common::ComparePartialString(begin, end, level_name))
            return Level(i);
    }
    return Level::Count;
}

template <typename It>
Class GetClassByName(const It begin, const It end) {
    for (u32 i = 0; i < u32(Class::Count); ++i) {
        const char* level_name = GetLogClassName(Class(i));
        if (Common::ComparePartialString(begin, end, level_name))
            return Class(i);
    }
    return Class::Count;
}

template <typename Iterator>
bool ParseFilterRule(Filter& instance, Iterator begin, Iterator end) {
    auto level_separator = std::find(begin, end, ':');
    if (level_separator == end) {
        LOG_ERROR(Log, "Invalid log filter. Must specify a log level after `:`: {}", std::string(begin, end));
        return false;
    }
    const Level level = GetLevelByName(level_separator + 1, end);
    if (level == Level::Count) {
        LOG_ERROR(Log, "Unknown log level in filter: {}", std::string(begin, end));
        return false;
    }
    if (Common::ComparePartialString(begin, level_separator, "*")) {
        instance.class_levels.fill(level);
        return true;
    }
    const Class log_class = GetClassByName(begin, level_separator);
    if (log_class == Class::Count) {
        LOG_ERROR(Log, "Unknown log class in filter: {}", std::string(begin, end));
        return false;
    }
    instance.SetClassLevel(log_class, level);
    return true;
}

/// @brief Trims up to and including the last of ../, ..\, src/, src\ in a string
/// do not be fooled this isn't generating new strings on .rodata :)
constexpr const char* TrimSourcePath(std::string_view source) noexcept {
    const auto rfind = [source](const std::string_view match) {
        return source.rfind(match) == source.npos ? 0 : (source.rfind(match) + match.size());
    };
    auto idx = (std::max)({rfind("src/"), rfind("src\\"), rfind("../"), rfind("..\\")});
    return source.data() + idx;
}

/// @brief Interface for logging backends.
struct Backend {
    virtual ~Backend() noexcept = default;
    virtual void Write(const Entry& entry) noexcept = 0;
    virtual void Flush() noexcept = 0;
};

/// @brief Instead of using fmt::format() just use the system's formatting capabilities directly
struct DirectFormatArgs {
    const char *class_name;
    const char *level_name;
    uint32_t time_seconds;
    uint32_t time_fractional;
};
[[nodiscard]] inline DirectFormatArgs GetDirectFormatArgs(Entry const& entry) noexcept {
    return {
        .class_name = GetLogClassName(entry.log_class),
        .level_name = GetLevelName(entry.log_level),
        .time_seconds = uint32_t(entry.timestamp.count() / 1000000),
        .time_fractional = uint32_t(entry.timestamp.count() % 1000000),
    };
}

/// @brief Backend that writes to stdout and with color
struct ColorConsoleBackend final : public Backend {
#ifdef _WIN32
    explicit ColorConsoleBackend() noexcept {
        console_handle = GetStdHandle(STD_ERROR_HANDLE);
        GetConsoleScreenBufferInfo(console_handle, &original_info);
    }
    ~ColorConsoleBackend() noexcept override {
        SetConsoleTextAttribute(console_handle, original_info.wAttributes);
    }
    void Write(const Entry& entry) noexcept override {
        if (enabled && console_handle != INVALID_HANDLE_VALUE) {
            WORD color = WORD([&entry]() {
                switch (entry.log_level) {
                case Level::Debug: return FOREGROUND_GREEN | FOREGROUND_BLUE; // Cyan
                case Level::Info: return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE; // Bright gray
                case Level::Warning: return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY;
                case Level::Error: return FOREGROUND_RED | FOREGROUND_INTENSITY;
                case Level::Critical: return FOREGROUND_RED | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
                default: break;
                }
                return FOREGROUND_INTENSITY; // Grey
            }());
            SetConsoleTextAttribute(console_handle, color);
            auto const df = GetDirectFormatArgs(entry);
            // One write per line: MinGW's fprintf emits each character separately, and stdout is
            // unbuffered here, so every character became a WriteFile on the thread that logs.
            fmt::memory_buffer line;
            fmt::format_to(fmt::appender(line), "[{:4d}.{:06d}] {} <{}> {}:{}:{}: ", df.time_seconds, df.time_fractional, df.class_name, df.level_name, entry.filename, entry.line_num, entry.function);
            line.append(entry.message, entry.message + entry.message_len);
            line.push_back('\n');
            std::fwrite(line.data(), 1, line.size(), stdout);
        }
    }
    void Flush() noexcept override {}
    CONSOLE_SCREEN_BUFFER_INFO original_info = {};
    HANDLE console_handle = INVALID_HANDLE_VALUE;
    std::atomic_bool enabled = false;
#else // ^^^ Windows vvv POSIX
    explicit ColorConsoleBackend() noexcept {}
    ~ColorConsoleBackend() noexcept override {}
    void Write(const Entry& entry) noexcept override {
        if (enabled) {
            auto const color_str = [&entry]() -> const char* {
                switch (entry.log_level) {
                case Level::Debug: return "[0;36m"; // Cyan
                case Level::Info: return "[0;37m"; // Bright gray
                case Level::Warning: return "[1;33m"; // Bright yellow
                case Level::Error: return "[1;31m"; // Bright red
                case Level::Critical: return "[1;35m"; // Bright magenta
                default: return "[1;30m"; // Grey
                }
            }();
            auto const df = GetDirectFormatArgs(entry);
            // more restrictive, because take for example this simple prelude:
            // [  50.872256] Config <Info> common/settings.cpp:142:LogSettings:
            char buffer[256];
            auto result = fmt::format_to_n(buffer, sizeof(buffer) - 1, "\x1b{}[{:4d}.{:06d}] {} <{}> {}:{}:{}: ", color_str, df.time_seconds, df.time_fractional, df.class_name, df.level_name, entry.filename, entry.line_num, entry.function, entry.message);
            std::fwrite(buffer, 1, (std::min)(sizeof(buffer) - 1, result.size), stdout);
            std::fwrite(entry.message, 1, entry.message_len, stdout);
            std::fwrite("\x1b[0m\n", 1, sizeof("\x1b[0m\n"), stdout);
        }
    }
    void Flush() noexcept override {
        std::fflush(stdout);
    }
    std::atomic_bool enabled = false;
#endif
};

// The PS5 SDK has IOFile (upstream's PS4 guard would remove every log sink).
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
/// @brief Backend that writes to a file passed into the constructor
struct FileBackend final : public Backend {
    /// (EglantinePS5) open_now false (Settings > Diagnostics > Logs off, SetFileWrites): nothing is
    /// opened, moved or written until SetWanted(true).
    explicit FileBackend(const std::filesystem::path filename, bool open_now = true) noexcept : name{filename} {
        wanted.store(open_now, std::memory_order_relaxed);
        if (open_now)
            Open();
    }

    /// (EglantinePS5, SetFileWrites) Off: the lines already queued are written and later ones are
    /// dropped before they are formatted. On: the file is opened if it was not.
    void SetWanted(bool on) noexcept {
        if (!on) {
            wanted.store(false, std::memory_order_release);
            Flush();
            return;
        }
        if (InIo())
            return;
        InIo() = true;
        {
            std::scoped_lock io{io_mutex};
            if (!opened)
                Open();
        }
        InIo() = false;
        wanted.store(true, std::memory_order_release);
    }

private:
    /// The file itself (upstream's constructor), once.
    void Open() noexcept {
        opened = true;
        const std::filesystem::path& filename = name;
        // Move a log over its ".old.txt" copy. The rename replaces the copy atomically, and on
        // Windows fails if the log is still open elsewhere (e.g. in a Lichii process that hasn't
        // exited yet). A log that can't even be checked counts as a failure, so it is never
        // truncated.
        const auto rotate = [](const std::filesystem::path& path) {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec))
                return !ec;
            auto old_path = path;
            old_path += ".old.txt";
            std::filesystem::rename(path, old_path, ec);
            return !ec;
        };
#ifdef _WIN32
        const auto claim = [&rotate](const std::filesystem::path& path) { return rotate(path); };
#else
        // Outside Windows the rename succeeds on a log another Lichii still writes: that process
        // would go on writing to the ".old.txt" copy, which the next start overwrites. Each log is
        // held instead with a lock file beside it for as long as this backend lives, and only a
        // log nobody holds is moved. A lock file that can't be made leaves it to the rename.
        // One try, no wait: a log a running Lichii holds stays held.
        bool held_elsewhere = false;
        const auto claim = [this, &rotate, &held_elsewhere](const std::filesystem::path& path) {
            auto lock_path = path;
            lock_path += ".lock";
            lock.emplace(lock_path);
            held_elsewhere = !lock->Held() && lock->Busy();
            if (!lock->Held()) {
                lock.reset();
                if (held_elsewhere)
                    return false;
            }
            return rotate(path);
        };
#endif
        // If the log can't be moved, write this session to a second log (eden_log_2.txt) so that
        // the previous session is kept and this one still gets the full size limit. Outside
        // Windows each further Lichii in the folder takes the next free log (eden_log_3.txt and
        // on), so every writer holds the lock of the file it writes and none is moved under it.
        // If none can be moved, append to the last one, unless another Lichii holds it: with
        // every log held, this session writes no log file at all.
#ifdef _WIN32
        constexpr int log_slots = 2;
#else
        constexpr int log_slots = 8;
#endif
        const auto slot_path = [&filename](int slot) {
            if (slot == 1)
                return filename;
            auto numbered = filename.parent_path() / filename.stem();
            numbered += fmt::format("_{}", slot);
            numbered += filename.extension();
            return numbered;
        };
        auto path = filename;
        auto mode = FS::FileAccessMode::Append;
        for (int slot = 1; slot <= log_slots; ++slot) {
            path = slot_path(slot);
            if (claim(path)) {
                mode = FS::FileAccessMode::Write;
                break;
            }
        }
#ifndef _WIN32
        if (mode == FS::FileAccessMode::Append && held_elsewhere) {
            // Too early for the log itself.
            std::fputs(fmt::format("Every log file in {} is held by another Lichii: this one keeps no "
                               "log file\n",
                       FS::PathToUTF8String(filename.parent_path())).c_str(), stderr); // (fmt::print crashes on the PS5: its FILE differs)
            enabled = false;
            return;
        }
#endif
        file.emplace(path, mode, FS::FileType::TextFile);
        file_path = path;
        // Count what is already there so the size limit still applies when appending.
        if (mode == FS::FileAccessMode::Append)
            bytes_written = file->GetSize();
#if defined(__PROSPERO__)
        rotate_cap = RotateCap();
#endif
    }

public:
    ~FileBackend() noexcept override = default;

    void Write(const Entry& entry) noexcept override {
        if (!enabled || !wanted.load(std::memory_order_relaxed))
            return;

        auto message = FormatLogMessage(entry);
#ifndef __ANDROID__
        if (Settings::values.censor_username.GetValue()) {
            // This must be a static otherwise it would get checked on EVERY
            // instance of logging an entry...
            static std::string username = []() -> std::string {
                // in order of precedence
                // LOGNAME usually works on UNIX, USERNAME on Windows
                // Some UNIX systems suck and don't use LOGNAME so we also need USER :(
                for (auto const var : { "LOGNAME", "USERNAME", "USER", })
                    if (auto const s = ::getenv(var); s != nullptr)
                        return std::string{s};
                return std::string{};
            }();
            if (!username.empty())
                boost::replace_all(message, username, "user");
        }
#endif
        // EglantinePS5 (EDEN_LOG_ASYNC, on; =0: every line written by its caller, as before): once the
        // writer thread runs (Start), a line only joins a queue in memory and that thread writes the file.
        // A write to the console's storage takes 25 ms on a quiet day and up to a second while the storage
        // is busy (cache writes, a file transfer), and it was made by whoever logged: the direct renderer's
        // replay thread stood 3.3 s of one race minute in this function, six times for 270 to 880 ms
        // (runs/bench-v29cold), the game waiting for it each time. Lines that find the queue full
        // (kAsyncCap bytes: the writer behind) are dropped and counted, never waited for. A Critical line
        // (an abort follows) and the "flush every line" setting still write at once, after the queue.
        // (A line logged by this thread's own write or flush, a failed one's Error, is queued too: the
        // file's lock is held.)
        if (InIo() || (async_running.load(std::memory_order_acquire) && entry.log_level < Level::Critical &&
                       !Settings::values.log_flush_line.GetValue())) {
            Enqueue(message, entry.log_level >= Level::Error);
            return;
        }
        InIo() = true;
        {
            std::scoped_lock io{io_mutex};
            DrainLocked();
            WriteLocked(message, entry.log_level >= Level::Error);
        }
        InIo() = false;
    }

    void Flush() noexcept override {
        // A failed flush logs an Error, whose own flush would fail and log again without end.
        if (InIo())
            return;
        InIo() = true;
        {
            std::scoped_lock io{io_mutex};
            DrainLocked();
            if (file)
                file->Flush();
        }
        InIo() = false;
    }

    /// The writer thread's turn (Start): what the callers queued goes to the file, the lines for
    /// stderr to stderr; the file is flushed when a line was an Error or a second has passed.
    void Pump() noexcept {
        if (InIo())
            return;
        InIo() = true; // (a failed write logs an Error from this thread: queued, Write)
        const auto begin = std::chrono::steady_clock::now();
        std::string for_stderr;
        {
            std::scoped_lock io{io_mutex};
            // (EDEN_QUIET_WRITES) Written every 2 s, an Error's line at most once a second: each write is a turn
            // of the storage's, whatever its size. The lines stay in the queue until then, not in the file's buffer.
            static const bool quiet = [] {
                const char* value = std::getenv("EDEN_QUIET_WRITES");
                return value == nullptr || value[0] != '0';
            }();
            const auto waited = begin - last_flush;
            bool due = !quiet || waited >= std::chrono::seconds{2};
            {
                std::scoped_lock lock{queue_mutex};
                due |= pending.size() >= kAsyncCap / 4 || (pending_urgent && waited >= std::chrono::seconds{1});
                if (!due)
                    for_stderr.swap(pending_stderr);
            }
            if (due) {
                const std::size_t before = bytes_written;
                const bool urgent = DrainLocked(&for_stderr);
                const auto now = std::chrono::steady_clock::now();
                if (file && (quiet || urgent || now - last_flush >= std::chrono::seconds{1})) {
                    file->Flush();
                    last_flush = now;
                }
#if defined(__PROSPERO__)
                if (eden_storage_wrote && bytes_written > before)
                    eden_storage_wrote("eden_log", bytes_written - before, 1, static_cast<unsigned long long>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - begin).count()));
#endif
            }
        }
        if (!for_stderr.empty()) {
            std::fwrite(for_stderr.data(), 1, for_stderr.size(), stderr);
        }
        const auto took = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
        if (took > 0 && static_cast<u64>(took) > slowest_pump_us.load(std::memory_order_relaxed))
            slowest_pump_us.store(static_cast<u64>(took), std::memory_order_relaxed);
        InIo() = false;
    }

    /// A line for stderr (with its newline) from a thread that must not wait for the storage:
    /// queued for the writer thread while it runs, else written here.
    void StderrLine(std::string_view line) noexcept {
        if (!wanted.load(std::memory_order_relaxed))
            return; // (logs off: stderr goes nowhere either)
        if (async_running.load(std::memory_order_acquire)) {
            try {
                std::scoped_lock lock{queue_mutex};
                if (pending_stderr.size() + line.size() <= kAsyncCap / 4) {
                    pending_stderr.append(line);
                    return;
                }
            } catch (const std::exception&) {
            }
            dropped_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::fwrite(line.data(), 1, line.size(), stderr);
    }

    std::filesystem::path name;      // the log asked for (Open)
    std::filesystem::path file_path; // the one written (eden_log_2.txt when that one was held)
    std::atomic<bool> wanted{true};  // (EglantinePS5) SetFileWrites
    bool opened = false;             // Open ran (io_mutex)
    std::atomic<bool> async_running{false};
    std::atomic<u64> queued_total{0}, dropped_total{0}, slowest_pump_us{0};

private:
#ifndef _WIN32
    // Before the file, so the file is closed first.
    std::optional<FS::FileLock> lock;
#endif
    static constexpr std::size_t kAsyncCap = 4 * 1024 * 1024;

    /// Whether this thread is inside a write or flush of the file (it holds io_mutex).
    static bool& InIo() noexcept {
        static thread_local bool in_io = false;
        return in_io;
    }

    /// The caller's whole part of an asynchronous line: appended under the queue's lock, which
    /// no thread holds across a write.
    void Enqueue(const std::string& message, bool urgent) noexcept {
        try {
            std::scoped_lock lock{queue_mutex};
            if (pending.size() + message.size() <= kAsyncCap) {
                pending.append(message);
                pending_urgent |= urgent;
                queued_total.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            ++dropped_pending;
        } catch (const std::exception&) {
            // Out of memory: the line is dropped rather than the process.
        }
        dropped_total.fetch_add(1, std::memory_order_relaxed);
    }

    /// (io_mutex held) What is queued goes to the file, in order, before anything written at
    /// once. Returns whether a queued line asked for a flush.
    bool DrainLocked(std::string* for_stderr = nullptr) noexcept {
        std::string take;
        u64 lost = 0;
        bool urgent = false;
        {
            std::scoped_lock lock{queue_mutex};
            take.swap(pending);
            lost = dropped_pending;
            dropped_pending = 0;
            urgent = pending_urgent;
            pending_urgent = false;
            if (for_stderr != nullptr)
                for_stderr->swap(pending_stderr);
        }
        if (lost != 0) {
            try {
                take += fmt::format("[log] {} lines dropped here: the log's writer was behind (the storage was busy)\n", lost);
            } catch (const std::exception&) {
            }
        }
        if (!take.empty())
            WriteLocked(take, false);
        return urgent || lost != 0;
    }

#if defined(__PROSPERO__)
    /// (EglantinePS5) The log's cap: 16 MiB (64 MiB with extended logging); EDEN_LOG_CAP_KB=<n>
    /// (env.txt, read before the log starts) sets it to n KiB for a quick test (headless/log_caps.h).
    static std::size_t RotateCap() noexcept {
        using namespace Common::Literals;
        if (const char* kib = std::getenv("EDEN_LOG_CAP_KB"); kib != nullptr && kib[0] != '\0') {
            const unsigned long long value = std::strtoull(kib, nullptr, 10);
            if (value != 0)
                return static_cast<std::size_t>(value) * 1024;
        }
        return Settings::values.extended_logging.GetValue() ? 64_MiB : 16_MiB;
    }

    /// (io_mutex held, EglantinePS5) The log reached its cap. Upstream stopped writing at 100 MiB, so
    /// a long session lost every later line (the ones before a crash) and still kept 100 MiB on the
    /// console's storage. Instead the log becomes its ".old.txt" copy (replacing the one there: the
    /// previous session's, or this session's part before) and this session goes on in a new file
    /// that says so: at most two caps on the storage, whatever the session's length.
    void RotateLocked() noexcept {
        file->Flush();
        file.reset(); // (closed before it is moved)
        auto old_path = file_path;
        old_path += ".old.txt";
        std::error_code error;
        std::filesystem::rename(file_path, old_path, error);
        // A log that cannot be moved starts over all the same: the cap is what matters here.
        file.emplace(file_path, FS::FileAccessMode::Write, FS::FileType::TextFile);
        if (!file->IsOpen()) {
            file.reset();
            enabled = false;
            return;
        }
        bytes_written = 0;
        ++rotations;
        try {
            const std::string note = fmt::format(
                "[log] {} reached its cap of {} KiB ({} times this session): the lines before are in {}{}\n",
                FS::PathToUTF8String(file_path.filename()), rotate_cap / 1024, rotations,
                FS::PathToUTF8String(old_path.filename()), error ? " (it could not be moved: lost)" : "");
            bytes_written += file->WriteSpan(std::span<const char>{note.begin(), note.end()});
        } catch (const std::exception&) {
        }
    }
#endif

    /// (io_mutex held) The write itself, with the size limit and the flushes, as before.
    void WriteLocked(const std::string& message, bool error) noexcept {
        if (!enabled || !file)
            return;
#if defined(__PROSPERO__)
        if (bytes_written != 0 && bytes_written + message.size() > rotate_cap) {
            RotateLocked();
            if (!file)
                return;
        }
#endif
        bytes_written += file->WriteSpan(std::span<const char>{message.begin(), message.end()});

        // Option to log each line rather than 4k buffers
        if (Settings::values.log_flush_line.GetValue())
            file->Flush();

        using namespace Common::Literals;
#if defined(__PROSPERO__)
        // (EglantinePS5) Rotated at rotate_cap above instead of stopped.
        constexpr bool write_limit_exceeded = false;
#else
        // Prevent logs from exceeding a set maximum size in the event that log entries are spammed.
        const auto write_limit = Settings::values.extended_logging.GetValue() ? 1_GiB : 100_MiB;
        const bool write_limit_exceeded = bytes_written > write_limit;
#endif
        // EglantinePS5: at most 2 s of lines wait in the buffer. The console ends a killed app at
        // once, and the lines before an out-of-memory kill were the ones lost.
        const auto now = std::chrono::steady_clock::now();
        if (error || write_limit_exceeded || now - last_flush >= std::chrono::seconds{2}) {
            // Stop writing after the write limit is exceeded.
            // Don't close the file so we can print a stacktrace if necessary
            if (write_limit_exceeded)
                enabled = false;
            file->Flush();
            last_flush = now;
        }
    }

    std::optional<FS::IOFile> file;
    std::size_t bytes_written = 0;
#if defined(__PROSPERO__)
    std::size_t rotate_cap = 16 * 1024 * 1024;
    unsigned rotations = 0;
#endif
    std::atomic<bool> enabled{true};
    std::chrono::steady_clock::time_point last_flush{};
    // The file, bytes_written and last_flush: the writer thread, or a caller that writes at once.
    std::mutex io_mutex;
    // The lines waiting for the writer thread. Taken after io_mutex, never the other way round.
    std::mutex queue_mutex;
    std::string pending, pending_stderr;
    u64 dropped_pending = 0;
    bool pending_urgent = false;
};
#endif
/// @brief Backend that keeps the last lines in memory, off unless the debug server turns it on
struct RingBackend final : public Backend {
    void Write(const Entry& entry) noexcept override {
        if (capacity.load(std::memory_order_relaxed) == 0) {
            return;
        }
        try {
            std::string text = FormatLogMessage(entry);
            if (!text.empty() && text.back() == '\n') {
                text.pop_back();
            }
            std::scoped_lock lock{mutex};
            lines.push_back({next_sequence++, std::move(text)});
            while (lines.size() > capacity.load(std::memory_order_relaxed)) {
                lines.pop_front();
            }
        } catch (const std::exception&) {
            // Out of memory: drop the line rather than the process.
        }
    }
    void Flush() noexcept override {}

    std::atomic<std::size_t> capacity{};
    std::mutex mutex;
    std::deque<RingLine> lines;
    u64 next_sequence = 1;
};
#ifdef _WIN32
/// @brief Backend that writes to Visual Studio's output window
struct DebuggerBackend final : public Backend {
    explicit DebuggerBackend() noexcept = default;
    ~DebuggerBackend() noexcept override = default;
    void Write(const Entry& entry) noexcept override {
        ::OutputDebugStringW(UTF8ToUTF16W(FormatLogMessage(entry)).c_str());
    }
    void Flush() noexcept override {}
};
#endif
#ifdef __ANDROID__
/// @brief Backend that writes to the Android logcat
struct LogcatBackend : public Backend {
    explicit LogcatBackend() noexcept = default;
    ~LogcatBackend() noexcept override = default;
    void Write(const Entry& entry) noexcept override {
        android_LogPriority android_log_priority = [&]() {
            switch (entry.log_level) {
            case Level::Debug: return ANDROID_LOG_DEBUG;
            case Level::Info: return ANDROID_LOG_INFO;
            case Level::Warning: return ANDROID_LOG_WARN;
            case Level::Error: return ANDROID_LOG_ERROR;
            case Level::Critical: return ANDROID_LOG_FATAL;
            case Level::Count:
            case Level::Trace: return ANDROID_LOG_VERBOSE;
            }
        }();
        auto const df = GetDirectFormatArgs(entry);
        __android_log_print(android_log_priority, "LichiiNative", "%s %s:%u:%s: %s", df.class_name, entry.filename, entry.line_num, entry.function, entry.message);
    }
    void Flush() noexcept override {}
};
#endif

/// @brief Static state as a singleton.
struct Impl {
    // Well, I mean it's the default constructor!
    explicit Impl() noexcept : filter(Level::Trace) {}

    template<typename F>
    void ForEachBackend(F&& lambda) noexcept {
        lambda(static_cast<Backend&>(color_console_backend));
        lambda(static_cast<Backend&>(ring_backend));
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
        if (file_backend)
            lambda(static_cast<Backend&>(*file_backend));
#endif
#ifdef _WIN32
        lambda(static_cast<Backend&>(debugger_backend));
#endif
#ifdef __ANDROID__
        lambda(static_cast<Backend&>(lc_backend));
#endif
    }

    Filter filter;
    ColorConsoleBackend color_console_backend{};
    RingBackend ring_backend{};
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    std::optional<FileBackend> file_backend;
#endif
#ifdef _WIN32
    DebuggerBackend debugger_backend{};
#endif
#ifdef __ANDROID__
    LogcatBackend lc_backend{};
#endif
    std::chrono::steady_clock::time_point time_origin{std::chrono::steady_clock::now()};
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    // Last, so it stops before the file backend it flushes is destroyed.
    std::jthread file_flush_thread;
#endif
};
} // Anonymous namespace

void Filter::ParseFilterString(std::string_view filter_view) {
    auto clause_begin = filter_view.cbegin();
    while (clause_begin < filter_view.cend()) {
        auto clause_end = std::find(clause_begin, filter_view.cend(), ' ');
        // If clause isn't empty
        if (clause_end != clause_begin) {
            ParseFilterRule(*this, clause_begin, clause_end);
        }
        if (clause_end != filter_view.cend()) {
            // Skip over the whitespace
            ++clause_end;
        }
        clause_begin = clause_end;
    }
}

// Constructor shall NOT depend upon Settings() or whatever
// it's ran at global static ctor() time... so BE CAREFUL MFER!
static std::optional<Common::Log::Impl> logging_instance{};
// (EglantinePS5) SetFileWrites: read by Initialize, which opens the file only when on.
static std::atomic<bool> file_writes{true};

void Initialize() {
    if (logging_instance) {
        LOG_WARNING(Log, "Reinitializing logging backend");
    } else {
        logging_instance.emplace();
        logging_instance->filter.ParseFilterString(Settings::values.log_filter.GetValue());
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
        using namespace Common::FS;
        const auto& log_dir = GetEdenPath(EdenPath::LogDir);
        void(CreateDirs(log_dir));
        logging_instance->file_backend.emplace(log_dir / LOG_FILE, file_writes.load(std::memory_order_acquire));
#endif
    }
}

void Start() {
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    // Lines below Error wait in the file's buffer until it fills. Flushing it every second keeps a
    // hang or a kill from losing more than the last second of the log.
    if (!logging_instance || !logging_instance->file_backend || logging_instance->file_flush_thread.joinable())
        return;
    // (EglantinePS5) No file to write (SetFileWrites): no thread either; a later Start with it on makes it.
    if (!file_writes.load(std::memory_order_acquire))
        return;
    // EglantinePS5 (EDEN_LOG_ASYNC, FileBackend::Write): the same thread writes the lines the others queue,
    // five times a second (an Error waits at most that long for the file; a Critical line is written by
    // its caller, and so is everything at Stop and in the crash handler).
    static const bool async = [] {
        const char* value = std::getenv("EDEN_LOG_ASYNC");
        return value == nullptr || value[0] != '0';
    }();
    logging_instance->file_flush_thread = std::jthread([&backend = *logging_instance->file_backend](std::stop_token token) {
        Common::SetCurrentThreadName("LogFlush");
        if (!async) {
            while (Common::StoppableTimedWait(token, std::chrono::seconds{1}))
                backend.Flush();
            return;
        }
        backend.async_running.store(true, std::memory_order_release);
        while (Common::StoppableTimedWait(token, std::chrono::milliseconds{200}))
            backend.Pump();
        backend.async_running.store(false, std::memory_order_release);
        backend.Flush();
    });
#endif
}

void Stop() {
    Flush();
}

void Flush() {
    if (logging_instance)
        logging_instance->ForEachBackend([](Backend& backend) { backend.Flush(); });
}

std::filesystem::path FilePath() {
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    if (logging_instance && logging_instance->file_backend)
        return logging_instance->file_backend->file_path;
#endif
    return {};
}

void FmtCrashMessageImpl(const char* filename, unsigned int line_num, const char* function, fmt::string_view format, const fmt::format_args& args) noexcept {
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    if (!logging_instance || !logging_instance->file_backend)
        return;
    char buffer[2048];
    const auto result = fmt::vformat_to_n(buffer, sizeof(buffer) - 1, format, args);
    const std::size_t length = (std::min)(result.size, sizeof(buffer) - 1);
    buffer[length] = '\0';
    const Entry e{
        .message = buffer,
        .message_len = length,
        .timestamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - logging_instance->time_origin),
        .log_class = Class::Common,
        .log_level = Level::Critical,
        .filename = TrimSourcePath(filename),
        .function = function,
        .line_num = line_num,
    };
    logging_instance->file_backend->Write(e); // (Critical: written here, after the queued lines)
    logging_instance->file_backend->Flush();
#endif
}

void StderrLine(std::string_view line) {
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    if (logging_instance && logging_instance->file_backend) {
        logging_instance->file_backend->StderrLine(line);
        return;
    }
#endif
    std::fwrite(line.data(), 1, line.size(), stderr);
}

void SetFileWrites(bool on) {
    file_writes.store(on, std::memory_order_release);
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    if (logging_instance && logging_instance->file_backend)
        logging_instance->file_backend->SetWanted(on);
#endif
}

bool FileWrites() noexcept {
    return file_writes.load(std::memory_order_relaxed);
}

AsyncStats GetAsyncStats() {
    AsyncStats stats{};
#if !defined(__OPENORBIS__) || defined(__PROSPERO__)
    if (logging_instance && logging_instance->file_backend) {
        const auto& backend = *logging_instance->file_backend;
        stats.running = backend.async_running.load(std::memory_order_relaxed);
        stats.queued_lines = backend.queued_total.load(std::memory_order_relaxed);
        stats.dropped_lines = backend.dropped_total.load(std::memory_order_relaxed);
        stats.slowest_write_us = logging_instance->file_backend->slowest_pump_us.exchange(0, std::memory_order_relaxed);
    }
#endif
    return stats;
}

void SetGlobalFilter(const Filter& filter) {
    if (logging_instance)
        logging_instance->filter = filter;
}

void SetColorConsoleBackendEnabled(bool enabled) {
    if (logging_instance)
        logging_instance->color_console_backend.enabled = enabled;
}

void SetRingCapacity(std::size_t capacity) {
    if (!logging_instance)
        return;
    auto& ring = logging_instance->ring_backend;
    std::scoped_lock lock{ring.mutex};
    ring.capacity.store(capacity, std::memory_order_relaxed);
    while (ring.lines.size() > capacity) {
        ring.lines.pop_front();
    }
}

std::vector<RingLine> ReadRing(u64 after) {
    std::vector<RingLine> result;
    if (!logging_instance)
        return result;
    auto& ring = logging_instance->ring_backend;
    std::scoped_lock lock{ring.mutex};
    for (const RingLine& line : ring.lines) {
        if (line.sequence > after) {
            result.push_back(line);
        }
    }
    return result;
}

bool IsLevelEnabled(Class log_class, Level log_level) {
    return logging_instance && logging_instance->filter.CheckMessage(log_class, log_level);
}

void FmtLogMessageImpl(Class log_class, Level log_level, const char* filename, unsigned int line_num, const char* function, fmt::string_view format, const fmt::format_args& args) {
    if (logging_instance && logging_instance->filter.CheckMessage(log_class, log_level)) {
        auto const flush = ::Settings::values.log_flush_line.GetValue();
        char buffer[BUFSIZ];
        auto result = fmt::vformat_to_n(buffer, sizeof(buffer) - 1, format, args);
        Entry e{
            .message = nullptr,
            .message_len = 0,
            .timestamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - logging_instance->time_origin),
            .log_class = log_class,
            .log_level = log_level,
            .filename = TrimSourcePath(filename),
            .function = function,
            .line_num = line_num,
        };
        if (result.size <= sizeof(buffer) - 1) {
            buffer[(std::min)(result.size, sizeof(buffer) - 1)] = '\0';
            e.message = buffer;
            e.message_len = (std::min)(result.size, sizeof(buffer) - 1);
            logging_instance->ForEachBackend([=](Backend& backend) {
                backend.Write(e);
                if (flush) backend.Flush();
            });
        } else {
            std::string s = fmt::vformat(format, args);
            e.message = s.c_str();
            e.message_len = s.size();
            logging_instance->ForEachBackend([=](Backend& backend) {
                backend.Write(e);
                if (flush) backend.Flush();
            });
        }
    }
}
} // namespace Common::Log
