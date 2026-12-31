// SPDX-License-Identifier: GPL-3.0-or-later
// The running game, for the reports on how well games run (game_reports_session.h): what main.cpp says of it as it starts, stops
// or fails. Two small files are written at a start, nothing while the game runs.
#pragma once
#include <algorithm>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

#include "assets_dir.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "eglantineps5/version.h"
#include "game_reports_session.h"
#include "game_reports_settings.h"
#include "hang_stacks.h"
#include "mods.h"
#include "storage_paths.h"

namespace Eden::GameReports {

// Whether anything is noted: only a build that can send it does.
inline bool On() {
#ifdef PS5_NATIVE
    return Achievements::Sharing::kCanSend && !kServer.empty() && FilesystemAccess();
#else
    return false;
#endif
}
inline std::int64_t Now() { return static_cast<std::int64_t>(std::time(nullptr)); }

// The names of the mods that are on. One that is nothing but a list of cheats counts when a cheat of it does.
inline std::vector<std::string> ModsOn(const std::vector<Mods::Mod>& all, const std::vector<std::string>& off, const std::vector<std::string>& cheats_on) {
    std::vector<std::string> on;
    for (const Mods::Mod& mod : all) {
        if (std::find(off.begin(), off.end(), mod.name) != off.end()) continue;
        if (mod.kinds == Mods::kCheats && !mod.cheats.empty() &&
            std::none_of(mod.cheats.begin(), mod.cheats.end(), [&](const auto& cheat) { return std::find(cheats_on.begin(), cheats_on.end(), cheat.id) != cheats_on.end(); }))
            continue;
        on.push_back(mod.name);
    }
    return on;
}

// How it is set up: known before it is loaded (main.cpp, frame_gen).
inline void TakeSettings(Facts& of, std::uint64_t title) {
    of.frames = ::Settings::values.frame_gen.GetValue() ? 1 : 0;
    of.target = of.frames ? static_cast<int>(::Settings::values.frame_gen_target_rate.GetValue()) : 0;
    of.settings = ChangedSettings(title);
}

// A game is about to be loaded: a crash from here on is its. Its name and version are known once it is loaded (Running).
inline void Starting(std::uint64_t title, std::vector<std::string> mods) {
    if (!On()) return;
    Session session{{TitleOf(title), {}, {}, kAppVersion, std::move(mods)}, Now()};
    TakeSettings(session.of, title);
    NoteSession(Folder(), session);
}

// While this exists the game runs: made once it is loaded and which mods fit its update is settled.
class Running {
public:
    Running(Core::System& system, std::uint64_t title) : on_(title != 0 && On()) {
        if (!on_) return;
        Session session{{TitleOf(title), {}, {}, kAppVersion, {}}, Now()};
        const FileSys::PatchManager patches{system.GetApplicationProcessProgramID(), system.GetFileSystemController(), system.GetContentProvider()};
        if (const auto update = patches.GetControlMetadata(); update.first != nullptr) {
            Take(session, *update.first);
        } else if (FileSys::NACP own; system.GetAppLoader().ReadControlData(own) == Loader::ResultStatus::Success) {
            Take(session, own);
        }
        const auto& off = ::Settings::values.disabled_addons[title];
        session.of.mods = ModsOn(Mods::List(AssetsPath("mods"), title), off, LoadChosenCheats(title));
        TakeSettings(session.of, title);
        NoteSession(Folder(), session);
        HangStacks::OnHang().store([](bool hangs) { NoteHang(Folder(), hangs, Now() - static_cast<std::int64_t>(HangStacks::kHangSeconds)); },
                                   std::memory_order_release);
    }
    ~Running() {
        if (on_) Left(Folder(), Now());
    }
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;

private:
    // Its names are in the order of FileSys::Language: American English first.
    static void Take(Session& session, const FileSys::NACP& control) {
        session.of.version = control.GetVersionString();
        for (const auto& entry : control.language_entries)
            if (std::string name = entry.GetApplicationName(); UsableName(name)) {
                session.of.name = PlainName(name);
                return;
            }
    }
    bool on_;
};

// The game stopped with an error, and the app goes back to its menu. kind: "game", "graphics" or "memory".
inline void Failed(const char* kind) {
    if (On()) (void)Stopped(Folder(), kind, Now());
}
// What the run before left (crash_report.h, Last::report).
inline void TakeLastRun(const std::string& report) {
    if (On()) (void)TakeCrash(Folder(), report, Now());
}

} // namespace Eden::GameReports
