// SPDX-License-Identifier: GPL-3.0-or-later
// The achievements of a game session, for main.cpp: what they need of the core, put together.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

#include "achievements.h"
#include "places.h"
#include "sharing_queue.h"
#include "../cheats.h"
#include "../play_time.h"
#include "../profiles.h"
#include "common/fs/path_util.h"
#include "common/thread.h"
#include "core/achievement_hooks.h"
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/savedata_factory.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/kernel/k_process.h"
#include "core/loader/loader.h"
#include "core/memory.h"

// (src/guest_memory_service.inc; absent where that service is)
extern "C" int eden_guest_memory_awake(const void* host, std::size_t bytes) noexcept __attribute__((weak));

namespace Eden::Achievements {

// Whether the game about to start has mods on (set where they are chosen).
inline bool& GameModified() {
    static bool modified = false;
    return modified;
}

// The game is loaded and its code does not run yet.
inline void BeginGame(Core::System& system, std::uint64_t title, const char* app_version, bool share) {
    if (!Enabled() || title == 0) return;
    Start start;
    start.places = AppPlaces();
    start.places.screenshots = Common::FS::GetEdenPathString(Common::FS::EdenPath::ScreenshotsDir);
    start.title = title;
    start.save_root = Common::FS::GetEdenPathString(Common::FS::EdenPath::NANDDir) + "/user/save";
    start.save_suffix = FileSys::SaveDataFactory::TitleSaveSuffix(title);
    start.app_version = app_version;
    start.modified = GameModified();
    // EDEN_ACHIEVEMENT_SHARE=0: the test runs, which are nobody's play, are not counted.
    const char* const counted = std::getenv("EDEN_ACHIEVEMENT_SHARE");
    start.share = share && Sharing::kCanSend && !Sharing::kServer.empty() && (counted == nullptr || counted[0] != '0');
    start.cheats_on = &Eden::Cheats::AnyOn; // (its list was loaded with the game's program)
    for (const auto byte : system.GetApplicationProcessBuildID()) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02X", static_cast<unsigned>(byte));
        start.build_id += hex;
    }
    const auto base = title & ~0xFFFull;
    if (const auto version = FileSys::PatchManager(base, system.GetFileSystemController(), system.GetContentProvider()).GetGameVersion())
        start.game_version = std::to_string(*version);
    const auto who = Profiles::Resolve();
    if (who.profiles.empty()) return;
    start.user = who.profiles[static_cast<std::size_t>(who.current)].Key();
    // The profile's own play time (play_time.h).
    const auto played = PlayTime::Load(PlayTime::FilesOf(ConfigDir(), Settings::OwnProfile(SettingsFile())).times);
    if (const auto* entry = PlayTime::Find(played, title)) {
        start.played_seconds = entry->seconds;
        start.played_sessions = entry->sessions;
    }
    // What the memory rules read (as core/memory/cheat_engine.cpp has it). Plain loads through the page table: no
    // renderer's copy is asked for and nothing is written. An address that is not mapped is an ordinary thing here.
    if (Kernel::KProcess* const process = system.ApplicationProcess()) {
        const auto& page_table = process->GetPageTable();
        start.memory.main = GetInteger(Core::FindMainModuleEntrypoint(process));
        start.memory.heap = GetInteger(page_table.GetHeapRegionStart());
        start.memory.alias = GetInteger(page_table.GetAliasRegionStart());
        start.memory.read = [memory = &process->GetMemory()](std::uint64_t address, void* to, std::size_t bytes, bool wake) {
            for (std::size_t done = 0; done < bytes;) {
                const std::uint64_t at = address + done;
                const std::size_t part = std::min<std::size_t>(bytes - done, 0x1000 - (at & 0xFFF));
                const u8* const host = memory->GetPointerSilent(at);
                if (!host) return MemoryRead::none;
                if (!wake && eden_guest_memory_awake && eden_guest_memory_awake(host, part) == 0) return MemoryRead::asleep;
                std::memcpy(static_cast<u8*>(to) + done, host, part);
                done += part;
            }
            return MemoryRead::ok;
        };
    }
    // (The folders are found at the first file asked for: only the few encrypted saves ask.)
    auto romfs = std::make_shared<std::optional<FileSys::VirtualDir>>();
    start.game_file = [&system, base, romfs](const std::string& path, GameFile& out) {
        FileSys::VirtualFile file;
        if (path == "exefs:main") {
            const auto program = system.GetContentProvider().GetEntry(base, FileSys::ContentRecordType::Program);
            const auto exefs = program ? program->GetExeFS() : nullptr;
            if (exefs)
                if (const auto patched = FileSys::PatchManager(base, system.GetFileSystemController(), system.GetContentProvider()).PatchExeFS(exefs))
                    file = patched->GetFile("main");
        } else {
            if (!romfs->has_value()) {
                FileSys::VirtualFile image;
                (void)system.GetAppLoader().ReadRomFS(image);
                *romfs = image ? FileSys::ExtractRomFS(image) : nullptr;
            }
            if (**romfs) file = (**romfs)->GetFileRelative(path);
        }
        if (!file) return false;
        out.size = file->GetSize();
        out.read = [file](std::uint64_t offset, void* to, std::size_t bytes) {
            return file->Read(static_cast<u8*>(to), bytes, offset) == bytes;
        };
        return true;
    };
    start.on_thread = [] {
        Common::SetCurrentThreadName("Achievements");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        Common::SetCurrentThreadToBackgroundWork();
    };
    Core::AchievementHooks::save_committed.store(&SaveCommitted, std::memory_order_release);
    Core::AchievementHooks::play_report.store(&Report, std::memory_order_release);
    Begin(std::move(start));
}

} // namespace Eden::Achievements
