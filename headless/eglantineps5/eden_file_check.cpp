// SPDX-License-Identifier: GPL-3.0-or-later
// The check of games and mods (file_checker.h), as the launcher has it: what it looks at, and the game that ran when
// the app crashed, from the report of that crash (headless/crash_report.h).
#include "eden_services.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <utility>

#include "../crash_report.h"
#include "../game_file_read.h"
#include "../leftovers.h"
#include "../metadata_bridge.h"
#include "../settings_store.h"
#include "assets_dir.h"

namespace {

constexpr const char* kObjects = "Data/objflow.byaml"; // the table track_objects.h asks for
constexpr std::size_t kMostObjects = 16u << 20;

// The report of a crash the menu tells of; empty: it does not.
std::string ReportOf(const std::string& launch_error) {
    for (const std::string_view notice : {Eden::Crash::kNotice, Eden::Crash::kNoticeWithoutLogs})
        if (launch_error.starts_with(notice)) return launch_error.substr(notice.size());
    if (launch_error != Eden::Crash::kGuestStartCrashed && launch_error != Eden::Crash::kGuestStartCrashedMods) return {};
    // (A start that crashed is told in words: its report is the newest.)
    std::ifstream index(Eden::LogsDir() + "/crash-index.txt");
    std::string newest;
    for (std::string entry; index >> entry;) newest = entry;
    return newest.empty() ? newest : Eden::LogsDir() + "/" + newest + ".txt";
}
// Its line "running: game <file> (<title ID>), ..."; `menu`: no game was, the menu itself crashed.
std::optional<Eden::FileChecker::Crashed> CrashedGame(const std::string& report, bool* menu) {
    constexpr std::string_view kGame = "running: game ", kMenu = "running: launcher";
    std::ifstream in(report);
    for (std::string line; std::getline(in, line);) {
        if (line.starts_with(kMenu)) *menu = true;
        if (!line.starts_with(kGame)) continue;
        for (std::size_t at = line.find(" ("); at != std::string::npos; at = line.find(" (", at + 1)) {
            const std::string id = line.substr(at + 2, 16);
            if (id.size() != 16 || id.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos || line.compare(at + 18, 1, ")") != 0) continue;
            return Eden::FileChecker::Crashed{line.substr(kGame.size(), at - kGame.size()), std::strtoull(id.c_str(), nullptr, 16)};
        }
    }
    return std::nullopt;
}

} // namespace

// The game's own file first, then those with its updates; the folder game's code file stands for the folder.
std::vector<std::string> EdenServices::CheckedFiles(std::uint64_t title_id) {
    std::string file;
    {
        const std::lock_guard state(state_lock_);
        if (const auto title = contents_.find(title_id); title != contents_.end()) file = title->second.primary;
    }
    if (file.empty()) return {};
    std::vector<std::string> files{game_path(file)};
    (void)eden_game_addon_files(title_id, Eden::AssetsPath("updates").c_str(), Eden::AssetsPath("keys").c_str(),
                                [](void* user, const char* found) { static_cast<std::vector<std::string>*>(user)->emplace_back(found); }, &files);
    return files;
}

void EdenServices::StartFileCheck(std::function<Eden::Mods::Index()> all_mods) {
    if (!Eden::FilesystemAccess()) return;
    static const auto told = std::make_shared<std::set<std::string>>();
    static std::string looked_into; // the report of the crash that was given to a check already
    Eden::FileChecker::Setup setup;
    setup.roms = Eden::AssetsPath("roms");
    setup.updates = Eden::AssetsPath("updates");
    setup.mods = Eden::AssetsPath("mods");
    setup.kept = Eden::ConfigFile("file-check.txt");
    setup.used_mods = [all_mods](std::uint64_t title_id) {
        std::vector<Eden::Mods::Mod> mods;
        if (!Eden::LoadModsEnabled(title_id)) return mods;
        const std::vector<std::string> off = Eden::LoadDisabledMods(title_id);
        for (Eden::Mods::Mod& mod : Eden::Mods::List(all_mods(), title_id, Eden::Mods::Assigned()))
            if (std::find(off.begin(), off.end(), mod.name) == off.end()) mods.push_back(std::move(mod));
        return mods;
    };
    setup.all_mods = std::move(all_mods);
    setup.game_name = [this](std::uint64_t title_id) {
        const std::lock_guard state(state_lock_);
        const auto title = contents_.find(title_id);
        return title == contents_.end() ? std::string{} : title->second.name;
    };
    setup.game_files = [this](const Eden::FileChecker::Crashed& crashed) { return CheckedFiles(crashed.title); };
    setup.table = [this](std::uint64_t title_id, const std::function<bool()>& stop) -> std::optional<Eden::Byaml::Bytes> {
        const std::vector<std::string> files = CheckedFiles(title_id);
        constexpr std::string_view kFolderGame = "/exefs/main";
        if (files.empty() || stop()) return std::nullopt;
        if (!files.front().ends_with(kFolderGame)) return Eden::ReadGameFile(files, title_id, Eden::AssetsPath("keys"), kObjects, kMostObjects, stop);
        std::ifstream in(files.front().substr(0, files.front().size() - kFolderGame.size()) + "/romfs/" + kObjects, std::ios::binary);
        Eden::Byaml::Bytes bytes{std::istreambuf_iterator<char>(in), {}};
        return bytes.empty() ? std::nullopt : std::optional(std::move(bytes));
    };
    setup.busy = [this] { return jobs_ && jobs_->Open(); };
    setup.files = [this] { return space_ ? space_->FilesNow() : std::unique_lock<std::mutex>{}; };
    setup.changed = [this, scan = setup.all_mods] {
        (void)scan();
        if (space_) space_->Forget();
    };
    setup.before = [] { Eden::Leftovers::Wait(); };
    setup.told = told;
    setup.automatic = Eden::LoadCheckFiles();
    bool menu = false;
    if (const std::string report = ReportOf(launch_error_); !report.empty() && report != looked_into) {
        looked_into = report;
        setup.crashed = CrashedGame(report, &menu);
    }
    // (The menu itself crashed: this start does without, in case it was this.)
    if (menu) held_check_ = true;
    checker_ = std::make_unique<Eden::FileChecker>(std::move(setup));
}

unsigned EdenServices::file_check_revision() { return checker_ ? checker_->Revision() : 0; }
pe::ui::FileCheck EdenServices::file_check() { return checker_ ? checker_->State() : pe::ui::FileCheck{}; }
void EdenServices::check_files() { if (checker_) checker_->CheckNow(); }
bool EdenServices::set_check_files(bool automatic) {
    if (!checker_ || !Eden::SaveCheckFiles(automatic)) return false;
    checker_->Automatic(automatic);
    return true;
}
void EdenServices::fix_files(const std::vector<std::string>& keys) { if (checker_) checker_->Fix(keys); }
void EdenServices::told_files(const std::vector<std::string>& keys, bool never) { if (checker_) checker_->Told(keys, never); }
