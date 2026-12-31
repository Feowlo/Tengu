// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// EglantinePS5 (close time, DM_VK_PCACHE_PARK_ASYNC): the NVN direct replay's last pipeline cache
// save, written after the device is gone. The park (vka_pso.c save_park) copies the cache into
// memory while the device still exists and hands the copy here; one writer thread writes each
// copy to <file>.tmp and renames it over the file, in the order they came, so the file is always
// the old cache or the new one whole. This file is not part of the replay's library: its state
// outlives nvn_direct_reset (nvn_reset.c), which returns the library's variables to their initial
// values when a game stops, possibly while a write is still under way.
//
// Waited for (eden_nvn_saves_wait, Vulkan::WaitNvnDirectSaves): by the next game's cache opening
// (vka_pso.c pc_open_once), which reads the same file, and by the front end before the process
// ends or hands over to a fresh one (headless/main.cpp).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "common/logging.h"
#include "common/thread.h"

namespace {
struct Job {
    std::string path;
    void* data;
    std::size_t size;
    const char* what;
};
std::mutex g_mutex;              // the queue, and who runs the writer
std::deque<Job> g_jobs;
std::thread g_writer;            // runs while there are jobs; joined by the next start or a wait
bool g_writer_running = false;

void Write(const Job& job) {
    const auto start = std::chrono::steady_clock::now();
    const std::string tmp = job.path + ".tmp";
    bool ok = false;
    if (std::FILE* file = std::fopen(tmp.c_str(), "wb")) {
        // In pieces: a short write is noticed where it happens.
        const auto* bytes = static_cast<const unsigned char*>(job.data);
        constexpr std::size_t kPiece = std::size_t{4} << 20;
        ok = true;
        for (std::size_t at = 0; ok && at < job.size; at += kPiece) {
            const std::size_t piece = std::min(kPiece, job.size - at);
            ok = std::fwrite(bytes + at, 1, piece, file) == piece;
        }
        ok = std::fclose(file) == 0 && ok;
    }
    if (ok) ok = std::rename(tmp.c_str(), job.path.c_str()) == 0;
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (ok) {
        LOG_INFO(Render_NvnDirect, "[dm] [vk] {}: {} bytes written to {} in the background in {:.0f} ms "
                 "(DM_VK_PCACHE_PARK_ASYNC)", job.what, job.size, job.path, ms);
    } else {
        std::remove(tmp.c_str());  // the file keeps its earlier cache
        // The next opening is told: what was marked as being in this copy is not (vka_pso.c pc_open_once).
        if (std::FILE* note = std::fopen((job.path + ".lost").c_str(), "wb")) std::fclose(note);
        LOG_ERROR(Render_NvnDirect, "[dm] [RED] {} not written to {} ({} bytes, {:.0f} ms): the file keeps its "
                  "earlier contents", job.what, job.path, job.size, ms);
    }
}

void WriterMain() {
    Common::SetCurrentThreadName("vk-pcache-bg");
    for (;;) {
        Job job;
        {
            std::scoped_lock lock{g_mutex};
            if (g_jobs.empty()) {
                g_writer_running = false;
                return;
            }
            job = g_jobs.front();
            g_jobs.pop_front();
        }
        Write(job);
        std::free(job.data);
    }
}
} // namespace

// Takes `data` (malloc'd, freed here once written): 1. 0: not taken (no thread), the caller keeps it.
extern "C" int eden_nvn_save_background(const char* path, void* data, std::size_t size, const char* what) {
    if (!path || !*path || !data || !size) return 0;
    std::thread finished;
    {
        std::scoped_lock lock{g_mutex};
        g_jobs.push_back(Job{path, data, size, what ? what : "file"});
        if (g_writer_running) return 1;
        finished = std::move(g_writer);  // (a writer that ran out of jobs: joined below)
        try {
            g_writer = std::thread(WriterMain);
            g_writer_running = true;
        } catch (...) {
            g_jobs.pop_back();
            g_writer = std::move(finished);
            return 0;
        }
    }
    if (finished.joinable()) finished.join();
    return 1;
}

// Every copy handed over is in its file when this returns.
extern "C" void eden_nvn_saves_wait(void) {
    const auto start = std::chrono::steady_clock::now();
    std::thread writer;
    bool waited = false;
    {
        std::scoped_lock lock{g_mutex};
        waited = g_writer_running;
        writer = std::move(g_writer);
    }
    if (writer.joinable()) writer.join();
    if (waited) {
        LOG_INFO(Render_NvnDirect, "[dm] [vk] waited {:.0f} ms for the background save of the last game's "
                 "pipeline cache (DM_VK_PCACHE_PARK_ASYNC)",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
}

namespace Vulkan {
void WaitNvnDirectSaves() {
    eden_nvn_saves_wait();
}
} // namespace Vulkan
