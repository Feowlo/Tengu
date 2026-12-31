// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/common_funcs.h"
#include "common/common_types.h"
#include "common/settings_enums.h"
#include "core/frontend/framebuffer_layout.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"

namespace Core::Frontend {
class EmuWindow;
class GraphicsContext;
} // namespace Core::Frontend

namespace VideoCore {

struct RendererDeviceInfo {
    std::string model;
    std::string driver;
    std::string api;
    /// Vulkan only, for bug reports: the API version, device-local memory, the device's
    /// extensions and the features Lichii checks.
    std::string api_version;
    u64 device_local_memory{};
    std::vector<std::string> extensions;
    std::vector<std::pair<std::string, bool>> features;
};

enum class FrameGenState : u8 {
    Pending,
    Running,
    UnsupportedRenderer,
    UnsupportedBuild,
    UnsupportedGpu,
    UnsupportedSurface,
    MissingLosslessDll,
    NvidiaFrameGen,
    MissingFlyHigh,
};

struct FrameGenStatus {
    FrameGenState state{FrameGenState::UnsupportedRenderer};
    u64 generated_frames{};
};

struct DlssStatus {
    u64 evaluations{};
    /// The last evaluation's settings: the mode it ran in, and the mode and preset the user chose
    Settings::NvidiaDlssQuality mode{};
    Settings::NvidiaDlssQuality requested{};
    Settings::NvidiaDlssPreset preset{};
};

struct RendererSettings {
    // Screenshot
    std::atomic<bool> screenshot_requested{false};
    void* screenshot_bits{};
    std::function<void(bool)> screenshot_complete_callback;
    Layout::FramebufferLayout screenshot_framebuffer_layout;
    Service::Nvnflinger::LayerStackId screenshot_layer_stack{Service::Nvnflinger::LayerStackId::Default};
};

class RendererBase {
public:
    LICHII_NON_COPYABLE(RendererBase);
    LICHII_NON_MOVEABLE(RendererBase);

    explicit RendererBase(Core::Frontend::EmuWindow& window,
                          std::unique_ptr<Core::Frontend::GraphicsContext> context);
    virtual ~RendererBase();

    /// Finalize rendering the guest frame and draw into the presentation texture
    virtual void Composite(std::span<const Tegra::FramebufferConfig> layers) = 0;

    /// Get the tiled applet layer capture buffer
    virtual std::vector<u8> GetAppletCaptureBuffer() = 0;

    [[nodiscard]] virtual RasterizerInterface* ReadRasterizer() = 0;

    [[nodiscard]] virtual std::string GetDeviceVendor() const = 0;

    /// Whether frame generation can run and how many frames it has generated so far
    [[nodiscard]] virtual FrameGenStatus GetFrameGenStatus() const {
        return {};
    }

    /// How many NVIDIA DLSS evaluations ran so far and the mode of the last one
    [[nodiscard]] virtual DlssStatus GetDlssStatus() const {
        return {};
    }

    /// Asks for one host GPU time sample of an upcoming frame
    virtual void RequestGpuBusySample() {}

    /// (EglantinePS5) A game is being closed and the GPU threads have stopped: the renderer
    /// presents the closing screen from a thread of its own until it is torn down (or
    /// StopClosingScreen), so the display never stands still on the last game frame.
    virtual void StartClosingScreen() {}
    virtual void StopClosingScreen() {}

    /// Host GPU busy time of the last sampled frame, nullopt when it isn't measured
    [[nodiscard]] virtual std::optional<double> GetGpuBusyMs() const {
        return std::nullopt;
    }

    [[nodiscard]] const RendererDeviceInfo& GetDeviceInfo() const {
        return device_info;
    }

    // Getter/setter functions:
    // ------------------------

    [[nodiscard]] f32 GetCurrentFPS() const {
        return m_current_fps;
    }

    [[nodiscard]] int GetCurrentFrame() const {
        return m_current_frame;
    }

    [[nodiscard]] Core::Frontend::GraphicsContext& Context() {
        return *context;
    }

    [[nodiscard]] const Core::Frontend::GraphicsContext& Context() const {
        return *context;
    }

    [[nodiscard]] Core::Frontend::EmuWindow& GetRenderWindow() {
        return render_window;
    }

    [[nodiscard]] const Core::Frontend::EmuWindow& GetRenderWindow() const {
        return render_window;
    }

    [[nodiscard]] RendererSettings& Settings() {
        return renderer_settings;
    }

    [[nodiscard]] const RendererSettings& Settings() const {
        return renderer_settings;
    }

    /// Refreshes the settings common to all renderers
    void RefreshBaseSettings();

    /// Returns true if a screenshot is being processed
    bool IsScreenshotPending() const;

    /// Request a screenshot of the next frame. Returns false, and never calls `callback`, when
    /// another screenshot is already requested.
    bool RequestScreenshot(void* data, std::function<void(bool)> callback,
                           const Layout::FramebufferLayout& layout,
                           Service::Nvnflinger::LayerStackId layer_stack =
                               Service::Nvnflinger::LayerStackId::Default);

    /// (EglantinePS5, EDEN_SHOT_SOURCE) What the display was given for the frame of a screenshot:
    /// the swapchain image (on the console the VideoOut buffer the display scans out) read back
    /// after that frame's present, made smaller to the screenshot's size, and how it and the frame
    /// the renderer composed for it compare at full size (video_core/frame_noise.h). The
    /// screenshot itself is the frame drawn a second time, as always.
    struct ScanoutShot {
        std::vector<u8> pixels;      ///< BGRA at the screenshot layout's size; empty: none taken
        u32 width{}, height{};       ///< the swapchain image's size
        u32 image_index{};           ///< which swapchain image the frame went to
        u32 frame_blocks{}, frame_over24{}, frame_over40{};       ///< the composed frame: static
        u32 scanout_blocks{}, scanout_over24{}, scanout_over40{}; ///< the swapchain image: static
        bool compared{};             ///< both are one size and layout: the figures below hold
        u64 differing{}, compared_pixels{}; ///< pixels further apart than 8 of 255
        u32 bad_blocks{}, largest{}; ///< 64x64 blocks a quarter different; the largest difference
        /// 64x64 blocks of the swapchain image of the screenshot before this one that changed
        /// between its present and the next present: something wrote it while it was shown.
        /// -1: not looked at (no screenshot right before).
        s32 changed_while_shown{-1};
        u32 changed_index{};         ///< ... and which swapchain image that was
    };
    /// (EglantinePS5, EDEN_SHOT_BURST_MODE=present) Every presented frame, small: while a capture
    /// runs, each present also scales its composed frame down into a ring of pictures, inside
    /// the present's own command buffer (no second draw, no wait for the GPU), and the pictures
    /// are taken from the ring afterwards, in order.
    struct PresentPicture {
        std::vector<u8> pixels; ///< BGRA, the size asked for
        u64 present{};          ///< the renderer's present it is of (counted from its start)
        u64 guest_frame{};      ///< the game's frame it shows (the same twice: shown twice)
        u64 time_ns{};          ///< when the present was recorded (steady clock)
        u64 lost{};             ///< presents so far that found the ring full (not captured)
        u64 record_ns{};        ///< CPU time so far spent recording the captures
    };
    /// The next `frames` presents are captured at width x height. False: this renderer cannot.
    virtual bool PresentCaptureStart(u32 frames, u32 width, u32 height) {
        (void)frames, (void)width, (void)height;
        return false;
    }
    /// The oldest captured picture not yet taken, once the GPU has written it. False: none yet.
    virtual bool PresentCaptureNext(PresentPicture& picture) {
        (void)picture;
        return false;
    }

    /// The next screenshot request also fills `shot` (before its callback runs); nullptr: none.
    /// Only a renderer that can read its swapchain back does (Vulkan, presenting without the
    /// present thread); pixels stays empty otherwise.
    void WantScanoutShot(ScanoutShot* shot) {
        scanout_shot.store(shot);
    }

protected:
    std::atomic<ScanoutShot*> scanout_shot{};
    Core::Frontend::EmuWindow& render_window; ///< Reference to the render window handle.
    std::unique_ptr<Core::Frontend::GraphicsContext> context;
    f32 m_current_fps = 0.0f; ///< Current framerate, should be set by the renderer
    int m_current_frame = 0;  ///< Current frame, should be set by the renderer

    RendererSettings renderer_settings;
    RendererDeviceInfo device_info;

private:
    /// Serializes requesters (the frontend, the debug server, the frame capture) so that only one
    /// of them claims a free screenshot slot.
    std::mutex screenshot_request_mutex;

    /// Updates the framebuffer layout of the contained render window handle.
    void UpdateCurrentFramebufferLayout();
};

} // namespace VideoCore
