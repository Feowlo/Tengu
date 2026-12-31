#include "core/file_sys/save_activity.h"
#include "core/arm/debug.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_thread.h"
// Opt-in controls and snapshots for reproducible racing game profiling.
#ifdef EDEN_MKW_DIAGNOSTICS
#define MKW_DIAGNOSTIC_INPUT 1
#endif
#if defined(EDEN_DEV_ROM_ID) || defined(MKW_DIAGNOSTIC_INPUT)
#include "development_input.h"
#endif
#include "public_switches.h"
#include "player_start.h"
#include "save_guard.h"
#include "save_copy_start.h"
#include "player_window.h"
#include "profile_miis.h"
#include <utility>
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <algorithm>
#include <exception>
#include "assets_dir.h"
#include "boot_watch.h"
#include "forwarded_launch.h"
#include "gpu_failure.h"
#include "guest_fault.h"
#include "game_reports_game.h"
#include "jit_list.h"
#include "boot_trace.h"
#ifdef PS5_NATIVE
#include "boot_monitor.h"
#include "elevation/elevation.hpp"
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
extern "C" void eden_restart_carry(const char* path, const char* text); // src/lifecycle.c
extern "C" size_t eden_heap_last_failure(unsigned*, size_t*);
// (src/guest_memory_service.inc) The memory emergency, raised for a heap request that found no memory.
extern "C" void eden_memory_emergency_raise(void) __attribute__((weak));
#endif
#ifdef EDEN_DEV_VULKAN
#include "sdk_audit.h"
#endif
#include <filesystem>
#include <unistd.h>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <new>
#include <string_view>
#include <stdexcept>
#include <fstream>
#include <nlohmann/json.hpp>
#include "devices.h"
#include "diagnostics.h"
#ifdef EDEN_PS5_VULKAN
extern "C" void vka_rc_counts(unsigned* made, unsigned* kept) __attribute__((weak));  // nvn_recompile.c
namespace Vulkan { void WaitNvnDirectSaves(); }  // vk_nvn_direct_background_save.cpp (closing.h)
#endif
#include "hud.h"
#include "display_refresh.h"
#include "log_caps.h"
#include "log_flusher.h"
#include "env_snapshot.h"
#include "logs_switch.h"
#include "multiplayer_logging.h"
#include "mod_source.h"
#include "leftovers_places.h"
#include "mod_temp.h"
#include "mods.h"
#include "mods_view.h"
#include "joined_games.h"
#include "core/file_sys/bis_factory.h"
#include "memory_size.h"
#include "game_versions.h"
#include "content_compat.h"
#include "content_facts.h"
#include "start_updates.h"
#include "controller_applet.h"
#include "error_applet.h"
#include "keyboard_applet.h"
#include "load_address.h"
#include "preferences.h"
#include "metadata_bridge.h"
#ifdef EDEN_PS5_OPENGL
#include "graphics.h"
#include "video_core/renderer_base.h"
#include "video_core/rasterizer_interface.h"
#endif
#include "closing.h"
#include "play_time.h"
#ifdef PS5_NATIVE
#include "achievements/host.h"
#include "achievement_popup_look.h"
#include "player_screen.h"
#include "prepare_screen_host.h"
#include "eglantineps5/pe/audio/cue_feel.hpp"
#include "eglantineps5/pe/ui/tokens.hpp"
#endif
#include "video_presets.h"
#include "game_rates.h"
#ifndef EDEN_PS5_OPENGL
// No EGL in this build (graphics.cpp is not in it): no closing screen, only the close's line.
namespace Eden {
void PrepareClosingFrame() {}
void SaveSessionMeasurement() {}
void NoteGameRate() {}
namespace ClosingScreen {
void Start() {}
void Stop() {}
bool DrawOnCurrent() { return false; }
void ReleaseOnCurrent() {}
} // namespace ClosingScreen
} // namespace Eden
#endif
#ifdef PS5_NATIVE
#include "native_directory.h"
#include "extracted_game.h"
#include "cache_budget.h"
#include "guest_clock.h"
#include "hang_stacks.h"
#include "input_recording_start.h"
#include "shots.h"
#include "performance.h"
#include "crash_site.h"
#include "core/memory.h"
#include "video_core/dma_pusher.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/nx2_loading_probe.h"
#include "stall_watchdog.h"
#include "start_memory.h"
#include "dev_vulkan.h"
#include "../src/fastmem.h"
// The 64-bit fastmem window's demoted sites, kept per title (headless/dynarmic/fastmem-callback.cmake).
extern "C" std::size_t eden_fastmem64_load_sites(const char*, unsigned long long, const unsigned char*) __attribute__((weak));
extern "C" unsigned long long eden_fastmem_demotion_count() __attribute__((weak));
extern "C" std::size_t eden_fastmem64_save_sites(const char*, unsigned long long, unsigned long long,
                                                 const unsigned char*) __attribute__((weak));
#include "crash_report.h"
#include "eglantineps5/frontend.h"
#include "eglantineps5/version.h"
#include "fresh_start_run.h"
extern "C" void ps5_opengl_heap_snapshot(const char*, unsigned);
extern "C" std::int64_t sceKernelGetDirectMemorySize();
extern "C" void eden_clock_sites_start(); // src/clock_sites.c
// headless/crash_report.cpp: a crash ends the running game's play-time session at its moment (one
// clock read and one pwrite: safe in the signal handler).
extern "C" void eden_play_time_crash(void) { Eden::PlayTime::CrashNote(); }
#else
#include <malloc.h>
#include "mock_devices.h"
#endif
#include "common/fs/cache_use.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/file_sys/savedata_factory.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/service/acc/default_profile_image.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/registered_cache.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/set/settings_types.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
// The game's small controller hold type (UpdateGrips) is asked of the HID service; its headers bring kernel
// ones that do not pass this file's warnings.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-private-field"
#include "core/hle/service/hid/hid_server.h"
#include "core/hle/service/sm/sm.h"
#include "hid_core/resource_manager.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/mouse/jcms_input.h"
#include "hid_core/resources/npad/npad.h"
#pragma GCC diagnostic pop
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field"
#include "core/hle/kernel/k_process.h"  // every build: the game's code address (jit_list.h)
// (EglantinePS5) The renderer's freeze note asks for every guest thread's state: the session's loop writes it.
static std::atomic<bool> freeze_stacks_due{false};
extern "C" void eden_freeze_stacks(void) { freeze_stacks_due.store(true, std::memory_order_relaxed); }
#ifdef PS5_NATIVE
#include "core/hle/kernel/k_thread.h"
#endif
#pragma clang diagnostic pop
#ifdef EDEN_DEV_PROFILE
#include "crash_trigger.h"
#include "watch.h"
#include "core/arm/debug.h"
#include "core/memory.h"
extern "C" bool eden_jit_shared;  // headless/dynarmic/jit_group_support.inc
#endif
#include "video_core/gpu.h"
#ifdef EDEN_PS5_FRAMEGEN
#include "video_core/frame_gen/lossless_dll.h"
#endif
#include "app_user.h"
#include "profiles.h"
#include "stop_limit.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_memory_layout.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/kernel.h"
namespace Common {
bool SparseTablesAvailable() noexcept; // src/memory_pages.cpp
void GuestMemoryUsage(std::size_t* span, std::size_t* held) noexcept;
std::size_t GuestMemoryHeldIn(std::uint64_t offset, std::size_t bytes) noexcept;
std::size_t GuestPinnedSlots() noexcept;
void GuestMemorySplit(char* line, std::size_t size) noexcept;
void GuestViewCounts(std::uint64_t* made, std::uint64_t* gone, std::uint64_t* failed, std::uint64_t* bytes, std::uint64_t* fill_bytes,
                     std::uint64_t* frees) noexcept;
}
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
static bool dev_stop_hang = false; // dev-settings stop_hang=on
static bool dev_load_hang = false; // dev-settings load_hang=on
#endif

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() { UpdateCurrentFramebufferLayout(1280, 720); }
    ~HeadlessWindow() override = default;
    bool IsShown() const override { return false; }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
};

#ifdef PS5_NATIVE
// First start with filesystem access: copy what the sandbox kept (settings, covers, Eden's saves
// and caches) into /data/Tengu. Only folders that do not exist yet are filled, and the
// sandbox copy stays, so an older EglantinePS5 still finds its data.
static void MigrateSandboxData() {
    const std::filesystem::path sandbox{"/mnt/sandbox/PPSA73648_000/download0"};
    const std::pair<std::filesystem::path, std::string> moves[] = {
        {sandbox / "eden-headless-g7/user", Eden::UserDir()},
        {sandbox / "eglantineps5/covers", Eden::CoversDir()},
    };
    const auto options = std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing;
    for (const auto& [from, to] : moves) {
        std::error_code error;
        if (Eden::DirectoryExists(to) || !Eden::DirectoryExists(from.string())) continue;
        std::filesystem::copy(from, to, options, error);
        const std::string detail = from.string() + " -> " + to + (error ? " failed: " + error.message() : "");
        Eden::Report("data migration", detail.c_str());
    }
    // Settings files (not the covers folder) go to config/.
    if (!Eden::DirectoryExists(Eden::ConfigDir()) && Eden::DirectoryExists((sandbox / "eglantineps5").string())) {
        std::error_code error;
        std::filesystem::create_directories(Eden::ConfigDir(), error);
        for (std::filesystem::directory_iterator it{sandbox / "eglantineps5", error}, end; !error && it != end; it.increment(error))
            if (it->is_regular_file())
                std::filesystem::copy_file(it->path(), std::filesystem::path{Eden::ConfigDir()} / it->path().filename(),
                                           std::filesystem::copy_options::skip_existing, error);
        Eden::Report("data migration", error ? ("settings failed: " + error.message()).c_str() : "settings copied");
    }
}
#endif

#ifdef PS5_NATIVE
// Game files an early version kept inside the app's folder (assets/ with keys, firmware and
// roms) move to /data/Tengu, where replacing the app cannot take them away: an update
// that replaces the whole folder left the app without its keys and games. Both are on /data, so
// it is a rename of each folder. Nothing moves unless all of it can: a folder chosen in Settings,
// or anything already in /data/Tengu, leaves everything where it is.
static void MoveGameFilesOutOfTheApp() {
    const std::string from = std::string{Eden::kInstallDir} + "/assets", to = Eden::DataDir();
    const std::string saved = Eden::LoadSavedAssetsDir();
    if ((!saved.empty() && saved != from) || !Eden::FileExists(from + "/keys/prod.keys") ||
        Eden::FileExists(to + "/keys/prod.keys"))
        return;
    static constexpr const char* kFolders[] = {"keys", "firmware", "roms", "updates", "mods", "ryujinx", "save-import"};
    (void)mkdir(to.c_str(), 0777);
    for (const char* folder : kFolders) {
        const std::string target = to + "/" + folder;
        if (Eden::DirectoryExists(from + "/" + folder) && rmdir(target.c_str()) != 0 && errno != ENOENT) {
            Eden::Report("game files", ("Left in the app's folder: " + target + " already holds files").c_str());
            return;
        }
    }
    int moved = 0;
    for (const char* folder : kFolders) {
        const std::string source = from + "/" + folder, target = to + "/" + folder;
        if (!Eden::DirectoryExists(source)) continue;
        if (std::rename(source.c_str(), target.c_str()) != 0) {
            Eden::Report("game files", ("Could not move " + source + " to " + target + ": " + std::strerror(errno)).c_str());
            continue;
        }
        ++moved;
    }
    if (!saved.empty()) (void)Eden::SaveAssetsDir(to);
    Eden::Report("game files", (std::to_string(moved) + " folders moved from " + from + " to " + to +
                                ", where an update of the app leaves them alone").c_str());
}
#endif

// A player who has a single small controller plays it on a whole DualSense (Pad::Grip): the pad presses
// that small controller's buttons and moves its stick from both halves. When the game has single small controllers
// held sideways (their hold type, set by the game), the DualSense is still held as usual, and
// the pad also turns the stick, the button places and the motion by a quarter. Asked a few
// times a second.
static void UpdateGrips(Core::System& system, Eden::Pad& pad) {
    using Grip = Eden::Pad::Grip;
    static unsigned calls = 0;
    static std::array<Grip, Eden::Pad::kMaxPlayers> last{};
    if (calls++ % 15 != 0) return;
    Eden::FollowHandheld(system.HIDCore());
    bool sideways = false;
    if (const auto hid = system.ServiceManager().GetService<Service::HID::IHidServer>("hid")) {
        const auto resources = hid->GetResourceManager();
        const auto npad = resources ? resources->GetNpad() : nullptr;
        const auto applets = resources ? resources->GetAppletResource() : nullptr;
        auto hold = Service::HID::NpadJoyHoldType::Vertical;
        sideways = npad && applets && npad->GetNpadJoyHoldType(applets->GetActiveAruid(), hold).IsSuccess() &&
                   hold == Service::HID::NpadJoyHoldType::Horizontal;
    }
    for (std::size_t index = 0; index < Eden::Pad::kMaxPlayers; ++index) {
        const auto style = system.HIDCore().GetEmulatedControllerByIndex(index)->GetNpadStyleIndex();
        const Grip grip =
            style == Core::HID::NpadStyleIndex::JoyconLeft ? (sideways ? Grip::sideways_left : Grip::upright_left) :
            style == Core::HID::NpadStyleIndex::JoyconRight ? (sideways ? Grip::sideways_right : Grip::upright_right) :
                                                              Grip::usual;
        pad.SetGrip(index, grip);
        if (grip == last[index]) continue;
        last[index] = grip;
        Eden::Report("controllers", ("Player " + std::to_string(index + 1) +
                                     (grip == Grip::usual ? ": controller as usual" :
                                      grip == Grip::sideways_left ? ": a left small controller held sideways, turned for a DualSense held as usual" :
                                      grip == Grip::sideways_right ? ": a right small controller held sideways, turned for a DualSense held as usual" :
                                      grip == Grip::upright_left ? ": a left small controller held upright; the shapes are its four buttons, the arrows and either stick its stick" :
                                                                   ": a right small controller held upright; the shapes are its four buttons, the arrows and either stick its stick")).c_str());
    }
}

#ifdef EDEN_PS5_RADV
void EdenRegisterNirBackend(); // nir_backend.cpp
#endif

#if defined(PS5_NATIVE)
// (logs_switch.h) Measurement switches whose only output is the logs, off while logs are: the replay's
// hitch report and stall dumps (vka_perf.c) and the hang watch (hang_stacks.h). A switch env.txt sets
// keeps its value. The hang watch is decided once a process, at its first thread name.
static constexpr const char* kLogOnlySwitches[] = {"DM_VK_HITCH_MS", "DM_VK_STALL_DUMP_MS", "DM_VK_OTHER_SAMPLE_MS",
                                                   "EDEN_HANG_STACKS"};
static void SetLogOnlySwitches(bool logs) {
    static bool set_here[std::size(kLogOnlySwitches)] = {};
    for (std::size_t i = 0; i < std::size(kLogOnlySwitches); ++i) {
        if (!logs && std::getenv(kLogOnlySwitches[i]) == nullptr) {
            setenv(kLogOnlySwitches[i], "0", 1);
            set_here[i] = true;
        } else if (logs && std::exchange(set_here[i], false)) {
            unsetenv(kLogOnlySwitches[i]);
        }
    }
}

// EDEN_LOGS from env.txt (the app folder's, then /data/Tengu's, which wins) for the decision at
// start: main reads env.txt as a whole only later, and the early reader above main may find /data
// closed before filesystem access.
static void ReadLogsSwitch() {
    for (const std::string& path : {Eden::AppFile("env.txt"), Eden::DataDir() + "/env.txt"}) {
        std::ifstream environment(path);
        for (std::string entry; std::getline(environment, entry);) {
            if (!entry.empty() && entry.back() == '\r') entry.pop_back();
            if (entry.rfind("EDEN_LOGS=", 0) == 0) setenv("EDEN_LOGS", entry.c_str() + 10, 1);
        }
    }
}

// Settings > Diagnostics > Logs (logs_switch.h), read again before each game: changed in the launcher,
// it applies from this game on. The streams move between their files and /dev/null, Eden's log file
// is opened or no longer written, the alive record and the boot trace start or stop.
static void ApplyLogsSetting(Eden::LogFlusher& flusher) {
    const Eden::Preferences preferences = Eden::LoadPreferences();
    const bool logs = Eden::Logs::Decide(!Eden::FilesystemAccess() || preferences.logs);
    if (logs == Eden::Logs::On()) return;
    Eden::Multiplayer::SetDetailedLogging(logs && preferences.detailed_logging);
    if (!logs) {
        Eden::Report("logs", "Off from here (Settings > Diagnostics > Logs)");
        Eden::Logs::on_now.store(false, std::memory_order_relaxed);
        Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Critical});
        Common::Log::SetFileWrites(false);
        Eden::Performance::StopAliveRecord();
        Eden::BootTrace::Ready(Eden::LogsDir(), Eden::FilesystemAccess(), false);
        Eden::Crash::SetLogs(false);
        SetLogOnlySwitches(false);
        (void)flusher.Redirect(false);
        return;
    }
    const bool redirected = flusher.Redirect(true);
    Eden::Logs::on_now.store(true, std::memory_order_relaxed);
    SetLogOnlySwitches(true);
    Eden::Crash::SetLogs(true);
    Common::Log::SetFileWrites(true);  // (the game's filter is set as it starts)
    Eden::Performance::StartAliveRecord(Eden::LogsDir(), false);
    Eden::BootTrace::Ready(Eden::LogsDir(), Eden::FilesystemAccess(), true);
    Eden::Report("logs", redirected ? "On from here (Settings > Diagnostics > Logs)"
                                    : "On from here (Settings > Diagnostics > Logs); stderr.log or heap.log could not be opened");
}

// Development: /data/Tengu/env.txt also applies before the core's static initializers.
// Several of its diagnostic switches are constants read with getenv at start-up
// (EDEN_NX2_GUEST_THREAD_STATS, EDEN_NX2_FS_READ_TRACE...), which main's reader came too late for.
__attribute__((constructor(101))) static void EarlyEnvironment() {
    std::FILE* const file = std::fopen((Eden::DataDir() + "/env.txt").c_str(), "r");
    if (file == nullptr) return;
    char line[512];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        line[std::strcspn(line, "\r\n")] = 0;
        char* const split = std::strchr(line, '=');
        if (line[0] == '#' || split == nullptr || split == line) continue;
        *split = 0;
        if (Eden::PublicSwitches::Allowed(line)) setenv(line, split + 1, 1);
    }
    std::fclose(file);
}
#endif


int main(int argc, char** argv) {
    try {
#ifdef EDEN_PS5_RADV
        // Compute shaders reach RADV as NIR where translatable (nir_handoff.h; EDEN_NX2_NIR=0: SPIR-V).
        EdenRegisterNirBackend();
#endif
        std::FILE* report = stdout;
        SCOPE_EXIT { if (report != stdout) std::fclose(report); };
        std::setvbuf(report, nullptr, _IONBF, 0);
#ifdef PS5_NATIVE
        Eden::BootTrace::Begin(Eden::kAppVersion, __DATE__ " " __TIME__);
        // The PS5 keyboard's module, for a game's text entry: asked for before anything else
        // changes what the app may load (system_keyboard.h).
        Eden::BootTrace::Line("PS5 keyboard module: %#x", static_cast<unsigned>(Eden::PrepareSystemKeyboard()));
        Eden::BootTrace::Line("requesting filesystem access");
        // Filesystem access beyond the sandbox, first: every path below depends on it
        // (assets_dir.h). A resident upstream Lapy service gets the first opportunity; otherwise
        // the packaged exact-title upstream helper is sent to the local elfldr. EglantinePS5
        // contains no locally implemented kernel mutation code. If neither path works, the app
        // keeps its sandbox paths.
#if defined(EDEN_DEV_PROFILE)
        // Development: a start without access, to see what the launcher says then.
        if (access("/app0/no-filesystem-access.txt", F_OK) == 0) Eden::FilesystemAccessStatus() = 99;
        else
#endif
        Eden::FilesystemAccessStatus() = static_cast<int>(elevation::request(elevation::Capability::filesystem));
        Eden::BootTrace::Line("filesystem access returned status=%d, uid %d/%d gid %d/%d", Eden::FilesystemAccessStatus(),
                              static_cast<int>(getuid()), static_cast<int>(geteuid()), static_cast<int>(getgid()),
                              static_cast<int>(getegid()));
#if defined(EDEN_DEV_PROFILE)
        // Upstream Lapy deliberately accepts only a single-threaded target. Keep every
        // development worker behind the completed elevation exchange.
        Eden::Stall::Start();
#endif
        // Elevation leaves the effective group (1) apart from the real one (0), and Mesa turns
        // RADV's disk cache off for a process whose real and effective ids differ, so no
        // compiled shader was ever kept between sessions. Match them; the effective user is
        // root, which may set its group.
        if (getegid() != getgid() && setegid(getgid()) != 0)
            Eden::Report("filesystem access", "Could not match the effective group; RADV's disk cache stays off");
        if (Eden::FilesystemAccess()) {
            MigrateSandboxData();
            MoveGameFilesOutOfTheApp();
        }
        for (const auto& folder : {Eden::UserDir(), Eden::ConfigDir(), Eden::CoversDir(), Eden::LogsDir()}) {
            std::error_code folder_error;
            std::filesystem::create_directories(folder, folder_error);
        }
        Eden::SaveCopy::AtStart();
        // Settings > Diagnostics > Logs (logs_switch.h): off for players, EDEN_LOGS=1 (env.txt) for a
        // test. Without access to the storage the setting cannot be read: logs on, to say why.
        ReadLogsSwitch();
        const bool logs = Eden::Logs::Decide(!Eden::FilesystemAccess() || Eden::LoadPreferences().logs);
        Eden::Logs::on_now.store(logs, std::memory_order_relaxed);
        SetLogOnlySwitches(logs);
        // (fresh_start.h) The process before this one ended a game and started the app again to
        // carry on in a fresh process: its note says with what. Taken once, here; a crash's note
        // comes first (that start shows the crash notice and nothing else).
        long long fresh_age_ms = 0;
        std::optional<Eden::FreshStart::Request> fresh =
            Eden::FreshStart::Take(Eden::LogFile(Eden::FreshStart::kNoteName), Eden::FreshStart::WallMs(), &fresh_age_ms);
        if (fresh && Eden::FileExists(Eden::LogFile("crash-note.txt"))) fresh.reset();
        // Keep the previous session's logs: a freeze is diagnosed after the app is reopened. A
        // process that carries on after a game writes on in the same logs instead: one opening of
        // the app stays one stderr.log, with the game's lines in it, as when it was one process.
        // With logs off they stay as they are, unless a crash report wants them (TakeLast).
        // A game that would not stop (stop_limit.h): that run's logs first, under names nothing overwrites
        // (a crash report takes them instead, below).
        const unsigned stopped_logs = logs && !Eden::FileExists(Eden::LogFile("crash-note.txt"))
            ? Eden::LogCaps::KeepStopped(Eden::LogsDir(), Eden::UserDir() + "/log", Eden::LogFile("stop-limit.txt")) : 0;
        if (!fresh && (logs || Eden::FileExists(Eden::LogFile("crash-note.txt"))))
        for (const char* name : {"stderr.log", "heap.log"}) {
            const std::string log = Eden::LogFile(name);
            std::rename(log.c_str(), (log.substr(0, log.size() - 4) + ".prev.log").c_str());
        }
        // A crash report the previous run left: that run's logs move beside it, and the launcher
        // says where it is (crash_report.h).
        const Eden::Crash::Last last_crash = Eden::Crash::TakeLast(Eden::LogsDir(), Eden::UserDir() + "/log/eden_log.txt");
        Eden::GameReports::TakeLastRun(last_crash.report);
#ifdef EDEN_DEV_PROFILE
        // UI inspection captures are disposable; keep saves, settings and shader caches.
        for (const char* name : {"ui-preview.bmp", "ui-main.bmp", "ui-nav.bmp",
                                 "ui-library.bmp", "ui-about.bmp"})
            std::filesystem::remove(std::filesystem::path{Eden::ConfigDir()} / name);
        for (const char* name : {"eden_log.txt", "eden_log.txt.old.txt"})
            std::filesystem::remove(std::filesystem::path{Eden::UserDir()} / "log" / name);
#endif
        // Logs off: both streams write to /dev/null, and the files keep the last session with logs.
        if (logs) {
            if (!std::freopen(Eden::LogFile("stderr.log").c_str(), fresh ? "a" : "w", stderr) ||
                !std::freopen(Eden::LogFile("heap.log").c_str(), fresh ? "a" : "w", stdout)) return 2;
        } else {
            (void)Eden::LogFlusher::Discard(stderr, Eden::LogFile("stderr.log"));
            (void)Eden::LogFlusher::Discard(stdout, Eden::LogFile("heap.log"));
        }
        // Console storage writes take ~25 ms each; a background thread writes both streams out,
        // unless Settings > Diagnostics asks for every line at once (to find a crash).
        static Eden::LogFlusher log_flusher;
        {
            // Each file within its cap for however long the session runs (log_caps.h); the caps
            // EDEN_LOG_CAP_KB asks for are set once env.txt is read, below.
            const Eden::LogCaps::Caps caps;
            log_flusher.Watch(stderr, Eden::LogFile("stderr.log"), Eden::LogFile("stderr.prev.log"), caps.stderr_log);
            log_flusher.Watch(stdout, Eden::LogFile("heap.log"), Eden::LogFile("heap.prev.log"), caps.heap_log);
            log_flusher.SetWatching(logs);
        }
        // (Once a second on its thread: the second pass of the cleanup after a game, performance.cpp.)
        log_flusher.SetTick(&Eden::Performance::SessionCleanupTick);
        if (!log_flusher.Start(logs && Eden::LoadPreferences().immediate_logs)) return 2;
        Eden::Crash::Install(Eden::LogsDir(), Eden::kAppVersion, last_crash.restarted);
        Eden::Crash::SetLogs(logs);
        if (logs) Eden::Performance::StartAliveRecord(Eden::LogsDir());   // (how the last run ended, when no report says)
        Eden::BootTrace::Ready(Eden::LogsDir(), Eden::FilesystemAccess(), logs);
        Eden::BootTrace::Line("logs and crash handler ready (%s)", Eden::LogsDir().c_str());
        if (fresh) {
            const std::string text = "a fresh process, " + std::to_string(fresh_age_ms) + " ms after the last one asked for it (" +
                                     (fresh->next == Eden::FreshStart::Next::game ? "to start " + fresh->game : std::string{"to open the launcher"}) + ")";
            Eden::Report("fresh start", text.c_str());
            Eden::BootTrace::Line("fresh start: %s", text.c_str());
        }
        // What every later "memory ..." line is compared with (performance.cpp, MemorySummary).
        Eden::Performance::MemorySummary(fresh ? "at app start (a fresh process after a game)" : "at app start");
        for (const char* folder : {"/app0", Eden::kMountedAppDir, Eden::kInstallDir, "/mnt/sandbox/PPSA73648_000/app0"})
            Eden::BootTrace::Line("app folder candidate %s: eboot %s, font %s", folder,
                                  Eden::FileExists(std::string{folder} + "/eboot.bin") ? "yes" : "no",
                                  Eden::FileExists(std::string{folder} + "/ui/fonts/montserrat-medium.pefont") ? "yes" : "no");
        Eden::BootTrace::Line("app folder: %s", Eden::AppDir().c_str());
        std::set_new_handler([] {
            unsigned reason = 0;
            size_t count = 0;
            const size_t bytes = eden_heap_last_failure(&reason, &count);
            // (EglantinePS5) Not the end at the first refusal: the memory emergency is raised (the
            // renderer lets go of what is not drawn now, the keeper gives free pieces back), and the
            // request is tried again, every 20 ms for EDEN_HEAP_RETRY_MS (default 15000, for a request
            // of more than 64 MiB 3000; 0: as before, at once). 15 s: what the renderer lets go of comes
            // back from the driver 10 s later (RADV_PS5_TRIM_QUARANTINE_MS); after 3 s a sports game
            // (run 384m) ended with 2 GiB of idle textures. operator new calls the handler
            // again for as long as it returns. A
            // thread that still has nothing then ends the session as before. The time counts from a
            // thread's first refusal; one more than 20 s after the thread's last starts anew (malloc
            // itself waits as long before it refuses, heap_pages.cpp: at 5 s each was a first one).
            {
                static const long long retry_set_ns = [] {
                    const char* value = std::getenv("EDEN_HEAP_RETRY_MS");
                    return (value != nullptr ? std::strtoll(value, nullptr, 10) : 15000LL) * 1'000'000LL;
                }();
                const long long retry_ns = bytes > (std::size_t{64} << 20) ? std::min(retry_set_ns, 3'000'000'000LL) : retry_set_ns;
                static thread_local long long first_ns = 0, last_ns = 0;
                static thread_local unsigned tries = 0;
                static std::atomic<unsigned> lines{0};
                const long long now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch()).count();
                if (tries == 0 || now - last_ns > 5'000'000'000LL + retry_ns) {
                    tries = 0;
                    first_ns = now;
                }
                last_ns = now;
                if (retry_ns > 0 && &eden_memory_emergency_raise != nullptr && now - first_ns < retry_ns) {
                    if (tries++ == 0 && lines.fetch_add(1, std::memory_order_relaxed) < 32)
                        std::fprintf(stderr, "EDEN_HEAP_RETRY requested=%zu reason=%u count=%zu: the memory emergency is raised and the "
                                             "request tried again for %lld ms (EDEN_HEAP_RETRY_MS)\n",
                                     bytes, reason, count, retry_ns / 1'000'000LL);
                    eden_memory_emergency_raise();
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    return;
                }
                if (tries != 0)
                    std::fprintf(stderr, "EDEN_HEAP_RETRY gave up after %u tries in %lld ms\n", tries, (now - first_ns) / 1'000'000LL);
                tries = 0;
            }
            std::fprintf(stderr, "EDEN_HEAP_FAILURE requested=%zu reason=%u count=%zu\n", bytes,
                         reason, count);
            ps5_opengl_heap_snapshot("allocation_failure", 0);
            std::fflush(stdout);
            Eden::Report("allocation failure", "operator new: heap exhausted");
            throw std::bad_alloc{};
        });
        // Name the exception in klog, then the crash report (which starts the app again).
        std::set_terminate([] {
            const char* detail = "no active exception";
            if (const auto current = std::current_exception()) {
                try {
                    std::rethrow_exception(current);
                } catch (const std::exception& error) {
                    detail = error.what();
                } catch (...) {
                    detail = "non-standard exception";
                }
            }
            Eden::Report("terminate", detail);
            Eden::Crash::Fail(detail);
        });
        {
            // The ids too: Mesa's disk cache turns itself off when the effective and real ids differ.
            const std::string access = "status=" + std::to_string(Eden::FilesystemAccessStatus()) +
                " elevation=" + elevation::path() +
                " app=" + Eden::AppDir() + " data=" + Eden::UserDir() + " game_files=" + Eden::AssetsDir() +
                " uid=" + std::to_string(getuid()) + "/" + std::to_string(geteuid()) +
                " gid=" + std::to_string(getgid()) + "/" + std::to_string(getegid());
            Eden::Report("filesystem access", access.c_str());
            if (Eden::FilesystemAccess() && Eden::AssetsDir() == Eden::DataDir())
                for (const char* folder : {"/keys", "/firmware", "/roms", "/updates", "/mods", "/ryujinx"})
                    (void)mkdir((Eden::DataDir() + folder).c_str(), 0777);
            // RADV's shader cache is kept with the app's data (its own default is /app0), so it also
            // works when the app is installed as a read-only package image. The cache an earlier
            // version kept in the app folder moves over.
            if (Eden::FilesystemAccess()) {
                const std::string cache = Eden::DataDir() + "/cache/radv";
                const std::string before = Eden::AppFile("radv-shader-cache");
                (void)mkdir((Eden::DataDir() + "/cache").c_str(), 0777);
                if (!Eden::DirectoryExists(cache) && Eden::DirectoryExists(before) &&
                    std::rename(before.c_str(), cache.c_str()) != 0)
                    Eden::Report("cache", "The driver's shader cache could not move to the data folder; it starts empty");
                (void)mkdir(cache.c_str(), 0777);
                setenv("MESA_SHADER_CACHE_DIR", cache.c_str(), 1);
                // The console gives a process ~267 descriptors (RLIMIT_NOFILE says 13952). Mesa's
                // cache database keeps 4 open per part, opening parts as they are used: its default
                // 50 parts grew to ~84 descriptors in two minutes of a racing game (and could
                // reach 200), which with the 128 the VFS keeps for loose game files ran out and the
                // game's own file opens failed ("Too many open files"). 4 parts: 16 at most.
                setenv("MESA_DISK_CACHE_DATABASE_NUM_PARTS", "4", 0);
                // (EglantinePS5) A size cap on the driver's cache (Mesa's default is 1 GiB): its database drops the
                // least recently used entries past it.
                setenv("MESA_SHADER_CACHE_MAX_SIZE", "256M", 0);
                Eden::Report("cache", ("RADV shader cache: " + cache).c_str());
            }
        }
        // Whether Eden's large tables can be sparse on this console (src/memory_pages.cpp),
        // decided now: every session's log says it, with or without a game.
        (void)Common::SparseTablesAvailable();
        {
            // A game that would not stop made the app start again (stop_limit.h): this log says so.
            const std::string note = Eden::LogFile("stop-limit.txt");
            if (std::remove(note.c_str()) == 0)
                Eden::Report("exit", "The last game did not stop (or finish loading) within ten seconds of being "
                                     "asked to, so Tengu started again");
            if (stopped_logs != 0)
                Eden::Report("exit", ("That run's logs are kept as " + Eden::LogsDir() + "/stopped-* (" +
                                      std::to_string(stopped_logs) + " files)").c_str());
            Eden::StopLimit::Start(note);
        }
        // (Not with logs off: a test sets EDEN_LOGS=1.)
        if (logs) {
            report = std::fopen(Eden::LogFile("result.tsv").c_str(), fresh ? "a" : "w");
            if (!report) { report = stdout; return 2; }
        }
        std::puts("[headless-startup] directories_ready");
#ifdef EDEN_DEV_VULKAN
        if (std::filesystem::exists(Eden::AppFile("sdk-audit.txt"))) {
            Eden::AuditSdk();
            std::puts("EDEN_SDK_AUDIT_COMPLETE");
            std::fflush(stdout);
            // Keep the sandbox mounted for the existing bounded FTP collector.
            std::this_thread::sleep_for(std::chrono::seconds(30));
            return 0;
        }
#endif
        const std::string user_dir = Eden::UserDir();
#ifdef EDEN_PS5_OPENGL
        const auto native_shader_cache = std::filesystem::path{user_dir} / "cache/native-opengl";
        if (setenv("PS5_GLTHREAD", "1", 1) != 0)
            throw std::runtime_error("Cannot configure GL worker");
#if defined(EDEN_DEV_PROFILE) && !defined(EDEN_DEV_VULKAN)
        Eden::Performance::BeginPcSampling();
        // A driver rebuild already invalidates these compiler records. Drop its
        // obsolete slots so repeated development builds fit the 256 MiB sandbox.
        std::string cached_runtime;
        std::ifstream(native_shader_cache / "development-runtime") >> cached_runtime;
        if (cached_runtime != EDEN_DEV_GL_VERSION) {
            std::filesystem::create_directories(native_shader_cache);
            std::error_code directory_error;
            size_t removed = 0;
            for (const auto& entry : Eden::ReadNativeDirectory(native_shader_cache, directory_error)) {
                const auto name = entry.path().filename().string();
                const auto dot = name.find(".bin");
                if ((dot == 3 || dot == 4) &&
                    name.find_first_not_of("0123456789abcdef", 0) == dot)
                    removed += std::filesystem::remove(entry.path());
            }
            if (directory_error) throw std::system_error(directory_error, "Read native compiler cache");
            std::ofstream(native_shader_cache / "development-runtime") << EDEN_DEV_GL_VERSION;
            std::printf("EDEN_DEV_CACHE removed_obsolete_files=%zu\n", size_t(removed));
        }
        for (unsigned i = 0; i < 8; ++i)
            std::filesystem::remove(std::filesystem::path{Eden::LogsDir()} /
                                    ("pass-" + std::to_string(i) + ".ppm"));
#endif
        std::error_code cache_error;
        std::filesystem::create_directories(native_shader_cache, cache_error);
        if (!cache_error && setenv("PS5_SHADER_CACHE_DIR", native_shader_cache.c_str(), 1) != 0)
            throw std::runtime_error("Cannot configure native shader cache");
#endif
        std::string launch_error;
        // The previous run crashed: the launcher says where its report is (and that logs were off).
        if (!last_crash.report.empty())
            launch_error = std::string{last_crash.logs ? Eden::Crash::kNotice : Eden::Crash::kNoticeWithoutLogs} +
                           last_crash.report;
        // It crashed on a guest core while the game started: the game couldn't start (a whole
        // sentence, the launcher shows it as a failed start), and the report is in the log.
        if (const char* notice = Eden::Crash::StartFailedNotice(last_crash)) {
            std::fprintf(stderr, "[Tengu] boot: the last start crashed on a guest core; report %s\n",
                         last_crash.report.c_str());
            launch_error = notice;
        }
        const Eden::ForwardedArgs forwarded = Eden::ParseForwardedArgs(argc, argv);
        std::string forwarded_game;
        // The version a PS5 home screen tile of one version starts (game_versions.h: "?version=<ID>"
        // after the game's path); empty: the game's own tile, which asks when the game has several.
        std::string forwarded_version;
        bool forwarded_session = false;
        // Where the session's game was started from (boot_watch.h, Place): the launcher's Home or
        // Library page, the PS5's home screen for a forwarded --rom launch, Home when not known (a
        // test launch, a development autoboot). Leaving a start that failed goes back there
        // (boot_monitor.h); close_app: to the PS5's home screen, EglantinePS5 closes.
        bool forwarded_from_args = false;
        Eden::BootWatch::Place launch_origin = Eden::BootWatch::Place::home;
        bool close_app = false;
#ifdef MKW_DIAGNOSTIC_INPUT
        // A test run (a test tool of the author's) forwards its game after a crash too: the next run starts
        // without a hand on the console.
        constexpr bool forward_after_crash = true;
#else
        constexpr bool forward_after_crash = false;
#endif
        // --exit-after-game of this launch, or of the launch the process before this one carried
        // on from (fresh_start.h: its note has the forwarded game's flags; the restart passes no
        // arguments, and whatever it passed is not looked at).
        bool exit_after_game = fresh ? fresh->exit_after_game : forwarded.exit_after_game;
        if (!fresh && !forwarded.rom.empty() && (last_crash.report.empty() || forward_after_crash)) {
            auto [rom, version] = Eden::GameVersions::SplitTileRom(forwarded.rom);
            forwarded_version = std::move(version);
            std::string path = Eden::JoinedGames::Mine().NowPath(Eden::ResolveForwardedRom(rom, Eden::AssetsPath("roms")));
            if (const auto main = Eden::ExtractedGameMain(path); !main.empty()) path = main;
            if (!path.empty() && Eden::FileExists(path)) forwarded_game = path, forwarded_from_args = true;
            else launch_error = "The game of this home screen tile was not found: " + (path.empty() ? forwarded.rom : path);
            Eden::BootTrace::Line("forwarded game: %s", forwarded_game.empty() ? "not found" : "found");
        }
        // One-shot test launch without a controller: /data/Tengu/autoboot.txt names a game
        // like --rom does (the PS5 shell's launch passes no arguments). Removed before the game
        // loads, so a crash comes back to the library and never loops.
        if (!fresh && forwarded_game.empty() && last_crash.report.empty()) {
            const std::string request_path = Eden::DataDir() + "/autoboot.txt";
            std::ifstream request_file(request_path);
            std::string rom;
            if (std::getline(request_file, rom)) {
                request_file.close();
                if (std::remove(request_path.c_str()) == 0) {
                    // "<game>?version=<ID>" starts that version, as a version's own PS5 tile does
                    // (game_versions.h), so a test can pick it without the picker.
                    auto [rom_only, version] = Eden::GameVersions::SplitTileRom(rom);
                    rom = std::move(rom_only);
                    forwarded_version = std::move(version);
                    std::string path = Eden::JoinedGames::Mine().NowPath(Eden::ResolveForwardedRom(rom, Eden::AssetsPath("roms")));
                    if (const auto main = Eden::ExtractedGameMain(path); !main.empty()) path = main;
                    if (!path.empty() && Eden::FileExists(path)) forwarded_game = path, forwarded_from_args = false;
                    Eden::BootTrace::Line("autoboot.txt game: %s", forwarded_game.empty() ? "not found" : "found");
                }
            }
        }
#ifdef MKW_DIAGNOSTIC_INPUT
        // One-shot launch for an explicitly prepared console experiment. Consume it before
        // loading so a crash returns to the normal library and never loops the diagnostic.
        {
            const auto request_path = Eden::AppFile("mkw-test-once.txt");
            std::ifstream request_file(request_path);
            std::string request;
            if (request_file >> request && request.starts_with("mkw-free-roam:") &&
                request.size() <= 80) {
                request_file.close();
                if (std::remove(request_path.c_str()) == 0) {
                    std::string path = "/data/Tengu/roms/MarioKartWorld/exefs/main";
                    if (const auto main = Eden::ExtractedGameMain(path); !main.empty()) path = main;
                    if (Eden::FileExists(path)) {
                        forwarded_game = path;
                        forwarded_from_args = false;
                        launch_error.clear();
                        Eden::BootTrace::Line("One-shot diagnostic launch: %s", request.c_str());
                    }
                }
            }
        }
#endif
        // A game that faulted early in its boot is restarted (at most four times per launch).
        std::string relaunch_game;
        unsigned guest_fault_retries = 0;
        // (fresh_start.h) Carrying on from the process a game ended in: the same game again (a
        // start that faulted early, Square on the screen of a start that failed) with where it
        // was started from, or the launcher on the page the game was started from, with the
        // notice a start that failed left.
        const std::string fresh_note = Eden::LogFile(Eden::FreshStart::kNoteName);
        bool game_ran = false;           // a game ran in this process since the last look at it
        bool fresh_launcher = false;     // the first launcher of this process comes back from a game
        long long fresh_asked_ms = 0;    // when the process before asked for this one (the wall clock)
        if (fresh) {
            fresh_asked_ms = fresh->at_ms;
            if (fresh->next == Eden::FreshStart::Next::game) {
                if (Eden::FileExists(fresh->game)) {
                    relaunch_game = fresh->game;
                    forwarded_session = fresh->forwarded;
                    launch_origin = fresh->origin == 1 ? Eden::BootWatch::Place::library :
                                    fresh->origin == 2 ? Eden::BootWatch::Place::ps5_home : Eden::BootWatch::Place::home;
                    guest_fault_retries = fresh->retries;
                    Eden::BootTrace::Line("fresh start: starting the game the last process asked for");
                } else {
                    exit_after_game = false;
                    launch_error = "The game's file is no longer there.";
                    Eden::Report("fresh start", ("the game to start is not there: " + fresh->game).c_str());
                }
            } else {
                exit_after_game = false;
                launch_error = fresh->notice;
                if (fresh->library) EglantinePS5OpenLibraryNext();
                fresh_launcher = true;
            }
            // The launcher that follows (now, or after the game) returns from a game: the resume
            // sound, no update question (frontend.h).
            EglantinePS5ReturnedFromGame();
            if (fresh->settle) {
                // The display is going back to 60 Hz after a 120 Hz session (display_refresh.h):
                // what is left of that wait after the time the restart took.
                const long long left = Eden::Display::kSettleSeconds * 1000LL - (Eden::FreshStart::WallMs() - fresh->at_ms);
                if (left > 0 && left <= Eden::Display::kSettleSeconds * 1000LL) {
                    Eden::Report("display", "Back to 60 Hz after a 120 Hz session");
                    std::this_thread::sleep_for(std::chrono::milliseconds(left));
                }
            }
        }
#ifdef EDEN_DEV_VULKAN
        std::string recovery_mode;
        std::ifstream(Eden::AppFile("backend-recovery.txt")) >> recovery_mode;
        const bool check_backend_recovery = !recovery_mode.empty();
        bool recovery_opengl = false;
#endif
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
        bool autoboot_pending = true;
        // dev-settings rom=TITLEID boots another title with the same development package
        // (tests on two consoles); the build's development title is the default.
#ifdef EDEN_DEV_ROM_ID
        std::string development_id = EDEN_DEV_ROM_ID;
#else
        std::string development_id = EDEN_DEV_PROFILE_TITLE;
#endif
        {
            std::ifstream dev_settings(Eden::AppFile("dev-settings.txt"));
            for (std::string entry; dev_settings >> entry;) {
                if (entry.starts_with("rom=") && entry.size() == 20) development_id = entry.substr(4);
                // dev-settings launcher=first opens the launcher instead of the development title
                // (launcher work: its captures and file-driven input need a development build).
                if (entry == "launcher=first") {
                    autoboot_pending = false;
                    forwarded_game.clear();
                }
            }
            // After a crash the launcher opens with its notice, not the development title again.
            if (!last_crash.report.empty()) autoboot_pending = false;
            // A process that carries on after a game does what its note says (fresh_start.h).
            if (fresh) autoboot_pending = false;
        }
#endif
#if defined(EDEN_DEV_ROM_ID) || defined(MKW_DIAGNOSTIC_INPUT)
        {
            // A scripted input left by an earlier run is not for this process (every build: the launcher
            // reads the file too, and once started a game its owner had not chosen).
            std::ifstream left_behind(Eden::AppFile("compat-input.txt"));
            Eden::DevelopmentInput::IgnoreExisting(left_behind);
        }
#endif
        setenv("EDEN_NX2_SPARSE_UNBACKED", "1", 1);
        // A sparse tiled image's blocks the game has not mapped share one zeroed block instead of
        // having none: a shader that read an unbound block faulted on the console's GPU and stalled
        // there, and the driver gave the device up 10 s later (what the core says of AMD's drivers
        // in Device::CanUseUnbackedSparseImages). A racing game lost the GPU each time a race
        // loaded: five sparse tiled images (8192x8192 and 16384x16384, "View of unbacked image"),
        // then submissions of one-group compute dispatches that never finished. One block of
        // memory a image; images the game maps keep their own blocks (Image::BindTiles).
        setenv("EDEN_NX2_SPARSE_ALIASED", "1", 0);
        setenv("EDEN_HOST_RESERVE_TRANSFER", "1", 1);
        {
            // Development: env.txt in the app folder sets core switches (NAME=VALUE per line,
            // e.g. EDEN_NX2_GPU_PROFILE=1) before the core reads them. Absent in a release.
            // /data/Tengu/env.txt is read after it (and wins): /app0 is read-only over FTP.
            for (const std::string& path : {Eden::AppFile("env.txt"), Eden::DataDir() + "/env.txt"}) {
                std::ifstream environment(path);
                for (std::string entry; std::getline(environment, entry);) {
                    if (!entry.empty() && entry.back() == '\r') entry.pop_back();
                    const auto split = entry.find('=');
                    if (entry.empty() || entry[0] == '#' || split == std::string::npos || split == 0 || !Eden::PublicSwitches::Allowed(entry.substr(0, split))) continue;
                    setenv(entry.substr(0, split).c_str(), entry.c_str() + split + 1, 1);
                    std::printf("EDEN_ENV %s\n", entry.c_str());
                    std::fprintf(stderr, "EDEN_ENV %s\n", entry.c_str());
                }
            }
        }
#ifdef PS5_NATIVE
        {
            // Logs, traces and dumps within their caps and retention (log_caps.h): the switches are
            // read, the previous session's logs are set aside and Eden's log is not open yet.
            const Eden::LogCaps::Caps caps = Eden::LogCaps::Read();
            log_flusher.SetCaps(caps.stderr_log, caps.heap_log);
            Eden::BootTrace::SetCap(caps.boot_trace);
            if (Eden::FilesystemAccess()) {
                Eden::LogCaps::Summary summary =
                    Eden::LogCaps::Clean(Eden::LogsDir(), Eden::UserDir(), caps, last_crash.report);
                Eden::Report("logs", summary.Line(caps).c_str());
                if (!summary.later.empty())
                    std::thread([files = std::move(summary.later)] { (void)Eden::LogCaps::RemoveLater(files); }).detach();
            }
        }
#endif
#ifdef PS5_NATIVE
        // EDEN_FAST_MONO (default 1): CLOCK_MONOTONIC and steady_clock::now from the TSC once it
        // is calibrated (250 ms from here; =0: from the kernel, ~0.87 us a read).
        // EDEN_CLOCK_SITES=1: the busiest callers of the system clock every EDEN_CLOCK_SITES_S
        // seconds (default 10) in stderr.log (src/clock_sites.c).
        eden_clock_sites_start();
#endif
        // EDEN_GPU_TIME=1: the GPU execution time of the scheduler's submissions every 5 s
        // (EDEN_GPU_TIME lines in stderr.log), also in release builds.
        if (const char* value = std::getenv("EDEN_GPU_TIME"); value != nullptr && value[0] == '1') {
            Eden::DevVulkan::gpu_time = true;
        }
        // The console's defaults for the core's switches (env.txt above wins). Without a fastmem
        // arena every guest read of a GPU-tracked page is a call; a second-generation title's reads of
        // pages with nothing to flush answer on the guest core instead of waiting for the GPU
        // thread, as they do with fastmem (a racing game's title screen: 13 -> 20 FPS). The
        // three waits poll 300 us before sleeping: a wake-up here is a system call on both sides.
        for (const auto& [name, value] : {std::pair{"EDEN_NX2_UNSAFE_PREEMPTIVE_READS", "1"},
                                          std::pair{"EDEN_PS5_READ_SPIN_US", "300"},
                                          std::pair{"EDEN_PS5_GPU_SPIN_US", "300"},
                                          std::pair{"EDEN_PS5_WORKER_SPIN_US", "300"}}) {
            setenv(name, value, 0);
        }
        // The guest memory service's swap store (src/guest_memory_service.inc, "Swap"): store.bin and
        // index.bin in the data folder's cache/swap, kept between sessions, so only with storage
        // access. They are opened when a game first runs short of memory.
        if (Eden::FilesystemAccess()) {
            (void)mkdir((Eden::DataDir() + "/cache").c_str(), 0777);
            setenv("EDEN_SWAP_DIR", (Eden::DataDir() + "/cache/swap").c_str(), 0);
            // "performance": { "swap_file": false } in the settings file switches it off.
            if (!Eden::LoadSwapFile()) setenv("EDEN_SWAP", "0", 0);
        }
        // Settings > Performance's fixes (settings_store.h, FixSettings): one switched off there is
        // switched off here, before a game starts (env.txt, read first, still decides).
        {
            Eden::FixSettings fixes = Eden::LoadFixes();
            for (int i = 0; i < int(std::size(Eden::kFixKeys)); ++i)
                if (!*Eden::FixSwitch(fixes, i)) setenv(Eden::kFixEnvironment[i], "0", 0);
            // (EglantinePS5) Switches whose code is off unless asked: the asset store (a store on the
            // console's storage that grows; off by default) and the NVN direct renderer (on by
            // default, with the 64-bit fastmem window it runs in).
            if (fixes.asset_store) setenv("EDEN_ASSET_STORE", "1", 0);
            if (fixes.direct_renderer) {
                setenv("EDEN_NX2_NVN_DIRECT", "1", 0);
                setenv("EDEN_FASTMEM64", "1", 0);
            }
        }
        // The 64-bit fastmem window (src/host_memory.cpp, Window64): opt-in while it is qualified,
        // EDEN_FASTMEM64=1. Chosen here, before Core::System (and so HostMemory) is made.
        if (const char* window64 = std::getenv("EDEN_FASTMEM64")) Eden::Fastmem::RequestA64(window64[0] == '1');
#ifdef EDEN_MKW_DIAGNOSTICS
        // Temporary capture for the racing game loading-screen investigation.
        const auto diagnostic_capture_dir = Eden::LogFile("mkw-gpfifo-" + std::to_string(getpid()));
        std::filesystem::create_directories(diagnostic_capture_dir);
        setenv("EDEN_NX2_GPFIFO_DUMP", diagnostic_capture_dir.c_str(), 1);
        setenv("EDEN_PS5_TRANSIENT_POOLS", "1", 1);
        Eden::DevVulkan::gpu_time = true;
        // Enable bounded readback probes for explicit diagnostic builds.
        setenv("EDEN_NX2_READBACK_DIAGNOSTICS", "1", 1);
        unsetenv("EDEN_NX2_PARTIAL_TEXTURE_READBACK");
        setenv("EDEN_NX2_PUBLISHED_SEMAPHORE_READS", "1", 1);
        setenv("EDEN_PS5_MAPPED_READBACK_PROBE", "0", 1);
        setenv("EDEN_PS5_READBACK_PRODUCERS", "1", 1);
        setenv("EDEN_PS5_MAPPED_READBACK", "1", 1);
        unsetenv("EDEN_NX2_SHADER_DUMP");
        unsetenv("EDEN_NX2_SHADER_DUMP_MAPPED");
        Eden::BootTrace::Line("Diagnostic45: host queue fix plus persistent sparse mapping diagnostics");
#endif
        Eden::BootTrace::Line("switches read"); // (EglantinePS5, boot time: the steps' times)
#ifdef EDEN_PS5_VULKAN
        // The pipeline cache's background write after a game (closing.h): waited for before the
        // process ends or hands over to a fresh one.
        Eden::Closing::wait_saves.store(&Vulkan::WaitNvnDirectSaves);
#endif
        // What leaves the process (the app closes after a game, the launcher quits): the closing
        // screen's thread stops and the background writes end first (closing.h).
        const auto finish_close = [] {
            Eden::ClosingScreen::Stop();
            Eden::Closing::WaitSaves();
            Eden::Closing::End();
        };
        Common::FS::CreateEdenPaths();
        Eden::Performance::PlatformChecks();
        // Logs off (logs_switch.h): Eden's log file is not opened, and no line below Critical is formatted.
        Common::Log::SetFileWrites(Eden::Logs::On());
        Common::Log::Initialize();
        if (!Eden::Logs::On()) Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Critical});
        Eden::BootTrace::Line("log ready");
        {
            // (EglantinePS5) EDEN_CACHE_STALE_DAYS (default 30; 0 = off): the per-game caches nobody used for that many
            // days go, once per launch and before any game runs (common/fs/cache_use.h, RemoveStaleCaches): those of a
            // title no longer installed, or of a renderer it no longer runs on. Each is logged with its size. A folder's
            // use is marked where the cache is read or written (MarkCacheFolderUsed); one never marked counts as used
            // when its newest file was written (one walk of it, once; later launches read two times a folder). Saves,
            // game files, keys, settings, logs and screenshots are not under these folders; RADV's cache and the swap
            // store keep their own bounds.
            long days = 30;
            if (const char* value = std::getenv("EDEN_CACHE_STALE_DAYS"); value != nullptr && *value != '\0')
                days = std::clamp<long>(std::strtol(value, nullptr, 10), 0, 36500);
            // Not in a process that carries on after a game (fresh_start.h): once for an opening of the app.
            if (days > 0 && Eden::FilesystemAccess() && !fresh) {
                const auto sweep_start = std::chrono::steady_clock::now();
                const std::filesystem::path cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
                const Common::FS::StaleCacheRoot roots[]{
                    {std::filesystem::path{Eden::DataDir()} / "texture-cache", false},  // <title>/ (vk_texture_cache.cpp)
                    {cache / "shader", false},      // <title>/ and <title>.<suffix>/ (vk_pipeline_cache.cpp)
                    {cache / "nvn_direct", false},  // <title>/ (the NVN direct renderer's DM_TEMP)
                    {cache / "jit", true},          // <TITLE>.<kind> files (jit_list.h, the fastmem64 sites)
                    {cache / "nup" / "large", false},  // <title>/<sha256>.bin and .blk, large NUP members kept decoded
                };
                const u64 removed = Common::FS::RemoveStaleCaches(roots, static_cast<unsigned>(days));
                Eden::BootTrace::Line("stale caches swept in %.0f ms (%llu MiB removed)",
                                      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                                sweep_start).count(),
                                      static_cast<unsigned long long>(removed >> 20));
            }
        }
        Eden::Multiplayer::SetDetailedLogging(Eden::LoadPreferences().detailed_logging && Eden::Logs::On());
        Eden::Multiplayer::RoomClient rooms;
        // (fresh_start.h) EDEN_FRESH_START (env.txt, read above) or "memory/fresh_start" in the settings
        // file: 0 off, 1 a fresh process after every game (the default), 2 also one for every game
        // started from the launcher.
        const Eden::FreshStart::Mode fresh_mode =
            Eden::FreshStart::ModeOf(std::getenv("EDEN_FRESH_START"), Eden::FilesystemAccess() ? Eden::LoadFreshStart() : std::string{});
        Eden::Report("fresh start", (std::string{"mode "} + Eden::FreshStart::ModeName(fresh_mode) +
                                     " (EDEN_FRESH_START: 0 off, 1 after a game, 2 also before a game)").c_str());
        // Why a fresh process cannot take over now (nullptr: it can): what only this process has.
        const auto fresh_stay = [&](const std::string& game) -> const char* {
            if (!Eden::FilesystemAccess()) return "no access to the console's storage";
            const auto phase = rooms.GetSnapshot().phase;
            if (phase == Eden::Multiplayer::Phase::Connected || phase == Eden::Multiplayer::Phase::Connecting)
                return "a multiplayer room is joined";
            // A game on a network share is found once the launcher has connected the shares.
            if (!game.empty() && nfs_is_path && nfs_is_path(game.c_str())) return "the game is on a network share";
#ifdef EDEN_DEV_VULKAN
            if (check_backend_recovery) return "the renderer recovery check runs in one process";
#endif
            return nullptr;
        };
        Eden::EnvSnapshot::Take();  // (env_snapshot.h) put back before each next game
        std::string memory_game;    // held back for want of memory (start_memory.h): the launcher asks about it
        for (bool first_pass = true;; first_pass = false) {
        Eden::StopLimit::End();  // whatever game ran before is gone
        if (!first_pass)
            if (const std::size_t changed = Eden::EnvSnapshot::Restore(); changed != 0)
                std::fprintf(stderr, "[Tengu] the last game's own switches undone: %zu environment variables\n", changed);
#ifdef PS5_NATIVE
        if (std::exchange(close_app, false)) {
            finish_close();
            Eden::Report("exit", "A game that did not start was left for the PS5's home screen");
            return 0;
        }
#endif
        // (fresh_start.h) A game ran in this process and is gone, with everything it writes
        // written: what comes next (the launcher, or the same game again) happens in a fresh
        // process, unless the app closes now anyway. Leave returns when this process carries on.
        // With fresh starts off it only gives the heap's empty spaces back and says what is held.
        if (std::exchange(game_ran, false)) {
            const bool closes = relaunch_game.empty() && forwarded_session && exit_after_game && launch_error.empty();
            if (!closes) {
                Eden::FreshStart::Request next;
                if (!relaunch_game.empty()) {
                    next.next = Eden::FreshStart::Next::game;
                    next.game = relaunch_game;
                    next.origin = static_cast<unsigned>(launch_origin);
                    next.forwarded = forwarded_session;
                    next.exit_after_game = exit_after_game;
                    next.retries = guest_fault_retries;
                } else {
                    next.notice = launch_error;
                    next.library = EglantinePS5LibraryNextPending();
                }
                next.settle = Eden::Display::settle.load();
                next.user = Eden::SettleAppUser().id;
                Eden::FreshStart::Leave(fresh_note, next, Eden::session_title.load(), true,
                                        fresh_mode == Eden::FreshStart::Mode::off ? "fresh starts are off" : fresh_stay(next.game));
                Eden::Closing::Step("memory cleanup");
            }
        }
#ifdef EDEN_PS5_OPENGL
        std::error_code trim_error;
        const auto cache_entries = Eden::ReadNativeDirectory(native_shader_cache, trim_error);
        if (!trim_error) {
            const auto removed = Eden::TrimShaderCache(cache_entries);
            if (removed) Eden::Report("cache", "Removed old shader cache records to reserve writable storage");
        }
#endif
        // The start animation is for the app opened on the launcher (frontend.h): not before a game
        // that starts at once, nor before a notice of what failed. Said before "Who's playing?",
        // which it comes before.
        {
            bool direct_start = !memory_game.empty() || !relaunch_game.empty() || !forwarded_game.empty() || !launch_error.empty();
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
            direct_start |= autoboot_pending;
#endif
            if (direct_start) EglantinePS5NoStartAnimation();
        }
#ifdef PS5_NATIVE
        // Whose save data it is, also for a game that starts without the launcher (a tile's).
        // Who said so when the app was opened still plays when it started itself again (player_start.h).
        const std::string carried = first_pass ?
            Eden::PlayerStart::TakeNote(Eden::LogFile(Eden::PlayerStart::kNoteName), static_cast<long long>(std::time(nullptr))) :
            std::string{};
        if (first_pass) {
            static const std::string note = Eden::LogFile(Eden::PlayerStart::kNoteName);
            eden_restart_carry(note.c_str(), Eden::Profiles::chosen_now.data());
            Eden::Profiles::SetChosenNow(carried);
        }
        (void)Eden::SettleAppUser(fresh ? fresh->user : -1);
        {
            Eden::PlayerStart::Start start{.first = first_pass, .carries_on = fresh.has_value() || !carried.empty(),
                                           .tile = !forwarded_game.empty() && forwarded_from_args,
                                           .other_game = !relaunch_game.empty() ||
                                                         (!forwarded_game.empty() && !forwarded_from_args)};
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
            start.other_game |= autoboot_pending;
#endif
            const auto ask = Eden::PlayerStart::Wanted(start, Eden::Settings::LoadAppWide(Eden::SettingsFile()),
                                                       Eden::PlayerStart::ToChooseFrom(Eden::Profiles::Hidden(Eden::Profiles::Read())));
            if (ask != Eden::PlayerStart::Ask::no) {
                std::string key;
                const auto answer = AskEglantinePS5Player(Eden::SettleAppUser().id, ask == Eden::PlayerStart::Ask::tile, &key);
                if (answer == EglantinePS5Player::left) {
                    finish_close();
                    Eden::Report("exit", "Nobody was chosen to play the tile's game");
                    return 0;
                }
                for (const auto& profile : Eden::Profiles::Read()) {
                    if (answer != EglantinePS5Player::chosen || profile.Key() != key) continue;
                    // (Not remembered for the PS5 user: next time the mark is on their own profile again.)
                    if (Eden::Profiles::Choose(profile)) Eden::Profiles::SetChosenNow(key);
                    Eden::Report("players", ("Playing: " + profile.name).c_str());
                }
            }
        }
#endif
        std::string selected_game;
        bool from_launcher = false;  // chosen in the launcher just now
#if defined(EDEN_DEV_ROM_ID) && !defined(EDEN_DEV_PROFILE)
        bool compatibility_probe = false;
#endif
        Eden::Crash::SetSession("launcher", false);
#ifdef PS5_NATIVE
        // A Vulkan session at 120 Hz handed the output back at 60 Hz as it closed; the launcher
        // opens it once the display has had time to follow (display_refresh.h).
        if (Eden::Display::settle.exchange(false)) {
            Eden::Report("display", "Back to 60 Hz after a 120 Hz session");
            std::this_thread::sleep_for(std::chrono::seconds(Eden::Display::kSettleSeconds));
        }
#endif
#ifdef EDEN_DEV_VULKAN
        if (check_backend_recovery && !recovery_opengl && !launch_error.empty()) {
            recovery_opengl = true;
            autoboot_pending = true;
            Eden::Report("recovery check", "Starting OpenGL after Vulkan session failure");
        }
        const bool automatic_launch = autoboot_pending;
#endif
        const auto open_launcher = [&] {
            Eden::BootTrace::Line("opening the launcher");
#ifdef PS5_NATIVE
            Eden::SweepLeftovers(); // before any job of the launcher's, not only before a game
#endif
            if (std::exchange(fresh_launcher, false)) {
                const std::string text = "back to the launcher in a fresh process (" +
                    std::to_string(Eden::FreshStart::WallMs() - fresh_asked_ms) + " ms after the game's process asked for it)";
                Eden::Report("fresh start", text.c_str());
                Eden::BootTrace::Line("fresh start: %s", text.c_str());
            }
            // A game's session that ended without the app seeing it (a crash, a kill): its play
            // time up to its last known moment (play_time.h).
            Eden::PlayTime::RecoverAll(Eden::ConfigDir());
            from_launcher = true;
            // A game that started again with more memory says so here (memory_size.h).
            if (launch_error.empty()) launch_error = Eden::MemorySize::TakeNotice();
            selected_game = SelectEglantinePS5Game(rooms, launch_error);
            if (EglantinePS5LaunchedFromLibrary()) launch_origin = Eden::BootWatch::Place::library;
        };
        const auto another_game = [&] { // started from the menu that opened for one: the menu stays after it
            forwarded_session = false;
            guest_fault_retries = 0;
            launch_origin = EglantinePS5LaunchedFromLibrary() ? Eden::BootWatch::Place::library : Eden::BootWatch::Place::home;
        };
        if (!memory_game.empty()) { // (start_memory.h) The launcher opens with the question whether it starts all the same.
            open_launcher();
            if (selected_game != std::exchange(memory_game, {})) another_game();
        } else if (!relaunch_game.empty()) {
            selected_game = std::exchange(relaunch_game, {});
        } else if (!forwarded_game.empty()) {
            guest_fault_retries = 0;
            forwarded_session = true;
            launch_origin = forwarded_from_args ? Eden::BootWatch::Place::ps5_home : Eden::BootWatch::Place::home;
            selected_game = std::exchange(forwarded_game, {});
            Eden::BootTrace::Line("starting the forwarded game");
#ifdef PS5_NATIVE
            // A game with several versions (game_versions.h): a tile of one version starts that one;
            // the game's own tile shows the launcher's version picker first, the last one used chosen.
            {
                const uint64_t forwarded_title = eden_game_title_id(selected_game.c_str());
                auto versions = Eden::GameVersions::Load(forwarded_title);
                const std::string asked = std::exchange(forwarded_version, {});
                if (!asked.empty() && versions.Find(asked)) {
                    versions.last = asked;
                    if (!Eden::GameVersions::Store(forwarded_title, versions))
                        Eden::Report("versions", "Could not save the version a tile started");
                } else if (versions.versions.size() >= 2) {
                    Eden::BootTrace::Line("the forwarded game has versions: asking which");
                    EglantinePS5AskVersionNext(std::filesystem::path(selected_game).filename().string());
                    // A game's session that ended without the app seeing it (a crash, a kill): its play
                    // time up to its last known moment (play_time.h).
                    Eden::PlayTime::RecoverAll(Eden::ConfigDir());
                    from_launcher = true;
                    const std::string chosen = SelectEglantinePS5Game(rooms, launch_error);
                    if (chosen != selected_game) another_game();
                    selected_game = chosen;
                }
            }
#endif
        } else if (forwarded_session && exit_after_game && launch_error.empty()) {
            finish_close();
            Eden::Report("exit", "Forwarded game ended");
            return 0;
        } else {
        guest_fault_retries = 0;
        forwarded_session = false;
        launch_origin = Eden::BootWatch::Place::home;
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
        if (std::exchange(autoboot_pending, false)) {
#if defined(EDEN_DEV_ROM_ID) && !defined(EDEN_DEV_PROFILE)
        compatibility_probe = true;
#endif
        // Match the title ID in the file name, else in the ROM's own metadata; the game files
        // folder first, then the pre-1.000.020 assets folder that still holds other test titles.
        const auto development_title = std::strtoull(development_id.c_str(), nullptr, 16);
        for (const std::string& folder : {Eden::AssetsPath("roms"), std::string{"/data/assets/roms"}}) {
            std::error_code rom_error;
            for (const auto& entry : Eden::ReadNativeDirectory(folder, rom_error)) {
                const auto filename = entry.path().filename().string();
                const auto extension = entry.path().extension();
                if (extension != ".nsp" && extension != ".xci" && extension != ".nup") continue;
                const auto path = folder + "/" + filename;
                if (filename.find(development_id) != std::string::npos ||
                    eden_game_title_id(path.c_str()) == development_title) {
                    selected_game = path;
                    break;
                }
            }
            if (!selected_game.empty()) break;
        }
        if (selected_game.empty()) {
            Eden::BootTrace::Line("development game %s not found; opening launcher", development_id.c_str());
            launch_error = "Configured game was not found. Select another game.";
        }
        }
        if (selected_game.empty()) {
#if defined(EDEN_DEV_ROM_ID) && !defined(EDEN_DEV_PROFILE)
            compatibility_probe = false;
#endif
            open_launcher();
        }
#else
        open_launcher();
#endif
        Eden::BootTrace::Line("launcher closed: %s", selected_game.empty() ? "no game (quit)" : "a game was chosen");
        }
        if (selected_game.empty()) {
            finish_close();
            // "Restart now" (restart.cpp). Refused by the system, the app closes as asked and is opened by hand.
            if (EglantinePS5RestartWanted()) Eden::FreshStart::Leave(fresh_note, Eden::FreshStart::Request{}, 0, false, nullptr);
            Eden::Report("exit", "Launcher closed");
#ifdef EDEN_DEV_ROM_ID
            // Development runs end here (EDEN_DEV_QUIT): flush the logs and let the log pipes copy
            // them out. Returning asks the system to end the title (src/lifecycle.c); the C library's
            // own exit here made every development run end as an app crash.
            std::fflush(nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
#endif
            return 0;
        }
        // (fresh_start.h, mode 2) The game the launcher gave runs in a process that has shown no
        // launcher: this one hands it over. Leave returns when this process starts it itself.
        if (from_launcher && fresh_mode == Eden::FreshStart::Mode::always && !EglantinePS5StartedShortOfMemory()) {
            Eden::FreshStart::Request next;
            next.next = Eden::FreshStart::Next::game;
            next.game = selected_game;
            next.origin = static_cast<unsigned>(launch_origin);
            next.user = Eden::SettleAppUser().id;
            Eden::FreshStart::Leave(fresh_note, next, 0, false, fresh_stay(selected_game));
        }
        // A game starts again with no launcher between (a guest fault's retry, Square on a failed
        // start, a forwarded game): the closing screen gives the display back, and the close's line
        // ends here.
        Eden::ClosingScreen::Stop();
        if (Eden::Closing::Timing()) {
            const std::string close = Eden::Closing::Finish("to the next start");
            if (!close.empty()) Eden::Report("close", close.c_str());
        }
        Eden::Closing::End();
        // The next start's screen begins from no step (it said "Closing the game" until now).
        Eden::Loading::Set(Eden::Loading::Step::none);
#ifdef PS5_NATIVE
        ApplyLogsSetting(log_flusher);  // (Settings > Diagnostics > Logs, changed in the launcher)
        if (Eden::StartMemory::Need need; !(from_launcher && EglantinePS5StartedShortOfMemory()) &&
                                          Eden::StartMemory::Short(eden_game_title_id(selected_game.c_str()), &need)) {
            memory_game = selected_game;
            launch_error.clear();
            EglantinePS5AskMemoryNext(std::filesystem::path(selected_game).filename().string(), need.free_mib, need.wanted_mib);
            continue;
        }
#endif
        try {
        launch_error.clear();
        if (!rooms.BeginGame()) throw std::runtime_error("Wait until you have joined the room, or leave it, before you start a game.");
        SCOPE_EXIT { rooms.EndGame(); };
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_MKW_DIAGNOSTICS)
        // The timers these builds' reports read (EDEN_DEV_ lines, EDEN_GUEST_RUN, the racing game timers);
        // off elsewhere, where a Timer is one look at the flag (performance.h timers_on).
        Eden::Performance::timers_on = true;
#endif
        // EDEN_TIMERS=1 (env.txt): the same timers in a release build, for the guest run time per
        // thread and each emulated core's wake-up latency (EDEN_GUEST_RUN, EDEN_GUEST_WAKE).
        if (const char* timers = std::getenv("EDEN_TIMERS"); timers != nullptr && timers[0] == '1') {
            Eden::Performance::timers_on = true;
        }
        // EDEN_CPU_WRITE_DEFER=0 (env.txt): guest writes to GPU-tracked pages wait for the cache lock
        // as upstream instead of being queued for the GPU thread to replay (performance.h,
        // cpu_write_defer). With upstream's render thread on, each replayed write is lent to
        // GPURender, a round trip per write: this measures what that costs.
        if (const char* defer = std::getenv("EDEN_CPU_WRITE_DEFER"); defer != nullptr && defer[0] == '0') {
            Eden::Performance::cpu_write_defer = false;
        }
#ifdef EDEN_DEV_VULKAN
        Eden::Performance::vulkan_cost_enabled = std::filesystem::exists(Eden::AppFile("cost-run.txt"));
        if (Eden::Performance::vulkan_cost_enabled) Eden::Performance::timers_on = true;  // a cost run
        const bool performance_run = std::filesystem::exists(Eden::AppFile("performance-run.txt"));
#ifdef EDEN_DEV_PROFILE
        Eden::Performance::texture_budget_log = true;  // EDEN_VULKAN_TEXTURE_BUDGET every 300 frames
        Eden::Performance::draw_marks = true;          // the phases of a draw, in the EDEN_DEV_ lines
        // Optional 20 Hz GPU-thread PC samples. The handler must exist before the
        // GPU thread registers, which unblocks SIGUSR2 only while sampling is on.
        const bool pc_sample_run = std::filesystem::exists(Eden::AppFile("pc-sample.txt"));
        static bool pc_sampler_installed = false;
        if (pc_sample_run && !pc_sampler_installed) {
            Eden::Performance::BeginPcSampling();
            pc_sampler_installed = true;
        }
#endif
        setenv("PS5VK_QUIET_LOG", performance_run ? "1" : "0", 1);
        // Bounded development cost breakdowns; never enable per-draw tracing.
        setenv("PS5VK_COST_LOG", std::filesystem::exists(Eden::AppFile("cost-run.txt")) ? "1" : "0", 1);
        if (performance_run) unsetenv("PS5VK_CAPTURE_SCANOUT");
        else setenv("PS5VK_CAPTURE_SCANOUT", "1", 1);
        std::printf("EDEN_VULKAN_MEASUREMENT quiet=%d captures=%d\n",
                    performance_run, !performance_run);
        const auto game_video = Eden::LoadGameSettings(eden_game_title_id(selected_game.c_str()));
        const auto backend = automatic_launch ?
            (recovery_opengl ? Eden::GraphicsBackend::OpenGL : Eden::GraphicsBackend::Vulkan) :
            game_video.renderer >= 0 ?
            (game_video.renderer == 0 ? Eden::GraphicsBackend::OpenGL : Eden::GraphicsBackend::Vulkan) :
            Eden::LoadPreferences().backend;
#else
        // Library > Game settings take precedence over Settings > Video.
        const auto game_video = Eden::LoadGameSettings(eden_game_title_id(selected_game.c_str()));
        const auto backend = game_video.renderer >= 0 ?
            (game_video.renderer == 0 ? Eden::GraphicsBackend::OpenGL : Eden::GraphicsBackend::Vulkan) :
            Eden::LoadPreferences().backend;
#ifdef EDEN_PS5_VULKAN
        // The user-facing diagnostics option controls Eden logs, not synchronous
        // driver traces for every draw. Keep those in explicit development probes.
        setenv("PS5VK_QUIET_LOG", "1", 1);
#endif
#endif
#ifndef EDEN_PS5_VULKAN
        if (backend == Eden::GraphicsBackend::Vulkan)
            throw std::runtime_error("Vulkan is not available in this build yet. Select OpenGL in Settings > Video to play.");
#endif
        Eden::Report("launch", Eden::BackendName(backend));
        Eden::FreshStart::BeforeGame(from_launcher);
        // The game version chosen for this start (game_versions.h): the file it starts, and below its
        // update, DLC, mods and save data. The recent games keep the file the library shows.
        std::string history_file = std::filesystem::path(selected_game).filename().string();
        std::optional<Eden::GameVersions::Version> game_version;
        FileSys::SaveDataFactory::SetTitleSaveSuffix(0, {});
#ifdef PS5_NATIVE
        if (std::filesystem::is_regular_file(selected_game)) {
            const uint64_t version_title = eden_game_title_id(selected_game.c_str());
            const auto versions = Eden::GameVersions::Load(version_title);
            if (const Eden::GameVersions::Version* chosen = Eden::GameVersions::Chosen(versions, {})) {
                game_version = *chosen;
                if (const std::string boot = Eden::JoinedGames::Mine().NowPath(chosen->boot); !boot.empty() && boot != selected_game) {
                    if (!std::filesystem::is_regular_file(boot))
                        throw std::runtime_error("The game file of this version is no longer there. Choose another version in Game settings, Versions.");
                    if (eden_game_title_id(boot.c_str()) == version_title) selected_game = boot;
                }
                Eden::Report("launch", ("Version " + chosen->id + ": update " +
                                        (chosen->update ? chosen->update_label : std::string{"none"}) + ", " +
                                        std::to_string(chosen->dlc_off.size()) + " DLC left out, save " +
                                        (Eden::GameVersions::SaveSuffix(*chosen).empty() ? std::string{"usual"} :
                                                                                         Eden::GameVersions::SaveSuffix(*chosen)) +
                                        ", file " + std::filesystem::path(selected_game).filename().string()).c_str());
            }
        }
#endif
        const bool game = std::filesystem::is_regular_file(selected_game);
        if (!game) throw std::runtime_error("The game's file is no longer there.");
        game_ran = true;  // (fresh_start.h) from here on a game's session leaves things behind in this process
        const char* guest = selected_game.c_str();
        // The audio and the renderer read this game's own settings (Library > Game settings).
#ifdef PS5_NATIVE
        const uint64_t game_title = game ? eden_game_title_id(guest) : 0;
#else
        const uint64_t game_title = 0;
#endif
        Eden::session_title.store(game_title);
        // An adventure game takes the 64-bit fastmem window unless EDEN_FASTMEM64 says otherwise:
        // standing in the forest village 45-47 FPS against ~41 through the page table.
        if (!std::getenv("EDEN_FASTMEM64"))
            Eden::Fastmem::RequestA64(game_title == 0x0400486024DEC000ULL);
        const unsigned cycles = game ? 1 : 3;
        const bool devices = EDEN_DEVICE_FRONTEND;
        if (game) {
            for (const char* capture : {"game-frame.ppm", "scanout.ppm", "game-hud.ppm", "game-hud-steady.ppm",
                                        "game-hud-late.ppm"})
                std::filesystem::remove(std::filesystem::path{Eden::LogsDir()} / capture);
            // Firmware and keys stay in the user-provided read-only assets tree.
            std::puts("EDEN_GAME_ASSETS_READY");
        }
        constexpr bool cpu_pressure = false;
        constexpr bool shutdown_sweep = false;
#else
        const char* guest = argc >= 2 ? argv[1] : nullptr;
        const uint64_t game_title = 0;  // the host build has no game's own settings
        unsigned cycles = 1;
        bool devices = false;
        bool game = false;
        bool cpu_pressure = false;
        bool shutdown_sweep = false;
        for (int i = 2; i < argc; ++i) {
            if (std::string_view{argv[i]} == "--repeat" && cycles == 1) cycles = 3;
            else if (std::string_view{argv[i]} == "--soak" && cycles == 1) cycles = 20;
            else if (std::string_view{argv[i]} == "--devices" && !devices) devices = true;
            else if (std::string_view{argv[i]} == "--game" && !game) game = true;
            else if (std::string_view{argv[i]} == "--cpu-pressure" && !cpu_pressure) cpu_pressure = true;
            else if (std::string_view{argv[i]} == "--shutdown-sweep" && !shutdown_sweep) shutdown_sweep = true;
            else return 2;
        }
        // Device mock assertions describe the homebrew fixture, not arbitrary games.
        if (game && devices) return 2;
        if (cpu_pressure && (game || devices || cycles == 20)) return 2;
        if (shutdown_sweep) {
            if (game || devices || cpu_pressure || cycles != 1) return 2;
            game = true;
            cycles = 6;
        }
        const char* user_dir = "user";
#endif
        const auto passed = [&](const char* name) {
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
            Eden::Stall::Progress(name);
#endif
            std::fprintf(report, "%s\tPASS\n", name);
#ifdef PS5_NATIVE
            const auto mono_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            std::printf("EDEN_STAGE backend=%s phase=%s mono_ns=%lld\n",
                        Eden::BackendName(backend), name, static_cast<long long>(mono_ns));
            ps5_opengl_heap_snapshot(name, 0);
            std::fflush(stdout);
#else
            const auto heap = mallinfo2();
            std::fprintf(stderr, "host_heap phase=%s allocated_bytes=%zu arena_bytes=%zu mapped_bytes=%zu free_bytes=%zu\n",
                         name, heap.uordblks + heap.hblkhd, heap.arena, heap.hblkhd, heap.fordblks);
#endif
        };
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
        Eden::Stall::Arm();
#endif
        passed("session_start");
        if (!std::filesystem::is_directory(user_dir)) {
            std::fputs("Run from the isolated directory containing user/.\n", stderr);
            return 2;
        }
        Common::FS::CreateEdenPaths();
#ifdef PS5_NATIVE
        Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, Eden::AssetsPath("keys"));
        // Mods come from the game files folder's mods/ (mods.h). Without that folder Eden's own
        // load folder stays, where nothing is expected.
        if (const std::string mods = Eden::AssetsPath("mods"); Eden::DirectoryExists(mods))
            Common::FS::SetEdenPath(Common::FS::EdenPath::LoadDir, mods);
        Eden::SweepLeftovers();
#endif
#ifdef PS5_NATIVE
        if (Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) != user_dir) return 2;
        std::puts("[headless-startup] absolute_paths_ready");
#endif
#ifndef PS5_NATIVE
        Common::Log::Initialize();
#endif
        if (!Eden::Logs::On()) {
            // Settings > Diagnostics > Logs off (logs_switch.h): nothing below Critical is formatted.
            Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Critical});
        } else if (game) {
            Common::Log::Filter filter;
            filter.SetClassLevel(Common::Log::Class::Service_FS, Common::Log::Level::Info);
#if defined(PS5_NATIVE) && !defined(EDEN_DEV_PROFILE) && !defined(EDEN_DEV_ROM_ID)
            if (Eden::LoadPreferences().detailed_logging) filter.ParseFilterString("*:Debug");
#endif
            // Development: EDEN_LOG_FILTER (env.txt) names an Eden log filter, e.g. *:Info HW.GPU:Debug.
            if (const char* development_filter = std::getenv("EDEN_LOG_FILTER"))
                filter.ParseFilterString(development_filter);
            Common::Log::SetGlobalFilter(filter);
        }
        Common::Log::Start();
        SCOPE_EXIT { Common::Log::Stop(); };
        #ifdef EDEN_PS5_OPENGL
        Settings::values.renderer_backend = backend == Eden::GraphicsBackend::Vulkan ?
            Settings::RendererBackend::Vulkan : Settings::RendererBackend::OpenGL_GLSL;
        // Keep emulator threads off the pinned guest-core and GPU CPUs and the GPU thread's SMT
        // sibling (Vulkan; performance.cpp CheckWorkerTopology).
        Eden::Performance::SetSecondaryPlacement(backend == Eden::GraphicsBackend::Vulkan);
        // A32 fastmem window (direct JIT accesses to aliased guest memory): opt-in with dev-settings
        // fastmem=on; on the console it is slower than the page-table path.
        Eden::Fastmem::Request(false);
        // EDEN_PS5_PRESENT_THREAD=1 (experiment): the renderer copies to the swapchain and presents
        // on its own thread instead of the GPU thread, which otherwise waits for the Vulkan worker
        // at every present.
        if (const char* present_thread = std::getenv("EDEN_PS5_PRESENT_THREAD");
            present_thread != nullptr && present_thread[0] == '1') {
            Settings::values.async_presentation = backend == Eden::GraphicsBackend::Vulkan;
        }
#ifdef EDEN_DEV_VULKAN
        Settings::values.async_presentation = backend == Eden::GraphicsBackend::Vulkan;
        // Exercise upstream's checked initialization error, never an invalid pointer.
        Settings::values.vulkan_device = recovery_mode == "init-failure" && !recovery_opengl ?
            0xffffffffu : 0u;
#endif
        Settings::values.renderer_debug = false;
        // RADV presents the console's 12 GiB of direct memory as an integrated GPU, for which
        // Eden budgets 4 GiB: a game using ~4.4 GB of Vulkan memory then ran the texture GC
        // every frame (20-25 FPS). Eden's larger integrated budget (6 GiB) holds it at 30 FPS
        // with ~0.9 GB of direct memory to spare.
        Settings::values.vram_usage_mode.SetValue(Settings::VramUsageMode::Aggressive);
#else
        Settings::values.renderer_backend = Settings::RendererBackend::Null;
#endif
        Settings::values.cpu_accuracy = Settings::CpuAccuracy::Auto;
        // The exact GPU and DMA levels too, every session: one app run starts many games, and a
        // level the game before lowered ("performance" in the settings file, below) would stay.
        Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::High);
        Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::High;
        Settings::values.dma_accuracy.SetValue(Settings::DmaAccuracy::Default);
        Settings::values.memory_layout_mode = Settings::MemoryLayout::Memory_4Gb;
        // A development run that names jit_list in dev-settings decides the block list by itself.
        [[maybe_unused]] bool dev_block_list = false;  // read where a session applies its settings
        [[maybe_unused]] bool dev_astc_cpu = false;   // dev-settings astc=cpu
        [[maybe_unused]] bool dev_astc_full = false;  // dev-settings astc_textures=full
        [[maybe_unused]] bool dev_gpu_clock = false;  // dev-settings gpu_clock=...: the settings do not change it
#ifdef EDEN_DEV_PROFILE
        // One-run A/B switches written by the development runner; absent = defaults.
        {
            std::ifstream dev_settings(Eden::AppFile("dev-settings.txt"));
            for (std::string entry; dev_settings >> entry;) {
                if (entry == "dma_accuracy=unsafe") {
                    Settings::values.dma_accuracy.SetValue(Settings::DmaAccuracy::Unsafe);
                } else if (entry == "placement=off") {
                    Eden::Performance::SetSecondaryPlacement(false);
                } else if (entry == "fastmem=off" || entry == "fastmem=on") {
                    Eden::Fastmem::Request(entry.ends_with("on"));
                } else if (entry.starts_with("cache_spin=")) {
                    // try_lock retries before a guest core sleeps on a GPU cache lock (0 = upstream).
                    Eden::Performance::cache_lock_spins = static_cast<unsigned>(std::strtoul(entry.c_str() + 11, nullptr, 10));
                } else if (entry.starts_with("cpu_write_ahead=")) {
                    // Buffer pages after a tracked write marked CPU-modified with it (performance.h).
                    Eden::Performance::cpu_write_ahead = static_cast<unsigned>(std::min(256UL, std::strtoul(entry.c_str() + 16, nullptr, 10)));
                } else if (entry == "cpu_write_defer=off") {
                    // Guest writes wait for a GPU cache lock the GPU thread holds, as upstream (performance.h).
                    Eden::Performance::cpu_write_defer = false;
                } else if (entry == "cpu_read_skip=on") {
                    // Reads skip the download check while a guest write holds the texture cache lock.
                    Eden::Performance::cpu_read_skip = true;
                } else if (entry == "dma_batch=off") {
                    // One engine call per GPU command word, as upstream (performance.h dma_batch).
                    Eden::Performance::dma_batch = false;
                    std::printf("EDEN_DEV_DMA_BATCH 0\n");
                } else if (entry == "timers=off") {
                    // No Timer counts (EDEN_DEV_ lines read 0): what the timers cost a development build.
                    Eden::Performance::timers_on = false;
                } else if (entry == "gc_dirty=upstream") {
                    // Eden's rule: evict GPU-written textures from the "expected" memory mark on.
                    Eden::Performance::gc_keep_dirty = false;
                } else if (entry == "gc_scan=upstream") {
                    // Eden's rule: the collector's budget counts visits, not evictions.
                    Eden::Performance::gc_count_visits = true;
                } else if (entry.starts_with("dispatch_draws=")) {
                    // Draws between Vulkan worker hand-offs: a power of two from 8 (upstream) to 512.
                    const unsigned long draws = std::strtoul(entry.c_str() + 15, nullptr, 10);
                    if (draws >= 8 && draws <= 512 && (draws & (draws - 1)) == 0)
                        Eden::Performance::dispatch_mask = static_cast<unsigned>(draws - 1);
                } else if (entry.starts_with("idle_spin_us=")) {
                    // Guest cores spin this long on their interrupt flag before sleeping (W1).
                    Eden::Performance::idle_spin_iterations = static_cast<unsigned>(std::stoul(entry.substr(13)) * 50);
                } else if (entry == "guest_clock=off") {
                    // The guest tick counter keeps the clock's rate when frames are late (guest_clock.h).
                    Eden::GuestClock::enabled = false;
                } else if (entry.starts_with("compose_delay_us=")) {
                    // Guest vsync signalled first, composition N us later (VI conductor; 0 = upstream).
                    Eden::Performance::compose_delay_us = std::stoi(entry.substr(17));
                } else if (entry.starts_with("kspin=")) {
                    // PAUSEs a contended guest kernel spin lock spins before it sleeps (Eglantine's
                    // KSpinLock, EDEN_PS5_KSPIN; 2048 by default). Read at the first contended lock.
                    setenv("EDEN_PS5_KSPIN", entry.substr(6).c_str(), 1);
                } else if (entry.starts_with("pin=") && entry.find(':') != std::string::npos) {
                    // A secondary thread on one CPU: pin=GPUBack:12 (performance.cpp PlaceSecondary).
                    const auto colon = entry.find(':');
                    setenv(("EDEN_PIN_" + entry.substr(4, colon - 4)).c_str(), entry.substr(colon + 1).c_str(), 1);
                } else if (entry.starts_with("back_cpu=")) {
                    // The split GPU thread's back pinned to this CPU (performance.cpp PlaceSecondary).
                    setenv("EDEN_BACK_CPU", entry.substr(9).c_str(), 1);
                } else if (entry.starts_with("secondary_mask=")) {
                    // The CPUs secondary threads share, in hex (performance.cpp PlaceSecondary).
                    setenv("EDEN_SECONDARY_MASK", entry.substr(15).c_str(), 1);
                } else if (entry.starts_with("pc_core=") && entry.size() == 9 && entry[8] >= '0' && entry[8] <= '3') {
                    // Host PC samples from this guest core instead of core 0 (with --pc-sample).
                    Eden::Performance::pc_sample_core = static_cast<unsigned>(entry[8] - '0');
                } else if (entry == "pc_fast=on") {
                    Eden::Performance::pc_fast = true;
                } else if (entry == "capture=early") {
                    Eden::Performance::capture_early = true;
                } else if (entry == "jit_dups=on") {
                    // Which cores compiled each A64 block, and when (EDEN_PERF_DUPLICATES).
                    Eden::Performance::jit_duplicate_tracking = true;
                } else if (entry == "applets=firmware") {
                    // Eden's default library applets: several run from the firmware as guest programs.
                    Eden::Performance::firmware_applets = true;
                } else if (entry == "jit_list=on" || entry == "jit_list=off") {
                    // The saved block list (jit_list.h), whatever the settings file says.
                    Eden::JitList::enabled = entry.ends_with("on");
                    dev_block_list = true;
                } else if (entry == "jit_shared=off") {
                    // Every guest core keeps its own compiled blocks (headless/dynarmic/jit_group.h).
                    eden_jit_shared = false;
                } else if (entry == "cpu_accuracy=unsafe") {
                    // Dynarmic's unsafe FP shortcuts on top of Auto (reduced-error estimates, inaccurate NaN).
                    Settings::values.cpu_accuracy = Settings::CpuAccuracy::Unsafe;
                } else if (entry == "replay=off") {
                    // The profile title takes controller and runner input instead of the timed replay.
                } else if (entry == "large_pages=off" || entry == "sparse_tables=off" || entry == "heap=whole") {
                    // Read directly by the page allocator (src/memory_pages.cpp) before this parse:
                    // 16 KiB pages only; Eden's large tables dense; the heap's 3 GiB taken at start.
                } else if (entry == "stop_hang=on") {
                    dev_stop_hang = true;
                } else if (entry == "load_hang=on") {
                    dev_load_hang = true;
                } else if (entry == "graphics_usage=driver") {
                    // The caches' "memory in use" as the driver counts it (performance.h).
                    Eden::Performance::graphics_usage_from_pool = false;
                } else if (entry == "gpu_accuracy=low") {
                    // Nothing calls UpdateGPUAccuracy() here; set the live value too.
                    Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::Low);
                    Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::Low;
                } else if (entry == "null_descriptor=off") {
                    Eden::DevVulkan::disable_null_descriptor = true;
                } else if (entry == "descriptor_buffer=off") {
                    Eden::DevVulkan::disable_descriptor_buffer = true;
                } else if (entry == "robustness2=on") {
                    Eden::DevVulkan::robustness2 = true;
                } else if (entry == "vertex_input_dynamic=off") {
                    Settings::values.vertex_input_dynamic_state.SetValue(false);
                } else if (entry == "static_vi=off") {
                    Eden::DevVulkan::static_vertex_input = false;
                } else if (entry == "pipeline_trace=on") {
                    Eden::DevVulkan::trace_pipelines = true;
                } else if (entry.starts_with("radv_debug=")) {
                    // Read by RADV at instance creation, which happens after this parse.
                    setenv("RADV_DEBUG", entry.c_str() + 11, 1);
                } else if (entry.starts_with("env=") && entry.find('=', 4) != std::string::npos) {
                    // Other driver switches read at device creation, e.g. env=RADV_PS5_BORDER_REBIND=1.
                    const auto split = entry.find('=', 4);
                    setenv(entry.substr(4, split - 4).c_str(), entry.c_str() + split + 1, 1);
                } else if (entry == "sparse=off") {
                    Eden::DevVulkan::disable_sparse = true;
                } else if (entry == "multirange=off") {
                    Eden::DevVulkan::disable_multi_range = true;
                } else if (entry == "custom_border=off") {
                    Eden::DevVulkan::disable_custom_border = true;
                } else if (entry == "custom_border=on") {
                    Eden::DevVulkan::disable_custom_border = false;
                } else if (entry == "vram=aggressive") {
                    // Eden's own larger integrated-GPU budget (6 GiB instead of 4 GiB), the default.
                    Settings::values.vram_usage_mode.SetValue(Settings::VramUsageMode::Aggressive);
                } else if (entry == "vram=conservative") {
                    Settings::values.vram_usage_mode.SetValue(Settings::VramUsageMode::Conservative);
                } else if (entry == "conditional_rendering=off") {
                    Eden::DevVulkan::disable_conditional_rendering = true;
                } else if (entry == "conditional_rendering=on") {
                    Eden::DevVulkan::disable_conditional_rendering = false;
                } else if (entry == "gpu_time=on") {
                    Eden::DevVulkan::gpu_time = true;
                } else if (entry == "submit_sync=on") {
                    Eden::DevVulkan::sync_submissions = true;
                } else if (entry == "astc=gpu") {
                    // The default (ASTC decoded on the GPU); kept so older run settings still parse.
                } else if (entry == "astc=cpu") {
                    // ASTC decoded on the CPU in the draw that uploads it (to compare with the GPU path).
                    dev_astc_cpu = true;
                } else if (entry == "astc_textures=full") {
                    // ASTC decoded at full quality instead of kept as BC3 (see the video settings below).
                    dev_astc_full = true;
                } else if (entry == "tex_partial=off") {
                    // The core's own partial texture refresh bound (16 MiB) instead of 1 MiB (texture_partial.h).
                    Eden::Performance::tex_partial = false;
                } else if (entry == "tex_partial_check=on") {
                    Eden::Performance::tex_partial_check = true;
                } else if (entry.starts_with("tex_partial_kb=")) {
                    Eden::Performance::tex_partial_min = std::strtoull(entry.c_str() + 15, nullptr, 10) << 10;
                } else if (entry == "log=render") {
                    // Renderer debug logging for crash probes (fetched every few seconds).
                    Common::Log::Filter filter;
                    filter.ParseFilterString("*:Info Render:Debug Render.Vulkan:Debug HW.GPU:Debug Shader:Debug");
                    Common::Log::SetGlobalFilter(filter);
                } else if (entry.starts_with("boot_trace=") && entry.find(':') != std::string::npos) {
                    // Individual guest GPU submissions/dispatches from START to END ms after now.
                    const auto colon = entry.find(':');
                    const long long now = Eden::Performance::NowNs();
                    Eden::Performance::boot_trace_begin = now + std::stoll(entry.substr(11, colon - 11)) * 1000000;
                    Eden::Performance::boot_trace_end = now + std::stoll(entry.substr(colon + 1)) * 1000000;
                } else if (entry == "hcr=eden" || entry == "hcr=exact" || entry == "hcr=cpu") {
                    Eden::DevVulkan::hcr_mode = entry == "hcr=eden" ? 0 : entry == "hcr=exact" ? 1 : 2;
                } else if (entry == "compute_barriers=off") {
                    Eden::DevVulkan::compute_barriers = false;
                } else if (entry == "gpu_clock=normal" || entry == "gpu_clock=boost" || entry == "gpu_clock=overclock") {
                    // Guest-visible GPU timestamp scale (Eden's fast_gpu_time; Boost is the default).
                    Settings::values.gpu_clock.SetValue(entry.ends_with("normal") ? Settings::GpuClock::Normal :
                        entry.ends_with("boost") ? Settings::GpuClock::Boost : Settings::GpuClock::Overclock);
                    dev_gpu_clock = true;
                } else if (entry.starts_with("rom=")) {
                    // Development title override, applied when the title is selected.
                } else if (entry == "fs_callers=on") {
                    Eden::Performance::trace_fs_callers = true;
                } else if (entry.starts_with("log_filter=")) {
                    // Any Eden log filter for crash probes, '+' for spaces,
                    // e.g. log_filter=*:Info+Service:Debug+Service.HID:Info.
                    std::string text = entry.substr(11);
                    std::replace(text.begin(), text.end(), '+', ' ');
                    Common::Log::Filter filter;
                    filter.ParseFilterString(text);
                    Common::Log::SetGlobalFilter(filter);
                } else if (Eden::Watch::Parse(entry)) {
                    // Write watch / code dump on the main module, armed after load (watch.h).
                } else if (entry.starts_with("dyna_state=") && entry.size() == 12 &&
                           entry[11] >= '0' && entry[11] <= '3') {
                    Settings::values.dyna_state.SetValue(
                        static_cast<Settings::ExtendedDynamicState>(entry[11] - '0'));
                } else {
                    std::printf("EDEN_DEV_SETTINGS unknown=%s\n", entry.c_str());
                }
            }
            std::printf("EDEN_DEV_SETTINGS dma_accuracy=%u gpu_accuracy=%u null_descriptor=%u "
                        "descriptor_buffer=%u robustness2=%u vertex_input_dynamic=%u dyna_state=%u "
                        "sparse=%u multirange=%u custom_border=%u submit_sync=%u fastmem=%u\n",
                        unsigned(Settings::values.dma_accuracy.GetValue()),
                        unsigned(Settings::values.current_gpu_accuracy),
                        unsigned(!Eden::DevVulkan::disable_null_descriptor),
                        unsigned(!Eden::DevVulkan::disable_descriptor_buffer),
                        unsigned(Eden::DevVulkan::robustness2),
                        unsigned(Settings::values.vertex_input_dynamic_state.GetValue()),
                        unsigned(Settings::values.dyna_state.GetValue()),
                        unsigned(!Eden::DevVulkan::disable_sparse),
                        unsigned(!Eden::DevVulkan::disable_multi_range),
                        unsigned(!Eden::DevVulkan::disable_custom_border),
                        unsigned(Eden::DevVulkan::sync_submissions),
                        unsigned(Eden::Fastmem::Requested()));
            std::printf("EDEN_DEV_MEMORY direct_memory=%lld vram_mode=%u\n",
                        static_cast<long long>(sceKernelGetDirectMemorySize()),
                        unsigned(Settings::values.vram_usage_mode.GetValue()));
        }
        Settings::values.use_docked_mode.SetValue(Settings::ConsoleMode::Docked);
        std::puts("[headless-startup] console_mode=docked");
#else
        Settings::values.use_docked_mode.SetValue(Settings::ConsoleMode::Handheld);
#if defined(PS5_NATIVE) && defined(EDEN_PS5_OPENGL)
        bool docked = Eden::LoadGameDocked(eden_game_title_id(guest));
        // EDEN_CONSOLE_MODE=handheld|docked overrides the game's saved choice (benchmarks: the second-generation console's
        // handheld mode renders at a lower resolution and runs at 60 fps there too).
        if (const char* mode = std::getenv("EDEN_CONSOLE_MODE")) {
            if (std::strcmp(mode, "handheld") == 0) docked = false;
            else if (std::strcmp(mode, "docked") == 0) docked = true;
        }
        Settings::values.use_docked_mode.SetValue(docked ? Settings::ConsoleMode::Docked
                                                       : Settings::ConsoleMode::Handheld);
        Eden::Report("launch", docked ? "Console mode: Docked" : "Console mode: Handheld");
#endif
#endif
#if defined(PS5_NATIVE) && defined(EDEN_PS5_OPENGL)
        {
            // Settings > Video: internal resolution and the filter scaling it to the output.
            // In kResolutionKeys' order (1.25x is Eden's Res5_4X: 5 / 4, 900p/1350p).
            static constexpr Settings::ResolutionSetup resolutions[] = {
                Settings::ResolutionSetup::Res1_2X, Settings::ResolutionSetup::Res3_4X, Settings::ResolutionSetup::Res1X,
                Settings::ResolutionSetup::Res5_4X, Settings::ResolutionSetup::Res3_2X, Settings::ResolutionSetup::Res2X,
                Settings::ResolutionSetup::Res3X, Settings::ResolutionSetup::Res4X};
            static_assert(std::size(resolutions) == std::size(Eden::kResolutionKeys));
            static constexpr Settings::ScalingFilter filters[] = {
                Settings::ScalingFilter::Bilinear, Settings::ScalingFilter::Fsr, Settings::ScalingFilter::Bicubic,
                Settings::ScalingFilter::NearestNeighbor, Settings::ScalingFilter::Fsr3};
            static_assert(std::size(filters) == std::size(Eden::kUpscalingFilterKeys));
            // Settings > Video, with what the game does differently (Library > Game settings > Video).
            const auto video = Eden::PreferencesFor(eden_game_title_id(guest));
            // Settings > Video: anti-aliasing, texture filtering and FSR's sharpness; the first two
            // with what the game does differently (its video preset sets them too).
            {
                const auto& saved = video;
                static constexpr Settings::AntiAliasing kAa[] = {
                    Settings::AntiAliasing::None, Settings::AntiAliasing::Fxaa, Settings::AntiAliasing::Smaa};
                static constexpr Settings::AnisotropyMode kAf[] = {
                    Settings::AnisotropyMode::Automatic, Settings::AnisotropyMode::X2, Settings::AnisotropyMode::X4,
                    Settings::AnisotropyMode::X8, Settings::AnisotropyMode::X16};
                static_assert(std::size(kAa) == std::size(Eden::kAntiAliasingKeys));
                static_assert(std::size(kAf) == std::size(Eden::kAnisotropyKeys));
                Settings::values.anti_aliasing.SetValue(kAa[std::clamp(saved.anti_aliasing, 0, int(std::size(kAa)) - 1)]);
                Settings::values.max_anisotropy.SetValue(kAf[std::clamp(saved.anisotropy, 0, int(std::size(kAf)) - 1)]);
                Settings::values.fsr_sharpening_slider.SetValue(std::clamp(saved.fsr_sharpness, 0, Eden::kFsrSharpnessMax));
            }
            // Settings > Video > AMD FSR 3.1: the FidelityFX SDK's FSR 3.1 upscaler in place of an adventure game's
            // own (vk_ocarina_camera_motion.cpp), from the game's camera motion and depth. On
            // the console: 1080p to 1440p, about 0.7 FPS and 250 MiB of graphics memory. env.txt's
            // EDEN_OCARINA_FSR=0/1 overrides the switch (A/B runs).
            bool ocarina_fsr = video.amd_fsr31;
            if (const char* value = std::getenv("EDEN_OCARINA_FSR")) ocarina_fsr = value[0] == '1';
            Settings::values.ocarina_fsr.SetValue(ocarina_fsr);
            const int resolution = video.resolution;
            const int filter = video.upscaling_filter;
            Settings::values.resolution_setup.SetValue(resolutions[resolution]);
            Settings::values.scaling_filter.SetValue(filters[filter]);
            // Upstream holds some titles at 1x whatever the setting says: it needs the title.
            Settings::values.UpdateRescalingInfo(eden_game_title_id(guest));
            // ASTC textures are kept as BC3 (ProsperoEden). The console's GPU has no ASTC, so Eden
            // holds such a texture decoded, at four bytes a pixel; BC3 takes one. A large open-world
            // game has two texture arrays of 121 layers in that format: 816 MiB decoded, 204 MiB as
            // BC3. At 2x, where every render target also has a copy four times its size, that was the
            // memory a session ran out of within a minute of play, and with BC3 it did not; the GPU
            // thread's time for a frame was the same either way. At 1x it took longer and ended the
            // same way. So at every resolution, and for first-generation titles too (the core already picks BC3
            // for a second-generation title on a GPU with less than a 12 GiB budget). dev-settings
            // astc_textures=full keeps them decoded.
            Settings::values.astc_recompression.SetValue(dev_astc_full ? Settings::AstcRecompression::Uncompressed
                                                                       : Settings::AstcRecompression::Bc3);
            // Kept as BC3, a texture decoded on the CPU is decoded inside the draw that first uses it,
            // with both GPU caches locked: 130 to 290 ms for a draw, three seconds for a texture array
            // of 121 layers. On another thread (CpuAsynchronous) no frame waits, but the texture is
            // black or missing until it lands. So the GPU decodes it (and compresses it to BC1/BC3 on
            // Vulkan) in the frame that uploads it: no such waits, the same frame rate and worst
            // frames (ProsperoEden runs/astc-*, 2026-11-02). dev-settings astc=cpu decodes on the CPU.
            Settings::values.accelerate_astc.SetValue(dev_astc_cpu ? Settings::AstcDecodeMode::Cpu
                                                                   : Settings::AstcDecodeMode::Gpu);
#ifdef EDEN_PS5_FRAMEGEN
            // Lossless Scaling frame generation (EDEN_PS5_FRAMEGEN, headless/vulkan.cmake).
            // Settings > Video's switch, or the game's own in Library > Triangle > Video, asks
            // for it. The app folder's framegen.txt overrides all of it, the way block-list.txt
            // turns the block list on: its first number is the target rate in Hz, its second the
            // multiplier.
            //
            // Eden's target rate makes the pacer add as many frames as that rate needs, up to
            // Eden's own maximum; its multiplier rules only without one. Per session, and before the renderer starts: the
            // swapchain and the presentation manager read them as they are created. Vulkan only,
            // and only when the build has the feature at all (it needs the user's own
            // Lossless.dll).
            {
                const auto at = [](int index, auto count) {
                    return std::clamp(index, 0, static_cast<int>(count) - 1);
                };
                const int target_index =
                    at(video.frame_gen_target, std::size(Eden::kFrameGenTargetHz));
                // (A game that runs at 60 by itself gets nothing at 60.)
                const Eden::FrameGenPlan plan = Eden::PlanFrameGen(
                    video.frame_gen, Eden::kFrameGenTargetHz[target_index],
                    Eden::GameRates::Load(eden_game_title_id(guest)), Eden::kRefreshHz[video.refresh]);
                int target = plan.hz;
                int multiplier = 2;
                int override_rate = -1;
                int override_multiplier = -1;
                std::ifstream frame_gen_file(Eden::AppFile("framegen.txt"));
                (void)(frame_gen_file >> override_rate);
                (void)(frame_gen_file >> override_multiplier);
                if (override_rate > 0) target = override_rate;
                // A target rate instead of the multiplier: a fixed 2x presents two frames for every real one, and
                // FIFO at 60 Hz then holds the game itself at 30 (a digging game ran at 30 where it can run 60).
                // Aimed at a rate, frames are made only while the game falls short of it. A multiplier rules when
                // framegen.txt asks for one.
                if (override_multiplier >= 2) multiplier = override_multiplier;
                const bool active = (override_rate >= 0 || override_multiplier >= 0 || plan.on) &&
                                    video.backend == Eden::GraphicsBackend::Vulkan;
                Settings::values.frame_gen.SetValue(active);
                // AMD FSR 3 (Eglantine's own, nothing needed from the user), Lossless Scaling's or
                // MihawkGen's network (kFrameGenTypeKeys order).
                static constexpr Settings::FrameGenType kTypes[] = {
                    Settings::FrameGenType::OpticalFlow, Settings::FrameGenType::Lsfg, Settings::FrameGenType::Mihawk};
                static_assert(std::size(kTypes) == std::size(Eden::kFrameGenTypeKeys));
                Settings::values.frame_gen_type.SetValue(
                    kTypes[std::clamp(video.frame_gen_type, 0, int(std::size(kTypes)) - 1)]);
                const bool lossless = video.frame_gen_type == 1;
                Settings::values.frame_gen_target_rate.SetValue(
                    active ? static_cast<unsigned>(std::min(target, 240)) : 0u);
                Settings::values.frame_gen_multiplier.SetValue(
                    static_cast<unsigned>(std::clamp(multiplier, 2, 4)));
                if (active)
                {
                    // Both of frame generation's gates give up silently, so a session that
                    // cannot run it looks exactly like one that never asked: the shaders load
                    // only from the user's own Lossless Scaling library, and the shader stage
                    // needs Vulkan memory model plus robustBufferAccess2's null descriptors.
                    // Say what this session found, in the log and in the crash report, so the
                    // answer does not need another console round trip.
                    const auto folder = Common::FS::GetEdenPath(Common::FS::EdenPath::LosslessDir);
                    const auto status =
                        static_cast<unsigned>(VideoCore::FrameGen::GetInstalledLosslessStatus());
                    constexpr const char* kLosslessStates[] = {
                        "ok",         "Lossless.dll not installed", "Lossless.dll unreadable",
                        "not a PE",   "no LSFG shaders in it",      "shader translation failed",
                        "shader cache unusable"};
                    Eden::Report("launch",
                                 ("Frame generation (" + std::string(Eden::kFrameGenTypeLabels[std::clamp(video.frame_gen_type, 0, int(std::size(Eden::kFrameGenTypeLabels)) - 1)]) + "): " +
                                  std::string(target > 0 ? std::to_string(target) + " Hz target"
                                                         : std::to_string(multiplier) + "x multiplier") +
                                  (lossless ? "; " + folder.string() + ": " +
                                                  (status < std::size(kLosslessStates) ? kLosslessStates[status]
                                                                                       : "unknown")
                                            : std::string{}) +
                                  "; null descriptors " +
                                  (Eden::DevVulkan::disable_null_descriptor ? "off" : "on"))
                                     .c_str());
                }
            }
#endif
            // The output's refresh rate while the game runs (display_refresh.h): the renderer asks
            // for it as it opens the output.
            const int refresh = video.refresh;
            Eden::Display::requested_hz.store(Eden::kRefreshHz[refresh]);
            Eden::Display::output_millihertz.store(0);
            setenv(Eden::Display::kVulkanSwitch, refresh ? "1" : "0", 1);
            Eden::Display::game_millihertz.store(60000);
            Eden::Display::skipped_frames.store(0);
            // The size of the picture the session puts out (Settings > Video > Output resolution).
            Eden::Display::output_width.store(Eden::kOutputWidth[video.output]);
            Eden::Display::output_height.store(Eden::kOutputHeight[video.output]);
            Eden::Report("launch", (std::string("Resolution ") + Eden::kResolutionKeys[resolution] + ", " +
                                    Eden::kUpscalingFilterLabels[filter] + ", output " +
                                    Eden::kOutputKeys[video.output] + ", " + Eden::kRefreshKeys[refresh] +
                                    " Hz").c_str());
            // Speed against accuracy ("performance" in the settings file, settings_store.h): each
            // one is off unless chosen there, for every game or for this one. The levels start
            // every session at their exact values (above), so one that is not chosen is off.
            // An adventure game: native task/mesh draws end the process without a signal ~2 s after
            // its opening movie (the first scene's first mesh draws) on the pinned RADV; the
            // compute fallback draws the same geometry and the game plays on. Measured with
            // autoboot.txt + a replayed controller: native died in 5 of 5 runs, the fallback and
            // EDEN_NX2_NO_MESH ran on. EDEN_NX2_FORCE_MESH_FALLBACK=0 in env.txt keeps native.
            {
                static bool fallback_ours = false;
                static const bool native_asked = [] {
                    const char* value = std::getenv("EDEN_NX2_FORCE_MESH_FALLBACK");
                    return value && value[0] == '0';
                }();
                const char* forced = std::getenv("EDEN_NX2_FORCE_MESH_FALLBACK");
                if (native_asked) {
                    unsetenv("EDEN_NX2_FORCE_MESH_FALLBACK");
                } else if (eden_game_title_id(guest) == 0x0400486024DEC000ULL && !forced) {
                    setenv("EDEN_NX2_FORCE_MESH_FALLBACK", "1", 1);
                    fallback_ours = true;
                    Eden::Report("launch", "This game's task/mesh draws take the compute fallback");
                }
                // Its first area runs the 12 GiB pool out: 4 arenas a thread (the heap's cap reads
                // the switch until it is set) played 131 s past the first scene against 16-30 s.
                // Its guest memory packs from the start, with a 512 MiB writers' reserve: 117 s past
                // the first scene against 45 s packing only below 3 GiB free (e99ccb8).
                // Every game: draws that write memory besides their render targets wait for a
                // pipeline still building instead of being skipped (EDEN_NX2_ASYNC_DRAWS_WAIT=w; an adventure game's
                // fix below). A skipped draw's writes never happen, and work that waits for
                // them stays on the GPU: a racing game lost the device as each race loaded (one-group
                // compute dispatches that never finished, right after the race's new pipelines). And
                // the driver keeps given-back memory 10 s, not 2: with 2 the GPU wrote to a granule
                // just given back (a GPU protection fault). env.txt overrides either.
                setenv("EDEN_NX2_ASYNC_DRAWS_WAIT", "w", 0);
                setenv("RADV_PS5_TRIM_QUARANTINE_MS", "10000", 0);
                // A sports game: its shaders read the texture pool by index, as an adventure game's do (below), and
                // its first scene makes 12,100 textures in 9 s (run 376, 29-38 s): 1,829 got no memory and
                // the pool stayed empty from then on. An adventure game's reserve, at 1.5 GiB: each scene's load is a burst
                // that needs the memory before it starts. For the burst itself: BC textures one level smaller from
                // 3 GiB free on (at 1 GiB, 1.4 GiB had gone in the first second), and from 256 KiB of storage while the
                // reserve is short, not 512. A texture that got no memory is tried again once 384 MiB are
                // free; it read zeros for good. The tennis match's load (run 378, 134-160 s) waited 8.8 s for memory while
                // its textures' storage came back from packing, 1.4 GiB of blocks the uploads read once: they are
                // lent 128 MiB for that instead (EDEN_CRAM_BORROW_MIB). Taken back for the next game; env.txt overrides each.
                {
                    static constexpr const char* kResort[][2] = {
                        {"DM_VK_POOL_SHRINK_MIB", "1536"},     {"DM_VK_POOL_RISE", "1"}, {"DM_VK_TEX_POOL_AHEAD_PART", "1"},
                        {"DM_VK_SCRATCH_IDLE_CRIT_MB", "48"},  {"DM_VK_SCRATCH_IDLE_TIGHT_MB", "48"},
                        {"DM_VK_SHRINK2_MIN_KB", "4096"},      // (as an adventure game's, below)
                        {"EDEN_CRAM_KEEP_FREE_MIB", "1024"},   {"EDEN_CRAM_HEADROOM_MIB", "1792"},
                        {"EDEN_RISE_TRIM", "1"},               {"EDEN_POOL_RECOUNT", "1"},
                        {"DM_VK_SHRINK_BC_POOL_MIB", "3072"},  {"DM_VK_SHRINK_BURST_KB", "256"},
                        {"DM_VK_OOM_RETRY_MIB", "384"},         {"EDEN_CRAM_BORROW_MIB", "128"},
                        {"DM_VK_REMAKE_WAIT_MS", "30"},
                        // (Run 381: a match's load of 27.7 s, the pool empty and every image and storage read looking for memory for ~10 ms.)
                        {"EDEN_RECOVER_DRY_MS", "250"},        {"EDEN_CRAM_BORROW_KEEP_MIB", "32"},
                        {"DM_VK_REL_EARLY", "1"},
                        // The heap held 336-565 MiB more than it used at the end of runs resort371-381 (an adventure game with this: 159-264).
                        {"EDEN_HEAP_LOW_FIRST", "64"},
                        // Skateboarding is played with a second-generation small controller on a table: the sensors that say so (jcms.h), moved by
                        // the DualSense's touchpad (joycon_mouse.h), and a pair for a controller style not known here.
                        {"EDEN_JOYCON2_SENSOR", "1"},          {"EDEN_NPAD_UNNAMED_STYLES", "1"},
                    };
                    static bool resort_ours[std::size(kResort)] = {};
                    const bool resort = eden_game_title_id(guest) == 0x04008E001F098000ULL;
                    for (size_t i = 0; i < std::size(kResort); ++i) {
                        if (resort && !std::getenv(kResort[i][0])) {
                            setenv(kResort[i][0], kResort[i][1], 1);
                            resort_ours[i] = true;
                        } else if (!resort && resort_ours[i]) {
                            unsetenv(kResort[i][0]);
                            resort_ours[i] = false;
                        }
                    }
                }
                {   // An adventure game's alone, taken back for the next game (DM_VK_EVICT_POOL_HOLD, below); env.txt's stays.
                    static bool hold_ours = false;
                    if (hold_ours) unsetenv("DM_VK_EVICT_POOL_HOLD");
                    hold_ours = eden_game_title_id(guest) == 0x0400486024DEC000ULL && !std::getenv("DM_VK_EVICT_POOL_HOLD");
                }
                if (eden_game_title_id(guest) == 0x0400486024DEC000ULL) {
                    setenv("EDEN_HEAP_THREAD_ARENAS_MAX", "4", 0);
                    // A third of the heap's 1,581 MiB was free but scattered at the end of build 372's run
                    // (headless/heap_arenas.inc, eden_heap_main): small requests fill the low spaces first.
                    setenv("EDEN_HEAP_LOW_FIRST", "64", 0);
                    // Device memory arrives with whatever the pool held. An adventure game's water ripple
                    // simulation (compute fb4203a7d928ed42 / e2ce39e630ce65f3, 256x256 ping-pong)
                    // never clears its textures and kept NaN forever; the scene took it into 54% of
                    // its pixels (blue, blinking trees). RADV's zerovram: a frame dump at 225 s had
                    // no NaN in the scene, against 1.1 million pixels without it.
                    if (!std::getenv("RADV_DEBUG")) setenv("RADV_DEBUG", "zerovram", 1);
                    // Packing is on, GPU-mapped slots included. What ended an adventure game with packing on was
                    // the driver's memory trim built from a doubly patched tree (each destroyed
                    // image counted out twice, live textures' memory given back: white scenes, GPU
                    // Protection faults at 0x40_xxxxxxxx; tools/build-radv-dependencies.sh now always
                    // patches a clean export). With the trim right, the forest draws correctly with
                    // the guest at 3.4 GB against 5.7 GB unpacked.
                    setenv("EDEN_CRAM_KEEP_GPU_MAPPED", "0", 0);
                    setenv("EDEN_CRAM_RESERVE_MIB", "128", 0);
                    // Unused parts of the pinned slots are given up from the start, not from the first shortage
                    // on (runs 390, run 390m: 341 MiB less held, 514 MiB written to the swap store and not 1,777).
                    setenv("EDEN_CRAM_PIN_BELOW_MIB", "12288", 0);
                    setenv("EDEN_CRAM_UNPACK_KEEP_MIB", "64", 0);
                    // Texture cache 1.5/2 GiB (2/2.5 before): in a 25-minute roam no allocation failed and
                    // the frame rate was the same (33.5 FPS mean, 1 of 82 600-frame blocks under 30).
                    setenv("EDEN_NX2_TC_EXPECTED_MIB", "1536", 0);
                    setenv("EDEN_NX2_TC_CRITICAL_MIB", "2048", 0);
                    setenv("EDEN_CRAM_PACK_BELOW_MIB", "12288", 0); // pack from the start
                    // The driver gives a granule back once nothing has been bound to it for this long.
                    // With 2 s, 20 minutes into a session with 14 to 86 MiB free and memory asked back
                    // several times a second, the GPU wrote to one just given back (kernel: GPU
                    // Protection fault, unmapped page access in the driver's range, Write).
                    setenv("RADV_PS5_TRIM_QUARANTINE_MS", "10000", 0);
                    // The swap store's keeper writes slots left cold once the pool has been short for 3 s, so a
                    // failed allocation rarely has to wait for writes: this game does not write them again.
                    // In 25-minute roams the frames of 0.5 to 1.2 s that came with each burst of writes
                    // after a failed allocation went (33.6 FPS mean, 1.3 GiB written).
                    // Off since 2026-12-25: the keeper wrote the whole store (512 MiB) in every run to keep 1,024 / 1,792 MiB
                    // free, not because memory was needed. Without it 35 minutes (run 450L) wrote 56 MiB, for failed
                    // allocations only, with no frame over 100 ms after 457 s and no crash. 1: as before.
                    setenv("EDEN_SWAP_KEEPER", "0", 0);
                    // In run 377 those writes took a second each once the storage was behind, and guest cores and
                    // failed allocations waited for them (frames of 0.8-1.9 s): then they rest, and nobody waits
                    // (src/guest_memory_service.inc, SwapStorageSlow).
                    setenv("EDEN_SWAP_SLOW_MS", "100", 0);
                    // The six guest cores share one L3 cluster, the other threads use the second one
                    // (performance.cpp, EDEN_PS5_ONE_CLUSTER): standing 6% faster.
                    setenv("EDEN_PS5_ONE_CLUSTER", "1", 0);
                    // ... except guest cores 4 and 5, a physical core each on the second cluster (CPUs 8 and
                    // 10, idle under the direct renderer) instead of the SMT siblings of guest cores 0-3:
                    // roaming at 93%, five or six guest threads were busy at once in 56% of the samples
                    // (performance.cpp, EDEN_PS5_GUEST45_SPLIT=1). Measured on the console it was slower:
                    // 91.2-91.8% against 96.7-97.2% over the same route (four runs each, HostTiming on the
                    // siblings or on CPUs 11-12 alike), the cost of sharing across the two clusters: off.
                    setenv("EDEN_PS5_GUEST45_SPLIT", "0", 0);
                    // The indirect-branch cache (EDEN_JIT_IBC): 98.0-98.1% against 97.3-97.7% over the same
                    // route, the heavy stretch 93.7-94.2% against 93.0-93.4% (three runs each, interleaved).
                    setenv("EDEN_JIT_IBC", "1", 0);
                    // Superblocks across conditional fall-throughs, two side exits a block (EDEN_JIT_SUPERBLOCK):
                    // the heavy stretch 94.2-94.3% against 93.5-93.7% off and 93.4-93.5% with four (two runs each).
                    setenv("EDEN_JIT_SUPERBLOCK", "2", 0);
                    // Draws wait for a pipeline still building instead of being skipped (vk_pipeline_cache.cpp,
                    // EDEN_NX2_ASYNC_DRAWS_WAIT): with no pipeline cache yet, a skipped draw left the GPU on a
                    // submission that never completed as gameplay started (6 of 6 on a tester's console, and
                    // here with the caches moved away); waiting costs one stall of about 16 s while the first
                    // scene's pipelines build, and nothing once they are in the cache.
                    setenv("EDEN_NX2_ASYNC_DRAWS_WAIT", "w", 0);
                    // The keeper aims for 1 GiB free in 2 MiB pieces, not 512 MiB: with 512, 1 GiB of idle guest
                    // memory stayed in place while late in a session allocations failed and waited for writes
                    // (frames of 1.7 s); with 1024 a 25-minute roam had no failed allocation, worst frame 236 ms.
                    setenv("EDEN_CRAM_KEEP_FREE_MIB", "1024", 0);
                    // An area change takes over a GiB within 5 s (run 371, 408-413 s: images, the game's memory and
                    // the heap together): more is made free in the calm minutes before it (EDEN_CRAM_HEADROOM_MIB), and
                    // what can be given back without a picture or an upload goes as the free memory falls, not once it
                    // is gone (DM_VK_POOL_RISE: vka_tex.c vka_pool_rise; EDEN_RISE_TRIM, EDEN_POOL_RECOUNT:
                    // src/guest_memory_service.inc). 0 for each: as before.
                    setenv("EDEN_CRAM_HEADROOM_MIB", "1792", 0);
                    setenv("DM_VK_POOL_RISE", "1", 0);
                    setenv("EDEN_RISE_TRIM", "1", 0);
                    // Its shaders read the texture pool by index, so no texture may be let go of while it plays, and
                    // from an area change on the pool stayed empty (run 375, 460-861 s). While less than this is
                    // free, large textures not bound lately are made again one level smaller (vka_tex.c psk_ent), and
                    // 48 MiB of upload staging is kept under the pool's floor instead of being given back and asked
                    // for again (26,084 refused blocks in that run). 0 for each: as before.
                    setenv("DM_VK_POOL_SHRINK_MIB", "1024", 0);
                    // Its largest textures two levels smaller under the pool's floor: it draws them right so (a racing game does not).
                    setenv("DM_VK_SHRINK2_MIN_KB", "4096", 0);
                    // Its 16 large compute programs of one kind (a039399e, 3a26262e, 5a2e3705, ..) store through a table
                    // of buffers in c4; which entries are empty is not in the program. Told here as every dispatch of
                    // runs 399c-401c answered, so they compile behind the title and not as the game begins
                    // (667 + 671 + 214 ms on the frame path; nvn_recompile_ahead.inc learn_seed). c3 + 0x60 is one in
                    // 3a26262e only: made with and without. Empty: as before.
                    setenv("DM_VK_SPEC_LEARN_SEED",
                           "4:0,10,20,30,40,50,60,70,80,a0,b0,c0,e0,f0,100,110,120,140,150,160;"
                           "4!90,d0,130,170,180,190,1a0,1b0,1c0,1d0,1e0;4*0,10,20,30,80,a0,b0,c0;0:50,60,70,80;3?60", 0);
                    // It sets ~8,000 shaders in 8 minutes, many of them minutes before their first draw, and translated
                    // each again there (run 413c: 60-370 ms in one frame, 12-100 stages). Their translations are
                    // kept packed (the oldest go first), and what the next draws need goes before what was only set
                    // (nvn_recompile_ahead.inc gsm_pack, sa_lib_push; nvn_recompile.c spec_defer). 0 for each: as before.
                    setenv("DM_VK_SHADER_GENERIC_SMALL", "4096", 0);
                    setenv("DM_VK_SHADER_GENERIC_SMALL_MB", "48", 0);
                    setenv("DM_VK_SPEC_LIB_LATE", "1", 0);
                    setenv("DM_VK_SPEC_YIELD", "1", 0);
                    setenv("DM_VK_SCRATCH_IDLE_CRIT_MB", "48", 0);
                    setenv("DM_VK_SCRATCH_IDLE_TIGHT_MB", "48", 0);
                    setenv("EDEN_POOL_RECOUNT", "1", 0);
                    // Run 376 (40 minutes) had 0-300 MiB free from 430 s on and 27,503 images refused. What costs no
                    // picture: the mesh emulation's buffers shared by the submissions in flight (465-600 MiB of them),
                    // a target that is both drawn into and written by shaders not made again twice a frame, a refused
                    // remake not tried again at each draw, and a texture that got no memory made once 256 MiB are free.
                    setenv("DM_VK_MESH_EMU_SHARE", "1", 0);
                    setenv("DM_VK_REMAKE_KEEP", "1", 0);
                    setenv("DM_VK_REMAKE_WAIT_MS", "30", 0);
                    setenv("DM_VK_OOM_RETRY_MIB", "256", 0);
                    // Its loading screens let go of ~5,500 textures the next scene makes again at once (run 401, 857
                    // and 1060 s). Only here: a sports game needs that room for the next place's (run 403s).
                    setenv("DM_VK_EVICT_POOL_HOLD", "1", 0);
                    // As a sports game's (above): packed storage a texture's upload reads once is lent a block and stays
                    // packed (run 401's bursts made 283 and 317 slots the game's again, 570-630 MiB beside the images
                    // made from them), and a request that found nothing to pack is not made again at once (130 in one
                    // frame at 1095.9 s, 241 ms, nothing freed).
                    setenv("EDEN_CRAM_BORROW_MIB", "128", 0);
                    setenv("EDEN_CRAM_BORROW_KEEP_MIB", "32", 0);
                    setenv("EDEN_RECOVER_DRY_MS", "250", 0);
                    // While the pool has 896 MiB, units of pinned slots stay as they are: what was packed before an area
                    // change came back within seconds of it, on the game's cores (guest_memory_service.inc).
                    setenv("EDEN_CRAM_PIN_PLENTY_MIB", "896", 0);
                    // EDEN_POOL_FRAME_MIB (128) and EDEN_KEEPER_HURRY (1) were set here from build 418 to 421. The first was
                    // asked in 2 of 6 runs; with them mostly 800 to 5,900 units were given up at 420-480 s and hundreds wanted
                    // again within 30 s (run 421b, 458 s: 327 of 334); without, mostly 0 to 40 and up to 60 (run 417*, run 418off*).
                } else if (fallback_ours && eden_game_title_id(guest) != 0x0400486024DEC000ULL) {
                    unsetenv("EDEN_NX2_FORCE_MESH_FALLBACK");
                    fallback_ours = false;
                }
            }
            auto speed = Eden::LoadPerformance(eden_game_title_id(guest));
            // EDEN_PERF=<name>=0|1,... (env.txt, experiments): overrides the Performance switches
            // for a run without touching the saved settings, e.g. EDEN_PERF=unsafe_cpu=1,fast_gpu=1.
            if (const char* perf = std::getenv("EDEN_PERF")) {
                std::string list{perf};
                for (size_t at = 0; at < list.size();) {
                    const size_t end = (std::min)(list.find(',', at), list.size());
                    const std::string item = list.substr(at, end - at);
                    at = end + 1;
                    const size_t eq = item.find('=');
                    if (eq == std::string::npos) continue;
                    const std::string name = item.substr(0, eq);
                    const bool on = item.compare(eq + 1, std::string::npos, "1") == 0;
                    if (name == "unsafe_cpu") speed.unsafe_cpu = on;
                    else if (name == "fast_gpu") speed.fast_gpu = on;
                    else if (name == "unsafe_dma") speed.unsafe_dma = on;
                    else if (name == "reactive_flushing") speed.reactive_flushing = on;
                    else if (name == "skip_invalidation") speed.skip_invalidation = on;
                    else if (name == "async_shaders") speed.async_shaders = on;
                    else continue;
                    std::fprintf(stderr, "EDEN_PERF %s=%d\n", name.c_str(), on ? 1 : 0);
                }
            }
            Settings::values.use_asynchronous_shaders = speed.async_shaders;
            // EDEN_ASYNC_SHADERS=0/1 (env.txt) overrides the Performance switch for a run.
            if (const char* value = std::getenv("EDEN_ASYNC_SHADERS"))
                Settings::values.use_asynchronous_shaders = value[0] == '1';
            if (speed.fast_gpu) {
                // Nothing calls UpdateGPUAccuracy() here; set the live value too.
                Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::Low);
                Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::Low;
            }
            if (speed.unsafe_cpu) Settings::values.cpu_accuracy = Settings::CpuAccuracy::Unsafe;
            // EDEN_CPUOPT=<name>=0|1,... (env.txt, experiments): the unsafe CPU shortcuts one by
            // one (they apply with unsafe_cpu): unfuse_fma, reduce_fp_error, ignore_standard_fpcr,
            // inaccurate_nan, fastmem_check, ignore_global_monitor, host_mmu.
            if (const char* opts = std::getenv("EDEN_CPUOPT")) {
                std::string list{opts};
                for (size_t at = 0; at < list.size();) {
                    const size_t end = (std::min)(list.find(',', at), list.size());
                    const std::string item = list.substr(at, end - at);
                    at = end + 1;
                    const size_t eq = item.find('=');
                    if (eq == std::string::npos) continue;
                    const std::string name = item.substr(0, eq);
                    const bool on = item.compare(eq + 1, std::string::npos, "1") == 0;
                    auto& v = Settings::values;
                    if (name == "unfuse_fma") v.cpuopt_unsafe_unfuse_fma.SetValue(on);
                    else if (name == "reduce_fp_error") v.cpuopt_unsafe_reduce_fp_error.SetValue(on);
                    else if (name == "ignore_standard_fpcr") v.cpuopt_unsafe_ignore_standard_fpcr.SetValue(on);
                    else if (name == "inaccurate_nan") v.cpuopt_unsafe_inaccurate_nan.SetValue(on);
                    else if (name == "fastmem_check") v.cpuopt_unsafe_fastmem_check.SetValue(on);
                    else if (name == "ignore_global_monitor") v.cpuopt_unsafe_ignore_global_monitor.SetValue(on);
                    else if (name == "host_mmu") v.cpuopt_unsafe_host_mmu.SetValue(on);
                    else continue;
                    std::fprintf(stderr, "EDEN_CPUOPT %s=%d\n", name.c_str(), on ? 1 : 0);
                }
            }
            if (speed.unsafe_dma) Settings::values.dma_accuracy.SetValue(Settings::DmaAccuracy::Unsafe);
            // How fast the GPU looks to the game (settings_store.h, LoadGpuClock; fixed for a racing game).
            // EDEN_GPU_CLOCK=normal|boost|overclock|fixed in env.txt goes before the settings.
            {
                std::string clock = dev_gpu_clock ? std::string{} : Eden::LoadGpuClock(eden_game_title_id(guest));
                if (const char* const forced = std::getenv("EDEN_GPU_CLOCK")) clock = forced;
                if (clock == "normal") Settings::values.gpu_clock.SetValue(Settings::GpuClock::Normal);
                else if (clock == "boost") Settings::values.gpu_clock.SetValue(Settings::GpuClock::Boost);
                else if (clock == "overclock" || clock == "fixed") Settings::values.gpu_clock.SetValue(Settings::GpuClock::Overclock);
                Eden::Performance::gpu_clock_divisor.store(clock == "fixed" ? 256 : 0, std::memory_order_relaxed);
                const auto set = Settings::values.gpu_clock.GetValue();
                Eden::Report("launch", (std::string("GPU clock: ") +
                                        (clock == "fixed" ? "fixed"
                                         : set == Settings::GpuClock::Normal ? "normal"
                                         : set == Settings::GpuClock::Overclock ? "overclock" : "boost")).c_str());
            }
            Settings::values.use_reactive_flushing.SetValue(speed.reactive_flushing);
            Settings::values.skip_cpu_inner_invalidation.SetValue(speed.skip_invalidation);
            // The block list is off unless the settings turn it on (block-list.txt in the app
            // folder still does, further down).
            if (!dev_block_list) Eden::JitList::enabled = speed.block_list;
            // The report reads the values back: what the emulator has, whoever set it.
            const auto on = [](bool value) { return value ? "on" : "off"; };
            Eden::Report("launch", (std::string("Performance: block list ") + on(Eden::JitList::enabled) +
                                    ", async shaders " + on(Settings::values.use_asynchronous_shaders.GetValue()) +
                                    ", fast GPU " + on(!Settings::IsGPULevelHigh()) +
                                    ", unsafe CPU " +
                                    on(Settings::values.cpu_accuracy.GetValue() == Settings::CpuAccuracy::Unsafe) +
                                    ", unsafe DMA " +
                                    on(Settings::values.dma_accuracy.GetValue() == Settings::DmaAccuracy::Unsafe) +
                                    ", reactive flushing " + on(Settings::values.use_reactive_flushing.GetValue()) +
                                    ", skip invalidation " +
                                    on(Settings::values.skip_cpu_inner_invalidation.GetValue())).c_str());
            // What a crash report says was running.
            char title_id[20];
            std::snprintf(title_id, sizeof(title_id), "%016llx",
                          static_cast<unsigned long long>(eden_game_title_id(guest)));
            // The game's mods, minus those switched off in the launcher (Library > Game settings >
            // Mods): Eden's patch manager skips the names in this list. With the Library's Mods
            // switch off for the game, every one of them is in it.
            const u64 title = eden_game_title_id(guest);
            // Mods that name no game are the game's the launcher matched them to, or the player
            // gave them to (mods.h, settings_store.h mod_games).
            {
                std::map<std::string, Eden::Mods::Assignment> assigned;
                for (const auto& [name, owner] : Eden::LoadModGames()) assigned[name] = {owner.title_id, owner.by_player};
                Eden::Mods::SetAssigned(std::move(assigned));
            }
            const auto all_mods = Eden::Mods::List(Eden::AssetsPath("mods"), title);
            // Mods of other layouts (Atmosphere's contents/ and exefs_patches/, ...) reach Eden's
            // patch manager as one view of the game's mods (mods_view.h); none: its own folder.
            FileSys::BISFactory::SetModificationLoadOverride(title, Eden::Mods::View(Eden::AssetsPath("mods"), all_mods));
            auto mods_off = Eden::LoadDisabledMods(title);
            if (!Eden::LoadModsEnabled(title)) {
                for (const auto& mod : all_mods)
                    if (std::find(mods_off.begin(), mods_off.end(), mod.name) == mods_off.end())
                        mods_off.push_back(mod.name);
            }
            // Of a mod that lists several cheats, only the ones chosen there run (cheats.h).
            const auto cheats_on = Eden::LoadChosenCheats(title);
            Eden::Cheats::Off() = Eden::Mods::CheatsOff(all_mods, cheats_on);
            // Downloaded cheats run only when chosen; whether any cheat runs is counted anew.
            Eden::Cheats::DatabaseOn().clear();
            for (const auto& mod : all_mods)
                if (mod.name == Eden::Cheats::kDatabaseMod)
                    for (const auto& cheat : mod.cheats)
                        if (std::find(cheats_on.begin(), cheats_on.end(), cheat.id) != cheats_on.end())
                            Eden::Cheats::DatabaseOn().push_back(Eden::Cheats::Key(mod.name, cheat.name));
            Eden::Cheats::AnyOnStore() = false;
            const std::string mods = Eden::Mods::Summary(all_mods, mods_off, cheats_on);
            // A game version (game_versions.h): exactly its mods, its update and its DLC, and its save data.
            if (game_version) {
                if (game_version->own_mods) {
                    for (const auto& mod : all_mods) {
                        const bool used = std::find(game_version->mods.begin(), game_version->mods.end(), mod.name) !=
                                          game_version->mods.end();
                        const auto at = std::find(mods_off.begin(), mods_off.end(), mod.name);
                        if (used && at != mods_off.end()) mods_off.erase(at);
                        if (!used && at == mods_off.end()) mods_off.push_back(mod.name);
                    }
                }
                for (std::string& key : Eden::GameVersions::DisabledAddOns(*game_version)) mods_off.push_back(std::move(key));
                FileSys::SaveDataFactory::SetTitleSaveSuffix(title, Eden::GameVersions::SaveSuffix(*game_version));
            }
            Settings::values.disabled_addons[title] = mods_off;
            // A crash on a guest core before the first picture then says to try the game without
            // them (crash_report.h, Last::guest_mods).
            const bool mods_used = std::any_of(all_mods.begin(), all_mods.end(), [&](const auto& mod) {
                return std::find(mods_off.begin(), mods_off.end(), mod.name) == mods_off.end();
            });
            Eden::Crash::SetGameMods(mods_used);
            Eden::Achievements::GameModified() = mods_used;  // kept with each achievement earned
            if (game) Eden::GameReports::Starting(title, Eden::GameReports::ModsOn(all_mods, mods_off, cheats_on));
            if (const std::string skyline = Eden::Mods::SkylineSummary(all_mods, mods_off); !skyline.empty())
                Eden::Report("launch", ("Code plugins (Skyline): " + skyline).c_str());
            Eden::Report("launch", ("Mods: " + (game_version && game_version->own_mods ?
                                                    Eden::Mods::Summary(all_mods, mods_off, cheats_on) : mods)).c_str());
            // The console memory size (memory_size.h): Auto, or the game's own choice. A second-generation
            // game gets the core's 12 GB whatever this says (core.cpp).
            Eden::MemorySize::Current() = {};
            if (title != 0 && (title >> 56) != 0x04) {
                std::vector<std::string> used;
                for (const auto& mod : all_mods)
                    if (std::find(mods_off.begin(), mods_off.end(), mod.name) == mods_off.end()) used.push_back(mod.name);
                const int choice = Eden::MemorySize::LoadChoice(title);
                std::string mods_why, line;
                const int for_mods = choice < 0 ? Eden::MemorySize::ModsSize(all_mods, used, mods_why) : 4;
                const int gib = Eden::MemorySize::Choose(title, choice,
                                                         Eden::MemorySize::SetKey(used, game_version ? game_version->id : std::string{}),
                                                         for_mods, mods_why, Eden::Fastmem::Requested(), line);
                Settings::values.memory_layout_mode = gib >= 8 ? Settings::MemoryLayout::Memory_8Gb :
                                                      gib >= 6 ? Settings::MemoryLayout::Memory_6Gb :
                                                                 Settings::MemoryLayout::Memory_4Gb;
                Eden::Report("launch", ("Console memory: " + line).c_str());
            }
            Eden::Crash::SetSession("game " + std::filesystem::path(guest).filename().string() + " (" + title_id +
                                    "), " + Eden::BackendName(backend) + ", resolution " +
                                    Eden::kResolutionKeys[resolution] + ", " + Eden::kUpscalingFilterLabels[filter] +
                                    ", output " + Eden::kOutputKeys[video.output] + ", " +
                                    Eden::kRefreshKeys[refresh] + " Hz, mods: " + mods,
                                    true);
        }
#endif
        Settings::values.sink_id = Settings::AudioEngine::Null;
        Settings::values.use_multi_core = true;
        // A game's library applets (its error dialog, profile picker, amiibo screen, Mii editor,
        // manual, album...) are Eden's built-in ones. Eden's defaults start several of them from
        // the firmware as a second guest program. Nothing can operate those here, and the error
        // applet started that way ran a game's session out of graphics memory on the console
        // (CreateBuffer: VK_ERROR_OUT_OF_DEVICE_MEMORY as the applet started). The built-in ones
        // answer at once: the error is logged (error_applet.h), the first profile is chosen, the
        // others close.
        // (dev-settings applets=firmware keeps Eden's defaults.)
#ifdef EDEN_DEV_PROFILE
        if (!Eden::Performance::firmware_applets)
#endif
        {
            Settings::values.cabinet_applet_mode = Settings::AppletMode::HLE;
            Settings::values.error_applet_mode = Settings::AppletMode::HLE;
            Settings::values.net_connect_applet_mode = Settings::AppletMode::HLE;
            Settings::values.player_select_applet_mode = Settings::AppletMode::HLE;
            Settings::values.mii_edit_applet_mode = Settings::AppletMode::HLE;
            Settings::values.photo_viewer_applet_mode = Settings::AppletMode::HLE;
            Settings::values.offline_web_applet_mode = Settings::AppletMode::HLE;
            Settings::values.my_page_applet_mode = Settings::AppletMode::HLE;
        }
        // The PS5 build bounds Eden's GPU command queue below, so the CPU and renderer can run in
        // parallel without accumulating the multi-frame controller lag of the upstream queue.
        Settings::values.use_asynchronous_gpu_emulation = true;
#ifdef EDEN_PS5_OPENGL
        Settings::values.use_disk_shader_cache = game;
#else
        Settings::values.use_disk_shader_cache = false;
#endif
        // The PS5 port has software FFmpeg decoders but no FFmpeg hardware-device adapter.
        Settings::values.nvdec_emulation = game ? Settings::NvdecEmulation::Cpu
                                                : Settings::NvdecEmulation::Off;
        Settings::values.use_gdbstub = false;
        // Settings > Language: the system language games see, with its console region.
        static_assert(static_cast<int>(Settings::Language::EnglishBritish) == 12 &&
                      static_cast<int>(Settings::Language::ChineseTraditional) == 16 &&
                      static_cast<int>(Settings::Language::Thai) == 19 &&
                      static_cast<int>(Settings::Region::Taiwan) == 6, "Eden's language or region order changed");
        {
            // Eden only finds a game's supported languages when an update supplies its control data.
            // Without them it hands the game the chosen language as it is, and a game that does not
            // know it (an older one given pt-BR) falls back to Japanese. So the game gets its own
            // closest language, the one the launcher shows for it (eden_game_language).
            const int choice = Eden::PreferencesFor(game_title).language;
            int language = Eden::kLanguageSettings[choice];
#ifdef PS5_NATIVE
            if (game && guest)
                language = eden_game_language(guest, Eden::AssetsPath("keys").c_str(), eden_game_title_id(guest), language);
#endif
            Settings::values.language_index.SetValue(static_cast<Settings::Language>(language));
            Settings::values.region_index.SetValue(static_cast<Settings::Region>(Eden::kLanguageRegions[choice]));
            const std::string code(reinterpret_cast<const char*>(
                &Service::Set::available_language_codes[static_cast<std::size_t>(language)]), 8);
            Eden::Report("launch", ("Language: " + std::string(code.c_str()) + " (chosen " +
                                    Eden::kLanguageKeys[choice] + ")").c_str());
        }
        std::unique_ptr<Eden::Pad> pad;
        bool return_to_menu = false;
        if (devices || game) {
            Eden::BootTrace::Line("opening the controllers");
            pad = std::make_unique<Eden::Pad>();
            if (!pad->Open()) throw std::runtime_error("The controller could not be set up. Start the game again.");
            Eden::BootTrace::Line("controllers open");
            Settings::values.audio_output_device_id = "ps5";
            // Settings > Controls, or the game's own (Library > Game settings > Controls).
            const auto controls = Eden::PreferencesFor(game_title);
            Settings::values.vibration_enabled.SetValue(controls.vibration);
            Eden::rumble_feel = static_cast<Eden::RumbleFeel>(controls.rumble_feel);
            pad->SetMapping(controls.mapping);
            Eden::Report("launch", (std::string("Controls: vibration ") +
                                    (controls.vibration ? std::to_string(controls.vibration_strength) + "% " +
                                        Eden::kRumbleFeelKeys[controls.rumble_feel] : "off") +
                                    ", buttons " + (controls.mapping == Eden::kDefaultMapping ? std::string("as usual") :
                                    Eden::Settings::MappingJson(controls.mapping).dump())).c_str());
            // One Pro Controller per signed-in user's DualSense; later changes apply mid-game.
            const unsigned connected = pad->ConnectedPlayers();
            (void)pad->TakeConnectionChanges();
            // The game's own Controller type (Game settings > Controls), a Pro Controller without
            // one. The handheld is a controller of its own, for player 1 only.
            Eden::session_controller = controls.controller;
            const bool handheld = Eden::ControllerSetting(controls.controller) == Settings::ControllerType::Handheld;
            Eden::handheld_in_use = handheld;
            for (std::size_t index = 0; index < Eden::Pad::kMaxPlayers; ++index) {
                auto& player = Settings::values.players.GetValue()[index];
                player.connected = handheld ? false : index == 0 || (connected & (1u << index)) != 0;
                player.controller_type = handheld ? Settings::ControllerType::ProController :
                                                    Eden::ControllerSetting(controls.controller);
                // DualSense rumble (headless/pad.cpp) at the strength of Settings > Controls: Eden
                // scales what the game asks for by it (emulated_controller.cpp).
                player.vibration_enabled = true;
                player.vibration_strength = controls.vibration_strength;
            }
            {
                auto& player = Settings::values.players.GetValue()[8];  // Eden's handheld controller
                player.connected = handheld;
                player.controller_type = Settings::ControllerType::Handheld;
                player.vibration_enabled = true;
                player.vibration_strength = controls.vibration_strength;
            }
            if (controls.controller >= 0)
                Eden::Report("launch", (std::string("Controller type: ") +
                                        Eden::kControllerKeys[controls.controller]).c_str());
        }
        {
#ifdef EDEN_PS5_OPENGL
            Eden::BootTrace::Line("opening the graphics window (%s)", backend == Eden::GraphicsBackend::Vulkan ? "Vulkan" : "OpenGL");
            Eden::GraphicsWindow window(backend == Eden::GraphicsBackend::Vulkan);
            Eden::BootTrace::Line("graphics window open");
#ifdef EDEN_GPU_PROBE
            window.RunGpuProbe();
            passed("GPU_PROBE_COMPLETE");
            return 0;
#endif
#else
            HeadlessWindow window;
#endif
            // The running game's own contents, filled for each session below. The system keeps this
            // object's address, so it is declared first; its files belong to the system's file
            // system, so it is emptied before the system goes (a second launch crashed when it
            // released the first session's files after their file system).
            FileSys::ManualContentProvider game_contents;
#ifdef PS5_NATIVE
            if (game) {
                // Who is playing (profiles.h): Eden opens this user of its list, and the game's
                // save data is that user's.
                const auto who = Eden::Profiles::Resolve();
                Settings::values.current_user = who.current;
                // Everybody's Mii, for the games that ask the console for its Miis.
                Eden::ProfileMiis::Prepare(who, Eden::AppFile("characters"),
                                           [](const std::string& line) { Eden::Report("miis", line.c_str()); });
                if (!who.profiles.empty())
                    Eden::Report("launch", ("Profile: " + who.profiles[static_cast<std::size_t>(who.current)].name +
                                            " (" + std::to_string(who.current + 1) + " of " +
                                            std::to_string(who.profiles.size()) + ")").c_str());
            }
            // The game's RNG seed fixes where its code is loaded and nothing else
            // (load_address.h): Eden's own setting stays off, so the random numbers the game
            // is given still differ from start to start.
            Settings::values.rng_seed_enabled.SetValue(false);
            Eden::code_seed = -1;
            if (game && guest) {
                const auto rng_seed = Eden::LoadGameSettings(eden_game_title_id(guest)).rng_seed;
                if (rng_seed >= 0) {
                    Eden::code_seed = rng_seed;
                    Eden::Report("launch", ("RNG seed: " + std::to_string(rng_seed)).c_str());
                }
            }
#endif
            Core::System system;
            SCOPE_EXIT { game_contents.ClearAllEntries(); };
            passed("core_constructed");
#ifdef EDEN_PS5_OPENGL
            window.SetSystem(system);
#endif
            system.Initialize();
            if (system.IsPoweredOn()) return 1;
            passed("core_initialized");
            Eden::BootTrace::Line("core initialized");
            for (unsigned cycle = 0; guest && cycle < cycles; ++cycle) {
                if (game) LOG_INFO(Frontend, "EDEN_GAME_SESSION_BEGIN {}", cycle + 1);
                struct Completion {
                    std::mutex mutex;
                    std::condition_variable wake;
                    bool exited = false;
                    bool captured = false;
                    bool return_to_menu = false;
                    bool room_lost = false;
                    std::exception_ptr failure;
                    std::string guest_fault;
                    std::string boot_failure;        // the start failed (boot_monitor.h): the library's notice
                    bool boot_left = false;          // the player (or the screen's time) left the start
                    Eden::BootWatch::Place boot_to = Eden::BootWatch::Place::home;  // for where
                    bool boot_restart = false;       // to start the same game again (Square)
                    std::string play_as;             // ... as this user (their profile's key; player_window.h)
                    std::string out_of_memory;       // a memory request refused just before the stop (memory_size.h)
                };
                auto completion = std::make_shared<Completion>();
                system.RegisterExitCallback([completion] {
                    // A game that ends itself before its first picture did not start: the loading
                    // screen says so (boot_monitor.h), and the session ends from there.
                    if (Eden::BootWatch::Exited()) return;
                    std::lock_guard lock(completion->mutex);
                    (void)Eden::MemorySize::RanOut(completion->out_of_memory);
                    completion->exited = true;
                    completion->wake.notify_one();
                });
                SCOPE_EXIT {
                    if (system.IsPoweredOn()) system.ShutdownMainProcess();
                    system.RegisterExitCallback({});
                };
                // Like Eden's Qt/Android frontends, reset shutdown state for each load.
                system.SetShuttingDown(false);
                // Update and DLC files (NSP or XCI) in the game files' updates folder apply to their
                // base game: Eden's ExternalContentProvider, which the patch manager checks first.
                Settings::values.external_content_dirs = Eden::DriveFolders::All(Eden::AssetsPath("updates"), "updates");
                system.GetFileSystemController().CreateFactories(*system.GetFilesystem());
                // The game's own contents, registered as Eden's desktop frontends do before booting a
                // game (ConfigureFilesystemProvider). An update's data is a patch on the base game's:
                // the patch manager looks the base up here, and without it applied only the update's
                // code, which then ran against the old data. It also gives Eden the game's control data.
                game_contents.ClearAllEntries();
                if (game && guest && !game_contents.AddEntriesFromContainer(
                        system.GetFilesystem()->OpenFile(guest, FileSys::OpenMode::Read)))
                    Eden::Report("loader", "Game contents not registered; an update's data will not apply");
                system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &game_contents);
                Eden::BootTrace::Line("game contents read");
                const Eden::StartUpdates updates{game && guest ? system.GetFilesystem()->OpenFile(guest, FileSys::OpenMode::Read) : nullptr,
                                                 game_contents, system.GetContentProviderUnion().GetExternalProvider()};
#ifdef PS5_NATIVE
                // A game version's update must be there: without it the game would start without
                // any update, with that version's save data (game_versions.h).
                if (game && game_version && game_version->update != 0) {
                    if (!updates.Has(FileSys::GetBaseTitleID(eden_game_title_id(guest)), game_version->update))
                        throw std::runtime_error("Update " + game_version->update_label +
                                                 " of this version is not installed. Copy it to the updates folder, or "
                                                 "choose another update in Game settings, Versions.");
                }
#endif
                // Which mods and DLC go with the update this start uses (content_compat.h), checked
                // once more with what Eden registered for it: the launcher's editor, picker and Mods
                // screen apply the same rules, so this catches what changed since, or a start that
                // did not pass them (a PS5 home screen tile). A version's own mods that do not fit
                // its update keep it from starting; mods of the game's Mods settings and DLC that do
                // not fit are left out.
                if (game && guest) {
                    const u64 started = eden_game_title_id(guest);
                    const u64 base_title = FileSys::GetBaseTitleID(started);
                    Eden::Compat::Facts facts;
                    facts.mods = Eden::GameVersions::ModFacts(Eden::AssetsPath("mods"), started);
                    // The code's build IDs are read only when a mod names builds.
                    const bool keyed = std::any_of(facts.mods.begin(), facts.mods.end(),
                                                   [](const Eden::Compat::ModFacts& mod) { return mod.Keyed(); });
                    const u32 newest = updates.AddBuilds(facts, base_title, keyed);
                    Eden::ModInstall::Refit(Eden::AssetsPath("mods"), started, facts.builds);
                    const auto& provided = system.GetContentProviderUnion();
                    for (const auto& entry : provided.ListEntriesFilter(FileSys::TitleType::AOC, FileSys::ContentRecordType::Meta,
                                                                        std::nullopt)) {
                        if (FileSys::GetBaseTitleID(entry.title_id) != base_title || facts.FindDlc(entry.title_id)) continue;
                        u32 required = 0;
                        (void)Eden::Compat::ReadMeta(provided.GetEntryRaw(entry.title_id, FileSys::ContentRecordType::Meta),
                                                     nullptr, &required);
                        facts.dlc.push_back({entry.title_id, required});
                    }
                    const Eden::Compat::Choice choice = Eden::GameVersions::ChoiceFor(
                        started, facts, game_version ? &*game_version : nullptr, newest, game_version.has_value());
                    const Eden::Compat::Plan plan = Eden::Compat::Resolve(facts, choice);
                    if (!plan.Starts())
                        throw std::runtime_error(Eden::Compat::Describe(facts, plan.blocking.front()) +
                                                 ". This does not fit the update this version uses. Choose another update, or "
                                                 "turn that mod off in Game settings, Versions.");
                    auto& disabled = Settings::values.disabled_addons[started];
                    if (const std::string only = updates.Only(newest); !only.empty() && !game_version) disabled.push_back(only);
                    std::string left;
                    for (const Eden::Compat::Item& item : plan.left) {
                        std::string key = item.dlc != 0 ? "DLC@" + Eden::GameVersions::TitleKey(item.dlc) : item.mod;
                        if (std::find(disabled.begin(), disabled.end(), key) == disabled.end()) disabled.push_back(std::move(key));
                        left += (left.empty() ? "" : "; ") + Eden::Compat::Describe(facts, item);
                    }
                    if (!left.empty()) Eden::Report("launch", ("Left out (they do not fit this update): " + left).c_str());
                    // Two releases of one mod from GameBanana never run together (mod_source.h).
                    for (const std::string& name : Eden::ModInstall::OtherReleases(
                             Eden::ModInstall::Installed(Eden::AssetsPath("mods"), started), disabled, choice.update)) {
                        disabled.push_back(name);
                        Eden::Report("launch", ("Left out (another release of it is used): " + name).c_str());
                    }
                    // The console memory size on Auto counts only the mods this start uses (memory_size.h):
                    // it was chosen before the mods that do not fit this update were known. A size that
                    // changes here reaches the core as the game loads (System::Load reinitializes).
                    if (!plan.left.empty() && Eden::MemorySize::Current().automatic && (started >> 56) != 0x04) {
                        const auto mods_now = Eden::Mods::List(Eden::AssetsPath("mods"), started);
                        std::vector<std::string> used;
                        for (const auto& mod : mods_now)
                            if (std::find(disabled.begin(), disabled.end(), mod.name) == disabled.end()) used.push_back(mod.name);
                        const int before = Eden::MemorySize::Current().gib;
                        std::string mods_why, line;
                        const int for_mods = Eden::MemorySize::ModsSize(mods_now, used, mods_why);
                        const int gib = Eden::MemorySize::Choose(
                            started, -1, Eden::MemorySize::SetKey(used, game_version ? game_version->id : std::string{}),
                            for_mods, mods_why, Eden::Fastmem::Requested(), line);
                        if (gib != before) {
                            Settings::values.memory_layout_mode = gib >= 8 ? Settings::MemoryLayout::Memory_8Gb :
                                                                  gib >= 6 ? Settings::MemoryLayout::Memory_6Gb :
                                                                             Settings::MemoryLayout::Memory_4Gb;
                            Eden::Report("launch", ("Console memory: " + line + " (the mods left out do not count)").c_str());
                        }
                        Eden::Crash::SetGameMods(!used.empty());
                    }
                    if (!plan.unset.empty()) {
                        std::string names;
                        for (const std::string& name : plan.unset) names += (names.empty() ? "" : ", ") + name;
                        Eden::Report("launch", ("Mods whose version is not set (used as chosen): " + names).c_str());
                    }
                }
                {
                    Service::AM::Frontend::FrontendAppletSet applets;
                    // A game's "connect controllers" screen: one player per PS5 controller in use.
                    // A profile without a picture of its own shows a game our character (package-headless-native.sh).
                    Service::Account::SetCharacters(Eden::AppFile("characters"), [](std::string_view profile) {
                        return Eden::Profiles::LoadCharacter(profile).id;
                    });
                    if (pad) Eden::FollowStyles(system.HIDCore());
                    // "Who's playing?": the users, on a page over the game.
                    if (pad && Eden::PlayerAsk::Enabled()) {
                        auto host = Eden::ProfileHost(Eden::AppFile("characters"));
#ifdef PS5_NATIVE
                        const Eden::Preferences wanted = Eden::LoadPreferences();
                        Eden::PlayerScreen::Setup({.font = Eden::AppFile("ui/fonts/montserrat-medium.pefont"),
                                                   .language = EglantinePS5Language(),
                                                   .large_text = wanted.large_text,
                                                   .high_contrast = wanted.high_contrast,
                                                   .reduce_motion = wanted.reduce_motion,
                                                   .theme = wanted.theme,
                                                   .accent = wanted.accent,
                                                   .surfaces = wanted.surfaces,
                                                   .darker_colors = wanted.darker_colors});
                        Eden::PlayerScreen::Attach(host);
#endif
                        applets.profile_select = std::make_unique<Eden::PlayerSelectApplet>(std::move(host), [&pad] {
                            std::vector<int> users;
                            for (std::size_t player = 1; player < Eden::Pad::kMaxPlayers; ++player)
                                if (const int user = pad->UserOf(player); user >= 0) users.push_back(user);
                            return users;
                        });
                    }
                    if (pad) applets.controller = std::make_unique<Eden::PadControllerApplet>(system.HIDCore(), *pad);
                    // A game's error dialog: logged and closed, so the game carries on.
                    applets.error = std::make_unique<Eden::LoggedErrorApplet>();
                    // A game's text entry: the PS5's own on-screen keyboard.
                    applets.software_keyboard = std::make_unique<Eden::SystemKeyboardApplet>(Eden::AskSystemKeyboard);
                    system.GetFrontendAppletHolder().SetFrontendAppletSet(std::move(applets));
                }
                Service::AM::FrontendAppletParameters params{
                    .applet_id = Service::AM::AppletId::Application,
                };
#ifdef PS5_NATIVE
                // While a game loads nothing else reads the controller, so Touchpad + L1 did nothing
                // until the game ran: a load that hung could only be left by closing EglantinePS5.
                // Now it is heard here too. The stop limit starts at the press (stop_limit.h): a
                // load that finishes within it ends as a normal stop, one that does not ends with
                // the app starting again at the launcher.
                std::atomic<bool> left_while_loading{false};
                std::jthread load_watch;
                if (pad && game) load_watch = std::jthread([&](std::stop_token stop) {
                    while (!stop.stop_requested()) {
                        pad->Poll();
                        (void)pad->TakeHudToggle();
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
                        // The runner's stand-in for the press: its input commands are read only
                        // once the game runs.
                        const bool asked = std::remove(Eden::AppFile("leave-loading.txt").c_str()) == 0;
#else
                        const bool asked = false;
#endif
                        if (pad->TakeReturnToMenu() || asked) {
                            Eden::Report("exit", "Touchpad + L1 while the game loads: leaving as soon as it can be stopped");
                            Eden::StopLimit::Begin();
                            left_while_loading = true;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(8));
                    }
                });
#endif
                Eden::Loading::Set(Eden::Loading::Step::game);
#ifdef PS5_NATIVE
                // Until the game's first picture: a start that fails or stalls is said on the
                // loading screen instead of loading for good (boot_monitor.h). Its input thread
                // reads the controllers, so only with them.
                Eden::BootMonitor boot_monitor;
                // A start that runs out of memory on Auto starts again with more (memory_size.h).
                boot_monitor.more_memory = [](const std::string& why) { return Eden::MemorySize::Grow(why); };
                if (game && pad) boot_monitor.Begin(launch_origin);
                SCOPE_EXIT {
                    if (game && pad && !boot_monitor.Active()) Eden::JoinedGames::Mine().Started(std::filesystem::path(selected_game).filename().string());
                    boot_monitor.End();
                };
#endif
                Eden::BootTrace::Line("loading the game");
                Core::SystemResultStatus loaded;
                try {
                    loaded = system.Load(window, guest, params);
                } catch (const std::exception& error) {
                    // Preserve the original error before partial core teardown.
                    std::fprintf(stderr, "Game load failed: %s\n", error.what());
                    std::fflush(stdout);
                    throw;
                }
                if (loaded != Core::SystemResultStatus::Success) {
                    std::fprintf(stderr, "Core load failed: %u\n", static_cast<unsigned>(loaded));
                    if (loaded == Core::SystemResultStatus::ErrorVideoCore) {
                        throw std::runtime_error("The graphics could not start. Try the other renderer in Settings, Video.");
                    }
                    throw std::runtime_error("The game could not be loaded, code " + std::to_string(static_cast<unsigned>(loaded)) +
                        (Eden::Logs::On() ? ". Check the game file, your keys and firmware. Details are in stderr.log."
                                          : ". Check the game file, your keys and firmware. For details, turn on Settings > Diagnostics > Logs."));
                }
#ifdef PS5_NATIVE
                if (game) {
                    const auto& filename = history_file;
                    const bool saved_last = Eden::SaveLastGame(filename);
                    const bool saved_recent = Eden::SaveRecentGame(filename);
                    if (!saved_last || !saved_recent)
                        Eden::Report("history", "Could not save recent game");
                }
#endif
                passed(game ? "game_loaded" : "nro_loaded");
#if defined(PS5_NATIVE) && (defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID))
                if (dev_load_hang) {
                    // dev-settings load_hang=on: a load that never finishes, to check leaving it.
                    Eden::Report("loader", "Development: holding the load to check leaving it");
                    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
                }
#endif
                Eden::BootTrace::Line("game loaded (status %u)", static_cast<unsigned>(loaded));
                Eden::Report("loader", "Game loaded; initializing renderer");
                Eden::Loading::Set(Eden::Loading::Step::graphics);
#ifdef EDEN_PS5_OPENGL
                // Retain the failure, then release CPU readiness and complete normal
                // shutdown before reporting it. Unwinding before OnGpuReady can hang.
                std::exception_ptr graphics_error;
#ifndef PS5_NATIVE
                std::shared_future<bool> game_capture;
                try { window.CheckPresentation(system.GPU().Renderer().Context()); }
                catch (...) { graphics_error = std::current_exception(); }
                if (game && !graphics_error)
                    game_capture = window.CaptureNextFrame(system.GPU().Renderer(), [completion] {
                        std::lock_guard lock(completion->mutex);
                        completion->captured = true;
                        completion->wake.notify_one();
                    });
#endif
#endif
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                Eden::Stall::Trace("main gpu_start");
#endif
                system.GPU().Start();
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                Eden::Stall::Trace("main gpu_started");
#endif
                const Eden::GameReports::Running reported{system, game_title};
                Eden::InputRecording::Begin(system, history_file);   // EDEN_INPUT_RECORD, EDEN_INPUT_REPLAY; next: EDEN_SHOT_EVERY_S
                Eden::Shots::Start(system.GPU().Renderer(), (Eden::DataDir() + "/logs").c_str());
                system.GetCpuManager().OnGpuReady();
                passed("cpu_manager_ready");
                Eden::BootTrace::Line("GPU started");
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                Eden::Stall::Trace("main shader_cache");
#endif
#ifdef EDEN_PS5_OPENGL
                // Match yuzu_cmd's ordering: GPU/context ready, cache load, guest Run.
                if (Settings::values.use_disk_shader_cache.GetValue() && !graphics_error) {
                    // Every cached pipeline is built before the game starts; report progress
                    // every five seconds so a slow build can be told apart from a stalled one.
                    std::atomic<size_t> built{0}, total{0};
                    std::atomic<bool> counted{false};
                    Eden::Loading::Set(Eden::Loading::Step::shaders);
                    const auto load_start = std::chrono::steady_clock::now();
                    // (EglantinePS5, boot time) the reporter's wait ends at the stop: a plain 100 ms sleep held
                    // the join, and with it the game's start, for up to 100 ms ("Shader cache ready: 0 pipelines in 100 ms")
                    std::mutex reporter_mutex;
                    std::condition_variable_any reporter_wake;
                    std::jthread reporter([&](std::stop_token stop) {
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                        Eden::Stall::Trace("reporter start");
#endif
                        for (unsigned tick = 1; !stop.stop_requested(); ++tick) {
                            {
                                std::unique_lock lock{reporter_mutex};
                                (void)reporter_wake.wait_for(lock, stop, std::chrono::milliseconds(100), [] { return false; });
                            }
                            if (tick % 50 != 0 || stop.stop_requested()) continue;
                            const std::string line = counted
                                ? fmt::format("Shader cache: {} of {} pipelines built ({} s)",
                                              built.load(), total.load(), tick / 10)
                                : fmt::format("Shader cache: reading ({} s)", tick / 10);
                            Eden::Report("loader", line.c_str());
                        }
                    });
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                    Eden::Stall::Trace("main cache_load");
#endif
                    system.Renderer().ReadRasterizer()->LoadDiskResources(
                        system.GetApplicationProcessProgramID(), std::stop_token{},
                        [&](VideoCore::LoadCallbackStage stage, size_t value, size_t count) {
                            if (stage != VideoCore::LoadCallbackStage::Build) return;
                            built = value;
                            Eden::Loading::Shaders(value, count);
                            total = count;
                            counted = true;
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                            Eden::Stall::Tick();
#endif
                        });
                    reporter.request_stop();
                    reporter.join();
                    const auto load_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - load_start).count();
                    Eden::Report("loader", fmt::format("Shader cache ready: {} pipelines in {} ms",
                                                       total.load(), load_ms).c_str());
                    std::puts("EDEN_SHADER_CACHE_LOADED");
                    std::fflush(stdout);
                }
#endif
#ifndef PS5_NATIVE
                if (devices) Eden::Mock::BeginGuestCycle();
#endif
#ifdef EDEN_DEV_PROFILE
                if (auto* process = system.ApplicationProcess()) {
                    // P1: guest code reads for the core-0 profile's block dumps.
                    static Core::Memory::Memory* dev_guest_memory = nullptr;
                    dev_guest_memory = &process->GetMemory();
                    Eden::Performance::guest_read32 = [](unsigned long long address, unsigned& value) {
                        if (!dev_guest_memory || !dev_guest_memory->IsValidVirtualAddressRange(address, 4)) return false;
                        value = dev_guest_memory->Read32(address);
                        return true;
                    };
                    std::printf("EDEN_MAIN_BASE main=%llx\n",
                                static_cast<unsigned long long>(GetInteger(Core::FindMainModuleEntrypoint(process))));
                }
                if (auto* process = system.ApplicationProcess();
                    process && (Eden::Watch::watch_range.size || Eden::Watch::dump_range.size)) {
                    // Resolve dev-settings watch=/dump= against this boot's main module.
                    const u64 main_base = GetInteger(Core::FindMainModuleEntrypoint(process));
                    auto& memory = process->GetMemory();
                    if (const auto range = Eden::Watch::dump_range; range.size) {
                        for (u64 at = main_base + range.offset; at < main_base + range.offset + range.size; at += 0x40) {
                            std::string line = fmt::format("EDEN_CRASH_CODE dump ret={:016X} from={:016X}:", at, at);
                            for (u64 word = at; word < at + 0x40; word += 4)
                                line += fmt::format(" {:08X}", memory.IsValidVirtualAddressRange(word, 4) ? memory.Read32(word) : 0u);
                            LOG_CRITICAL(Core_ARM, "{}", line);
                        }
                    }
                    if (const auto range = Eden::Watch::watch_range; range.size) {
                        const u64 first = main_base + range.offset;
                        Eden::Watch::end = first + range.size;
                        Eden::Watch::begin = first;
                        memory.MarkRegionDebug(first, range.size, true);
                    }
                    LOG_CRITICAL(Core_ARM, "EDEN_WATCH main={:016X} watch=+{:#x}:{:#x} dump=+{:#x}:{:#x}", main_base,
                                 Eden::Watch::watch_range.offset, Eden::Watch::watch_range.size,
                                 Eden::Watch::dump_range.offset, Eden::Watch::dump_range.size);
                }
#endif
                // The blocks this game compiled in earlier sessions, compiled ahead on a spare CPU.
                if (std::filesystem::exists(Eden::AppFile("block-list.txt"))) Eden::JitList::enabled = true;
                Eden::JitList::Session jit_list;
                [[maybe_unused]] std::string fastmem64_sites;  // the title's demoted 64-bit fastmem sites (cache/jit)
                [[maybe_unused]] bool jit_cache_read = false;  // (EglantinePS5) sites read from cache/jit
                [[maybe_unused]] u64 fastmem64_code_start = 0, fastmem64_code_size = 0;
                [[maybe_unused]] unsigned char fastmem64_build[32]{};
                // Saves the demoted sites every minute while new ones appear, so a session that ends
                // without the menu (a crash, the console turned off) still gives the next one a warm window.
                [[maybe_unused]] std::jthread fastmem64_saver;
                // (EglantinePS5) The demotion count the sites file last matched (load or save): the save at
                // a close is skipped when no site was demoted since (it took ~0.75 s, the longest step).
                [[maybe_unused]] std::atomic<unsigned long long> fastmem64_saved_count{~0ull};
                if (auto* process = system.ApplicationProcess()) {
                    Eden::JitList::BuildId build{};
                    const auto& id = system.GetApplicationProcessBuildID();
                    std::memcpy(build.data(), id.data(), std::min(build.size(), id.size()));
                    // The game's own modules: the run of code mappings from its entry point.
                    const u64 code_start = GetInteger(process->GetEntryPoint());
                    u64 code_end = code_start;
                    for (;;) {
                        Kernel::KMemoryInfo info{};
                        Kernel::Svc::PageInfo page{};
                        if (process->GetPageTable().QueryInfo(&info, &page, code_end).IsError() || info.m_size == 0 ||
                            (info.m_state != Kernel::KMemoryState::Code && info.m_state != Kernel::KMemoryState::CodeData))
                            break;
                        code_end = info.m_address + info.m_size;
                    }
#ifdef PS5_NATIVE
                    // The 64-bit fastmem window's demoted sites from earlier sessions (fastmem-callback.cmake).
                    // (EglantinePS5) EDEN_FASTMEM64_SITES=0: neither read nor written (a run with nothing kept from earlier ones)
                    const char* const sites_env = std::getenv("EDEN_FASTMEM64_SITES");
                    const bool sites_kept = !(sites_env != nullptr && sites_env[0] == '0');
                    if (!sites_kept) std::printf("EDEN_FASTMEM64 sites: not kept (EDEN_FASTMEM64_SITES=0)\n");
                    if (sites_kept && Eden::Fastmem::Window64Base() != 0 && eden_fastmem64_load_sites) {
                        char name[64];
                        std::snprintf(name, sizeof(name), "/cache/jit/%016llX.fastmem64-sites",
                                      static_cast<unsigned long long>(system.GetApplicationProcessProgramID()));
                        (void)mkdir((Eden::UserDir() + "/cache").c_str(), 0777);
                        (void)mkdir((Eden::UserDir() + "/cache/jit").c_str(), 0777);
                        fastmem64_sites = Eden::UserDir() + name;
                        fastmem64_code_start = code_start;
                        fastmem64_code_size = code_end - code_start;
                        std::memcpy(fastmem64_build, build.data(), std::min(sizeof(fastmem64_build), build.size()));
                        const std::size_t sites_loaded =
                            eden_fastmem64_load_sites(fastmem64_sites.c_str(), fastmem64_code_start, fastmem64_build);
                        std::printf("EDEN_FASTMEM64 sites_loaded=%zu\n", sites_loaded);
                        jit_cache_read = jit_cache_read || sites_loaded != 0;
                        fastmem64_saved_count.store(eden_fastmem_demotion_count ? eden_fastmem_demotion_count() : 0);
                        if (eden_fastmem64_save_sites)
                            fastmem64_saver = std::jthread([&](std::stop_token stop) {
                                unsigned long long saved = fastmem64_saved_count.load();
                                // (a stop wakes it at once: a close waited up to a second for the 1 s naps)
                                std::mutex nap_mutex;
                                std::condition_variable_any nap;
                                while (!stop.stop_requested()) {
                                    {
                                        std::unique_lock nap_lock{nap_mutex};
                                        (void)nap.wait_for(nap_lock, stop, std::chrono::seconds{60}, [] { return false; });
                                    }
                                    const unsigned long long now = eden_fastmem_demotion_count ? eden_fastmem_demotion_count() : 0;
                                    if (stop.stop_requested() || now == saved) continue;
                                    saved = now;
                                    eden_fastmem64_save_sites(fastmem64_sites.c_str(), fastmem64_code_start,
                                                              fastmem64_code_size, fastmem64_build);
                                    fastmem64_saved_count.store(now);
                                }
                            });
                    }
#endif
                    // (EglantinePS5) after the demoted fastmem sites are known: a block compiled ahead then
                    // takes the slow path where an earlier session found the fast one faulting, as the
                    // game's own compilation of it would (before, the list's worker raced the sites' load)
                    jit_list.Start(system.GetApplicationProcessProgramID(), build, code_start, code_end - code_start);
                    // (EglantinePS5) The title's lists in cache/jit were read: their group is in use (its marker,
                    // EDEN_CACHE_STALE_DAYS). A session that saves them changes their own times as well.
                    if (jit_cache_read || jit_list.LoadedEarlier()) {
                        char marker[48];
                        std::snprintf(marker, sizeof(marker), "/cache/jit/%016llX.last_used",
                                      static_cast<unsigned long long>(system.GetApplicationProcessProgramID()));
                        Common::FS::MarkCacheUseFile(Eden::UserDir() + marker);
                    }
                }
                Eden::TakeGuestFault(); // Nothing from an earlier session belongs to this one.
                static uint32_t made_before = 0;
                static const auto shaders_made = [] {
                    unsigned made = 0, kept = 0;
                    if (vka_rc_counts) vka_rc_counts(&made, &kept);
                    return static_cast<uint32_t>(made);
                };
                made_before = shaders_made();
                Eden::Loading::made = [] { return shaders_made() - made_before; };
                Eden::Loading::Set(Eden::Loading::Step::starting);
                // The memory report's kernel-side figure (performance.cpp), for this game.
                static Core::System* reporting_system = nullptr;
                reporting_system = &system;
                Eden::Performance::guest_kernel_memory.store([]() -> unsigned long long {
                    auto* const running = reporting_system;
                    if (!running || !running->IsPoweredOn()) return 0;
                    auto* const process = running->ApplicationProcess();
                    return process ? process->GetUsedUserPhysicalMemorySize(running->Kernel()) : 0;
                });
                Eden::Performance::guest_pool_report.store([] {
                    auto* const running = reporting_system;
                    if (!running || !running->IsPoweredOn()) return;
                    auto& kernel = running->Kernel();
                    struct PoolRegion { const char* name; u32 type; };
                    static constexpr PoolRegion pools[] = {
                        {"application", static_cast<u32>(Kernel::KMemoryRegionType_DramApplicationPool.GetValue())},
                        {"applet", static_cast<u32>(Kernel::KMemoryRegionType_DramAppletPool.GetValue())},
                        {"system_nonsecure", static_cast<u32>(Kernel::KMemoryRegionType_DramSystemNonSecurePool.GetValue())},
                        {"system", static_cast<u32>(Kernel::KMemoryRegionType_DramSystemPool.GetValue())},
                    };
                    char line[512];
                    int length = std::snprintf(line, sizeof(line), "EDEN_GUEST_POOLS");
                    std::size_t outside = 0;
                    for (const auto& pool : pools) {
                        std::size_t held = 0, span = 0;
                        for (const auto& region : kernel.MemoryLayout().GetPhysicalMemoryRegionTree()) {
                            if (!region.IsDerivedFrom(pool.type)) continue;
                            span += region.GetSize();
                            held += ::Common::GuestMemoryHeldIn(region.GetAddress() - Core::DramMemoryMap::Base, region.GetSize());
                        }
                        // (Not the kernel's free size: its pool lock needs a guest thread.)
                        outside += held;
                        if (length > 0 && static_cast<std::size_t>(length) < sizeof(line))
                            length += std::snprintf(line + length, sizeof(line) - length, " %s=held:%zu/span:%zu",
                                                    pool.name, held >> 20, span >> 20);
                    }
                    std::size_t guest_span = 0, guest_held = 0;
                    ::Common::GuestMemoryUsage(&guest_span, &guest_held);
                    if (length > 0 && static_cast<std::size_t>(length) < sizeof(line))
                        length += std::snprintf(line + length, sizeof(line) - length, " other_held=%zu (MiB)",
                                                (guest_held > outside ? guest_held - outside : 0) >> 20);
                    {   // (EglantinePS5) the GPU's views of the guest's memory: their slots stay put
                        std::uint64_t made = 0, gone = 0, failed = 0, bytes = 0, fill = 0, frees = 0;
                        ::Common::GuestViewCounts(&made, &gone, &failed, &bytes, &fill, &frees);
                        if (length > 0 && static_cast<std::size_t>(length) < sizeof(line))
                            std::snprintf(line + length, sizeof(line) - length,
                                          "; views %llu MiB (%llu live), pinned slots %zu MiB\n",
                                          static_cast<unsigned long long>(bytes >> 20),
                                          static_cast<unsigned long long>(made - gone),
                                          ::Common::GuestPinnedSlots() * 2);
                    }
                    std::fputs(line, stderr);
                    char split[640]; // what of the memory held is in use
                    ::Common::GuestMemorySplit(split, sizeof(split));
                    std::fputs(split, stderr);
                });
#ifdef PS5_NATIVE
                // The achievements (achievements/achievements.h): a thread of their own that reads the save after the
                // game wrote it. (The guard is for a session that ends with an exception.)
                if (const Eden::Preferences wanted = Eden::LoadPreferences(); game && wanted.achievements) {
                    // The pop-up first: it drops what an earlier session left unshown.
                    if (wanted.achievement_popup) {
                        Eden::Popup::Options popup;
                        popup.output_height = Eden::kOutputHeight[std::clamp(wanted.output, 0, int(std::size(Eden::kOutputKeys)) - 1)];
                        popup.large_text = wanted.large_text;
                        popup.high_contrast = wanted.high_contrast;
                        popup.reduce_motion = wanted.reduce_motion;
                        popup.theme = wanted.theme;
                        const std::string player = Eden::Profiles::SettingsValue(Eden::Settings::LoadWhole(Eden::SettingsFile()), "/profiles/current");
                        Eden::Popup::SetLook(popup, wanted, Eden::Profiles::LoadCharacter(player).id);
                        popup.font = Eden::AppFile("ui/fonts/montserrat-medium.pefont");
                        // The sound set's "saved" chime, at the level of the menu's sounds.
                        if (wanted.achievement_sound && !wanted.mute && wanted.menu_volume > 0) {
                            namespace tok = pe::ui::tok;
                            popup.sound = Eden::AppFile(tok::kSoundSets[tok::sound_set_index(wanted.interface_sounds)].folder) +
                                          "/saved_01.wav";
                            const float level = static_cast<float>(std::clamp(wanted.menu_volume, 0, 100)) / 100.0f;
                            popup.gain = level * level;
                        }
                        // And its small cheer in the controller, over the game's own rumble, as strong
                        // as the menu's. A save does not say who earned it: player 1's. (The pop-up stops
                        // before the pad goes.)
                        if (const float gain = pe::audio::feel_gain(static_cast<pe::audio::FeelStrength>(wanted.menu_rumble));
                            pad && gain > 0) {
                            static const std::vector<std::int16_t> pcm = pe::audio::feel_pcm(pe::audio::Feel::unlock);
                            static const Eden::RumbleExtra cheer{.pcm = pcm.data(),
                                                                 .frames = static_cast<std::uint32_t>(pcm.size() / 2),
                                                                 .motor = 110,
                                                                 .motor_ns = 45'000'000};
                            popup.feel = [&engine = pad->Engine(), gain] { engine.Inbox(0).Add(cheer, gain); };
                        }
                        Eden::Popup::Start(std::move(popup));
                    }
                    Eden::Achievements::BeginGame(system, game_title, Eden::kAppVersion, wanted.achievement_sharing);
                }
                SCOPE_EXIT {
                    Eden::Popup::Stop();
                    Eden::Achievements::End();
                };
#endif
                Eden::BootTrace::Line("starting the game's code");
#ifdef PS5_NATIVE
                if (const auto id = system.GetApplicationProcessProgramID(); game && id != 0) {
                    // The save as it is before the game touches it (save_guard.h)
                    char title[17];
                    std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(id));
                    const auto players = Eden::Profiles::Resolve();
                    const std::string at = players.profiles[static_cast<std::size_t>(players.current)].Key() + "/" + title;
                    const bool kept = Eden::SaveGuard::Keep(Eden::UserDir() + "/nand/user/save/0000000000000000/" + at,
                                                            Eden::DataDir() + "/backup/last-start/" + at);
                    Eden::Report("saves", kept ? "The save was copied to backup/last-start" : "No save to copy to backup/last-start");
                }
#endif
                system.Run();
#if defined(EDEN_DEV_PROFILE) && defined(PS5_NATIVE)
                Eden::Stall::Trace("main running");
                Eden::Stall::Disarm();
#endif
#ifdef PS5_NATIVE
                // The controller goes to the session's own reader from here.
                load_watch.request_stop();
                if (load_watch.joinable()) load_watch.join();
                if (left_while_loading) {
                    std::lock_guard lock(completion->mutex);
                    completion->return_to_menu = true;
                }
#endif
                const auto session_start = std::chrono::steady_clock::now();
                [[maybe_unused]] double session_seconds = 0;  // guest-fault relaunch (PS5 only)
#ifdef PS5_NATIVE
                // The game's play time (play_time.h), from here to the session's end. Written at the
                // end and at most once every ten minutes of play, from a thread of its own.
                // It is the playing profile's own.
                const auto play_files = Eden::PlayTime::FilesOf(Eden::ConfigDir(), Eden::Settings::OwnProfile(Eden::SettingsFile()));
                Eden::PlayTime::Session play_time(play_files.times, play_files.marker);
                if (game) play_time.Begin(game_title);
                std::jthread play_time_saver;
                if (play_time.Running())
                    play_time_saver = std::jthread([&play_time](std::stop_token stop) {
                        std::mutex mutex;
                        std::condition_variable_any wake;
                        std::unique_lock lock(mutex);
                        while (!wake.wait_for(lock, stop, std::chrono::seconds(Eden::PlayTime::kCheckpointSeconds),
                                              [] { return false; }) && !stop.stop_requested()) {
                            play_time.Checkpoint();
                            Eden::NoteGameRate();
                        }
                    });
#endif
                std::jthread input_worker;
                if (pad) Eden::pad_ask.Serve(true);
                if (pad) Eden::player_ask.Serve(true);
                {
                    const auto users = Eden::Profiles::Read();
                    if (const auto now = static_cast<std::size_t>(Eden::Profiles::CurrentIndex()); pad && now < users.size()) {
                        Eden::player_ask.Plays(Common::UUID{users[now].id});
#ifdef PS5_NATIVE
                        // For a moment, who is playing: only where it could be somebody else.
                        if (game && users.size() > 1 && Eden::PadScreen::drawable.load())
                            Eden::PlayerScreen::Greet(users[now].name, Eden::Profiles::ShownPicture(users[now], Eden::AppFile("characters")));
#endif
                    }
                }
                if (pad) input_worker = std::jthread([&](std::stop_token stop) {
#ifdef EDEN_DEV_PROFILE
                    // The timed input replay drives the profile's own title (EDEN_DEV_PROFILE_TITLE);
                    // other development titles take runner commands (compat-input.txt).
                    bool replay_off = false;
                    {
                        std::ifstream dev_settings(Eden::AppFile("dev-settings.txt"));
                        for (std::string entry; dev_settings >> entry;) replay_off |= entry == "replay=off";
                    }
                    const bool timed_replay = development_id == EDEN_DEV_PROFILE_TITLE && !replay_off;
                    const auto replay_start = std::chrono::steady_clock::now();
#endif
#if defined(EDEN_DEV_ROM_ID) || defined(MKW_DIAGNOSTIC_INPUT)
                    Eden::DevelopmentInput development_input;   // player 1's
                    std::array<Eden::DevelopmentInput, Eden::Pad::kMaxPlayers> development_players{};   // EglantinePS5: players 2-4
                    unsigned command_poll = 0;
#endif
#ifdef EDEN_MKW_DIAGNOSTICS
                    unsigned diagnostic_sample{};
                    unsigned memory_sample{};
#endif
                    // EDEN_THREAD_SNAPSHOT_S=<s>[,<s>...]: every guest thread (state, what it waits on, its frames:
                    // EDEN_CRASH_THREAD snapshot) at those seconds of the session, for a game that stops without a
                    // crash (an adventure game's black screen: no wait ever ends, so nothing slow is ever logged).
                    std::vector<long> thread_snapshots;
                    if (const char* value = std::getenv("EDEN_THREAD_SNAPSHOT_S")) {
                        for (const char* at = value; *at;) {
                            char* end = nullptr;
                            const long seconds = std::strtol(at, &end, 10);
                            if (end == at) break;
                            thread_snapshots.push_back(seconds);
                            at = *end == ',' ? end + 1 : end;
                        }
                    }
                    std::size_t next_thread_snapshot = 0;
#ifdef PS5_NATIVE
                    Eden::PrepareScreen prepare(Eden::PrepareHostOf(system)); // (DM_VK_PREPARE; the game goes on when this thread ends)
#else
                    Eden::PrepareScreen prepare({});
#endif
                    freeze_stacks_due.store(false, std::memory_order_relaxed); // (EglantinePS5: a freeze of the game before)
                    while (!stop.stop_requested()) {
                        if (next_thread_snapshot < thread_snapshots.size() &&
                            std::chrono::steady_clock::now() - session_start >=
                                std::chrono::seconds(thread_snapshots[next_thread_snapshot])) {
                            ++next_thread_snapshot;
                            if (auto* process = system.ApplicationProcess())
                                Eden::CrashSite::DumpThreads("snapshot", *process);
                        }
                        // (EglantinePS5) No present for 30 s (vka_perf.c freeze_check).
                        if (freeze_stacks_due.exchange(false, std::memory_order_relaxed)) {
                            if (auto* process = system.ApplicationProcess())
                                Eden::CrashSite::DumpThreads("freeze", *process);
                        }
#ifdef EDEN_MKW_DIAGNOSTICS
                        const auto diagnostic_elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - session_start).count();
                        if (diagnostic_elapsed >= memory_sample * 5) {
                            Eden::Performance::ReportMemoryPressure(static_cast<unsigned>(diagnostic_elapsed));
                            memory_sample = static_cast<unsigned>(diagnostic_elapsed) / 5 + 1;
                        }
                        if (diagnostic_sample < 8 && diagnostic_elapsed >= 20 + diagnostic_sample * 15) {
                            ++diagnostic_sample;
                            if (diagnostic_sample == 8) {
                                if (auto* process = system.ApplicationProcess()) {
                                    std::array<Kernel::KThread*, 256> threads{};
                                    size_t count{};
                                    {
                                        Kernel::KScopedLightLock list_lock(process->GetListLock());
                                        for (auto& thread : process->GetThreadList()) {
                                            if (count == threads.size()) break;
                                            if (thread.Open(system.Kernel())) threads[count++] = &thread;
                                        }
                                    }
                                    for (size_t i = 0; i < count; ++i) {
                                        auto* thread = threads[i];
                                        SCOPE_EXIT { thread->Close(system.Kernel()); };
                                        const auto name = Core::GetThreadName(thread);
                                        std::printf("MKW_THREAD tid=%llu name=%s\n",
                                                    static_cast<unsigned long long>(thread->GetThreadId()),
                                                    name ? name->c_str() : "unknown");
                                    }
                                }
                            }
                            if (diagnostic_sample == 1) {
                                VideoCommon::LoadingProbe::capture_enabled = true;
                                LOG_CRITICAL(HW_GPU, "Diagnostic GPFIFO ring armed, maximum8MiB/4096records");
                            }
                            if (diagnostic_sample == 4) Tegra::GpfifoCapture::Flush("mkw-loading-snapshot");
                            const auto report = [](const char* name, auto& channel) {
                                LOG_CRITICAL(Render_Vulkan, "Diagnostic progress {} phase={} arg={:#x} serial={}", name,
                                    channel.phase.load(), channel.argument.load(), channel.serial.load());
                            };
                            report("gpu", VideoCommon::LoadingProbe::gpu);
                            report("compiler", VideoCommon::LoadingProbe::compiler);
                            report("driver", VideoCommon::LoadingProbe::driver);
                            report("record", VideoCommon::LoadingProbe::record);
                            report("queue", VideoCommon::LoadingProbe::queue);
                            report("wait", VideoCommon::LoadingProbe::wait);
                            report("command", VideoCommon::LoadingProbe::command);
                            report("blit", VideoCommon::LoadingProbe::blit);
                            report("writeback", VideoCommon::LoadingProbe::writeback);
                            report("enqueue", VideoCommon::LoadingProbe::enqueue);
                            LOG_CRITICAL(HW_GPU, "Diagnostic enqueue registry_owned={}",
                                VideoCommon::LoadingProbe::enqueue_registry_owned.load());
                            LOG_CRITICAL(HW_GPU, "Diagnostic blit source={:#x} destination={:#x} lookup_loops={} rebind_loops={}",
                                VideoCommon::LoadingProbe::blit_src.load(), VideoCommon::LoadingProbe::blit_dst.load(),
                                VideoCommon::LoadingProbe::blit_lookup_loops.load(), VideoCommon::LoadingProbe::blit_rebind_loops.load());
                            LOG_CRITICAL(HW_GPU, "Diagnostic command address={:#x} word={} raw={:#x} channel={} subchannel={} remaining={} value={:#x}",
                                VideoCommon::LoadingProbe::command_address.load(),
                                VideoCommon::LoadingProbe::command_word.load(),
                                VideoCommon::LoadingProbe::command_raw.load(),
                                VideoCommon::LoadingProbe::command_channel.load(),
                                VideoCommon::LoadingProbe::command_subchannel.load(),
                                VideoCommon::LoadingProbe::command_remaining.load(),
                                VideoCommon::LoadingProbe::command_value.load());
                            auto& syncpoints = system.Host1x().GetSyncpointManager();
                            for (unsigned slot = 0; slot < VideoCommon::LoadingProbe::guest_waits.size(); ++slot) {
                                auto& probe = VideoCommon::LoadingProbe::guest_waits[slot];
                                if (!probe.requests.load()) continue;
                                const auto point = probe.point.load();
                                LOG_CRITICAL(Service, "Diagnostic sync slot={} session={:#x} point={} target={:#x} current={:#x} pending={} requests={}",
                                    slot, probe.session.load(), point, probe.target.load(),
                                    point < 192 ? syncpoints.GetGuestSyncpointValue(point) : 0U,
                                    probe.pending.load(), probe.requests.load());
                            }
                            const auto sync_ro = VideoCommon::LoadingProbe::sync_ro.load();
                            const auto sync_rw = VideoCommon::LoadingProbe::sync_rw.load();
                            LOG_CRITICAL(Service, "Diagnostic sync shared ro={:#x} rw={:#x} count={} polls={} acks={}",
                                sync_ro, sync_rw, VideoCommon::LoadingProbe::sync_count.load(),
                                VideoCommon::LoadingProbe::sync_polls.load(), VideoCommon::LoadingProbe::sync_acks.load());
                            auto& diagnostic_memory = system.ApplicationMemory();
                            for (unsigned point = 0; point < 192; ++point) {
                                const auto current = syncpoints.GetGuestSyncpointValue(point);
                                if (!current) continue;
                                const auto mirror = sync_ro && diagnostic_memory.IsValidVirtualAddressRange(sync_ro + 0x40 + point * 8, 8)
                                    ? diagnostic_memory.Read64(sync_ro + 0x40 + point * 8) : 0ULL;
                                LOG_CRITICAL(Service, "Diagnostic sync counter={} current={:#x} mirror={:#x}", point, current, mirror);
                            }
                            if (diagnostic_sample == 4 || diagnostic_sample == 7) {
                                if (auto* process = system.ApplicationProcess())
                                    Eden::CrashSite::DumpThreads("Diagnostic loading snapshot", *process);
                            }
                        }
#endif
                        if (auto error = Eden::TakeGpuFailure()) {
                            std::lock_guard lock(completion->mutex);
                            completion->failure = std::move(error);
                            completion->wake.notify_one();
                            break;
                        }
                        if (auto fault = Eden::TakeGuestFault(); !fault.empty()) {
                            bool start_failed = false;
#ifdef PS5_NATIVE
                            // Before the first picture, a fault the session would not restart the
                            // game for (below) is a start that failed: the loading screen says so.
                            const bool restart = std::chrono::steady_clock::now() - session_start < std::chrono::seconds(60) &&
                                                 guest_fault_retries < 4;
                            start_failed = !restart && boot_monitor.Active() &&
                                           Eden::BootWatch::Fail(Eden::BootWatch::Kind::crashed, 0, fault);
#endif
                            if (!start_failed) {
                                std::lock_guard lock(completion->mutex);
                                (void)Eden::MemorySize::RanOut(completion->out_of_memory);
                                completion->guest_fault = std::move(fault);
                                completion->wake.notify_one();
                                break;
                            }
                        }
                        pad->HoldFromGame(Eden::pad_ask.IsOpen() || Eden::player_ask.IsOpen() || prepare.IsOpen());
#ifdef EDEN_DEV_PROFILE
                        if (!timed_replay) {
#endif
#if defined(EDEN_DEV_ROM_ID) || defined(MKW_DIAGNOSTIC_INPUT)
                        if (!development_input.active) { UpdateGrips(system, *pad); pad->Poll(); }
#else
                        UpdateGrips(system, *pad);
                        pad->Poll();
#endif
#if defined(EDEN_DEV_ROM_ID) || defined(MKW_DIAGNOSTIC_INPUT)
                        const auto command_now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        if (++command_poll >= 25) {
                            command_poll = 0;
                            std::ifstream command(Eden::AppFile("compat-input.txt"));
                            Eden::DevelopmentInput read;
                            if (read.Read(command, command_now)) {
                                std::printf("EDEN_DEV_INPUT sequence=%llu buttons=%x player=%u",
                                    static_cast<unsigned long long>(read.sequence), read.buttons, read.player + 1);
                                if (read.motion_keys != 0 || read.mouse_keys != 0)
                                    std::printf(" motion=%zu mouse=%zu ms=%llu", read.motion_keys, read.mouse_keys,
                                                static_cast<unsigned long long>(read.until - read.start));
                                std::printf("\n");
                                auto& to = read.player == 0 ? development_input : development_players[read.player];
                                if (to.active && to.motion_keys != 0) {
                                    to.until = command_now; // a gesture cut short: still, not turning on
                                    if (const auto sample = to.Sample(command_now)) pad->Consume(read.player, {&*sample, 1});
                                }
                                if (to.motion_keys != 0 || read.motion_keys != 0) pad->RestartMotionClock(read.player);
                                read.EnterFrom(to.EndPose());
                                to = read;
                            }
                        }
                        for (std::size_t p = 0; p < development_players.size(); ++p) {
                            auto& from = p == 0 ? development_input : development_players[p];
                            if (const auto step = from.TakeMouse(command_now)) Eden::InputRecording::MoveMouse(p, step->hands, step->surface, step->dx, step->dy);
                            if (const auto sample = from.Sample(command_now)) {
                                pad->Consume(p, {&*sample, 1});
                                if (!from.active && from.motion_keys != 0) pad->RestartMotionClock(p);
                            }
                        }
                        // The guest's Minus going down and up, with how long the state before it
                        // lasted: the touchpad's tap and long press (headless/pad.cpp) on real timing.
                        {
                            static bool minus_down = false;
                            static auto minus_since = std::chrono::steady_clock::now();
                            const bool down = pad->Engine().GetButton({}, static_cast<int>(
                                InputCommon::VirtualGamepad::VirtualButton::ButtonMinus));
                            if (down != minus_down) {
                                const auto changed = std::chrono::steady_clock::now();
                                std::printf("EDEN_DEV_MINUS state=%d after_ms=%lld\n", down,
                                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        changed - minus_since).count()));
                                minus_down = down;
                                minus_since = changed;
                            }
                        }
#endif
#ifdef EDEN_DEV_PROFILE
                        } else {
                        using Button = InputCommon::VirtualGamepad::VirtualButton;
                        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - replay_start).count();
                        // Development replay: enter Single Player/Grand Prix using defaults.
                        pad->Engine().SetButtonState(0, Button::TriggerL, seconds == 45);
                        pad->Engine().SetButtonState(0, Button::TriggerR, seconds == 45);
                        pad->Engine().SetButtonState(0, Button::ButtonA,
                            (seconds >= 50 && seconds < 200 && seconds % 5 == 0) || seconds >= 200);
                        }
#endif
                        if (const unsigned changed = pad->TakeConnectionChanges()) {
                            // A controller that came or went connects or disconnects its player.
                            const unsigned connected = pad->ConnectedPlayers();
                            for (std::size_t index = 1; index < Eden::Pad::kMaxPlayers; ++index) {
                                if (!(changed & (1u << index))) continue;
                                const bool present = (connected & (1u << index)) != 0;
                                Settings::values.players.GetValue()[index].connected = present;
                                auto* controller = system.HIDCore().GetEmulatedControllerByIndex(index);
                                // With the handheld chosen, the game has one player.
                                const auto chosen = Eden::ChosenStyle(Eden::session_controller.load());
                                if (system.HIDCore().FollowsStyles()) {
                                    system.HIDCore().SetPlayerPresent(index, present);
                                    LOG_INFO(Input, "EDEN_PLAYER player={} connected={}", index + 1, present);
                                    continue;
                                }
                                if (present && chosen == Core::HID::NpadStyleIndex::Handheld) continue;
                                if (present) {
                                    controller->SetNpadStyleIndex(chosen.value_or(Core::HID::NpadStyleIndex::Fullkey));
                                    controller->Connect();
                                } else {
                                    controller->Disconnect();
                                }
                                LOG_INFO(Input, "EDEN_PLAYER player={} connected={}", index + 1, present);
                            }
                        }
#ifdef EDEN_PS5_OPENGL
                        if (pad->TakeHudToggle()) Eden::ToggleHud();
#else
                        (void)pad->TakeHudToggle();
#endif
                        bool room_lost = false;
#ifdef PS5_NATIVE
                        room_lost = rooms.GameConnectionLost();
#endif
                        if (pad->TakeReturnToMenu() || room_lost) {
                            // From here the player is waiting to leave (stop_limit.h).
                            Eden::StopLimit::Begin();
                            std::lock_guard lock(completion->mutex);
                            completion->return_to_menu = true;
                            completion->room_lost = room_lost;
                            completion->wake.notify_one();
                            break;
                        }
                        {
                            // A game that waits for more controllers (controller_applet.h), or for a
                            // player to say who they are (player_window.h).
                            const unsigned buttons = pad->Buttons();
                            bool users = pad->TakeUsers();
#ifdef PS5_NATIVE
                            users = users && !boot_monitor.Active(); // not over the loading screen
#endif
                            Eden::PlayerAsk::Request look;
                            look.running = true;
                            if (users && game && !prepare.IsOpen() && Eden::PlayerAsk::Enabled() && !Eden::pad_ask.IsOpen())
                                (void)Eden::player_ask.Open(std::move(look), [completion](std::optional<Common::UUID> id) {
                                    if (!id || !id->IsValid()) return;
                                    // Another user: their save data opens with the game, so it starts again as them.
                                    Eden::Report("players", "The game starts again for another user");
                                    Eden::StopLimit::Begin();
                                    std::lock_guard lock(completion->mutex);
                                    completion->play_as = Eden::KeyOf(*id);
                                    completion->boot_left = completion->boot_restart = true;
                                    completion->return_to_menu = true;
                                    completion->wake.notify_one();
                                });
                            Eden::player_ask.Step(buttons | pad->StickArrows());
                            Eden::pad_ask.Step(std::popcount(pad->ConnectedPlayers() | 1u),
                                               (buttons & ps5::pad::kButtonCross) != 0,
                                               (buttons & ps5::pad::kButtonCircle) != 0);
#ifdef PS5_NATIVE
                            prepare.Step(game && !boot_monitor.Active() && !Eden::pad_ask.IsOpen() && !Eden::player_ask.IsOpen(),
                                         (buttons & ps5::pad::kButtonCircle) != 0);
#endif
                        }
#ifdef PS5_NATIVE
                        if (boot_monitor.Active() && !((Eden::pad_ask.IsOpen() || Eden::player_ask.IsOpen()) && boot_monitor.Hold())) {
                            const unsigned buttons = pad->Buttons();
                            if (auto leave = boot_monitor.Step((buttons & ps5::pad::kButtonCross) != 0,
                                                               (buttons & ps5::pad::kButtonCircle) != 0,
                                                               (buttons & ps5::pad::kButtonTriangle) != 0,
                                                               (buttons & ps5::pad::kButtonSquare) != 0)) {
                                std::lock_guard lock(completion->mutex);
                                if (leave->game_exited) {
                                    completion->exited = true;  // held back while the game started
                                } else {
                                    // The stop path arms the stop limit (stop_limit.h) at once.
                                    completion->return_to_menu = true;
                                    completion->boot_failure = std::move(leave->message);
                                    completion->boot_left = true;
                                    completion->boot_to = leave->to;
                                    completion->boot_restart = leave->restart;
                                }
                                completion->wake.notify_one();
                                break;
                            }
                        }
#endif
                        std::this_thread::sleep_for(std::chrono::milliseconds(4));
                    }
                });
                {
                    std::unique_lock lock(completion->mutex);
                    constexpr unsigned stop_delays_ms[] = {0, 1, 10, 100, 1000, 30000};
                    const auto wait_ms = shutdown_sweep ? stop_delays_ms[cycle] :
                        1000u * (cpu_pressure ? 180u : game ? 600u : devices ? 20u : 5u);
                    if (shutdown_sweep) LOG_INFO(Frontend, "EDEN_SHUTDOWN_DELAY_MS {}", wait_ms);
                    const auto completed = [&] {
                        return completion->failure || completion->exited || completion->captured ||
                            completion->return_to_menu || !completion->guest_fault.empty();
                    };
#ifdef EDEN_DEV_PROFILE
                    // The 30-second segments a development session samples before it only waits.
                    // On Vulkan a picture can be asked for (capture-once.txt) for as long as the
                    // game runs.
#ifdef EDEN_DEV_VULKAN
                    [[maybe_unused]] constexpr unsigned segments = ~0u;
#else
                    [[maybe_unused]] constexpr unsigned segments = 12;
#endif
#endif
#ifdef PS5_NATIVE
                    if (game) {
#ifdef EDEN_DEV_PROFILE
                        for (unsigned segment = 0; segment < segments; ++segment) {
                            bool finished = false;
                            for (unsigned poll = 0; poll < 600; ++poll) {
                                if (completion->wake.wait_for(lock, std::chrono::milliseconds(50), completed)) {
                                    finished = true;
                                    break;
                                }
                                // The runner's crash request, to test the crash report in a game.
                                if (poll % 20 == 0) {
                                    lock.unlock();
                                    Eden::Crash::DevelopmentRequest(Eden::AppFile("crash-app.txt"));
                                    lock.lock();
                                }
#ifndef EDEN_DEV_VULKAN
                                if (segment >= 5) {
                                    lock.unlock();
                                    Eden::Performance::PollGpuPc();
                                    lock.lock();
                                }
#else
                                // Cover the heavy phase (wall ~90-180 s) when requested.
                                if (pc_sample_run && segment >= 3) {
                                    lock.unlock();
                                    Eden::Performance::PollGpuPc();
                                    lock.lock();
                                }
#endif
                            }
                            if (finished) break;
                            if (segment == segments - 1) {
                                completion->wake.wait(lock, completed);
                                break;
                            }
                            lock.unlock();
#ifndef EDEN_DEV_VULKAN
                            Eden::Performance::Snapshot();
                            window.CaptureNextFrame(system.GPU().Renderer(), [] {});
#else
                            std::error_code capture_error;
                            if ((segment >= 4 || Eden::Performance::capture_early) &&
                                std::filesystem::remove(Eden::AppFile("capture-once.txt"), capture_error))
                                window.CaptureNextFrame(system.GPU().Renderer(), [] {});
#endif
                            lock.lock();
                        }
#elif defined(EDEN_DEV_ROM_ID)
                        // Library and forwarded launches are ordinary gameplay, even
                        // in a build that also supports automatic compatibility probes.
                        if (!compatibility_probe) {
                            completion->wake.wait(lock, completed);
                        } else {
                        // Only automatic development-title probes stop after ten minutes.
                        constexpr unsigned observation_samples = 120;
                        for (unsigned sample = 0; sample < observation_samples; ++sample) {
                            if (completion->wake.wait_for(lock, std::chrono::seconds(5), completed)) break;
                            if (sample == observation_samples - 1) {
                                completion->return_to_menu = true;
                                break;
                            }
                            lock.unlock();
#ifdef EDEN_DEV_VULKAN
                            std::error_code capture_error;
                            const bool capture_requested = performance_run &&
                                (sample >= 11 || std::getenv("EDEN_DEV_CAPTURE_EARLY")) &&
                                std::filesystem::remove(Eden::AppFile("capture-once.txt"), capture_error);
                            if (!performance_run || capture_requested)
#endif
                            window.CaptureNextFrame(system.GPU().Renderer(), [] {});
                            lock.lock();
                        }
                        }
#else
                        completion->wake.wait(lock, completed);
#endif
                    } else
#endif
                    completion->wake.wait_for(lock, std::chrono::milliseconds(wait_ms), completed);
                    const bool guest_exited = completion->exited;
                    return_to_menu = completion->return_to_menu;
#ifdef PS5_NATIVE
                    if (completion->room_lost)
                        launch_error = "The room connection was lost. Rejoin from Multiplayer before launching again.";
#endif
                    session_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - session_start).count();
                    if (!guest_exited && !game) {
                        std::fputs("Guest exit timed out\n", stderr);
                        return 1;
                    }
                    const char* const why = !completion->boot_failure.empty() ? "boot_failure" :
                        return_to_menu ? "shortcut_return_to_menu" :
                        guest_exited ? "guest_exit_callback" : !completion->guest_fault.empty() ? "guest_fault" :
                        completion->captured ? "game_capture_shutdown" : "game_observation_complete";
                    passed(why);
                    // Why the game is being stopped, in the kernel log too: a stop that then takes too long ends
                    // the process (stop_limit.h), and this was in its own logs only.
                    if (game) {
                        std::string cause = "The game is being stopped: ";
                        cause += why;
                        cause += " after " + std::to_string(static_cast<long long>(session_seconds)) + " s";
                        if (completion->failure) cause += "; the session failed";
                        if (!completion->guest_fault.empty()) cause += "; " + completion->guest_fault.substr(0, 400);
                        Eden::Report("shutdown", cause.c_str());
                    }
                }
                // (closing.h) The close begins: its timer, and the closing screen from here until the
                // launcher's first picture (on a failed start's screen at once; over a running game
                // once the GPU threads stop). A Vulkan session's renderer hands the display to a
                // thread of its own on EGL once it is gone (core.cpp).
                Eden::Closing::Begin();
                // What the session measured for the next recommendation of a video preset
                // (video_presets.h): a tiny file write, once.
                Eden::SaveSessionMeasurement();
#ifdef PS5_NATIVE
                // The play time: the rest of the session and the session itself (one small file).
                play_time_saver.request_stop();
                if (play_time_saver.joinable()) play_time_saver.join();
                play_time.End();
#endif
                if (Eden::Closing::active.load()) {
                    Eden::Loading::Set(Eden::Loading::Step::closing);
                    Eden::Closing::renderer_gone.store(backend == Eden::GraphicsBackend::Vulkan ? &Eden::ClosingScreen::Start
                                                                                               : nullptr);
                }
                Eden::pad_ask.Serve(false);  // a game that waits for controllers is stopped as it is
                Eden::player_ask.Serve(false);
#ifdef PS5_NATIVE
                Eden::PlayerScreen::Dismiss();
#endif
                input_worker.request_stop();
                if (input_worker.joinable()) input_worker.join();
                if (pad) pad->HoldFromGame(false);
#ifdef PS5_NATIVE
                boot_monitor.End();  // a game that ends itself from here ends the usual way
#endif
                Eden::Closing::Step("input threads");
                if (pad) {
                    const auto neutral = ps5::pad::neutral_data();
                    pad->Consume({&neutral, 1});
                }
                // A game that ended itself or failed is being stopped too (stop_limit.h).
                Eden::StopLimit::Begin();
                jit_list.Finish();  // while the JITs still exist: their block list is saved
                Eden::Closing::Step("jit list");
#ifdef PS5_NATIVE
                if (fastmem64_saver.joinable()) {
                    fastmem64_saver.request_stop();
                    fastmem64_saver.join();
                }
                if (!fastmem64_sites.empty() && eden_fastmem64_save_sites) {
                    const unsigned long long demotions = eden_fastmem_demotion_count ? eden_fastmem_demotion_count() : 0;
                    if (eden_fastmem_demotion_count && demotions == fastmem64_saved_count.load())
                        std::printf("EDEN_FASTMEM64 sites unchanged since the last save: not saved again\n");
                    else
                        std::printf("EDEN_FASTMEM64 sites_saved=%zu\n",
                                    eden_fastmem64_save_sites(fastmem64_sites.c_str(), fastmem64_code_start,
                                                              fastmem64_code_size, fastmem64_build));
                }
                Eden::Closing::Step("fastmem sites");
#endif
                // Shutdown requests cancellation before suspending cores; Pause can
                // block while a CPU producer is waiting on a full GPU queue.
                // A save being written is let finish first (save_activity.h), 3 s at most.
                for (int waited = 0; waited < 3000 && FileSys::SaveActivity::Busy(system.GetExitLocked()); waited += 20)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                Eden::ReportStep("shutdown", "Stopping the game");
#if defined(EDEN_DEV_PROFILE) || defined(EDEN_DEV_ROM_ID)
                if (dev_stop_hang) {
                    // dev-settings stop_hang=on: a stop that never finishes, to check its limit.
                    Eden::Report("shutdown", "Development: holding the stop to check its limit");
                    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
                }
#endif
                Eden::Shots::Stop(); Eden::InputRecording::End();
#ifdef PS5_NATIVE
                Eden::Popup::Stop();
                Eden::Achievements::StopMemory();
#endif
                system.ShutdownMainProcess();
                Eden::Closing::Step("guest memory released");
#ifdef PS5_NATIVE
                Eden::Achievements::End();  // the save as the game left it, and what is known is written
                Eden::Closing::Step("achievements");
#endif
#if defined(PS5_NATIVE) || defined(__linux__)
                // The launcher beats no heartbeat: no hang report until the next game runs.
                Eden::HangStacks::Pause();
#endif
                Eden::Report("shutdown", "Game stopped; releasing renderer");
#ifndef PS5_NATIVE
                if (devices) {
                    Eden::Mock::CheckGuestCycle();
                    LOG_INFO(Frontend, "EDEN_GUEST_AUDIO_OUTPUT_PASS");
                    LOG_INFO(Frontend, "EDEN_GUEST_RENDERER_PCM_PASS");
                }
#endif
                if (system.IsPoweredOn()) return 1;
                passed("core_shutdown");
                if (completion->failure) {
                    try { std::rethrow_exception(completion->failure); }
                    catch (const std::exception& error) {
                        // Out of graphics memory: seen with the resolution above 1x in a game that
                        // runs at 1x. The launcher shows this sentence in the player's language
                        // (eglantineps5/eden_services.cpp, kLaunchErrors). The driver's own words go
                        // to the log; the player gets what to do.
                        const std::string what = error.what();
                        Eden::Report("rendering failed", what.c_str());
                        const bool no_memory = what.find("OUT_OF_DEVICE_MEMORY") != std::string::npos ||
                                               what.find("OUT_OF_HOST_MEMORY") != std::string::npos;
                        Eden::GameReports::Failed(no_memory ? "memory" : "graphics");
                        if (no_memory)
                            throw std::runtime_error("There was not enough graphics memory. Lower the resolution in "
                                                     "Settings, Video, then start the game again.");
                        throw std::runtime_error("The game's graphics stopped. Try the other renderer in Settings, "
                                                 "Video, then start the game again.");
                    }
                }
                if (!completion->guest_fault.empty()) {
#ifdef PS5_NATIVE
                    // A game can run its save-load completion before its own callback exists
                    // (a boot race between two guest threads); a fresh boot normally passes. Retry early faults, report others.
                    // Four retries: two faults in a row were seen with slower GPU synchronization
                    // (RADV_DEBUG=syncshaders), so the per-boot rate can exceed the usual ~1 in 5.
                    // One that ran out of memory first starts again with more, on Auto (memory_size.h).
                    if (game && !completion->out_of_memory.empty() &&
                        Eden::MemorySize::Grow(completion->out_of_memory + ", then the game stopped: " +
                                               completion->guest_fault)) {
                        relaunch_game = selected_game;
                        return_to_menu = true;
                    } else if (game && session_seconds < 60 && guest_fault_retries < 4) {
                        ++guest_fault_retries;
                        relaunch_game = selected_game;
                        return_to_menu = true;
                        LOG_WARNING(Frontend, "EDEN_GUEST_FAULT_RETRY {} after {:.1f} s: {}", guest_fault_retries,
                                    session_seconds, completion->guest_fault);
                        Eden::Report("guest fault", ("Restarting the game: " + completion->guest_fault).c_str());
                    } else
#endif
                    {
                        Eden::Report("game stopped", completion->guest_fault.c_str());
                        Eden::GameReports::Failed(completion->out_of_memory.empty() ? "game" : "memory");
                        throw std::runtime_error("The game stopped unexpectedly. Start it again from the library.");
                    }
                }
#ifdef PS5_NATIVE
                // A game that closed itself just after it was refused memory: the same, on Auto.
                if (game && completion->exited && completion->guest_fault.empty() && !completion->boot_left &&
                    !completion->out_of_memory.empty() &&
                    Eden::MemorySize::Grow(completion->out_of_memory + ", then the game closed itself")) {
                    relaunch_game = selected_game;
                    return_to_menu = true;
                }
                if (completion->boot_left) {
                    if (!completion->boot_failure.empty()) Eden::GameReports::Failed("game");
                    // The player left a start that failed or stalled for where the loading screen
                    // named (boot_monitor.h): the launcher's Library or Home page, with a failure's
                    // words as its notice, or the PS5's home screen: EglantinePS5 closes (at the
                    // loop's top), the words stay in the log.
                    if (completion->boot_restart) {
                        // Square: the same game again, the way a guest fault's restart starts it
                        // (the loop's top): same file, and the origin and forwarded arguments stay.
                        relaunch_game = selected_game;
                        guest_fault_retries = 0;
                        // (Only now: until here the play time and the achievements were the other user's.)
                        for (const auto& profile : Eden::Profiles::Read())
                            if (profile.Key() == completion->play_as)
                                (void)Eden::Profiles::Choose(profile, Eden::SettleAppUser().id);
                        return_to_menu = true;
                    } else if (completion->boot_to == Eden::BootWatch::Place::ps5_home) {
                        close_app = true;
                        return_to_menu = true;
                    } else {
                        if (completion->boot_to == Eden::BootWatch::Place::library) EglantinePS5OpenLibraryNext();
                        if (!completion->boot_failure.empty()) throw std::runtime_error(completion->boot_failure);
                    }
                }
#endif
#ifdef EDEN_PS5_OPENGL
                if (graphics_error) std::rethrow_exception(graphics_error);
#ifndef PS5_NATIVE
                if (game) {
                    bool captured = false;
                    try {
                        captured = game_capture.wait_for(std::chrono::seconds(2)) ==
                            std::future_status::ready && game_capture.get();
                    } catch (const std::future_error& error) {
                        if (error.code() != std::make_error_code(std::future_errc::broken_promise)) throw;
                    }
                    if (!captured) throw std::runtime_error("No completed game frame capture");
                }
#endif
#endif
                if (game) LOG_INFO(Frontend, "EDEN_GAME_SESSION_END {}", cycle + 1);
            }
        }
        passed("core_destroyed");
        Eden::Closing::Step("core and window destroyed");
        // An OpenGL session's window let the display go only now (a Vulkan one's renderer did in
        // the core's stop: the thread runs already, Start does nothing then).
        Eden::ClosingScreen::Start();
        if (devices && pad) {
            pad.reset();
            LOG_INFO(Frontend, "EDEN_DEVICE_FRONTEND_PASS");
        }
#ifdef PS5_NATIVE
        if (return_to_menu) continue;
#endif
        passed("HEADLESS_COMPLETE");
#ifdef EDEN_DEV_PROFILE
        // Keep the sandbox mounted long enough to collect final driver counters.
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(20));
#endif
        return 0;
#ifdef PS5_NATIVE
        } catch (const std::exception& error) {
            launch_error = error.what();
            Eden::Report("session failed", error.what());
            // A close that ends in the launcher's notice (a failed start left with Cross): the
            // session's window is gone by now (closing.h; nothing without a close under way).
            Eden::Closing::Step("core and window destroyed");
            Eden::ClosingScreen::Start();
            Eden::LogFlusher::FlushNow();
        }
        }
#endif
    } catch (const std::exception& error) {
        std::fflush(stdout);
        Eden::Report("fatal startup failure", error.what());
        return 1;
    }
}
