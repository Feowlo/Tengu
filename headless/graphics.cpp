// SPDX-License-Identifier: GPL-3.0-or-later
#include "../src/fastmem.h"
#include "performance.h"
#include "ordered_read_trace.h"
#include "assets_dir.h"
#include <glad/glad.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#if __has_include(<ps5_opengl_display_modes.h>)
#include <ps5_opengl_display_modes.h>  // the output's refresh rate (display_refresh.h)
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <iterator>
#include <vector>
#include <chrono>
#include <ctime>
#include <mutex>
#include <thread>
#include <string>
#include <condition_variable>
#include <cstring>
#include <time.h>
#include "hud.h"
#include "sensors.h"
#ifdef PS5_NATIVE
#include "achievement_popup.h"
#include "player_screen.h"
#endif
#include "boot_watch.h"
#include "network/network.h"
#include "loading_scene_glsl.h"
#include "loading_glyphs.h"
#include "preferences.h"
#include "diagnostics.h"
#include "display_refresh.h"
#include "graphics.h"
#include "closing.h"
#include "game_rates.h"
#include "video_presets.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/graphics_context.h"
#include "core/perf_stats.h"
#include "video_core/renderer_base.h"
#include "video_core/gpu_split.h"

// Match the SDK native application's shim: Mesa's C TLS is initialized by
// compiler-rt; it has no additional C++ per-thread initializer.
extern "C" void eden_glapi_tls_context_init() __asm__("_ZTH23_mesa_glapi_tls_Context");
extern "C" void eden_glapi_tls_context_init() {}
#ifdef PS5_NATIVE
extern "C" int sceSystemServiceHideSplashScreen(void);
#endif

namespace Eden {
#ifdef EDEN_PS5_VULKAN
void PresentVulkanLoading(VideoCore::RendererBase& renderer);
#endif
namespace {
int RoomPingMilliseconds() {
    const auto member = Network::GetRoomMember().lock();
    return member ? member->GetPingMilliseconds() : -1;
}
// What the loading screen's time carries for reduced motion (loading_scene.glsl): 1000 when the
// player turned it on in Settings > Accessibility, read once.
double LoadingCalm() {
    static const double calm = LoadPreferences().reduce_motion ? 1000.0 : 0.0;
    return calm;
}
std::atomic<bool> hud_enabled{true};
// What the overlay shows and where (hud.h; Settings > Video): its fields, its size and its corner.
// Read by the renderer thread, so they are set with the session's preferences as hud_enabled is.
std::atomic<uint32_t> hud_fields{kHudFieldDefault};
std::atomic<int> hud_size{0}, hud_corner{0};
// The session's measurement for the video preset it is recommended next time (video_presets.h):
// fed once a second by the Vulkan renderer's thread, taken at the end of the session by main.cpp.
std::mutex session_meter_mutex;
VideoPresets::SessionMeter session_meter;
GameRates::Meter rate_meter; // (with it, under session_meter_mutex)
// The meter's window of GPU timing is under way.
std::atomic<bool> meter_gpu_time{false};
// The GPU is timed only while the overlay is on and shows its share (hud_gpu_time.h), and in the
// meter's one window of a session.
void WantGpuTime() {
    Hud::gpu_time_wanted.store((hud_enabled.load(std::memory_order_relaxed) &&
                                (hud_fields.load(std::memory_order_relaxed) & kHudFieldGpu) != 0) ||
                                   meter_gpu_time.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
}
void LoadHudPreferences() {
    const auto preferences = PreferencesFor(session_title.load());
    hud_enabled.store(preferences.hud, std::memory_order_relaxed);
    hud_fields.store(static_cast<uint32_t>(preferences.hud_fields), std::memory_order_relaxed);
    hud_size.store(preferences.hud_size, std::memory_order_relaxed);
    hud_corner.store(preferences.hud_corner, std::memory_order_relaxed);
    WantGpuTime();
}
// The GPU's busy share since the previous call, from the scheduler's timestamps (hud_gpu_time.h):
// ~0u without them (the OpenGL renderer, a driver that refuses them, before the first results).
unsigned GpuBusyPercent() {
    static long long last_wall = 0;
    static unsigned long long last_busy = 0;
    if (Hud::gpu_time_failed.load(std::memory_order_relaxed) ||
        Hud::gpu_results.load(std::memory_order_relaxed) == 0) {
        last_wall = 0;
        return ~0u;
    }
    const long long now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const unsigned long long busy = Hud::gpu_busy_ns.load(std::memory_order_relaxed);
    const bool first = last_wall == 0;
    const long long wall = now - last_wall;
    const unsigned long long work = busy - last_busy;
    last_wall = now;
    last_busy = busy;
    return first ? ~0u : HudPercent(static_cast<long long>(work), wall);
}
// The game on the screen, for the log of the console's heat (sensors.h).
void PlaceSensors(double fps) {
    char title[24];
    std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(session_title.load(std::memory_order_relaxed)));
    Sensors::Place(title, fps);
}
// What the overlay's line says about the machine (hud.h, HudMachine). Read once a second with the
// emulation speed, and only for the fields shown, so a field that is off costs nothing.
HudMachine MachineNow(double fps) {
    HudMachine machine;
    PlaceSensors(fps);
    if (!hud_enabled.load(std::memory_order_relaxed)) return machine;
    const uint32_t fields = hud_fields.load(std::memory_order_relaxed);
    if (fields & kHudFieldCpu) machine.cpu = Performance::BusiestGuestCore();
    if (fields & kHudFieldGpu) machine.gpu = GpuBusyPercent();
    // The pool's largest free block, less the guest's headroom: what the caches see, and what the
    // next large allocation needs (performance.h, graphics_memory_free). Not known off the console.
    if (fields & kHudFieldMem)
        if (const auto pool = Performance::graphics_memory_free.load(std::memory_order_relaxed)) machine.memory_free = pool();
    if (fields & kHudFieldRes) {
        const uint64_t size = Hud::render_size.load(std::memory_order_relaxed);
        machine.render_width = static_cast<uint32_t>(size >> 32);
        machine.render_height = static_cast<uint32_t>(size);
    }
    if (fields & kHudFieldHeat) Sensors::Now().To(machine);
    return machine;
}
// The internal resolution this session draws at, as an index of kResolutionKeys: from Eden's own
// scale (UpdateRescalingInfo holds some titles at 1x whatever the setting says). -1: none of them.
int SessionResolution() {
    const auto& info = ::Settings::values.resolution_info;
    for (int i = 0; i < int(std::size(kResolutionKeys)); ++i)
        if (uint32_t(kResolutionUp[i]) == info.up_scale && uint32_t(kResolutionShift[i]) == info.down_shift) return i;
    return -1;
}
// Once a second on the Vulkan renderer's thread: the meter's numbers (video_presets.h). A second-generation
// title on the NVN direct renderer draws on queues the scheduler's timestamps do not see, so only
// first-generation titles are measured.
void MeterTick(double now, unsigned long long frames) {
    const uint64_t title = session_title.load(std::memory_order_relaxed);
    if (title) {
        std::scoped_lock lock{session_meter_mutex};
        rate_meter.Tick(now, frames);
    }
    if (!title || (title >> 56) != 0x01) return;
    unsigned long long free_bytes = 0;
    if (const auto pool = Performance::graphics_memory_free.load(std::memory_order_relaxed)) free_bytes = pool();
    const bool valid = !Hud::gpu_time_failed.load(std::memory_order_relaxed) &&
                       Hud::gpu_results.load(std::memory_order_relaxed) != 0;
    bool wants;
    {
        std::scoped_lock lock{session_meter_mutex};
        session_meter.Tick(now, Hud::gpu_busy_ns.load(std::memory_order_relaxed), valid, frames, free_bytes,
                           SessionResolution());
        wants = session_meter.WantsGpuTime(now);
    }
    if (wants != meter_gpu_time.load(std::memory_order_relaxed)) {
        meter_gpu_time.store(wants, std::memory_order_relaxed);
        WantGpuTime();
    }
}
HudClock vulkan_hud_clock;
// What the display is actually given: the guest's frames plus the ones frame generation
// adds (CountPresentedFrame(), hud.h).
HudClock vulkan_hud_output_clock;
// The present thread counts frames into it while the GPU thread reads it (frame generation).
std::mutex vulkan_hud_output_mutex;
HudSnapshot vulkan_hud;
double vulkan_hud_stats_time{}, vulkan_hud_speed{};
HudMachine vulkan_hud_machine;
// Read by the GPU thread, cleared by whichever thread composites the first guest frame (the
// split GPU thread's back, when it runs).
std::atomic<bool> vulkan_loading{};
double vulkan_loading_start{-1};
unsigned vulkan_loading_frames{};
LoadingPace vulkan_loading_pace;
void Check(bool success, const char* operation) {
    if (!success) {
        char detail[256];
        std::snprintf(detail, sizeof(detail), "%s (EGL 0x%x)", operation, eglGetError());
        Report("Graphics failure", detail);
        std::fflush(stdout);
        throw std::runtime_error(operation);
    }
}
void CheckDirectFormats() {
    // Run before creating the renderer: these draws qualify its two formerly staged formats.
    GLuint program = glCreateProgram(), vao{}, texture{}, framebuffer{}, queries[3]{};
    const GLenum query_targets[]{GL_SAMPLES_PASSED, GL_PRIMITIVES_GENERATED,
                                  GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN};
    glGenVertexArrays(1, &vao);
    glGenTextures(1, &texture);
    glGenFramebuffers(1, &framebuffer);
    glGenQueries(3, queries);
    SCOPE_EXIT {
        glUseProgram(0);
        glBindVertexArray(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glDeleteProgram(program);
        glDeleteVertexArrays(1, &vao);
        glDeleteTextures(1, &texture);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteQueries(3, queries);
    };
    const char* sources[]{
        "#version 330 core\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
        "gl_Position=vec4(p*2.0-1.0,0.0,1.0);}",
        "#version 330 core\nout vec4 color;void main(){color=vec4(0.25,0.5,0.75,0.5);}"};
    for (unsigned i = 0; i < 2; ++i) {
        GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(shader, 1, &sources[i], nullptr);
        glCompileShader(shader);
        GLint ok{};
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        glAttachShader(program, shader);
        glDeleteShader(shader);
        Check(ok, "direct-format shader compilation");
    }
    glLinkProgram(program);
    GLint linked{};
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    Check(linked, "direct-format program link");
    glUseProgram(program);
    glBindVertexArray(vao);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, 256, 144);
    const GLenum formats[]{GL_R11F_G11F_B10F, GL_SRGB8_ALPHA8, GL_SRGB8_ALPHA8,
                           GL_RGBA8, GL_RGBA16F};
    const int expected[][4]{{64, 128, 191, 255}, {137, 188, 225, 128}, {64, 128, 191, 128},
                           {64, 128, 191, 128}, {64, 128, 191, 128}};
    const int clear_expected[][4]{{191, 64, 128, 255}, {225, 137, 188, 64}, {191, 64, 128, 64},
                                 {191, 64, 128, 64}, {191, 64, 128, 64}};
    for (unsigned i = 0; i < 5; ++i) {
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, formats[i], 256, 144, 1, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture, 0, 0);
        Check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
              "direct-format framebuffer");
        if (i == 1) glEnable(GL_FRAMEBUFFER_SRGB); else glDisable(GL_FRAMEBUFFER_SRGB);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        unsigned char pixel[4]{};
        glReadPixels(128, 72, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        std::printf("EDEN_GL_DIRECT_FORMAT case=%u rgba=%u,%u,%u,%u\n", i,
                    pixel[0], pixel[1], pixel[2], pixel[3]);
        Check(glGetError() == GL_NO_ERROR, "direct-format GL error");
        for (unsigned channel = 0; channel < 4; ++channel)
            Check(std::abs(int(pixel[channel]) - expected[i][channel]) <= 1,
                  "direct-format pixel mismatch");
        for (unsigned q = 0; q < 3; ++q) glBeginQuery(query_targets[q], queries[q]);
        glClearColor(0.75f, 0.25f, 0.5f, 0.25f);
        glClear(GL_COLOR_BUFFER_BIT);
        glReadPixels(192, 72, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        std::printf("EDEN_GL_CLEAR_FORMAT case=%u rgba=%u,%u,%u,%u\n", i,
                    pixel[0], pixel[1], pixel[2], pixel[3]);
        for (unsigned channel = 0; channel < 4; ++channel)
            Check(std::abs(int(pixel[channel]) - clear_expected[i][channel]) <= 1,
                  "direct-format full-clear mismatch");
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, 128, 144);
        glClearColor(0.25f, 0.5f, 0.75f, 0.5f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        for (unsigned side = 0; side < 2; ++side) {
            glReadPixels(side ? 192 : 64, 72, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            for (unsigned channel = 0; channel < 4; ++channel)
                Check(std::abs(int(pixel[channel]) -
                               (side ? clear_expected[i][channel] : expected[i][channel])) <= 1,
                      "direct-format scissor or preserved-pixel mismatch");
        }
        Check(glGetError() == GL_NO_ERROR, "direct-format clear GL error");
        std::printf("EDEN_GL_DIRECT_CLEAR_PASS case=%u full=1 scissor=1 preserved=1\n", i);
        for (GLenum target : query_targets) glEndQuery(target);
        GLuint counts[3]{};
        for (unsigned q = 0; q < 3; ++q) {
            glGetQueryObjectuiv(queries[q], GL_QUERY_RESULT, &counts[q]);
            Check(counts[q] == 0, "clear-only query must be zero");
        }
        // Both guest-style draws must count, but the intervening clear must not.
        for (unsigned q = 0; q < 3; ++q) glBeginQuery(query_targets[q], queries[q]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        for (GLenum target : query_targets) glEndQuery(target);
        const GLuint expected_counts[]{2u * 256u * 144u, 2, 0};
        for (unsigned q = 0; q < 3; ++q) {
            glGetQueryObjectuiv(queries[q], GL_QUERY_RESULT, &counts[q]);
            Check(counts[q] == expected_counts[q], "draw-clear-draw query count mismatch");
        }
        glReadPixels(128, 72, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        for (unsigned channel = 0; channel < 4; ++channel)
            Check(std::abs(int(pixel[channel]) - expected[i][channel]) <= 1,
                  "draw state not restored after query-isolated clear");
        Check(glGetError() == GL_NO_ERROR, "query-isolated clear GL error");
        std::printf("EDEN_GL_CLEAR_QUERY_PASS case=%u clear_counts=0,0,0 draw_counts=%u,%u,%u\n",
                    i, counts[0], counts[1], counts[2]);
    }
    std::puts("EDEN_GL_DIRECT_FORMAT_PASS cases=5");
}
void Cleanup(bool success, const char* operation) noexcept {
    if (!success) {
        std::fprintf(stderr, "EGL cleanup failed: %s (0x%x)\n", operation, eglGetError());
        std::_Exit(1);
    }
}
class Context;
thread_local Context* current_window_context{};
class Context final : public Core::Frontend::GraphicsContext {
public:
    Context(EGLDisplay d, EGLConfig config, EGLSurface s, EGLContext share,
            std::atomic<bool>* owner, Core::System* system_)
        : display(d), surface(s), window_owner(owner), system(system_) {
        constexpr EGLint attributes[]{EGL_CONTEXT_MAJOR_VERSION_KHR, 4,
            EGL_CONTEXT_MINOR_VERSION_KHR, 6, EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
            EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR, EGL_NONE};
        Check(eglBindAPI(EGL_OPENGL_API), "eglBindAPI");
        context = eglCreateContext(display, config, share, attributes);
        Check(context != EGL_NO_CONTEXT, "eglCreateContext 4.6");
        if (window_owner) {
            hud_context = eglCreateContext(display, config, share, attributes);
            if (hud_context == EGL_NO_CONTEXT) {
                Cleanup(eglDestroyContext(display, context), "failed HUD context setup");
                context = EGL_NO_CONTEXT;
                Check(false, "HUD context creation");
            }
        }
    }
    ~Context() override {
        if (hud_context != EGL_NO_CONTEXT) {
            Cleanup(eglMakeCurrent(display, surface, surface, hud_context), "HUD cleanup current");
            glDeleteProgram(hud_program);
            glDeleteVertexArrays(1, &hud_vao);
            glDeleteProgram(loading_program);
            glDeleteVertexArrays(1, &loading_vao);
            glDeleteTextures(1, &loading_words);
            DoneCurrent();
            Cleanup(eglDestroyContext(display, hud_context), "HUD context");
        }
        if (eglGetCurrentContext() == context) DoneCurrent();
        Cleanup(eglDestroyContext(display, context), "eglDestroyContext");
        if (window_owner) *window_owner = false;
    }
    void MakeCurrent() override {
        Check(eglMakeCurrent(display, surface, surface, context), "eglMakeCurrent");
        if (window_owner && !swap_interval_set) {
            Check(eglSwapInterval(display, 0), "disable presentation throttling");
            swap_interval_set = true;
            std::puts("EDEN_EGL_SWAP_INTERVAL value=0");
        }
        current_window_context = window_owner ? this : nullptr;

    }
    void DoneCurrent() override {
        current_window_context = nullptr;
        Cleanup(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT),
                "release current context");
    }
    void SwapBuffers() override {
        const auto now = Now();
        if (loading && !startup_gate.Ready(now)
        ) {
            ++startup_guest_frames;
            PresentLoading();
            return;
        }
        if (loading) {
            loading = false;
            BootWatch::FirstFrame();  // the start is over (boot_monitor.h)
            std::printf("EDEN_LOADING_DONE frames=%u seconds=%.2f scene=%d\n", loading_frames,
                        loading_start < 0 ? 0.0 : now - loading_start, !loading_failed);
            if (system) (void)system->GetAndResetPerfStats();
            last_stats = now;
            std::printf("EDEN_GAME_VISIBLE guest_frames=%u stabilization_ms=100 smooth_frames=8\n",
                        startup_guest_frames + 1);
        }
        ++presented_frames;
#ifdef EDEN_DEV_PROFILE
        static const double capture_start = now;
        static bool captured_passes = false;
        if (!captured_passes && now - capture_start >= 150.0) {
            captured_passes = true;
            Eden::Performance::capture_passes = 8;
            std::printf("EDEN_DEV_PASS_REQUEST time=%.3f\n", now - capture_start);
        }
        static double sample_start = now, prior_frame = now, worst_frame = 0;
        static unsigned sample_frames = 0;
        worst_frame = std::max(worst_frame, now - prior_frame);
        prior_frame = now;
        ++sample_frames;
        if (now - sample_start >= 5.0) {
            Eden::Performance::SampleGpuFrame(presented_frames);
            std::printf("EDEN_DEV_DRAW calls=%llu ns=%llu\n",
                        Eden::Performance::rasterizer_draw.calls.load(),
                        Eden::Performance::rasterizer_draw.nanoseconds.load());
            std::printf("EDEN_DEV_QUEUE idle_ns=%llu dispatch_ns=%llu\n",
                        Eden::Performance::gpu_queue_wait.nanoseconds.load(),
                        Eden::Performance::gpu_dispatch.nanoseconds.load());
            std::printf("EDEN_DEV_FRAME frames=%u seconds=%.6f fps=%.3f worst_ms=%.3f total=%u\n",
                        sample_frames, now - sample_start, sample_frames / (now - sample_start),
                        worst_frame * 1000.0, presented_frames);
            sample_start = now;
            sample_frames = 0;
            worst_frame = 0;
        }
#endif
#ifndef EDEN_DEV_PROFILE
        if (sample_start < 0) {
            sample_start = prior_sample_frame = now;
        } else {
            ++sample_frames;
            sample_worst = std::max(sample_worst, now - prior_sample_frame);
            prior_sample_frame = now;
            if (now - sample_start >= 5.0) {
                std::printf("EDEN_GAME_FRAME frames=%u seconds=%.6f fps=%.3f worst_ms=%.3f total=%u\n",
                            sample_frames, now - sample_start,
                            sample_frames / (now - sample_start), sample_worst * 1000.0,
                            presented_frames);
                sample_start = now;
                sample_frames = 0;
                sample_worst = 0;
            }
        }
#endif
        clock.Present(now);
        if (system && now - last_stats >= 1.0) {
            const auto stats = system->GetAndResetPerfStats();
            speed_percent = stats.emulation_speed * 100.0;
            machine = MachineNow(clock.fps);
            last_stats = now;
        }
        const auto text = FormatHudText(clock, speed_percent, "OGL", machine, RoomPingMilliseconds(),
                                        hud_fields.load(std::memory_order_relaxed));
        if (hud_enabled.load(std::memory_order_relaxed)) DrawHud(text.data(), false);
        Check(eglSwapBuffers(display, surface), "eglSwapBuffers");
    }
    void PresentLoading() {
        const double now = Now();
        if (loading_start < 0) loading_start = now;
        if (!DrawLoading(now - loading_start + LoadingCalm())) {
            // The scene's shader did not build on this driver: plain text instead (the overlay's
            // font has no E: a start that failed says LOAD FAIL, boot_monitor.h).
            const unsigned dots = static_cast<unsigned>(now * 4) % 4;
            char text[16] = "LOADING";
            for (unsigned i = 0; i < dots; ++i) text[7 + i] = '.';
            if (Loading::notice.load(std::memory_order_relaxed) == 1) std::strcpy(text, "LOAD FAIL");
            DrawHud(text, true);
        }
        Check(eglSwapBuffers(display, surface), "loading swap");
        if (loading_frames++ < 4) std::printf("EDEN_LOADING frame=%u scene=%d\n", loading_frames, !loading_failed);
    }
    // idle: the GPU thread has no game commands waiting (hud.h, LoadingPace).
    bool LoadingTick(bool idle) {
        if (!loading) return false;
        if (loading_pace.Due(Now(), idle)) PresentLoading();
        return true;
    }
private:
    static double Now() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // The loading screen (loading_scene.glsl): false when its shader cannot be used.
    bool DrawLoading(double seconds) {
        if (!window_owner || loading_failed) return false;
        Check(eglMakeCurrent(display, surface, surface, hud_context), "loading current");
        SCOPE_EXIT { Cleanup(eglMakeCurrent(display, surface, surface, context), "loading restore"); };
        if (!loading_program) {
            // The lettering (loading_glyphs.h) comes from a texture, kLoadingWordsRow words to a row.
            const std::string row = std::to_string(kLoadingWordsRow);
            const std::string fragment = "#version 330 core\nuniform usampler2D loading_words;\n"
                "uint loading_word(int i) { return texelFetch(loading_words, ivec2(i % " + row + ", i / " + row +
                "), 0).r; }\n" + kLoadingSceneGlsl +
                "uniform vec2 size; uniform float seconds; uniform uint state[24]; out vec4 color;\n"
                "void main(){ color = vec4(loading_scene(gl_FragCoord.xy, size, seconds, state), 1.0); }\n";
            const char* sources[]{
                "#version 330 core\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
                "gl_Position=vec4(p*2.0-1.0,0.0,1.0);}",
                fragment.c_str()};
            const GLuint program = glCreateProgram();
            bool built = true;
            for (unsigned i = 0; i < 2; ++i) {
                GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
                glShaderSource(shader, 1, &sources[i], nullptr);
                glCompileShader(shader);
                GLint ok{};
                glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
                if (!ok) {
                    char log[512]{};
                    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
                    Report("loading screen", log);
                }
                glAttachShader(program, shader);
                glDeleteShader(shader);
                built = built && ok;
            }
            GLint linked{};
            if (built) {
                glLinkProgram(program);
                glGetProgramiv(program, GL_LINK_STATUS, &linked);
            }
            if (!linked) {
                Report("loading screen", "The loading scene's shader did not build; showing text instead");
                glDeleteProgram(program);
                loading_failed = true;
                return false;
            }
            loading_program = program;
            glGenVertexArrays(1, &loading_vao);
            // The loading screen's lettering, once: one 32-bit word to a texel, read exactly.
            static_assert(std::size(kLoadingWords) % kLoadingWordsRow == 0);
            glGenTextures(1, &loading_words);
            glBindTexture(GL_TEXTURE_2D, loading_words);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, kLoadingWordsRow,
                         GLsizei(std::size(kLoadingWords) / kLoadingWordsRow), 0, GL_RED_INTEGER, GL_UNSIGNED_INT,
                         kLoadingWords);
            glUseProgram(loading_program);
            glUniform1i(glGetUniformLocation(loading_program, "loading_words"), 0);
        }
        EGLint width{}, height{};
        Check(eglQuerySurface(display, surface, EGL_WIDTH, &width) &&
              eglQuerySurface(display, surface, EGL_HEIGHT, &height), "loading dimensions");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_BLEND);
        glUseProgram(loading_program);
        glBindVertexArray(loading_vao);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, loading_words);
        glViewport(0, 0, width, height);
        glUniform2f(glGetUniformLocation(loading_program, "size"), float(width), float(height));
        glUniform1f(glGetUniformLocation(loading_program, "seconds"), float(seconds));
        // What the start is doing (hud.h).
        const auto state = Loading::State();
        glUniform1uiv(glGetUniformLocation(loading_program, "state[0]"), state.size(), state.data());
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFlush();
        return true;
    }
    void DrawHud(const char* text, bool startup) {
        if (!window_owner) return;
        // A separate context on this same thread isolates guest GL state and queries.
        Check(eglMakeCurrent(display, surface, surface, hud_context), "HUD current");
        SCOPE_EXIT { Cleanup(eglMakeCurrent(display, surface, surface, context), "HUD restore"); };
        if (!hud_program) {
            hud_program = glCreateProgram();
            const char* sources[]{
                "#version 330 core\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
                "gl_Position=vec4(p*2.0-1.0,0.0,1.0);}",
                "#version 330 core\nuniform uint glyphs[28]; uniform ivec2 origin; uniform int startup;"
                "uniform float cell; out vec4 color;"
                "void main(){ivec2 p=ivec2(gl_FragCoord.xy)-origin; bool ink=false;"
                "if(p.x>=0&&p.y>=0){ivec2 c=ivec2(vec2(p)/cell);int i=c.x/4;int x=c.x%4;"
                "if(i<56&&x<3&&c.y<5) ink=((((glyphs[i>>1]>>uint((i&1)*16))&0x7fffu)>>uint(c.y*3+2-x))&1u)!=0u;}"
                "color=startup!=0?(ink?vec4(0.7216,0.9490,0.0471,1.0):vec4(0.0196,0.0392,0.0039,1.0))"
                ":(ink?vec4(0.9,0.95,1.0,1.0):vec4(0.025,0.04,0.075,0.5));}"};
            for (unsigned i = 0; i < 2; ++i) {
                GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
                glShaderSource(shader, 1, &sources[i], nullptr);
                glCompileShader(shader);
                GLint ok{};
                glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
                glAttachShader(hud_program, shader);
                glDeleteShader(shader);
                Check(ok, "HUD shader compile");
            }
            glLinkProgram(hud_program);
            GLint ok{};
            glGetProgramiv(hud_program, GL_LINK_STATUS, &ok);
            Check(ok, "HUD program link");
            glGenVertexArrays(1, &hud_vao);
        }
        EGLint width{}, height{};
        Check(eglQuerySurface(display, surface, EGL_WIDTH, &width) &&
              eglQuerySurface(display, surface, EGL_HEIGHT, &height), "HUD dimensions");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glUseProgram(hud_program);
        glBindVertexArray(hud_vao);
        // Laid out for a picture 1080 rows high (a glyph's cell is 4 pixels there) and scaled to
        // the surface's. The overlay's line goes where its settings put it (hud.h, PlaceHud: rows
        // counted from the top, which OpenGL counts from the bottom); "LOADING" in the middle at 1x.
        const float scale = static_cast<float>(height) / 1080.0f;
        const auto units = [scale](int value) { return static_cast<int>(std::lround(value * scale)); };
        const int text_width = int(std::strlen(text)) * 16;
        HudSnapshot line{};
        line.width = static_cast<uint32_t>(text_width + 24);
        line.x = static_cast<uint32_t>(std::clamp(hud_corner.load(std::memory_order_relaxed), 0, kHudCorners - 1));
        line.y = static_cast<uint32_t>(std::clamp(hud_size.load(std::memory_order_relaxed), 0, kHudSizes - 1));
        const auto place = PlaceHud(line, static_cast<uint32_t>(width), static_cast<uint32_t>(height));
        if (!startup && !place.shown) return;
        const float cell = 4.0f * static_cast<float>(startup ? height : place.cell_rows) / 1080.0f;
        if (startup)
            glViewport(0, 0, width, height);
        else
            glViewport(int(place.box_x), height - int(place.box_y + place.box_h), int(place.box_w), int(place.box_h));
        const auto glyphs = HudText(text);
        glUniform1uiv(glGetUniformLocation(hud_program, "glyphs[0]"), glyphs.size(), glyphs.data());
        glUniform2i(glGetUniformLocation(hud_program, "origin"),
                    startup ? (width - units(text_width)) / 2 : int(place.text_x),
                    startup ? (height - units(20)) / 2 :
                              height - int(place.text_y) - int(std::lround(5.0f * cell)));
        glUniform1i(glGetUniformLocation(hud_program, "startup"), startup);
        glUniform1f(glGetUniformLocation(hud_program, "cell"), cell);
        if (!startup) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFlush();
    }
    unsigned presented_frames{}, loading_frames{};
    bool loading{true}, loading_failed{};
    double loading_start{-1};
    LoadingPace loading_pace;
    GLuint loading_program{}, loading_vao{}, loading_words{};
    unsigned startup_guest_frames{};
    StartupGate startup_gate;
    HudClock clock;
#ifndef EDEN_DEV_PROFILE
    double sample_start{-1}, prior_sample_frame{}, sample_worst{};
    unsigned sample_frames{};
#endif
    EGLContext hud_context{EGL_NO_CONTEXT};
    GLuint hud_program{}, hud_vao{};
    EGLDisplay display;
    EGLSurface surface;
    EGLContext context{EGL_NO_CONTEXT};
    std::atomic<bool>* window_owner;
    bool swap_interval_set{};
    Core::System* system{};
    double last_stats{}, speed_percent{100.0};
    HudMachine machine;
};
}
void NoteGameRate() {
    double rate;
    {
        std::scoped_lock lock{session_meter_mutex};
        rate = rate_meter.Rate();
    }
    (void)GameRates::Note(session_title.load(), rate);
}
void SaveSessionMeasurement() {
    const uint64_t title = session_title.load();
    VideoPresets::Measurement measured;
    double rate;
    {
        std::scoped_lock lock{session_meter_mutex};
        measured = session_meter.Finish();
        session_meter = {};
        rate = rate_meter.Rate();
        rate_meter = {};
    }
    (void)GameRates::Save(title, rate);
    meter_gpu_time.store(false, std::memory_order_relaxed);
    WantGpuTime();
    if (!title || !measured.Usable()) return;
    char line[160];
    std::snprintf(line, sizeof(line), "GPU %.0f%% busy (%.1f ms a frame, %.0f FPS) at %s; lowest free memory %.1f GB",
                  measured.gpu_share * 100.0, measured.gpu_ms, measured.fps, kResolutionKeys[measured.resolution],
                  static_cast<double>(measured.min_free) / 1073741824.0);
    const bool saved = VideoPresets::SaveMeasurement(title, measured, static_cast<long long>(std::time(nullptr)));
    Report("video measurement", saved ? line : "could not be saved");
}
void ToggleHud() {
    const bool enabled = !hud_enabled.load(std::memory_order_relaxed);
    hud_enabled.store(enabled, std::memory_order_relaxed);
    WantGpuTime();
    // A game with its own FPS overlay setting keeps the change for itself.
    const uint64_t title = session_title.load();
    if (auto game = LoadGameSettings(title); title && game.hud >= 0) {
        game.hud = enabled ? 1 : 0;
        if (!SaveGameSettings(title, game)) Report("settings", "Could not save the game's HUD setting");
        return;
    }
    auto preferences = LoadPreferences();
    preferences.hud = enabled;
    if (!SavePreferences(preferences)) Report("settings", "Could not save HUD preference");
}
HudSnapshot GetVulkanHud() {
    if (PadScreen::open.load(std::memory_order_acquire)) return MakePadSnapshot();
    return vulkan_loading || hud_enabled.load(std::memory_order_relaxed) ? vulkan_hud : HudSnapshot{};
}
PopupPicture GetVulkanPopup() {
#ifdef PS5_NATIVE
    // Never over the loading screen, the controllers' screen or the users' page (which takes its place): it waits.
    const bool asking = PadScreen::open.load(std::memory_order_acquire) ||
                        PadScreen::player_open.load(std::memory_order_acquire) ||
                        PadScreen::prepare_open.load(std::memory_order_acquire);
    // (The notice who is playing, at the game's start, is one of these pictures too.)
    bool noticing = false;
    const auto notice = PlayerScreen::Notice(vulkan_loading || asking, noticing);
    const auto blocked = vulkan_loading       ? Popup::Wait::loading :
                         asking || noticing ? Popup::Wait::controllers :
                                              Popup::Wait::none;
    const auto popup = Popup::Next(
        std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(), blocked);
    if (PadScreen::player_open.load(std::memory_order_acquire) || PadScreen::prepare_open.load(std::memory_order_acquire))
        return PlayerScreen::Page();
    return noticing ? notice : popup;
#else
    return {};
#endif
}
void PopupOnScreen(uint32_t serial, bool drawn, uint32_t width, uint32_t height) {
#ifdef PS5_NATIVE
    if (serial & (PlayerScreen::kSerial | PlayerScreen::kNotice)) PlayerScreen::OnScreen(serial, drawn);
    else Popup::OnScreen(serial, drawn, width, height);
#else
    (void)serial, (void)drawn, (void)width, (void)height;
#endif
}
// idle: the GPU thread has no game commands waiting (hud.h, LoadingPace).
bool LoadingTick(VideoCore::RendererBase& renderer, bool idle) {
#ifdef EDEN_PS5_VULKAN
    if (vulkan_loading) {
        const double now = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const bool first = vulkan_loading_start < 0;
        if (first) vulkan_loading_start = now;
        if (vulkan_loading_pace.Due(now, idle)) {
            vulkan_hud = MakeLoadingSnapshot(now - vulkan_loading_start + LoadingCalm());
            // With the split GPU thread the renderer belongs to the back thread (gpu_split.h):
            // presenting from the front raced its composites in the scheduler and the blit
            // screen's layers (a descriptor set allocation failed, then a null layer crashed).
            // Send the present through the ring so it runs in order with the guest's work.
            if (auto& split = VideoCommon::GpuSplit::Get();
                split.Active() && !VideoCommon::GpuSplit::OnBackThread()) {
                split.DeferFunction([&renderer] {
                    if (vulkan_loading.load(std::memory_order_relaxed)) PresentVulkanLoading(renderer);
                });
                split.Publish();
            } else {
                PresentVulkanLoading(renderer);
            }
            ++vulkan_loading_frames;
            if (first) sceSystemServiceHideSplashScreen();
        }
        return true;
    }
#endif
    return current_window_context && current_window_context->LoadingTick(idle);
}
GraphicsWindow::GraphicsWindow(bool use_vulkan) : vulkan(use_vulkan) {
    vulkan_loading = vulkan;
    vulkan_loading_start = -1;
    vulkan_loading_frames = 0;
    vulkan_loading_pace = {};
    LoadHudPreferences();
    Sensors::Start();
    PlaceSensors(-1.0);
#ifdef EDEN_PS5_VULKAN
    PadScreen::drawable = vulkan;
    if (vulkan) {
        vulkan_hud_clock = {};
        {
            std::scoped_lock lock{vulkan_hud_output_mutex};
            vulkan_hud_output_clock = {};
        }
        vulkan_hud = MakeLoadingSnapshot(0);
        vulkan_hud_stats_time = vulkan_hud_speed = 0;
        vulkan_hud_machine = {};
        Hud::render_size.store(0, std::memory_order_relaxed);
        {
            std::scoped_lock lock{session_meter_mutex};
            session_meter = {};
        }
        meter_gpu_time.store(false, std::memory_order_relaxed);
        WantGpuTime();
        window_info.type = Core::Frontend::WindowSystemType::PS5;
        window_info.render_surface = this;
        // The frame the filter scales the game to (Settings > Video > Output resolution); the
        // renderer copies it to the driver's output.
        UpdateCurrentFramebufferLayout(static_cast<u32>(Display::output_width.load()),
                                       static_cast<u32>(Display::output_height.load()));
        std::printf("EDEN_VULKAN_FRAME_SIZE %dx%d\n", Display::output_width.load(), Display::output_height.load());
        return;
    }
#else
    if (vulkan) throw std::runtime_error("Vulkan adapter not built");
#endif
    // PS5 shader compilation uses the renderer context; parallel shared contexts are not stable.
    strict_context_required = true;
    try {
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#ifdef PS5_OPENGL_DYNAMIC_DISPLAY
        // Settings > Video: the output's size and refresh rate. They are settings of the process, so
        // every session sets them; a display that cannot show 120 Hz presents at 60 Hz, and a size
        // that is refused leaves the one the launcher opened with.
        if (display != EGL_NO_DISPLAY &&
            !eglSetDisplayModePS5(display, Display::output_width.load(), Display::output_height.load()))
            std::fprintf(stderr, "[Tengu] OpenGL display: the output size was not set (0x%x)\n",
                         static_cast<unsigned>(eglGetError()));
        if (display != EGL_NO_DISPLAY && !eglSetDisplayRefreshPS5(display, Display::requested_hz.load()))
            std::fprintf(stderr, "[Tengu] OpenGL display: the refresh rate was not set (0x%x)\n",
                         static_cast<unsigned>(eglGetError()));
#endif
        Check(display != EGL_NO_DISPLAY && eglInitialize(display, nullptr, nullptr), "eglInitialize");
        constexpr EGLint attributes[]{EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        EGLint count{};
        Check(eglChooseConfig(display, attributes, &config, 1, &count) && count == 1,
              "eglChooseConfig");
        surface = eglCreateWindowSurface(display, config, 0, nullptr);
        Check(surface != EGL_NO_SURFACE, "eglCreateWindowSurface");
        EGLint width{}, height{};
        Check(eglQuerySurface(display, surface, EGL_WIDTH, &width) &&
              eglQuerySurface(display, surface, EGL_HEIGHT, &height) && width > 0 && height > 0,
              "eglQuerySurface dimensions");
        UpdateCurrentFramebufferLayout(width, height);
        constexpr EGLint ctx_attributes[]{EGL_CONTEXT_MAJOR_VERSION_KHR, 4,
            EGL_CONTEXT_MINOR_VERSION_KHR, 6, EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
            EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR, EGL_NONE};
        Check(eglBindAPI(EGL_OPENGL_API), "eglBindAPI");
        root = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attributes);
        Check(root != EGL_NO_CONTEXT, "root Compatibility context");
        Check(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, root), "root current");
        Check(gladLoadGLLoader([](const char* name) -> void* {
            return reinterpret_cast<void*>(eglGetProcAddress(name));
        }) && GLAD_GL_VERSION_4_6, "GLAD OpenGL 4.6 loading");
        GLint profile{};
        glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
        Check(profile & GL_CONTEXT_COMPATIBILITY_PROFILE_BIT, "OpenGL Compatibility profile");
        CheckDirectFormats();
        std::printf("EDEN_GL_VERSION %s\nEDEN_GL_RENDERER %s\nEDEN_GL_PROFILE %d\n",
                    glGetString(GL_VERSION), glGetString(GL_RENDERER), profile);
        Check(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "root release");
        window_info.render_surface = surface;
        std::printf("EDEN_EGL_SURFACE %dx%d\n", width, height);
    } catch (...) {
        if (root != EGL_NO_CONTEXT) {
            Cleanup(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "root release");
            Cleanup(eglDestroyContext(display, root), "root");
        }
        if (surface != EGL_NO_SURFACE) Cleanup(eglDestroySurface(display, surface), "surface");
        if (display != EGL_NO_DISPLAY) Cleanup(eglTerminate(display), "display");
        throw;
    }
}
GraphicsWindow::~GraphicsWindow() {
    if (vulkan) return;
    Cleanup(!window_context.load(), "renderer context still alive");
#ifdef PS5_OPENGL_DYNAMIC_DISPLAY
    // What the display took (known once a frame was presented).
    if (EGLint hz = 0; eglGetDisplayModePS5(display, nullptr, nullptr, &hz)) {
        Display::output_millihertz.store(hz * 1000);
        std::printf("EDEN_EGL_REFRESH asked=%d hz=%d\n", Display::requested_hz.load(), hz);
    }
#endif
    Cleanup(eglDestroyContext(display, root), "root");
    Cleanup(eglDestroySurface(display, surface), "surface");
    Cleanup(eglTerminate(display), "display");
    std::puts("EDEN_EGL_CLOSED");
}
void CountPresentedFrame() {
    // The present manager calls this for every frame it presents (on its present thread with
    // frame generation), so F in the HUD is the output rate. Same clock and timestamp as OnFrameDisplayed(); only the count differs.
    const double now = std::chrono::duration<double>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    std::scoped_lock lock{vulkan_hud_output_mutex};
    vulkan_hud_output_clock.Present(now);
}

#ifdef PS5_NATIVE
// (EglantinePS5) The presenting thread's reports every 5 s, printed by a thread of their own
// (EDEN_PRESENT_REPORTS_ASYNC, OnFrameDisplayed says why): the lines after the frame line.
static void PresentReportsBody() {
    Eden::Performance::ReportVulkan();
    Eden::Performance::ReportGuestRun();
    if (Eden::Fastmem::Window64Base() != 0) {
        char window64[2560];
        Eden::Fastmem::Window64Report(window64, sizeof(window64));
        std::fprintf(stderr, "%s\n", window64);  // stdout is not kept on the console
        // (measurement) EDEN_FASTMEM64_SHAPE=1: regions whole and in pieces now.
        char shape[512];
        Eden::Fastmem::Window64Shape(shape, sizeof(shape));
        if (shape[0] != 0) std::fprintf(stderr, "%s\n", shape);
        // (measurement) Who the host-code faults are: every 5 s while they go on.
        static char sites[4096];
        static std::size_t sites_length = 0;
        Eden::Fastmem::Window64Sites(sites, sizeof(sites));
        if (const std::size_t length = std::strlen(sites); length != 0 && length != sites_length) {
            sites_length = length;
            std::fprintf(stderr, "EDEN_FASTMEM64_SITES %s\n", sites);
        }
        // (measurement) EDEN_FASTMEM64_PATH_STATS=1: the guest's loads and stores by path, a second.
        static char paths[6144];
        Eden::Fastmem::Window64Paths(paths, sizeof(paths));
        if (paths[0] != 0) std::fprintf(stderr, "EDEN_FASTMEM64_PATHS %s\n", paths);
    }
}
static bool PresentReportsAsync() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_PRESENT_REPORTS_ASYNC");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
static void PresentReportsPost(const char* frame_line) {
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::string line;
        bool wanted = false, started = false;
    };
    static State state;
    bool start = false;
    {
        // Held for a copy only: the thread below prints outside it.
        std::lock_guard lock{state.mutex};
        state.line = frame_line;
        state.wanted = true;
        if (!state.started) state.started = start = true;
    }
    if (start) {
        std::thread([] {
            Eden::Performance::RegisterWorker("PresentReports");
            for (;;) {
                std::string line;
                {
                    std::unique_lock lock{state.mutex};
                    state.wake.wait(lock, [] { return state.wanted; });
                    state.wanted = false;
                    line.swap(state.line);
                }
                std::fputs(line.c_str(), stdout);
                PresentReportsBody();
            }
        }).detach();
    }
    state.wake.notify_one();
}
#endif
void GraphicsWindow::OnFrameDisplayed() {
#ifdef PS5_NATIVE
    if (vulkan) {
        const double now = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (vulkan_loading) {
            if (vulkan_loading_start >= 0)
                std::printf("EDEN_LOADING_DONE frames=%u seconds=%.2f\n", vulkan_loading_frames,
                            now - vulkan_loading_start);
            BootWatch::FirstFrame();  // the start is over (boot_monitor.h)
        }
        vulkan_loading = false;
#ifdef EDEN_PS5_VULKAN
        vulkan_hud_clock.Present(now);
        if (system && now - vulkan_hud_stats_time >= 1.0) {
            vulkan_hud_speed = system->GetAndResetPerfStats().emulation_speed * 100.0;
            // S: the speed the game really runs at, where the game says how much game time each
            // frame stands for (second-generation titles' presents, core.h g_nx2_game_time_ns): game time shown
            // over wall time. The core's own figure above follows the host clock and reads 100.
            {
                static u64 last_game_ns{};
                const u64 game_ns = Core::g_nx2_game_time_ns.load(std::memory_order_relaxed);
                const double wall = now - vulkan_hud_stats_time;
                if (game_ns > last_game_ns && last_game_ns != 0 && wall > 0.0 && wall < 5.0) {
                    vulkan_hud_speed = static_cast<double>(game_ns - last_game_ns) / 1e7 / wall;
                }
                last_game_ns = game_ns;
            }
            vulkan_hud_machine = MachineNow(vulkan_hud_clock.fps);
            vulkan_hud_stats_time = now;
            MeterTick(now, frame_total);
        }
        const HudClock output_clock = [] {
            std::scoped_lock lock{vulkan_hud_output_mutex};
            return vulkan_hud_output_clock;
        }();
        vulkan_hud =
            MakeHudSnapshot(vulkan_hud_clock, output_clock, vulkan_hud_speed, vulkan_hud_machine,
                            Eden::Display::output_millihertz.load(std::memory_order_relaxed) / 1000.0,
                            RoomPingMilliseconds(), hud_fields.load(std::memory_order_relaxed),
                            hud_size.load(std::memory_order_relaxed), hud_corner.load(std::memory_order_relaxed));
#endif
        ++frame_total;
        Eden::OrderedReadTrace::Frame(frame_total,
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        // What an input recording counts frames by (input_recording.h): the input
        // worker runs on another thread, so it reads a copy rather than the member.
        Display::gameplay_frame.store(frame_total, std::memory_order_relaxed);
        if (frame_sample_start < 0) {
            frame_sample_start = frame_sample_last = now;
        } else {
            ++frame_sample_count;
            frame_sample_worst = std::max(frame_sample_worst, now - frame_sample_last);
#ifdef EDEN_DEV_PROFILE
            // Present intervals by vsync multiple: a 60 FPS title that misses by a little
            // shows up in the 2-vsync bucket, a slow one across all of them. "half" counts the
            // frames that came within one refresh of a 120 Hz output.
            static std::array<unsigned, 5> interval_hist{};
            const double interval_ms = (now - frame_sample_last) * 1000.0;
            ++interval_hist[interval_ms < 12.5 ? 4 : interval_ms < 20.0 ? 0 : interval_ms < 36.0 ? 1 :
                            interval_ms < 52.0 ? 2 : 3];
#endif
            frame_sample_last = now;
            if (now - frame_sample_start >= 5.0 && !Eden::Logs::On()) {
                // Settings > Diagnostics > Logs off (logs_switch.h): no reports, the counts start over.
                frame_sample_start = now;
                frame_sample_count = 0;
                frame_sample_worst = 0;
            } else if (now - frame_sample_start >= 5.0) {
                // The game's frames; the ones a slower display did not show are counted apart.
                char frame_line[256];
                std::snprintf(frame_line, sizeof(frame_line), "EDEN_VULKAN_FRAME frames=%u seconds=%.6f fps=%.3f worst_ms=%.3f total=%u "
                            "not_shown=%u clock_hz=%.1f\n",
                    frame_sample_count, now - frame_sample_start,
                    frame_sample_count / (now - frame_sample_start),
                    frame_sample_worst * 1000.0, frame_total, Display::skipped_frames.load(),
                    Display::game_millihertz.load() / 1000.0);
                // (EglantinePS5) EDEN_PRESENT_REPORTS_ASYNC (on; =0: printed here, as before): this is the presenting
                // thread, and the lines below (this one, the Vulkan costs, the guest's run times, the fastmem
                // window's) go to stdout and stderr, whose buffers a background thread writes to the console's
                // storage once a second (log_flusher.h): a print while that write is under way waits for it,
                // 0.5 to 0.7 s with the storage busy (runs/bench-v29cold: the present stood in this function's
                // prints twice in a minute, the game waiting). A thread of their own prints them; this thread
                // only hands it the frame line.
                const bool reports_async = PresentReportsAsync();
                if (reports_async) PresentReportsPost(frame_line); else std::fputs(frame_line, stdout);
#ifdef EDEN_DEV_PROFILE
                std::printf("EDEN_VULKAN_INTERVALS v1=%u v2=%u v3=%u v4plus=%u half=%u\n", interval_hist[0],
                            interval_hist[1], interval_hist[2], interval_hist[3], interval_hist[4]);
                interval_hist = {};
#endif
                if (!reports_async) PresentReportsBody();
#ifdef EDEN_DEV_PROFILE
                // Composite runs on the GPU thread, so its owner CPU clock is valid here.
                Eden::Performance::ReportGpuThread(frame_total);
#endif
                frame_sample_start = now;
                frame_sample_count = 0;
                frame_sample_worst = 0;
            }
        }
    }
    if (!first_frame_reported) {
        first_frame_reported = true;
        const auto mono_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::printf("EDEN_STAGE backend=%s phase=first_frame_callback mono_ns=%lld\n",
                    vulkan ? "Vulkan" : "OpenGL", static_cast<long long>(mono_ns));
        std::fflush(stdout);
    }
    // Development autoboot bypasses the launcher, which normally hides splash.
    // OpenGL already does this inside EGL; Vulkan uses the shared frame callback.
    if (vulkan && !splash_hidden) {
        const int result = sceSystemServiceHideSplashScreen();
        std::printf("EDEN_VULKAN_HIDE_SPLASH rc=%08x\n", static_cast<unsigned>(result));
        std::fflush(stdout);
        splash_hidden = result == 0;
    }
#endif
}
void GraphicsWindow::CheckPresentation(Core::Frontend::GraphicsContext& context) {
    if (vulkan) return;
    auto current = context.Acquire();
    // Preserve the renderer's bindings and clear state around this startup oracle.
    GLint framebuffer{}, read_framebuffer{};
    GLfloat clear[4]{};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    SCOPE_EXIT {
        glClearColor(clear[0], clear[1], clear[2], clear[3]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer);
    };
    const GLenum initial_error = glGetError();
    if (initial_error != GL_NO_ERROR) std::fprintf(stderr, "Renderer initialization GL error: 0x%x\n", initial_error);
    Check(initial_error == GL_NO_ERROR, "renderer initialization GL state");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (unsigned frame = 0; frame < 2; ++frame) {
        glClearColor(frame ? 1.0f : 0.0f, 0.0f, frame ? 0.0f : 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        unsigned char pixel[4]{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        std::printf("EDEN_GL_PIXEL frame=%u rgba=%u,%u,%u,%u\n", frame,
                    pixel[0], pixel[1], pixel[2], pixel[3]);
        Check(pixel[0] == (frame ? 255 : 0) && pixel[1] == 0 &&
              pixel[2] == (frame ? 0 : 255) && pixel[3] == 255,
              "EGL presentation pixel mismatch");
        Check(glGetError() == GL_NO_ERROR, "presentation GL error");
        static_cast<Context&>(context).PresentLoading();
    }
    std::puts("EDEN_GL_PRESENTATION_PASS frames=2");
}
std::unique_ptr<Core::Frontend::GraphicsContext> GraphicsWindow::CreateSharedContext() const {
    if (vulkan) return std::make_unique<Core::Frontend::GraphicsContext>();
    const bool owns_window = !window_context.exchange(true);
    try {
        return std::make_unique<Context>(display, config, owns_window ? surface : EGL_NO_SURFACE,
                                         root, owns_window ? &window_context : nullptr, system);
    } catch (...) {
        if (owns_window) window_context = false;
        throw;
    }
}
std::shared_future<bool> GraphicsWindow::CaptureNextFrame(VideoCore::RendererBase& renderer,
                                                       std::function<void()> on_complete) {
    const auto layout = GetFramebufferLayout();
    auto pixels = std::make_shared<std::vector<unsigned char>>(layout.width * layout.height * 4);
    auto done = std::make_shared<std::promise<bool>>();
    auto result = done->get_future().share();
    renderer.RequestScreenshot(pixels->data(), [pixels, done, layout, on_complete](bool flip) {
        // Renderer owns GPU readback; its completion callback only writes the captured bytes.
        const auto path_text = Eden::LogFile("game-frame.ppm");
        const char* path = path_text.c_str();
        const auto partial_text = Eden::LogFile("game-frame.ppm.partial");
        const char* partial = partial_text.c_str();
        std::FILE* output = std::fopen(partial, "wb");
        bool ok = output != nullptr;
        if (output) {
            ok = std::fprintf(output, "P6\n%u %u\n255\n", layout.width, layout.height) > 0;
            std::vector<unsigned char> row(layout.width * 3);
            for (unsigned y = 0; ok && y < layout.height; ++y) {
                const unsigned source_y = flip ? layout.height - 1 - y : y;
                for (unsigned x = 0; x < layout.width; ++x) {
                    const auto at = (source_y * layout.width + x) * 4;
                    row[x * 3] = (*pixels)[at + 2];
                    row[x * 3 + 1] = (*pixels)[at + 1];
                    row[x * 3 + 2] = (*pixels)[at];
                }
                ok = std::fwrite(row.data(), 1, row.size(), output) == row.size();
            }
            ok = std::fclose(output) == 0 && ok;
        }
        if (ok) ok = std::rename(partial, path) == 0;
        if (!ok) std::remove(partial);
        std::printf("EDEN_GAME_CAPTURE completed=%u width=%u height=%u\n", ok, layout.width, layout.height);
        done->set_value(ok);
        on_complete();
    }, layout);
    return result;
}
// ---- The closing screen (closing.h) ----
// The Vulkan renderer's thread asks for each picture's state here (RendererVulkan::StartClosingScreen).
void PrepareClosingFrame() {
    const double seconds = static_cast<double>(Closing::NowMs() - Closing::began_ms.load(std::memory_order_relaxed)) / 1000.0;
    vulkan_hud = MakeLoadingSnapshot(seconds + LoadingCalm());
    vulkan_loading = true;
}
namespace {
// The loading scene's program on the context current on this thread (the same shader as the OpenGL
// window's loading screen, Context::DrawLoading), for the closing screen's own EGL thread and for
// the launcher's pictures while it gets ready.
struct ClosingProgram {
    GLuint program{}, vao{}, words{};
    bool failed{};
    bool Ready() {
        if (program) return true;
        if (failed) return false;
        const std::string row = std::to_string(kLoadingWordsRow);
        const std::string fragment = "#version 330 core\nuniform usampler2D loading_words;\n"
            "uint loading_word(int i) { return texelFetch(loading_words, ivec2(i % " + row + ", i / " + row +
            "), 0).r; }\n" + kLoadingSceneGlsl +
            "uniform vec2 size; uniform float seconds; uniform uint state[24]; out vec4 color;\n"
            "void main(){ color = vec4(loading_scene(gl_FragCoord.xy, size, seconds, state), 1.0); }\n";
        const char* sources[]{
            "#version 330 core\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
            "gl_Position=vec4(p*2.0-1.0,0.0,1.0);}",
            fragment.c_str()};
        const GLuint built_program = glCreateProgram();
        bool built = true;
        for (unsigned i = 0; i < 2; ++i) {
            const GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
            glShaderSource(shader, 1, &sources[i], nullptr);
            glCompileShader(shader);
            GLint ok{};
            glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            glAttachShader(built_program, shader);
            glDeleteShader(shader);
            built = built && ok;
        }
        GLint linked{};
        if (built) {
            glLinkProgram(built_program);
            glGetProgramiv(built_program, GL_LINK_STATUS, &linked);
        }
        if (!linked) {
            glDeleteProgram(built_program);
            failed = true;
            Report("closing screen", "The loading scene's shader did not build: the screen stays as it is");
            return false;
        }
        program = built_program;
        glGenVertexArrays(1, &vao);
        glGenTextures(1, &words);
        glBindTexture(GL_TEXTURE_2D, words);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, kLoadingWordsRow,
                     GLsizei(std::size(kLoadingWords) / kLoadingWordsRow), 0, GL_RED_INTEGER, GL_UNSIGNED_INT,
                     kLoadingWords);
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program, "loading_words"), 0);
        return true;
    }
    void Draw(EGLint width, EGLint height) {
        const double seconds =
            static_cast<double>(Closing::NowMs() - Closing::began_ms.load(std::memory_order_relaxed)) / 1000.0;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(program);
        glBindVertexArray(vao);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, words);
        glViewport(0, 0, width, height);
        glUniform2f(glGetUniformLocation(program, "size"), float(width), float(height));
        glUniform1f(glGetUniformLocation(program, "seconds"), float(seconds + LoadingCalm()));
        const auto state = Loading::State();
        glUniform1uiv(glGetUniformLocation(program, "state[0]"), state.size(), state.data());
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    void Release() {
        if (program) glDeleteProgram(program);
        if (vao) glDeleteVertexArrays(1, &vao);
        if (words) glDeleteTextures(1, &words);
        program = vao = words = 0;
        failed = false;
    }
};
bool LoadClosingGl() {
    return gladLoadGLLoader([](const char* name) -> void* {
        return reinterpret_cast<void*>(eglGetProcAddress(name));
    }) != 0;
}
// The closing screen's own EGL thread: once the game's renderer has let the display go, until the
// launcher (or the next game) takes it.
struct ClosingThread {
    std::mutex mutex;
    std::thread thread;
    std::atomic<bool> stop{false}, done{true};
};
ClosingThread& Presenter() {
    static ClosingThread presenter;
    return presenter;
}
void ClosingMain(std::atomic<bool>& stop) {
    const auto opened = std::chrono::steady_clock::now();
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    ClosingProgram scene;
    unsigned frames = 0;
    const char* failed = nullptr;
    do {
        if (display == EGL_NO_DISPLAY) { failed = "eglGetDisplay"; break; }
#ifdef PS5_OPENGL_DYNAMIC_DISPLAY
        // The size and rate the launcher opens with (frontend.cpp OpenDisplay), so it takes the
        // display over without changing its mode.
        const int output = std::clamp(LoadPreferences().output, 0, static_cast<int>(std::size(kOutputWidth)) - 1);
        if (!eglSetDisplayModePS5(display, kOutputWidth[output], kOutputHeight[output]))
            (void)eglSetDisplayModePS5(display, kOutputWidth[0], kOutputHeight[0]);
        (void)eglSetDisplayRefreshPS5(display, 60);
#endif
        if (!eglInitialize(display, nullptr, nullptr)) { failed = "eglInitialize"; display = EGL_NO_DISPLAY; break; }
        if (!eglBindAPI(EGL_OPENGL_API)) { failed = "eglBindAPI"; break; }
        constexpr EGLint attributes[]{EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                                      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        EGLConfig config{};
        EGLint count{};
        if (!eglChooseConfig(display, attributes, &config, 1, &count) || count != 1) { failed = "eglChooseConfig"; break; }
        surface = eglCreateWindowSurface(display, config, 0, nullptr);
        if (surface == EGL_NO_SURFACE) { failed = "eglCreateWindowSurface"; break; }
        constexpr EGLint context_attributes[]{EGL_CONTEXT_MAJOR_VERSION_KHR, 4, EGL_CONTEXT_MINOR_VERSION_KHR, 6,
                                              EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
                                              EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
        if (context == EGL_NO_CONTEXT) { failed = "eglCreateContext"; break; }
        if (!eglMakeCurrent(display, surface, surface, context)) { failed = "eglMakeCurrent"; break; }
        (void)eglSwapInterval(display, 1);
        if (!LoadClosingGl()) { failed = "the OpenGL functions"; break; }
        EGLint width{}, height{};
        if (!eglQuerySurface(display, surface, EGL_WIDTH, &width) ||
            !eglQuerySurface(display, surface, EGL_HEIGHT, &height) || width <= 0 || height <= 0) {
            failed = "eglQuerySurface";
            break;
        }
        if (!scene.Ready()) break;
        while (!stop.load(std::memory_order_acquire)) {
            scene.Draw(width, height);
            if (!eglSwapBuffers(display, surface)) { failed = "eglSwapBuffers"; break; }
            if (frames++ == 0) {
                const std::string text = "first picture " +
                    std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - opened).count()) + " ms after the renderer let the display go";
                Report("closing screen", text.c_str());
            }
        }
    } while (false);
    if (failed) {
        char text[160];
        std::snprintf(text, sizeof(text), "not shown after the renderer: %s failed (0x%x)", failed,
                      static_cast<unsigned>(eglGetError()));
        Report("closing screen", text);
    }
    if (display != EGL_NO_DISPLAY) {
        if (context != EGL_NO_CONTEXT && eglGetCurrentContext() == context) scene.Release();
        Cleanup(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "closing screen release");
        if (context != EGL_NO_CONTEXT) Cleanup(eglDestroyContext(display, context), "closing screen context");
        if (surface != EGL_NO_SURFACE) Cleanup(eglDestroySurface(display, surface), "closing screen surface");
        Cleanup(eglTerminate(display), "closing screen display");
    }
    Closing::Step("closing screen (EGL) closed");
    (void)frames;
}
// The launcher's own pictures while it gets ready: a context of their own on its surface, so its
// GL state is not touched (made on the first picture, gone with ReleaseOnCurrent).
struct LauncherClosing {
    EGLDisplay display{EGL_NO_DISPLAY};
    EGLContext context{EGL_NO_CONTEXT};
    ClosingProgram scene;
    bool failed{};
};
LauncherClosing launcher_closing;
} // namespace
namespace ClosingScreen {
void Start() {
    if (!Closing::active.load(std::memory_order_acquire) || Closing::ScreenMode() == 2) return;
    auto& presenter = Presenter();
    std::scoped_lock lock{presenter.mutex};
    if (presenter.thread.joinable()) return;
    // A 120 Hz session hands the output back at 60 Hz as it closes: the display is changing, and
    // the launcher waits for it (display_refresh.h); nothing is drawn meanwhile.
    if (Display::settle.load()) return;
    presenter.stop.store(false);
    presenter.done.store(false);
    try {
        presenter.thread = std::thread([&presenter] {
            ClosingMain(presenter.stop);
            presenter.done.store(true, std::memory_order_release);
        });
    } catch (...) {
        presenter.done.store(true);
    }
}
void Stop() {
    auto& presenter = Presenter();
    std::scoped_lock lock{presenter.mutex};
    if (!presenter.thread.joinable()) return;
    presenter.stop.store(true, std::memory_order_release);
    // Bounded: a thread stuck in the driver must not keep the launcher (or the next game) away.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!presenter.done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (presenter.done.load(std::memory_order_acquire)) {
        presenter.thread.join();
    } else {
        Report("closing screen", "its thread did not stop within 3 s: left behind");
        presenter.thread.detach();
    }
}
bool DrawOnCurrent() {
    if (!Closing::active.load(std::memory_order_acquire) || launcher_closing.failed) return false;
    const EGLDisplay display = eglGetCurrentDisplay();
    const EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
    const EGLContext own = eglGetCurrentContext();
    if (display == EGL_NO_DISPLAY || surface == EGL_NO_SURFACE || own == EGL_NO_CONTEXT) return false;
    auto& closing = launcher_closing;
    if (closing.context == EGL_NO_CONTEXT || closing.display != display) {
        EGLint id{}, count{};
        EGLConfig config{};
        if (!eglQueryContext(display, own, EGL_CONFIG_ID, &id)) { closing.failed = true; return false; }
        const EGLint attributes[]{EGL_CONFIG_ID, id, EGL_NONE};
        if (!eglChooseConfig(display, attributes, &config, 1, &count) || count != 1) { closing.failed = true; return false; }
        constexpr EGLint context_attributes[]{EGL_CONTEXT_MAJOR_VERSION_KHR, 4, EGL_CONTEXT_MINOR_VERSION_KHR, 6,
                                              EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
                                              EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR, EGL_NONE};
        closing.context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
        if (closing.context == EGL_NO_CONTEXT) { closing.failed = true; return false; }
        closing.display = display;
    }
    bool drawn = false;
    if (eglMakeCurrent(display, surface, surface, closing.context)) {
        EGLint width{}, height{};
        if (LoadClosingGl() && eglQuerySurface(display, surface, EGL_WIDTH, &width) &&
            eglQuerySurface(display, surface, EGL_HEIGHT, &height) && width > 0 && height > 0 && closing.scene.Ready()) {
            closing.scene.Draw(width, height);
            drawn = eglSwapBuffers(display, surface) == EGL_TRUE;
        } else {
            closing.failed = true;
        }
    } else {
        closing.failed = true;
    }
    Cleanup(eglMakeCurrent(display, surface, surface, own), "launcher context back");
    return drawn;
}
void ReleaseOnCurrent() {
    auto& closing = launcher_closing;
    const EGLDisplay display = eglGetCurrentDisplay();
    if (closing.context != EGL_NO_CONTEXT && closing.display == display && display != EGL_NO_DISPLAY) {
        const EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
        const EGLContext own = eglGetCurrentContext();
        if (eglMakeCurrent(display, surface, surface, closing.context)) closing.scene.Release();
        Cleanup(eglMakeCurrent(display, surface, surface, own), "launcher context back");
        Cleanup(eglDestroyContext(display, closing.context), "launcher closing context");
    }
    closing.context = EGL_NO_CONTEXT;
    closing.display = EGL_NO_DISPLAY;
    closing.scene = {};
    closing.failed = false;
}
} // namespace ClosingScreen
}

#ifdef EDEN_GPU_PROBE
#include "gpu_probe.inc"
#endif
