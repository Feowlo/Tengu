// SPDX-License-Identifier: GPL-3.0-or-later
// EDEN_SHOT_EVERY_S=<seconds> (off by default): a small screenshot of the presented frame every
// <seconds>, written to /data/Tengu/logs/shots/shot-<seconds since boot>.bmp (480x270, BGRA),
// so remote test scripts can see which menu or scene the game shows. Uses the renderer's own
// screenshot request (one frame renders a second time into a buffer: a small stall, diagnostic only).
// A file "slow" in the folder spaces them 30 s apart from then on. The folder keeps the newest
// EDEN_SHOT_KEEP_MIB of pictures (256; WriteBmp, log_caps.h). Start after the GPU starts; Stop before the system shuts down (the renderer goes away then).
//
// Broken frames (a racing game: for single frames or seconds the 3D scene is static or one flat
// colour under an intact HUD) are found here, so a run counts them without a person at the TV:
// every screenshot is measured (video_core/frame_noise.h) and logged on stderr as one line
//   EDEN_SHOT t=<s> file=<name or -> k=<place in its burst> noise=<blocks over 40>/<blocks>
//     over24=<n> flat=<one-colour blocks> mean=<mean luma step> step=<mean change from the frame
//     before in the burst> broken=<0|1> why=<static|flat|->
// broken=1: static over 8 % of the picture, or a fifth of the picture more of it one flat colour
// than the frame before of the same burst (and the picture not black: a loading screen).
//   EDEN_SHOT_BURST=<frames> (0): every EDEN_SHOT_BURST_EVERY_S seconds (30), and right after a
//     broken screenshot (at most EDEN_SHOT_BURST_ON_BROKEN times a run, 8), that many CONSECUTIVE
//     presented frames are taken and measured. Their pictures are kept as burst-<s>-<k>.bmp only
//     for broken frames and the frame before and after each (EDEN_SHOT_BURST_KEEP=all: every one).
//   EDEN_SHOT_BURST_MODE=present: a burst is EVERY presented frame, EDEN_SHOT_BURST of them. A
//     burst of screenshots is not that: each screenshot draws its frame a second time and waits
//     for the GPU, and the pictures came 41-44 ms apart (every second or third frame). Here each
//     present scales its composed frame down into a ring of pictures in its own command buffer
//     (RendererBase::PresentCaptureStart: no second draw, no wait), and this thread takes them
//     from the ring, measures them and keeps the pictures as above. The lines then end with
//     " present=<renderer's present> guest=<the game's frame> dt_us=<since the picture before>":
//     a present number left out is a present the ring had no room for (lost=, EDEN_SHOT_PRESENT_RING,
//     32 pictures), a guest number left out a game frame never shown, one twice a frame shown
//     twice. The burst's last line gives the cost: EDEN_SHOT_PRESENT frames=.. lost=..
//     record_us=<CPU time a present spent recording its capture>.
//   EDEN_SHOT_SOURCE=scanout: each picture also comes from the swapchain image the frame went to
//     (the VideoOut buffer the display scans out), read back after its present: scan-<...>.bmp
//     beside it for the pictures kept, and on the line " | scanout ..." how the display's buffer and
//     the frame the renderer composed for it compare at full size. differ=0 with noise in both: the
//     frame was broken before the present; differ>0 or changed_while_shown>0: the present path.
//   EDEN_SHOT_RTDUMP=<MiB> (off): after a broken frame (a screenshot's or a burst's; the first
//     EDEN_SHOT_RTDUMP_N of a run, 3) the replay's GPU-written colour images are read back into
//     /data/Tengu/logs/rtdump/<n> (up to that many MiB each), to find the first wrong
//     render target. The dump is of the frame the replay is at when the GPU is next idle, one to
//     three frames after the broken one: its window texture (the RGBA8 image of the presented
//     size) tells whether that frame was broken too.
//   EDEN_SHOT_WIDTH=<pixels> (480; 320 to 2560, 16:9): the pictures' width, for details like noise on hair.
//     1280 is 3.7 MB a picture: with EDEN_SHOT_EVERY_S=5 or more.
// a test tool of the author's measures the same on a PC from the pictures.
#pragma once
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "live_switches.h"
#include "core/frontend/framebuffer_layout.h"
#include "log_caps.h"
#include "storage_writes.h"
#include "video_core/frame_noise.h"
#include "video_core/renderer_base.h"

#if defined(__PROSPERO__)
extern "C" void nvn_direct_rtdump_request(const char* dir, unsigned max_mib); // nvn_present.c
#endif

namespace Eden::Shots {
inline std::atomic<bool> g_stop{false};
inline std::thread g_thread;

inline void WriteBmp(const std::string& path, const std::vector<std::uint8_t>& bgra, std::uint32_t w,
                     std::uint32_t h) {
    std::FILE* const file = std::fopen(path.c_str(), "wb");
    if (!file) {
        return;
    }
    const std::uint32_t image = w * h * 4;
    std::uint8_t header[54]{};
    auto put32 = [&](int at, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) header[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
    };
    header[0] = 'B';
    header[1] = 'M';
    put32(2, 54 + image);
    put32(10, 54);
    put32(14, 40);
    put32(18, w);
    put32(22, static_cast<std::uint32_t>(-static_cast<std::int32_t>(h)));  // top-down rows
    header[26] = 1;
    header[28] = 32;
    put32(34, image);
    // (one write: storage_writes.h; stdio may write a picture in many pieces of its buffer's size)
    std::vector<std::uint8_t> whole(sizeof(header) + image);
    std::memcpy(whole.data(), header, sizeof(header));
    std::memcpy(whole.data() + sizeof(header), bgra.data(), image);
    const auto began = std::chrono::steady_clock::now();
    unsigned writes = 0;
    for (std::size_t done = 0; done < whole.size(); ++writes) {
        const auto count = ::write(fileno(file), whole.data() + done, whole.size() - done);
        if (count <= 0) break;
        done += static_cast<std::size_t>(count);
    }
    std::fclose(file);
    Eden::StorageWrites::Wrote("shots", whole.size(), writes, static_cast<std::uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - began).count()));
    // (EglantinePS5) The folder's pictures within EDEN_SHOT_KEEP_MIB (256 MiB; log_caps.h): a 24 h
    // run took thousands. Every 16th picture, the oldest go (other files there, "slow", stay).
    static unsigned written = 0;
    if (++written % 16 == 0) {
        static const std::uint64_t budget = Eden::LogCaps::Read().shots;
        if (const auto slash = path.rfind('/'); slash != std::string::npos) {
            Eden::LogCaps::Summary pruned;
            Eden::LogCaps::PruneTree(path.substr(0, slash), budget, 0, pruned, Eden::LogCaps::IsBmp);
            if (pruned.removed != 0)
                std::fprintf(stderr, "EDEN_SHOT kept within %llu MiB: %u older pictures removed\n",
                             static_cast<unsigned long long>(budget >> 20), pruned.removed);
        }
    }
}

inline std::uint32_t Width() {
    const char* const text = std::getenv("EDEN_SHOT_WIDTH");
    return static_cast<std::uint32_t>(std::clamp(text != nullptr ? std::atoi(text) : 480, 320, 2560)) / 32 * 32;
}

inline void Start(VideoCore::RendererBase& renderer, const char* dir) {
    const char* const value = std::getenv("EDEN_SHOT_EVERY_S");
    const double every = value ? std::atof(value) : 0.0;
    if (every <= 0.0 || g_thread.joinable()) {
        return;
    }
    g_stop = false;
    g_thread = std::thread([&renderer, every, logs = std::string{dir}, folder = std::string{dir} + "/shots"] {
        (void)mkdir(folder.c_str(), 0777);
        const std::uint32_t w = Width(), h = w * 9 / 16;
        const auto layout = Layout::DefaultFrameLayout(w, h);
        const auto boot = std::chrono::steady_clock::now();
        const auto number = [](const char* name, double fallback) {
            const char* const text = std::getenv(name);
            return text != nullptr && text[0] != '\0' ? std::atof(text) : fallback;
        };
        const int burst_frames = static_cast<int>(number("EDEN_SHOT_BURST", 0));
        const double burst_every = number("EDEN_SHOT_BURST_EVERY_S", 30);
        int bursts_on_broken = static_cast<int>(number("EDEN_SHOT_BURST_ON_BROKEN", 8));
        const char* const keep_text = std::getenv("EDEN_SHOT_BURST_KEEP");
        const bool keep_all = keep_text != nullptr && std::strcmp(keep_text, "all") == 0;
        const char* const mode_text = std::getenv("EDEN_SHOT_BURST_MODE");
        const bool every_present = mode_text != nullptr && std::strcmp(mode_text, "present") == 0;
        const char* const source = std::getenv("EDEN_SHOT_SOURCE");
        const bool scanout = source != nullptr && (std::strcmp(source, "scanout") == 0 ||
                                                   std::strcmp(source, "both") == 0);
        const unsigned rtdump_mib = static_cast<unsigned>(number("EDEN_SHOT_RTDUMP", 0));
        int rtdumps_left = rtdump_mib != 0 ? static_cast<int>(number("EDEN_SHOT_RTDUMP_N", 3)) : 0, rtdumps = 0;
        const auto rtdump = [&](const std::string& after) {
            if (rtdumps_left <= 0) {
                return;
            }
            --rtdumps_left;
            ++rtdumps;
#if defined(__PROSPERO__)
            const std::string top = logs + "/rtdump", rt = top + "/" + std::to_string(rtdumps);
            (void)mkdir(top.c_str(), 0777);
            (void)mkdir(rt.c_str(), 0777);
            nvn_direct_rtdump_request(rt.c_str(), rtdump_mib);
            std::fprintf(stderr, "EDEN_SHOT render-target dump asked into %s after %s (up to %u MiB)\n",
                         rt.c_str(), after.c_str(), rtdump_mib);
#else
            (void)after;
#endif
        };
        // Never freed: a request still pending at Stop may be filled (and its callback run) later.
        struct Shared {
            std::vector<std::uint8_t> pixels;
            VideoCore::RendererBase::ScanoutShot scan;
            std::mutex mutex;
            std::condition_variable wake;
            bool done = false;
        };
        auto* const shared = new Shared;
        shared->pixels.resize(std::size_t{w} * h * 4);
        // One screenshot: false when stopping (nothing more is asked for then).
        const auto take = [&]() -> bool {
            // The request before is cleared right after its callback: a moment.
            for (int i = 0; i < 500 && renderer.IsScreenshotPending() && !g_stop; ++i) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            if (g_stop) {
                return false;
            }
            {
                std::lock_guard lock(shared->mutex);
                shared->done = false;
            }
            shared->scan.pixels.clear();
            for (;;) {
                renderer.WantScanoutShot(scanout ? &shared->scan : nullptr);
                if (renderer.RequestScreenshot(shared->pixels.data(), [shared](bool) {
                        std::lock_guard lock(shared->mutex);
                        shared->done = true;
                        shared->wake.notify_one();
                    }, layout)) {
                    break;
                }
                // Another requester's screenshot is in progress: after it.
                renderer.WantScanoutShot(nullptr);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                if (g_stop) {
                    return false;
                }
            }
            std::unique_lock lock(shared->mutex);
            // Filled on the renderer's next frame; none while loading or stopping: wait in short
            // steps so Stop is never held up.
            while (!shared->done && !g_stop) {
                shared->wake.wait_for(lock, std::chrono::milliseconds(200));
            }
            return shared->done;
        };
        struct Picture {
            std::vector<std::uint8_t> pixels, scan;
            std::string name; // without folder and prefix: "0117" or "0117-003"
            bool broken = false, written = false, valid = false;
        };
        const auto write = [&](Picture& picture, const char* prefix) {
            if (!picture.valid || picture.written) {
                return;
            }
            picture.written = true;
            WriteBmp(folder + "/" + prefix + picture.name + ".bmp", picture.pixels, w, h);
            if (!picture.scan.empty()) {
                WriteBmp(folder + "/scan-" + picture.name + ".bmp", picture.scan, w, h);
            }
        };
        // Measures the screenshot just taken into `now` and logs its line.
        std::string line_tail; // (the present capture's figures of the picture being measured)
        const auto measure = [&](Picture& now, const Picture* before, double at, int k,
                                 std::uint32_t flat_before, std::uint32_t* flat_out) {
            namespace Noise = VideoCore::FrameNoise;
            now.pixels = shared->pixels;
            now.scan = shared->scan.pixels;
            now.valid = true;
            now.written = false;
            const Noise::Noise noise = Noise::Measure(now.pixels.data(), w, h, std::size_t{w} * 4, 8);
            double step = -1.0;
            if (before != nullptr && before->valid) {
                std::uint64_t sum = 0;
                for (std::size_t i = 0; i < now.pixels.size(); i += 4) {
                    sum += static_cast<std::uint64_t>(
                        std::abs(Noise::Luma(&now.pixels[i]) - Noise::Luma(&before->pixels[i])));
                }
                step = static_cast<double>(sum) / (w * h);
            }
            const bool is_static = noise.Broken();
            // (not a black picture: a loading screen is flat too)
            std::uint64_t light = 0;
            for (std::size_t i = 0; i < now.pixels.size(); i += 4) {
                light += static_cast<std::uint64_t>(Noise::Luma(&now.pixels[i]));
            }
            const bool is_flat = before != nullptr && before->valid && light >= std::uint64_t{24} * w * h &&
                                 noise.flat > flat_before + noise.blocks / 5;
            now.broken = is_static || is_flat;
            *flat_out = noise.flat;
            char line[640];
            int used = std::snprintf(line, sizeof(line),
                                     "EDEN_SHOT t=%.2f file=%s k=%d noise=%u/%u over24=%u flat=%u mean=%.1f "
                                     "step=%.1f broken=%d why=%s",
                                     at, now.name.c_str(), k, noise.over40, noise.blocks, noise.over24,
                                     noise.flat, static_cast<double>(noise.mean), step, now.broken ? 1 : 0,
                                     is_static ? "static" : is_flat ? "flat" : "-");
            if (scanout && used > 0 && static_cast<std::size_t>(used) < sizeof(line)) {
                const auto& s = shared->scan;
                if (s.pixels.empty()) {
                    std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
                                  " | scanout none");
                } else {
                    const Noise::Noise small =
                        Noise::Measure(s.pixels.data(), w, h, std::size_t{w} * 4, 8);
                    std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
                                  " | scanout image=%u %ux%u small_noise=%u/%u full_noise=%u/%u "
                                  "frame_full_noise=%u/%u compared=%d differ=%llu/%llu bad_blocks=%u "
                                  "largest=%u changed_while_shown=%d(image %u)",
                                  s.image_index, s.width, s.height, small.over40, small.blocks,
                                  s.scanout_over40, s.scanout_blocks, s.frame_over40, s.frame_blocks,
                                  s.compared ? 1 : 0, static_cast<unsigned long long>(s.differing),
                                  static_cast<unsigned long long>(s.compared_pixels), s.bad_blocks,
                                  s.largest, s.changed_while_shown, s.changed_index);
                }
            }
            std::fprintf(stderr, "%s%s\n", line, line_tail.c_str());
        };
        const auto seconds = [&] {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - boot).count();
        };
        // A burst of consecutive presented frames; false when stopping.
        std::uint64_t broken_frames = 0, burst_frames_taken = 0;
        const auto burst = [&](double at) -> bool {
            Picture before, now;
            bool keep_next = false;
            std::uint32_t flat = 0;
            VideoCore::RendererBase::PresentPicture picture;
            while (every_present && renderer.PresentCaptureNext(picture)) {
                // (pictures a burst before left in the ring: not this burst's)
            }
            const bool presents = every_present &&
                                  renderer.PresentCaptureStart(static_cast<std::uint32_t>(burst_frames), w, h);
            std::uint64_t time_before = 0, lost0 = 0, record0 = 0;
            int taken = 0;
            for (int k = 0; k < burst_frames; ++k) {
                if (presents) {
                    // The next picture of the ring, once the GPU has written it (a few presents
                    // after its own); given up after 2 s without one (the game stopped presenting).
                    int waited = 0;
                    while (!renderer.PresentCaptureNext(picture) && !g_stop && waited < 2000) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        waited += 2;
                    }
                    if (g_stop) {
                        return false;
                    }
                    if (waited >= 2000 || picture.pixels.size() != shared->pixels.size()) {
                        break;
                    }
                    shared->pixels = picture.pixels;
                    shared->scan.pixels.clear();
                    char tail[160];
                    std::snprintf(tail, sizeof(tail), " present=%llu guest=%llu dt_us=%lld",
                                  static_cast<unsigned long long>(picture.present),
                                  static_cast<unsigned long long>(picture.guest_frame),
                                  time_before != 0
                                      ? static_cast<long long>((picture.time_ns - time_before) / 1000)
                                      : -1LL);
                    line_tail = tail;
                    time_before = picture.time_ns;
                    if (taken++ == 0) {
                        lost0 = picture.lost;
                        record0 = picture.record_ns;
                    }
                } else if (!take()) {
                    return false;
                }
                char name[64];
                std::snprintf(name, sizeof(name), "%04d-%03d", static_cast<int>(at), k);
                now.name = name;
                measure(now, &before, seconds(), k, flat, &flat);
                ++burst_frames_taken;
                broken_frames += now.broken;
                if (now.broken) {
                    write(before, "burst-");
                    rtdump(now.name);
                }
                if (now.broken || keep_next || keep_all) {
                    write(now, "burst-");
                }
                keep_next = now.broken;
                std::swap(before, now);
            }
            line_tail.clear();
            if (presents) {
                // (lost: presents of this burst that found the ring full; its first picture's
                // own recording is not in record_us)
                std::fprintf(stderr, "EDEN_SHOT_PRESENT frames=%d of %d lost=%llu record_us=%.1f\n", taken,
                             burst_frames, static_cast<unsigned long long>(picture.lost - lost0),
                             taken > 1 ? static_cast<double>(picture.record_ns - record0) / 1000.0 / (taken - 1)
                                       : 0.0);
            } else if (every_present) {
                std::fprintf(stderr, "EDEN_SHOT_PRESENT not available in this renderer: screenshots instead\n");
            }
            std::fprintf(stderr, "EDEN_SHOT_BURSTS frames=%llu broken=%llu\n",
                         static_cast<unsigned long long>(burst_frames_taken),
                         static_cast<unsigned long long>(broken_frames));
            return true;
        };
        // A file named "slow" in the folder (the test runner writes it once it has found its way
        // through the menus) spaces the screenshots 30 s apart from then on.
        const std::string slow_file = folder + "/slow";
        bool slow = false;
        double next_burst = burst_frames > 0 ? burst_every : 1e300;
        double next_shot = every;
        while (!g_stop) {
            // Until the next screenshot or the next burst, whichever is first (in steps, for Stop).
            const double wait = (std::min)(next_shot, next_burst) - seconds();
            if (wait > 0.0) {
                Eden::LiveSwitches::Look(logs + "/live.txt");
                std::this_thread::sleep_for(std::chrono::duration<double>((std::min)(wait, 0.5)));
                continue;
            }
            if (!slow) {
                struct stat info {};
                slow = stat(slow_file.c_str(), &info) == 0;
            }
            const double at = seconds();
            bool broken = false;
            if (at >= next_shot) {
                next_shot = at + (slow ? 30.0 : every);
                if (renderer.IsScreenshotPending()) {
                    continue;
                }
                if (!take()) {
                    return;
                }
                Picture shot;
                char name[64];
                std::snprintf(name, sizeof(name), "%04d", static_cast<int>(at));
                shot.name = name;
                std::uint32_t flat = 0;
                measure(shot, nullptr, at, -1, 0, &flat);
                write(shot, "shot-");
                broken = shot.broken;
            }
            if (broken) {
                char name[64];
                std::snprintf(name, sizeof(name), "%04d", static_cast<int>(at));
                rtdump(name);
            }
            const bool on_broken = broken && burst_frames > 0 && bursts_on_broken > 0;
            if (on_broken || at >= next_burst) {
                bursts_on_broken -= on_broken ? 1 : 0;
                next_burst = at + burst_every;
                if (!burst(at)) {
                    return;
                }
            }
        }
    });
}

inline void Stop() {
    if (!g_thread.joinable()) {
        return;
    }
    g_stop = true;
    g_thread.join();
}
} // namespace Eden::Shots
