// SPDX-License-Identifier: GPL-3.0-or-later
// Starts the input recording and its replay (input_recording.h) for a game: its name and version, and the
// small pictures of its frames, which the renderer makes inside each present (RendererBase::PresentCaptureStart:
// 64x36, no second draw and no wait). EDEN_SHOT_BURST_MODE=present needs those pictures for itself: the
// recording then has no scenes, and its replay only counts frames.
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "eglantineps5/version.h"
#include "input_recording.h"
#include "input_tape.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

namespace Eden::InputRecording {
inline void Begin(Core::System& system, const std::string& game_file) {
    if (std::getenv("EDEN_INPUT_RECORD") == nullptr && std::getenv("EDEN_INPUT_REPLAY") == nullptr) return;
    Session session;
    session.title = system.GetApplicationProcessProgramID();
    session.game_file = game_file;
    session.emulator_version = kAppVersion;
    const FileSys::PatchManager patches{session.title, system.GetFileSystemController(), system.GetContentProvider()};
    if (const auto update = patches.GetControlMetadata(); update.first != nullptr) {
        session.game_version = update.first->GetVersionString();
    } else if (FileSys::NACP own; system.GetAppLoader().ReadControlData(own) == Loader::ResultStatus::Success) {
        session.game_version = own.GetVersionString();
    }
    auto& renderer = system.GPU().Renderer();
    const char* const burst = std::getenv("EDEN_SHOT_BURST_MODE");
    if ((burst == nullptr || std::strcmp(burst, "present") != 0) &&
        renderer.PresentCaptureStart(UINT32_MAX, Tape::kPictureW, Tape::kPictureH)) {
        session.next_picture = [&renderer](Picture& picture) {
            VideoCore::RendererBase::PresentPicture taken;
            if (!renderer.PresentCaptureNext(taken)) return false;
            picture.bgra = std::move(taken.pixels);
            picture.time_ns = taken.time_ns;
            return true;
        };
    }
    Begin(std::move(session));
}
} // namespace Eden::InputRecording
