// SPDX-License-Identifier: GPL-3.0-or-later
// The updates a start of a game can use, as Eden registered them (main.cpp): those in the updates folder and in the
// game's own file; and the builds of the game's code they make (content_compat.h).
//
// A .nup file with several updates in it (content_facts.h NupContents) has them all itself: one in the updates folder is
// a patch on the base game's own file and is none of its updates.
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "content_compat.h"
#include "content_facts.h"
#include "game_versions.h"

#include "core/file_sys/common_funcs.h"
#include "core/file_sys/registered_cache.h"

namespace Eden {

class StartUpdates {
public:
    // `file`: the game's; own: what Eden registered of it; folder: the updates folder's (or none).
    StartUpdates(const FileSys::VirtualFile& file, const FileSys::ManualContentProvider& own, const FileSys::ExternalContentProvider* folder)
        : inside_(Compat::NupContents(file)), own_(own), folder_(inside_.empty() ? folder : nullptr) {}

    bool Has(std::uint64_t base_title, std::uint32_t version) const {
        const auto same = [version](const auto& entry) { return entry.version == version; };
        if (std::any_of(inside_.begin(), inside_.end(), [&](const auto& content) { return content.update && same(content); })) return true;
        const auto listed = Listed(FileSys::GetUpdateTitleID(base_title));
        return std::any_of(listed.begin(), listed.end(), same);
    }

    // Adds a build for the game without an update and for each update; with their code's build IDs when `keyed`.
    // Returns the newest update: the one that is applied when no version chooses. 0: none.
    std::uint32_t AddBuilds(Compat::Facts& facts, std::uint64_t base_title, bool keyed) const {
        using Record = FileSys::ContentRecordType;
        constexpr auto kProgram = static_cast<std::size_t>(Record::Program);
        const auto add_build = [&](std::uint32_t update, std::uint32_t version, std::string label, const FileSys::VirtualFile& program,
                                   const FileSys::VirtualDir& exefs = {}) {
            if (facts.FindBuild(update)) return;
            Compat::Build build;
            build.update = update;
            build.version = version;
            if (label.size() > 1 && (label[0] == 'v' || label[0] == 'V')) label.erase(0, 1);
            build.label = label.empty() && update != 0 ? GameVersions::Label(update) : label;
            if (keyed && program) build.ids = Compat::ProgramBuildIds(program);
            else if (keyed && exefs) build.ids = Compat::ExeFsBuildIds(exefs);
            facts.builds.push_back(std::move(build));
        };
        std::uint32_t base_version = 0, newest = 0;
        for (const Compat::NupContent& content : inside_) {
            add_build(content.update ? content.version : 0, content.version, content.update ? content.label : std::string{}, {}, content.exefs);
            if (content.update) newest = std::max(newest, content.version);
        }
        if (const auto meta = own_.GetEntryRaw(base_title, Record::Meta)) (void)Compat::ReadMeta(meta, &base_version, nullptr);
        add_build(0, base_version, {}, own_.GetEntryRaw(base_title, Record::Program));
        // A collection has a program for each game in it: a mod may be for any of them.
        constexpr std::uint64_t kPrograms = 8;
        const auto add_program = [&](std::uint32_t update, int program, const FileSys::VirtualFile& file) {
            if (!keyed || !file) return;
            for (Compat::Build& build : facts.builds)
                if (build.update == update) Compat::AddProgram(build, program, Compat::ProgramBuildIds(file));
        };
        for (std::uint64_t program = 1; program < kPrograms; ++program)
            add_program(0, static_cast<int>(program), own_.GetEntryRaw(base_title + program, Record::Program));
        for (const auto& entry : Listed(FileSys::GetUpdateTitleID(base_title))) {
            if (entry.version == 0) continue;
            add_build(entry.version, entry.version, entry.version_string, entry.files[kProgram]);
            newest = std::max(newest, entry.version);
        }
        for (std::uint64_t program = 1; program < kPrograms; ++program)
            for (const auto& entry : Listed(base_title + program))
                add_program(entry.version, static_cast<int>(program), entry.files[kProgram]);
        return newest;
    }

    // What the disabled add-ons need besides when no version of the player's chooses: a file with several updates runs
    // with its newest, and no other's code goes over it. Empty: nothing.
    std::string Only(std::uint32_t newest) const {
        return inside_.empty() ? std::string{} : newest != 0 ? "Update!" + std::to_string(newest) : std::string{"Update"};
    }

private:
    // The folder's first, as the patch manager looks.
    std::vector<FileSys::ExternalUpdateEntry> Listed(std::uint64_t title) const {
        std::vector<FileSys::ExternalUpdateEntry> all;
        if (folder_) all = folder_->ListUpdateVersions(title);
        for (auto& entry : own_.ListUpdateVersions(title)) all.push_back(std::move(entry));
        return all;
    }

    const std::vector<Compat::NupContent> inside_;
    const FileSys::ManualContentProvider& own_;
    const FileSys::ExternalContentProvider* const folder_;
};

} // namespace Eden
