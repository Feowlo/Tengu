// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of log_caps.h: a stream past its cap starts over and keeps one previous copy, a log
// over its cap is cut to its last part, the start-up pass keeps the newest crash sets (and a
// consistent crash-index.txt), one perf map, the folders within their budgets, and leaves
// everything else alone.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "log_caps.h"

namespace {
std::string Read(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}
void Write(const std::string& path, const std::string& text, long long age_seconds = 0) {
    std::ofstream(path, std::ios::binary) << text;
    if (age_seconds != 0) {
        const time_t when = std::time(nullptr) - age_seconds;
        const timeval times[2] = {{when, 0}, {when, 0}};
        assert(utimes(path.c_str(), times) == 0);
    }
}
bool Exists(const std::string& path) {
    struct stat info {};
    return stat(path.c_str(), &info) == 0;
}
std::string Lines(int count, const char* word) {
    std::string text;
    for (int i = 0; i < count; ++i) text += std::string(word) + " " + std::to_string(i) + "\n";
    return text;
}
} // namespace

int main() {
    char pattern[] = "/tmp/eden-log-caps-XXXXXX";
    const char* made = mkdtemp(pattern);
    assert(made != nullptr);
    const std::string root = made, logs = root + "/logs", user = root + "/user";
    assert(mkdir(logs.c_str(), 0777) == 0 && mkdir(user.c_str(), 0777) == 0);
    assert(mkdir((user + "/log").c_str(), 0777) == 0 && mkdir((user + "/dump").c_str(), 0777) == 0);

    // A stream past its cap: copied to its previous file, started over on the same descriptor.
    {
        const std::string path = logs + "/stderr.log", previous = logs + "/stderr.prev.log";
        std::FILE* stream = std::fopen(path.c_str(), "w");
        assert(stream != nullptr);
        static char buffer[4096];
        std::setvbuf(stream, buffer, _IOFBF, sizeof(buffer));
        unsigned rotations = 0;
        std::fputs(Lines(100, "early").c_str(), stream);
        std::fflush(stream);
        assert(Eden::LogCaps::RotateStream(stream, path, previous, 64 * 1024, rotations) == 0);
        std::fputs(Lines(10000, "line").c_str(), stream);  // ~100 KiB, partly still buffered
        assert(Eden::LogCaps::RotateStream(stream, path, previous, 64 * 1024, rotations) == 1);
        assert(rotations == 1);
        std::fputs("after the rotation\n", stream);
        std::fflush(stream);
        const std::string kept = Read(previous), now = Read(path);
        assert(kept.find("early 0\n") == 0 && kept.find("line 9999\n") != std::string::npos);
        assert(now.find("[log] stderr.log reached its cap of 64 KiB (1 times this session)") == 0);
        assert(now.find("stderr.prev.log") != std::string::npos);
        assert(now.find("after the rotation\n") != std::string::npos && now.size() < 1024);
        assert(now.find('\0') == std::string::npos);  // no hole where the old offset was
        assert(!Exists(previous + ".part"));
        std::fclose(stream);
    }

    // A log over its cap: its last part stays, from a line start.
    {
        Eden::LogCaps::Summary summary;
        const std::string path = root + "/trim.txt";
        Write(path, Lines(20000, "eden"));
        assert(Eden::LogCaps::TrimToTail(path, 32 * 1024, summary));
        const std::string text = Read(path);
        assert(text.find("[log] cut at start to its cap of 32 KiB") == 0);
        assert(text.size() <= 32 * 1024 && text.find("eden 19999\n") != std::string::npos);
        assert(!Eden::LogCaps::TrimToTail(path, 32 * 1024, summary));  // within its cap now
        const std::size_t second = text.find('\n') + 1;
        assert(text.compare(second, 5, "eden ") == 0);
        assert(summary.trimmed == 1);
    }

    // The start-up pass.
    {
        // Seven crash sets (one of them not in the index: an orphan), the oldest first.
        const char* stamps[] = {"20261201-100000", "20261202-100000", "20261203-100000", "20261204-100000",
                                "20261205-100000", "20261206-100000", "20261207-100000"};
        std::string index;
        for (int i = 0; i < 7; ++i) {
            const std::string stem = std::string("crash-") + stamps[i];
            const long long age = (7 - i) * 3600;
            Write(logs + "/" + stem + ".txt", "report\n", age);
            Write(logs + "/" + stem + "-stderr.log", "stderr\n", age);
            if (i != 2) index += stem + "\n";
        }
        Write(logs + "/crash-index.txt", index);
        Write(logs + "/crash-note.txt", "crash-20261207-100000.txt 1\n");
        // Perf maps of three runs, outputs by process, stale and fresh fixed-name outputs.
        Write(logs + "/perf-100.map", "a\n", 300);
        Write(logs + "/perf-200.map", "b\n", 200);
        Write(logs + "/perf-300.map", "c\n", 100);
        for (int i = 0; i < 20; ++i) Write(logs + "/mkw-sample-" + std::to_string(i) + "-6.bin", "s", 1000 - i);
        Write(logs + "/samples.bin", "old", 8 * 86400);
        Write(logs + "/sched-trace.bin", "new");
        Write(logs + "/stderr.prev.log.part", "left over");
        Write(logs + "/stderr.log", Lines(20000, "live"));  // this session's: never cut here
        Write(logs + "/heap.prev.log", Lines(20000, "heap"));
        Write(logs + "/mkw-profile-arm.txt", "1 6 12000\n");
        // Shots over their budget, and a marker file there.
        assert(mkdir((logs + "/shots").c_str(), 0777) == 0);
        for (int i = 0; i < 10; ++i) Write(logs + "/shots/shot-" + std::to_string(i) + ".bmp", std::string(1000, 'x'), 100 - i);
        Write(logs + "/shots/slow", "");
        // Eden's log folder: a dump folder no run wrote for weeks, a fresh one, frame-time records.
        assert(mkdir((user + "/log/spv").c_str(), 0777) == 0 && mkdir((user + "/log/spv_dkb").c_str(), 0777) == 0);
        Write(user + "/log/spv/a.spv", "old", 30 * 86400);
        Write(user + "/log/spv_dkb/b.spv", "new");
        Write(user + "/log/eden_log.txt.old.txt", Lines(20000, "old"));
        Write(user + "/dump/0100000000000000_00000000000000aa.spv", "dump", 30 * 86400);
        assert(mkdir((user + "/dump/0100000000000000").c_str(), 0777) == 0);
        Write(user + "/dump/0100000000000000/romfs.bin", "the user's", 30 * 86400);

        Eden::LogCaps::Caps caps;
        caps.eden_log = caps.stderr_log = caps.heap_log = caps.boot_trace = caps.text = 32 * 1024;
        caps.shots = 5000;
        const Eden::LogCaps::Summary summary =
            Eden::LogCaps::Clean(logs, user, caps, logs + "/crash-20261202-100000.txt");
        const std::string line = summary.Line(caps);
        std::printf("logs: %s\n", line.c_str());

        // The five newest (the orphan among them), and the announced one although older.
        for (int i = 0; i < 7; ++i) {
            const std::string stem = std::string("crash-") + stamps[i];
            const bool kept = i >= 1;
            assert(Exists(logs + "/" + stem + ".txt") == kept);
            assert(Exists(logs + "/" + stem + "-stderr.log") == kept);
        }
        assert(Read(logs + "/crash-index.txt") ==
               "crash-20261202-100000\ncrash-20261203-100000\ncrash-20261204-100000\n"
               "crash-20261205-100000\ncrash-20261206-100000\ncrash-20261207-100000\n");
        assert(summary.crash_sets == 6);
        assert(Exists(logs + "/crash-note.txt"));  // (not a crash set's file)
        assert(!Exists(logs + "/perf-100.map") && !Exists(logs + "/perf-200.map") && Exists(logs + "/perf-300.map"));
        int samples = 0;
        for (int i = 0; i < 20; ++i) samples += Exists(logs + "/mkw-sample-" + std::to_string(i) + "-6.bin");
        assert(samples == 16 && Exists(logs + "/mkw-sample-19-6.bin") && !Exists(logs + "/mkw-sample-0-6.bin"));
        assert(!Exists(logs + "/samples.bin") && Exists(logs + "/sched-trace.bin"));
        assert(!Exists(logs + "/stderr.prev.log.part"));
        assert(Read(logs + "/stderr.log").size() > 32 * 1024);
        assert(Read(logs + "/heap.prev.log").size() <= 32 * 1024);
        assert(Read(logs + "/mkw-profile-arm.txt") == "1 6 12000\n");
        int shots = 0;
        for (int i = 0; i < 10; ++i) shots += Exists(logs + "/shots/shot-" + std::to_string(i) + ".bmp");
        assert(shots == 5 && Exists(logs + "/shots/shot-9.bmp") && Exists(logs + "/shots/slow"));
        assert(!Exists(user + "/log/spv") && Exists(user + "/log/spv_dkb/b.spv"));
        assert(Read(user + "/log/eden_log.txt.old.txt").size() <= 32 * 1024);
        assert(!Exists(user + "/dump/0100000000000000_00000000000000aa.spv"));
        assert(Exists(user + "/dump/0100000000000000/romfs.bin"));
        assert(line.find("kept 6 crash sets (of 5)") == 0);

        // A run whose game would not stop: its logs under names of their own, only when its note is there.
        const std::string note = logs + "/stop-limit.txt";
        Write(user + "/log/eden_log.txt", "eden\n");
        Write(logs + "/alive.txt", "state=restart\n");
        const std::string live = Read(logs + "/stderr.log");
        assert(Eden::LogCaps::KeepStopped(logs, user + "/log", note) == 0 && Exists(logs + "/stderr.log"));
        Write(note, "1\n");
        assert(Eden::LogCaps::KeepStopped(logs, user + "/log", note) == 3);
        assert(!Exists(logs + "/stderr.log") && Read(logs + "/stopped-stderr.log") == live);
        assert(!Exists(user + "/log/eden_log.txt") && Read(logs + "/stopped-eden_log.txt") == "eden\n");
        assert(Read(logs + "/alive.txt") == "state=restart\n" && Read(logs + "/stopped-alive.txt") == "state=restart\n");
        assert(Exists(note)); // (main.cpp takes it away once it has said so)
        std::remove((logs + "/stopped-stderr.log").c_str());

        // A second pass changes nothing.
        const Eden::LogCaps::Summary again =
            Eden::LogCaps::Clean(logs, user, caps, logs + "/crash-20261202-100000.txt");
        assert(again.removed == 0 && again.trimmed == 0 && again.crash_sets == 6);

        // No time to remove anything: the start leaves the old pictures, the background pass takes them, except one
        // that was written again meanwhile.
        for (int i = 0; i < 4; ++i) Write(logs + "/shots/old-" + std::to_string(i) + ".bmp", "x", 30 * 86400);
        Eden::LogCaps::Caps hurried = caps;
        hurried.delete_ms = 0;
        const Eden::LogCaps::Summary left =
            Eden::LogCaps::Clean(logs, user, hurried, logs + "/crash-20261202-100000.txt");
        assert(left.later.size() == 4 && left.removed == 0 && Exists(logs + "/shots/old-0.bmp"));
        assert(left.Line(hurried).find("4 more go in the background") != std::string::npos);
        Write(logs + "/shots/old-2.bmp", "new");
        assert(Eden::LogCaps::RemoveLater(left.later, 0) == 3);
        assert(!Exists(logs + "/shots/old-0.bmp") && Read(logs + "/shots/old-2.bmp") == "new");
    }
    std::string command = "rm -rf '" + root + "'";
    (void)std::system(command.c_str());
    std::puts("log caps: ok");
    return 0;
}
