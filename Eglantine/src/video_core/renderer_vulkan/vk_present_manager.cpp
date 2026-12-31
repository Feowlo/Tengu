// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <thread>

#include "common/display_hdr.h"
#include "common/dkb_frame_trace.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#ifdef _WIN32
#include "common/windows/timer_resolution.h"
#endif
#include "core/frontend/emu_window.h"
#include "core/nvn_hook.h"
#include "video_core/frame_noise.h"
#include "video_core/host_vsync.h"
#include "video_core/nx2_profile.h"
#ifdef HAS_LSFG
#include "video_core/renderer_vulkan/present/lsfg_common.h"
#endif
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/gpu_work_journal.h"
#include "video_core/nx2_back_watch.h"
#include "gpu_failure.h"
#include "hud.h"
#include "performance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_surface.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/vulkan_common/streamline.h"
#endif

namespace Vulkan {


namespace {

constexpr size_t MAX_FRAMES_IN_FLIGHT = 7;
constexpr u32 MAX_PRESENT_ATTEMPTS = 3;
#ifdef HAS_LSFG
static_assert(MAX_FRAMES_IN_FLIGHT <= LSFG_MAX_TARGETS);
#endif

// Sleeps until the deadline, without spinning: it may pass by up to a timer tick (about 0.5 ms
// on Windows), well within a refresh, and the next deadline counts from this one.
void SleepUntil(std::chrono::steady_clock::time_point deadline) {
    while (true) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) {
            return;
        }
#ifdef _WIN32
        Common::Windows::SleepForOneTick();
#else
        std::this_thread::sleep_for(left);
#endif
    }
}

// The shortest time between two presents while frame generation is on. On the PS5 the driver
// flips each present at the next vblank without waiting for the previous flip to show
// (wsi_common_videoout.c), so a generated frame and the real one after it, presented within one
// refresh, both went to the same vblank and only the real one was seen: an adventure game
// presented 65 frames a second at 59.94 Hz and looked like 30. One refresh apart, each shows.
// Elsewhere FIFO does this itself.
std::chrono::nanoseconds MinimumPresentInterval() {
#if defined(__PROSPERO__) // PS5
    if (!Settings::values.frame_gen.GetValue()) {
        return {};
    }
    // The output's rate: 119.88 Hz when the session asked for 120 Hz (headless/display_refresh.h),
    // 59.94 Hz otherwise.
    const char* high = std::getenv("EDEN_VIDEOOUT_120HZ");
    const bool hz120 = high != nullptr && high[0] == '1';
    return std::chrono::nanoseconds{hz120 ? 8'341'675 : 16'683'350};
#else
    return {};
#endif
}

// Sleeps short of the deadline and yields through the last millisecond: for the start of the
// game's frame (HostVsync), where a timer tick of overshoot would show as uneven frame times.
// (EglantinePS5) The yields count on HostClock (the TSC) from one steady_clock reading: that is a
// system call on the console (~0.9 us), read on every round of the last millisecond before.
void WaitUntil(std::chrono::steady_clock::time_point deadline) {
    SleepUntil(deadline - std::chrono::milliseconds{1});
    const auto until = Common::HostClock::now() + (deadline - std::chrono::steady_clock::now());
    while (Common::HostClock::now() < until) {
        std::this_thread::yield();
    }
}

bool CanStoreToFrame(const vk::PhysicalDevice& physical_device, VkFormat format) {
#ifdef HAS_LSFG
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
#else
    return false;
#endif
}

bool CanBlitToSwapchain(const vk::PhysicalDevice& physical_device, VkFormat format) {
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
}

[[nodiscard]] VkImageSubresourceLayers MakeImageSubresourceLayers() {
    return VkImageSubresourceLayers{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] VkImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                        s32 swapchain_height) {
    return VkImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            {
                {
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                {
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            {
                {
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                {
                    .x = swapchain_width,
                    .y = swapchain_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] VkImageCopy MakeImageCopy(u32 frame_width, u32 frame_height, u32 swapchain_width,
                                        u32 swapchain_height) {
    return VkImageCopy{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffset =
            {
                .x = 0,
                .y = 0,
                .z = 0,
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffset =
            {
                .x = 0,
                .y = 0,
                .z = 0,
            },
        .extent =
            {
                .width = (std::min)(frame_width, swapchain_width),
                .height = (std::min)(frame_height, swapchain_height),
                .depth = 1,
            },
    };
}

} // Anonymous namespace

PresentManager::PresentManager(const vk::Instance& instance_,
                               Core::Frontend::EmuWindow& render_window_,
                               const Device& device_,
                               MemoryAllocator& memory_allocator_,
                               Scheduler& scheduler_,
                               Swapchain& swapchain_,
                               vk::SurfaceKHR& surface_)
    : instance{instance_}
    , render_window{render_window_}
    , device{device_}
    , memory_allocator{memory_allocator_}
    , scheduler{scheduler_}
    , swapchain{swapchain_}
    , surface{surface_}
    , storage_supported{CanStoreToFrame(device.GetPhysical(), swapchain.GetImageFormat())}
    // Frame generation needs the present thread to space generated frames without stalling the
    // emulator.
    , use_present_thread{Settings::values.async_presentation.GetValue() ||
                         Settings::values.frame_gen.GetValue()}
    , present_wait{device.IsPresentWaitEnabled()}
{
    // No frame starter of an earlier boot is left for this presenter.
    VideoCore::HostVsync::Reset();
    SetImageCount();

    auto& dld = device.GetLogical();
    cmdpool = dld.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    auto cmdbuffers = cmdpool.Allocate(image_count);

    frames.resize(image_count);
    for (u32 i = 0; i < frames.size(); i++) {
        Frame& frame = frames[i];
        frame.index = i;
        frame.cmdbuf = vk::CommandBuffer{cmdbuffers[i], device.GetDispatchLoader()};
        frame.render_ready = dld.CreateSemaphore({
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
        frame.present_done = dld.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        });
        frame.storage_capable = storage_supported;
        free_queue.push_back(&frame);
    }

    if (use_present_thread) {
        StartPresentThread();
    }
    if (present_wait) {
        present_wait_thread =
            std::jthread([this](std::stop_token token) { PresentWaitThread(token); });
    }
}

void PresentManager::StartPresentThread() {
    use_present_thread = true;
    // (EglantinePS5) A failure on the present thread is kept for the threads that wait on it and
    // reported (headless/gpu_failure.h), instead of ending the process in the thread's function.
    present_thread = std::jthread([this](std::stop_token token) { try {
        PresentThread(token);
    } catch (...) {
        const auto error = std::current_exception();
        {
            std::scoped_lock lock{queue_mutex, free_mutex};
            present_failure = error;
            present_queue.clear();
        }
        free_cv.notify_all();
        frame_cv.notify_all();
        Eden::RecordGpuFailure(error);
    } });
}

void PresentManager::LogPacing(const Frame* frame, std::chrono::steady_clock::duration took,
                               std::chrono::steady_clock::time_point now) {
    if (!Settings::values.frame_gen.GetValue()) {
        return;
    }
    const bool generated = frame->present_spacing.count() != 0;
    ++(generated ? pacing_log.generated : pacing_log.real);
    pacing_log.spacing += frame->present_spacing;
    pacing_log.present_time += took;
    if (pacing_log.since == std::chrono::steady_clock::time_point{}) {
        pacing_log.since = now;
    } else if (now - pacing_log.since >= std::chrono::seconds(10)) {
        const auto ms = [](auto duration) {
            return std::chrono::duration<double, std::milli>(duration).count();
        };
        const u64 total = pacing_log.real + pacing_log.generated;
        LOG_INFO(Render_Vulkan,
                 "Frame gen pacing (10 s): {} real and {} generated presents, spacing {:.2f} ms "
                 "after each generated frame, {:.2f} ms average wait and present",
                 pacing_log.real, pacing_log.generated,
                 pacing_log.generated ? ms(pacing_log.spacing) / pacing_log.generated : 0.0,
                 total ? ms(pacing_log.present_time) / total : 0.0);
        pacing_log = {.since = now};
    }
}

PresentManager::~PresentManager() {
    // FrameGenSuspend uses state only the present thread touches: stop that thread first.
    if (present_thread.joinable()) {
        present_thread.request_stop();
        present_thread.join();
    }
#ifdef EGLANTINE_STREAMLINE
    Streamline::FrameGenSuspend();
#endif
}

Frame* PresentManager::GetRenderFrame() {

    VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::PresentWait};
    // Wait for free presentation frames
    ::Eden::Performance::Timer present_wait_timer(::Eden::Performance::gpu_present_wait);
    const auto waiting = std::chrono::steady_clock::now();
    std::unique_lock lock{free_mutex};
    free_cv.wait(lock, [this] { return present_failure || !free_queue.empty(); });
    if (present_failure) std::rethrow_exception(present_failure);

    // Take the frame from the queue
    Frame* frame = free_queue.front();
    free_queue.pop_front();

    // Wait for the presentation to be finished so all frame resources are free
    frame->present_done.Wait();
    if (frame->capture_slot >= 0) [[unlikely]] {
        // (EglantinePS5) The present capture's picture of its last present is written now.
        std::scoped_lock capture_lock{present_capture.mutex};
        if (static_cast<size_t>(frame->capture_slot) < present_capture.slot.size()) {
            present_capture.slot[frame->capture_slot].state = 2;
        }
        frame->capture_slot = -1;
    }
    blocked_time.fetch_add((std::chrono::steady_clock::now() - waiting).count(),
                           std::memory_order_relaxed);
    frame->present_done.Reset();
    frame->color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    frame->replay_image = false;
    frame->present_spacing = {};
    frame->game_frame_presents = 1;
#ifdef EGLANTINE_STREAMLINE
    frame->frame_gen = false;
#endif

    return frame;
}

void PresentManager::Present(Frame* frame) {
    if (!use_present_thread && Settings::values.frame_gen.GetValue()) {
        // Frame generation was turned on from the status bar while a game runs. Earlier frames
        // were presented here, so none are in flight.
        StartPresentThread();
    }
    if (use_present_thread) {
        scheduler.Record([this, frame](vk::CommandBuffer) {
            std::unique_lock lock{queue_mutex};
            if (present_failure) return;
            frame->queued_at = std::chrono::steady_clock::now();
            present_queue.push_back(frame);
            frame_cv.notify_one();
        });
    } else {
        {
            VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::PresentWait};
            VideoCommon::BackWatch::Step("present: wait for the worker");
            scheduler.WaitWorker();
        }
        VideoCommon::BackWatch::Step("present: copy to swapchain");
        CopyToSwapchain(frame);
        VideoCommon::BackWatch::Step("present: done");
        free_queue.push_back(frame);
    }
}

size_t PresentManager::MaxExtraFrames() const {
    return image_count - 1;
}

size_t PresentManager::FreeFrames() {
    std::scoped_lock lock{free_mutex};
    return free_queue.size();
}

bool PresentManager::NeedsStorage(const Frame* frame, bool required) const {
    return required && frame->storage_capable && !frame->storage_view;
}

VkFormat PresentManager::GetFrameImageFormat(VkFormat image_view_format) const {
    if (image_view_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
        image_view_format == VK_FORMAT_R16G16B16A16_SFLOAT) {
        return image_view_format;
    }
    // Render SDR through a UNORM view, but preserve the surface's transfer encoding for blits.
    return swapchain.GetSdrImageFormat();
}

void PresentManager::RecreateFrame(Frame* frame, u32 width, u32 height, VkFormat image_view_format,
                                   VkRenderPass rd, bool storage) {
    auto& dld = device.GetLogical();

    frame->width = width;
    frame->height = height;
    frame->format = image_view_format;
    frame->image_format = GetFrameImageFormat(image_view_format);
    frame->storage_capable = CanStoreToFrame(device.GetPhysical(), frame->image_format);

    const bool with_storage = storage && frame->storage_capable;
    VkImageUsageFlags storage_usage = 0;
    if (with_storage) {
        storage_usage = VK_IMAGE_USAGE_STORAGE_BIT;
    }

    frame->image = memory_allocator.CreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = frame->image_format,
        .extent =
            {
                .width = width,
                .height = height,
                .depth = 1,
            },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | storage_usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });

    frame->image_view = dld.CreateImageView({
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *frame->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = image_view_format,
        .components =
            {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY,
            },
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    });

    frame->storage_view = vk::ImageView{};
    if (with_storage) {
        frame->storage_view = dld.CreateImageView({
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = *frame->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = frame->image_format,
            .components =
                {
                    .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .a = VK_COMPONENT_SWIZZLE_IDENTITY,
                },
            .subresourceRange =
                {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        });
    }

    const VkImageView image_view{*frame->image_view};
    frame->framebuffer = dld.CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = rd,
        .attachmentCount = 1,
        .pAttachments = &image_view,
        .width = width,
        .height = height,
        .layers = 1,
    });
}

void PresentManager::WaitPresent() {
    if (!use_present_thread) {
        return;
    }

    // Wait for the present queue to be empty
    {
        std::unique_lock queue_lock{queue_mutex};
        frame_cv.wait(queue_lock, [this] { return present_failure || present_queue.empty(); });
    }

    // The above condition will be satisfied when the last frame is taken from the queue.
    // To ensure that frame has been presented as well take hold of the swapchain
    // mutex.
    std::scoped_lock swapchain_lock{swapchain_mutex};
}

void PresentManager::PresentThread(std::stop_token token) {
    Common::SetCurrentThreadName("VulkanPresent");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Common::SetCurrentThreadToPerformanceCores();
    while (!token.stop_requested()) {
        std::unique_lock lock{queue_mutex};
        // Wait for presentation frames
        frame_cv.wait(lock, token, [this] { return !present_queue.empty(); });
        if (!token.stop_requested()) {
            // Take the frame and notify anyone waiting
            Frame* frame = present_queue.front();
            present_queue.pop_front();
            frame_cv.notify_one();

            // By exchanging the lock ownership we take the swapchain lock
            // before the queue lock goes out of scope. This way the swapchain
            // lock in WaitPresent is guaranteed to occur after here.
            void(std::exchange(lock, std::unique_lock{swapchain_mutex}));
            const auto ready = std::chrono::steady_clock::now();
            // The spacing counts from when this present was due, not from when it returned. A
            // present that waits for vblank has already spent part of the spacing; counting it
            // again cost each generated frame an extra refresh, which lengthened the measured
            // frame interval and with it the spacing, until the game ran at a fraction of its
            // speed (#1772).
            const auto start = (std::max)(next_present, ready);
            const bool generated = frame->present_spacing.count() != 0;
            // (EglantinePS5) A generated frame is shown only in a refresh the game leaves free:
            // one that would go out later than it came (the present thread is behind) would hold
            // back the real frame queued after it, and with it the game. A game that times itself
            // by its frames (most count vsyncs) then ran slower with frame generation on than off:
            // An adventure game, 34 FPS off, held at 29 on. Dropped, the game keeps its own
            // rate and the frames it misses are filled (as Longshot's frame generation does).
            constexpr auto slack = std::chrono::milliseconds{2};
            if (generated && start > frame->queued_at + slack) {
                DiscardFrame(frame);
                ++pacing_dropped;
                LogFrameGenPresents(start);
                std::scoped_lock fl{free_mutex};
                free_queue.push_back(frame);
                free_cv.notify_one();
                continue;
            }
            SleepUntil(start);
            CopyToSwapchain(frame);
            ++(generated ? pacing_generated : pacing_real);
            LogFrameGenPresents(start);
            next_present = start + frame->present_spacing;
            if (generated) {
                generating_until = start + std::chrono::seconds{1};
            }
            // (EglantinePS5) While frames are generated, the next present also waits one refresh
            // after this one is done on the GPU, which is when the driver flips it: two flips
            // within one refresh show only the second (MinimumPresentInterval).
            if (const auto minimum = MinimumPresentInterval();
                minimum.count() != 0 && start < generating_until) {
                void(frame->present_done.Wait());
                next_present = (std::max)(next_present, std::chrono::steady_clock::now() + minimum);
            }
            if (Common::DkbFrameTrace::Enabled()) {
                const auto presented = std::chrono::steady_clock::now();
                LogPacing(frame, presented - ready, presented);
            }

            // Free the frame for reuse
            std::scoped_lock fl{free_mutex};
            free_queue.push_back(frame);
            free_cv.notify_one();
        }
    }
}

void PresentManager::LogFrameGenPresents(std::chrono::steady_clock::time_point now) {
    if (!Settings::values.frame_gen.GetValue()) {
        return;
    }
    if (pacing_since == std::chrono::steady_clock::time_point{}) {
        pacing_since = now;
        return;
    }
    const double seconds = std::chrono::duration<double>(now - pacing_since).count();
    if (seconds < 10.0) {
        return;
    }
    LOG_INFO(Render_Vulkan,
             "Frame generation presents ({:.1f} s): {:.1f} real/s, {:.1f} generated/s shown, "
             "{:.1f} generated/s left out (no free refresh)",
             seconds, pacing_real / seconds, pacing_generated / seconds, pacing_dropped / seconds);
    pacing_since = now;
    pacing_real = pacing_generated = pacing_dropped = 0;
}

void PresentManager::UpdateHdrMetadata() {
    // The values the guest was told it renders for (nx2:vi2 QueryDisplayHdrStatus).
    auto& monitor = Common::DisplayHdrMonitor::Instance();
    monitor.Watch(render_window.GetWindowInfo().render_surface);
    hdr_metadata_generation = monitor.Generation();
    const auto output = Common::ResolveHdrOutput(monitor.Current(), Settings::HdrMode::On,
                                                 Settings::values.hdr_peak_luminance.GetValue(),
                                                 Settings::values.hdr_reference_white.GetValue());
    swapchain.SetHdrMetadata(output.peak_luminance, output.reference_white);
}

// Returns false after discarding a deferred or incompatible frame; creation exceptions propagate.
bool PresentManager::RecreateSwapchain(Frame* frame) {
#ifdef EGLANTINE_STREAMLINE
    Streamline::FrameGenSuspend();
#endif
    if (swapchain.Create(*surface, frame->width, frame->height, frame->format,
                         frame->color_space)) {
        SetImageCount();
        if (frame->color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
            UpdateHdrMetadata();
        }
        ConfigureTransfer(frame);
        if (transfer_mode != TransferMode::Unsupported) {
            return true;
        }
    }
    DiscardFrame(frame);
    return false;
}

void PresentManager::ConfigureTransfer(const Frame* frame) {
    transfer_source_format = frame->image_format;
    transfer_mode = TransferMode::Unsupported;
    if (frame->image_format == GetFrameImageFormat(frame->format)) {
        if (CanBlitToSwapchain(device.GetPhysical(), swapchain.GetImageFormat()) &&
            (device.GetPhysical().GetFormatProperties(frame->image_format).optimalTilingFeatures &
             VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0) {
            transfer_mode = TransferMode::Blit;
        } else if (frame->image_format == swapchain.GetImageFormat()) {
            transfer_mode = TransferMode::Copy;
        }
    }
}

void PresentManager::SetImageCount() {
    // We cannot have more than 7 images in flight at any given time.
    // FRAMES_IN_FLIGHT is 8, and the cache TICKS_TO_DESTROY is 8.
    // Mali drivers will give us 6.
#ifdef HAS_LSFG
    const size_t generations = Settings::FrameGenMaxGenerations();
    const size_t queued_composites = Settings::values.frame_gen_queue_target.GetValue() + 1;
    // One frame more than the presents of the queued composites, for the next game frame
    // (GenerationsWithoutWaiting).
    image_count =
        std::clamp<size_t>((generations + 1) * queued_composites + 1, swapchain.GetImageCount(),
                           MAX_FRAMES_IN_FLIGHT);
#else
    image_count = std::min<size_t>(swapchain.GetImageCount(), MAX_FRAMES_IN_FLIGHT);
#endif
    swapchain_image_count = swapchain.GetImageCount();
    swapchain_image_format = swapchain.GetImageFormat();
}

void PresentManager::DiscardFrame(Frame* frame) {
    static constexpr VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    const VkSemaphore render_ready = *frame->render_ready;
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 1U,
        .pWaitSemaphores = &render_ready,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 0U,
        .pCommandBuffers = nullptr,
        .signalSemaphoreCount = 0U,
        .pSignalSemaphores = nullptr,
    };

    std::scoped_lock submit_lock{scheduler.submit_mutex};
    const auto out_of_memory = [](VkResult result) {
        return result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    VkResult result = device.GetGraphicsQueue().Submit(submit_info, *frame->present_done);
    if (out_of_memory(result)) {
        // A failed submit queues nothing, so the frame's fence would never signal and the next
        // GetRenderFrame would wait for it for ever. Let the GPU finish its work, then try again.
        LOG_ERROR(Render_Vulkan, "Discarding a frame failed with {}, retrying once the GPU is idle",
                  string_VkResult(result));
        // A device that cannot go idle may still use the semaphore and fence, so neither can be
        // replaced: that failure is raised below.
        result = device.GetLogical().WaitIdle();
        if (result == VK_SUCCESS) {
            result = device.GetGraphicsQueue().Submit(submit_info, *frame->present_done);
            if (out_of_memory(result)) {
                // The GPU is idle, so nothing uses the frame's semaphore or fence: replace them
                // with an unsignalled semaphore and a signalled fence, as a discard would leave.
                LOG_ERROR(Render_Vulkan, "Discarding a frame failed again with {}, resetting it",
                          string_VkResult(result));
                // Both are made before either is replaced: a creation that throws leaves the frame
                // as it was, so a retry can still submit it.
                auto& dld = device.GetLogical();
                vk::Semaphore fresh_render_ready = dld.CreateSemaphore({
                    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                });
                vk::Fence present_done = dld.CreateFence({
                    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = VK_FENCE_CREATE_SIGNALED_BIT,
                });
                frame->render_ready = std::move(fresh_render_ready);
                frame->present_done = std::move(present_done);
                return;
            }
        }
    }
    if (result == VK_ERROR_DEVICE_LOST) {
        device.ReportLoss();
    }
    vk::Check(result);
}

void PresentManager::CopyToSwapchain(Frame* frame) {
#ifdef EGLANTINE_STREAMLINE
    SCOPE_EXIT {
        if (frame->frame_gen) {
            Streamline::FrameGenClosePresent(frame->frame_gen_frame.index);
        }
    };
#endif
    auto began = std::chrono::steady_clock::now();
    const PresentEnd end = RunPresentAttempts<vk::Exception>(
        MAX_PRESENT_ATTEMPTS, swapchain.TakeSurfaceLost(),
        [&](bool recreate, bool& submitted) {
            began = std::chrono::steady_clock::now();
            // Recreate surface and swapchain if needed.
            if (recreate) {
#ifdef __ANDROID__
                surface = CreateSurface(instance, render_window.GetWindowInfo());
#endif
                if (!RecreateSwapchain(frame)) {
                    return;
                }
            }

            // Draw to swapchain.
            CopyToSwapchainImpl(frame, submitted);
        },
        [](const vk::Exception& except) { return RecoverableAtPresent(except.GetResult()); },
        [&](const vk::Exception& except) {
            swapchain.ReportRecovery(except.GetResult(), "present",
                                     std::chrono::steady_clock::now() - began);
        });
    switch (end) {
    case PresentEnd::Done:
        break;
    case PresentEnd::Retired:
        swapchain.MarkSurfaceLost();
        break;
    case PresentEnd::Discarded:
        DiscardFrame(frame);
        break;
    }
    if (RecreateAfterEnd(end)) {
        swapchain.MarkOutdated();
    }
}

void PresentManager::CopyToSwapchainImpl(Frame* frame, bool& submitted) {
    // The host's display starts the game's frames only while a session asks for it (a game whose
    // frame rate is unlocked), and not with frame generation, which spaces its own presents. The
    // swapchain is made with present ids the first time that happens, not before.
    const bool host_vsync = present_wait && !Settings::values.frame_gen.GetValue() &&
                            VideoCore::HostVsync::Active();
    swapchain.RequestPresentIds(host_vsync);

    // Recreate for size changes, SDR/HDR10/scRGB transitions, or a suboptimal swapchain.
    const bool is_suboptimal = swapchain.NeedsRecreation() || swapchain.IsOutDated();
    const bool surface_changed = swapchain.SurfaceExtentChanged();
    const bool size_changed =
        swapchain.GetWidth() != frame->width || swapchain.GetHeight() != frame->height;
    const bool format_changed = swapchain.GetRequestedFormat() != frame->format;
    const bool color_space_changed = swapchain.GetRequestedColorSpace() != frame->color_space;
    if (is_suboptimal || surface_changed || size_changed || format_changed ||
        color_space_changed) {
        const VkExtent2D old_extent = swapchain.GetExtent();
        if (!RecreateSwapchain(frame)) {
            return;
        }
        if (surface_changed) {
            const VkExtent2D new_extent = swapchain.GetExtent();
            LOG_WARNING(Render_Vulkan,
                        "The surface changed size under a {}x{} swapchain, recreated it at {}x{}",
                        old_extent.width, old_extent.height, new_extent.width, new_extent.height);
        }
    } else if (frame->color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
               Common::DisplayHdrMonitor::Instance().Generation() != hdr_metadata_generation) {
        // A new calibration or peak while HDR stays on: the game tone maps to the new peak.
        UpdateHdrMetadata();
    }

    // Queued SDR frames can retain an older underlying format after surface recreation.
    if (transfer_source_format != frame->image_format) {
        ConfigureTransfer(frame);
    }
    if (transfer_mode == TransferMode::Unsupported) {
        DiscardFrame(frame);
        return;
    }
    if (!swapchain.IsCreated()) {
        DiscardFrame(frame);
        return;
    }

    VideoCommon::BackWatch::Step("present: acquire image");
    if (host_vsync) {
        WaitForDisplay();
    }
    // Bounded like CopyToSwapchain: a surface that keeps going out of date (or an acquire that
    // keeps timing out) must not hold this frame for ever. The swapchain stays marked outdated,
    // so the next frame recreates it again (RomainROCH, #2626).
    u32 acquire_attempts = 0;
    while (swapchain.AcquireNextImage(!use_present_thread, frame->game_frame_presents)) {
        if (++acquire_attempts >= MAX_PRESENT_ATTEMPTS) {
            DiscardFrame(frame);
            return;
        }
        if (!RecreateSwapchain(frame)) {
            return;
        }
    }

    const vk::CommandBuffer cmdbuf{frame->cmdbuf};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });

    const VkImage image{swapchain.CurrentImage()};
    const VkExtent2D extent = swapchain.GetExtent();
    const std::array pre_barriers{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
    };
    const std::array post_barriers{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
    };

    const VkBuffer journal_marks = GpuWorkJournal::g_mark_buffer;
    const u32 present_mark = journal_marks != VK_NULL_HANDLE
                                 ? GpuWorkJournal::g_present_seq.fetch_add(1) + 1
                                 : 0;
    if (journal_marks != VK_NULL_HANDLE) {
        cmdbuf.WriteBufferMarkerAMD(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, journal_marks, 24,
                                    present_mark);
    }
    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT, {},
                           {}, {}, pre_barriers);

    if (transfer_mode == TransferMode::Blit) {
        cmdbuf.BlitImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageBlit(frame->width, frame->height, extent.width, extent.height),
                         VK_FILTER_LINEAR);
    } else {
        cmdbuf.CopyImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageCopy(frame->width, frame->height, extent.width, extent.height));
    }

    if (present_capture.remaining.load(std::memory_order_relaxed) != 0) [[unlikely]] {
        RecordPresentCapture(cmdbuf, frame);
    }
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, {},
                           {}, {}, post_barriers);
    if (journal_marks != VK_NULL_HANDLE) {
        cmdbuf.WriteBufferMarkerAMD(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, journal_marks, 28,
                                    present_mark);
    }

    cmdbuf.End();

    const VkSemaphore present_semaphore = swapchain.CurrentPresentSemaphore();
    const VkSemaphore render_semaphore = swapchain.CurrentRenderSemaphore();
    const std::array wait_semaphores = {present_semaphore, *frame->render_ready};

    static constexpr std::array<VkPipelineStageFlags, 2> wait_stage_masks{
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };

    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 2U,
        .pWaitSemaphores = wait_semaphores.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
        .signalSemaphoreCount = 1U,
        .pSignalSemaphores = &render_semaphore,
    };

    // Submit the image copy/blit to the swapchain
    {
        VideoCommon::BackWatch::Step("present: submit lock");
        const Swapchain::WaitScope waiting{swapchain, "swapchain copy submit",
                                           swapchain.GetImageIndex(), scheduler.CurrentTick()};
        std::scoped_lock submit_lock{scheduler.submit_mutex};
        VideoCommon::BackWatch::Step("present: submit");
        const auto submitting = std::chrono::steady_clock::now();
        const VkResult result = device.GetGraphicsQueue().Submit(submit_info, *frame->present_done);
        // (EglantinePS5) Under the submit lock, which every queue submission of the direct renderer takes too: logged at 5 ms
        // or more (the first 32), as the swapchain's present is (vk_swapchain.cpp).
        if (const auto held = std::chrono::steady_clock::now() - submitting;
            held >= std::chrono::milliseconds{5}) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
                LOG_WARNING(Render_Vulkan, "The present's copy submission took {:.1f} ms under the submit lock",
                            std::chrono::duration<double, std::milli>(held).count());
            }
        }
        switch (result) {
        case VK_SUCCESS:
            break;
        case VK_ERROR_DEVICE_LOST:
            device.ReportLoss();
        default:
            vk::Check(result);
            break;
        }
    }
    submitted = true;

    // Present
#ifdef EGLANTINE_STREAMLINE
    if (frame->frame_gen) {
        Streamline::FrameGenBeforePresent({
            .frame = frame->frame_gen_frame,
            .guest_rect = frame->guest_rect,
            .frame_extent = {frame->width, frame->height},
            .swapchain_extent = extent,
            .swapchain_format = swapchain.GetImageFormat(),
            .swapchain_images = static_cast<u32>(swapchain.GetImageCount()),
        });
    }
#endif
    PresentRecord record{
        .generation = swapchain.Generation(),
        .id = host_vsync && swapchain.WaitsForDisplay() ? ++last_present_id : 0,
    };
    VideoCommon::BackWatch::Step("present: flip");
    record.accepted = swapchain.Present(render_semaphore, record.id);
    ++present_count;
    if (scanout_capture.shot != nullptr || !scanout_capture.sums.empty()) [[unlikely]] {
        CaptureScanout(frame);
    }
    // The overlay's F: every frame that went to the display (headless/hud.h).
    Eden::CountPresentedFrame();
    VideoCommon::BackWatch::Step("present: flipped");
    if (record.accepted && frame->replay_image && !accepted_replay_image) {
        accepted_replay_image = true;
        Core::NvnHook::TraceStartup("first replay image accepted by host swapchain");
    }
#ifdef EGLANTINE_STREAMLINE
    if (frame->frame_gen) {
        Streamline::FrameGenAfterPresent(frame->frame_gen_frame.index);
    }
#endif
    if (record.id == 0) {
        return;
    }
    {
        std::scoped_lock lock{wait_mutex};
        wait_queue.push_back(record);
    }
    wait_cv.notify_one();
}

bool PresentManager::StartPresentCapture(u32 frames, u32 width, u32 height) {
    if (frames == 0 || width == 0 || height == 0) {
        return false;
    }
    std::scoped_lock lock{present_capture.mutex};
    present_capture.want_width = width;
    present_capture.want_height = height;
    present_capture.remaining.store(frames);
    return true;
}

bool PresentManager::NextPresentCapture(VideoCore::RendererBase::PresentPicture& picture) {
    auto& capture = present_capture;
    std::scoped_lock lock{capture.mutex};
    if (capture.slot.empty() || capture.slot[capture.read].state != 2) {
        return false;
    }
    const auto& slot = capture.slot[capture.read];
    const size_t bytes = size_t{capture.width} * capture.height * 4;
    capture.buffer.Invalidate();
    const u8* const source = capture.buffer.Mapped().data() + capture.read * bytes;
    picture.pixels.resize(bytes);
    if (capture.format == VK_FORMAT_R8G8B8A8_UNORM || capture.format == VK_FORMAT_R8G8B8A8_SRGB) {
        for (size_t i = 0; i < bytes; i += 4) {
            picture.pixels[i] = source[i + 2];
            picture.pixels[i + 1] = source[i + 1];
            picture.pixels[i + 2] = source[i];
            picture.pixels[i + 3] = 255;
        }
    } else {
        std::memcpy(picture.pixels.data(), source, bytes);
    }
    picture.present = slot.present;
    picture.guest_frame = slot.guest_frame;
    picture.time_ns = slot.time_ns;
    picture.lost = capture.lost;
    picture.record_ns = capture.record_ns;
    capture.slot[capture.read].state = 0;
    capture.read = (capture.read + 1) % static_cast<u32>(capture.slot.size());
    return true;
}

void PresentManager::RecordPresentCapture(vk::CommandBuffer cmdbuf, Frame* frame) {
    // EDEN_SHOT_PRESENT_RING pictures (32) wait in the ring for the screenshot thread: 16 MiB of
    // readback memory at 480x270, kept from the first capture on.
    static const u32 ring = [] {
        const char* const text = std::getenv("EDEN_SHOT_PRESENT_RING");
        const long value = text != nullptr ? std::strtol(text, nullptr, 10) : 32;
        return static_cast<u32>(std::clamp<long>(value, 4, 512));
    }();
    const auto began = std::chrono::steady_clock::now();
    auto& capture = present_capture;
    std::scoped_lock lock{capture.mutex};
    const VkFormat format = frame->image_format;
    const bool four_bytes = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB ||
                            format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
    if (!four_bytes || !frame->image) {
        capture.remaining.store(0); // (an HDR frame: not captured)
        return;
    }
    if (!capture.image || capture.format != format || capture.width != capture.want_width ||
        capture.height != capture.want_height) {
        for (const auto& slot : capture.slot) {
            if (slot.state != 0) {
                ++capture.lost; // (pictures of the size before still wait: not this present)
                return;
            }
        }
        capture.format = format;
        capture.width = capture.want_width;
        capture.height = capture.want_height;
        capture.image = memory_allocator.CreateImage({
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = {.width = capture.width, .height = capture.height, .depth = 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
        capture.buffer = memory_allocator.CreateBuffer(
            VkBufferCreateInfo{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = VkDeviceSize{capture.width} * capture.height * 4 * ring,
                .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            MemoryUsage::Download);
        capture.slot.assign(ring, {});
        capture.write = capture.read = 0;
        LOG_INFO(Render_Vulkan, "Present capture: {}x{} pictures of VkFormat {} in a ring of {}",
                 capture.width, capture.height, static_cast<int>(format), ring);
    }
    auto& slot = capture.slot[capture.write];
    if (slot.state != 0 || frame->capture_slot >= 0) {
        ++capture.lost; // the ring is full: the screenshot thread is behind
        return;
    }
    const auto barrier = [&](VkImageLayout from, VkImageLayout to) {
        return VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = from,
            .newLayout = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *capture.image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
    };
    const VkDeviceSize bytes = VkDeviceSize{capture.width} * capture.height * 4;
    const VkBufferImageCopy copy{
        .bufferOffset = bytes * capture.write,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .imageOffset{.x = 0, .y = 0, .z = 0},
        .imageExtent{.width = capture.width, .height = capture.height, .depth = 1},
    };
    // (the image's old content is not wanted: from UNDEFINED each time)
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
    cmdbuf.BlitImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *capture.image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     MakeImageBlit(static_cast<s32>(frame->width), static_cast<s32>(frame->height),
                                   static_cast<s32>(capture.width), static_cast<s32>(capture.height)),
                     VK_FILTER_LINEAR);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
    cmdbuf.CopyImageToBuffer(*capture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *capture.buffer,
                             copy);
    slot.state = 1;
    slot.present = present_count + 1;
    slot.guest_frame = frame->guest_frame;
    slot.time_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(began.time_since_epoch()).count());
    frame->capture_slot = static_cast<s32>(capture.write);
    capture.write = (capture.write + 1) % ring;
    capture.remaining.fetch_sub(1);
    capture.record_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - began)
                                              .count());
}

bool PresentManager::RequestScanoutCapture(VideoCore::RendererBase::ScanoutShot* shot,
                                           u32 out_width, u32 out_height) {
    if (use_present_thread || shot == nullptr || out_width == 0 || out_height == 0) {
        return false;
    }
    scanout_capture.shot = shot;
    scanout_capture.out_width = out_width;
    scanout_capture.out_height = out_height;
    return true;
}

bool PresentManager::ReadImageBack(VkImage image, VkImageLayout layout, VkExtent2D extent,
                                   VkBuffer buffer) {
    auto& capture = scanout_capture;
    auto& dld = device.GetLogical();
    if (!capture.fence) {
        capture.cmdbuf = vk::CommandBuffer{cmdpool.Allocate(1)[0], device.GetDispatchLoader()};
        capture.fence = dld.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
    }
    const auto barrier = [&](VkImageLayout from, VkImageLayout to) {
        return VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = from,
            .newLayout = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
    };
    const VkBufferImageCopy copy{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .imageOffset{.x = 0, .y = 0, .z = 0},
        .imageExtent{.width = extent.width, .height = extent.height, .depth = 1},
    };
    const vk::CommandBuffer cmdbuf{capture.cmdbuf};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           barrier(layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
    cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, copy);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                           barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout));
    cmdbuf.End();
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    {
        std::scoped_lock submit_lock{scheduler.submit_mutex};
        if (device.GetGraphicsQueue().Submit(submit_info, *capture.fence) != VK_SUCCESS) {
            return false;
        }
    }
    void(capture.fence.Wait());
    capture.fence.Reset();
    return true;
}

// A diagnostic (EDEN_SHOT_SOURCE): the GPU is waited for twice or three times here, and up to
// 66 MiB of readback buffers are kept from the first capture on.
void PresentManager::CaptureScanout(Frame* frame) {
    namespace Noise = VideoCore::FrameNoise;
    static constexpr u32 Block = 64;
    const auto four_bytes = [](VkFormat format) {
        return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB ||
               format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
    };
    const auto red_first = [](VkFormat format) {
        return format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
    };
    const auto block_sums = [](const u8* pixels, VkExtent2D extent, std::vector<u64>& sums) {
        const u32 across = (extent.width + Block - 1) / Block;
        sums.assign(std::size_t{across} * ((extent.height + Block - 1) / Block), 0);
        for (u32 y = 0; y < extent.height; ++y) {
            const u32* row = reinterpret_cast<const u32*>(pixels + std::size_t{y} * extent.width * 4);
            u64* const line = sums.data() + std::size_t{y / Block} * across;
            for (u32 x = 0; x < extent.width; ++x) {
                // (position-dependent, so two pixels changing places count)
                line[x / Block] += u64{row[x] & 0xffffffU} * ((x % Block) * 131 + (y % Block) + 1);
            }
        }
    };
    auto& capture = scanout_capture;
    auto* const shot = std::exchange(capture.shot, nullptr);
    const VkExtent2D extent = swapchain.GetExtent();
    const VkFormat format = swapchain.GetImageFormat();
    const u32 index = static_cast<u32>(swapchain.GetImageIndex());
    const VkDeviceSize size = VkDeviceSize{extent.width} * extent.height * 4;
    const auto buffer_of = [&](vk::Buffer& buffer, VkDeviceSize& held, VkDeviceSize wanted) {
        if (!buffer || held != wanted) {
            buffer = memory_allocator.CreateBuffer(
                VkBufferCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .size = wanted,
                    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                    .queueFamilyIndexCount = 0,
                    .pQueueFamilyIndices = nullptr,
                },
                MemoryUsage::Download);
            held = wanted;
        }
    };
    // The frame's copy into the swapchain image is done on the GPU from here on.
    void(frame->present_done.Wait());
    if (!four_bytes(format) || size == 0) {
        capture.sums.clear();
        return;
    }
    buffer_of(capture.scanout_buffer, capture.scanout_size, size);

    // The image of the capture one present ago: has anything written it since?
    s32 changed = -1;
    u32 changed_index = 0;
    std::vector<u64> now;
    if (!capture.sums.empty() && capture.sums_present + 1 == present_count &&
        capture.sums_generation == swapchain.Generation() &&
        capture.sums_extent.width == extent.width && capture.sums_extent.height == extent.height) {
        changed_index = capture.sums_index;
        if (capture.sums_index == index) {
            // The swapchain handed out the image it was given one present ago.
            changed = static_cast<s32>(capture.sums.size());
        } else if (ReadImageBack(swapchain.GetImageIndex(capture.sums_index),
                                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, extent, *capture.scanout_buffer)) {
            capture.scanout_buffer.Invalidate();
            block_sums(capture.scanout_buffer.Mapped().data(), extent, now);
            changed = 0;
            for (std::size_t i = 0; i < now.size(); ++i) {
                changed += now[i] != capture.sums[i];
            }
        }
        if (changed > 0) {
            LOG_WARNING(Render_Vulkan,
                        "Scanout capture: swapchain image {} changed in {} of {} blocks between "
                        "its present and the next (to image {})",
                        capture.sums_index, changed, capture.sums.size(), index);
        }
    }
    capture.sums.clear();
    if (shot == nullptr) {
        return;
    }
    shot->changed_while_shown = changed;
    shot->changed_index = changed_index;
    shot->pixels.clear();
    shot->compared = false;
    if (!ReadImageBack(swapchain.CurrentImage(), VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, extent,
                       *capture.scanout_buffer)) {
        return;
    }
    capture.scanout_buffer.Invalidate();
    const u8* const scanout = capture.scanout_buffer.Mapped().data();
    if (static bool told{}; !std::exchange(told, true)) {
        LOG_INFO(Render_Vulkan,
                 "Scanout capture: swapchain images {}x{} VkFormat {} ({} of them), the composed "
                 "frame {}x{} VkFormat {}, copied by a {}",
                 extent.width, extent.height, static_cast<int>(format), swapchain.GetImageCount(),
                 frame->width, frame->height, static_cast<int>(frame->image_format),
                 transfer_mode == TransferMode::Blit ? "blit" : "copy");
    }
    const std::size_t stride = std::size_t{extent.width} * 4;
    shot->width = extent.width;
    shot->height = extent.height;
    shot->image_index = index;
    const Noise::Noise scanout_noise = Noise::Measure(scanout, extent.width, extent.height, stride, 16);
    shot->scanout_blocks = scanout_noise.blocks;
    shot->scanout_over24 = scanout_noise.over24;
    shot->scanout_over40 = scanout_noise.over40;
    shot->pixels.resize(std::size_t{capture.out_width} * capture.out_height * 4);
    Noise::Shrink(scanout, extent.width, extent.height, stride, red_first(format),
                  shot->pixels.data(), capture.out_width, capture.out_height);
    block_sums(scanout, extent, capture.sums);
    capture.sums_index = index;
    capture.sums_extent = extent;
    capture.sums_generation = swapchain.Generation();
    capture.sums_present = present_count;

    // The frame the renderer composed, which the present copied: still whole (it is handed out
    // again by GetRenderFrame, after this).
    if (!four_bytes(frame->image_format) || !frame->image) {
        return;
    }
    const VkExtent2D frame_extent{frame->width, frame->height};
    buffer_of(capture.frame_buffer, capture.frame_size,
              VkDeviceSize{frame->width} * frame->height * 4);
    if (!ReadImageBack(*frame->image, VK_IMAGE_LAYOUT_GENERAL, frame_extent, *capture.frame_buffer)) {
        return;
    }
    capture.frame_buffer.Invalidate();
    const u8* const composed = capture.frame_buffer.Mapped().data();
    const std::size_t frame_stride = std::size_t{frame->width} * 4;
    const Noise::Noise frame_noise =
        Noise::Measure(composed, frame->width, frame->height, frame_stride, 16);
    shot->frame_blocks = frame_noise.blocks;
    shot->frame_over24 = frame_noise.over24;
    shot->frame_over40 = frame_noise.over40;
    if (frame->width != extent.width || frame->height != extent.height) {
        return; // (the present scales: nothing to compare pixel by pixel)
    }
    const Noise::Difference difference =
        Noise::Compare(scanout, stride, composed, frame_stride, extent.width, extent.height,
                       red_first(format) != red_first(frame->image_format), 8, Block);
    shot->compared = true;
    shot->differing = difference.differing;
    shot->compared_pixels = difference.pixels;
    shot->bad_blocks = difference.bad_blocks;
    shot->largest = difference.largest;
}

void PresentManager::WaitForDisplay() {
    if (last_present_id < 2 || !swapchain.WaitsForDisplay() ||
        display_silent.load(std::memory_order_acquire)) {
        return;
    }
    // Long enough for any refresh rate, short enough that a window that shows nothing does not
    // stall presentation.
    constexpr std::chrono::milliseconds Timeout{100};
    const u64 target = last_present_id - 1;
    {
        std::unique_lock lock{shown_mutex};
        if (!shown_cv.wait_for(lock, Timeout, [this, target] {
                return completed_present_id.load(std::memory_order_acquire) >= target;
            })) {
            display_silent.store(true, std::memory_order_release);
            return;
        }
    }
    if (shown_present_id.load(std::memory_order_acquire) < target) {
        return;
    }
    // The present before the last is on screen: the game may start its next frame, once the FPS
    // limit allows it. This thread holds its next present until then on purpose: the game has
    // nothing new to show before that start, and the frame after it is acquired right behind it.
    const auto start = VideoCore::HostVsync::NextStart(std::chrono::steady_clock::now());
    if (!start) {
        return;
    }
    WaitUntil(*start);
    VideoCore::HostVsync::StartFrame();
}

void PresentManager::PresentWaitThread(std::stop_token token) {
    Common::SetCurrentThreadName("VulkanPresentWait");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    // Vulkan allows no acquire or present on a swapchain during a present wait, so the swapchain
    // locks them out for each wait: short waits, which an acquire or a present gets in between
    // (it waits 1 ms at most), until the present is shown or counts as not shown.
    constexpr u64 WaitSliceNs = 1'000'000;
    constexpr std::chrono::milliseconds WaitLimit{100};
    while (!token.stop_requested()) {
        PresentRecord record{};
        {
            std::unique_lock lock{wait_mutex};
            if (!wait_cv.wait(lock, token, [this] { return !wait_queue.empty(); })) {
                break;
            }
            record = wait_queue.front();
            wait_queue.pop_front();
            // While the display shows nothing, only the newest present is worth waiting for.
            if (display_silent.load(std::memory_order_acquire) && !wait_queue.empty()) {
                continue;
            }
        }
        // Only the id of an accepted present can be waited for. One the driver refused (an
        // out of date swapchain) went through the queue in order and counts as gone.
        const auto began = std::chrono::steady_clock::now();
        VkResult result = record.accepted ? VK_TIMEOUT : VK_ERROR_OUT_OF_DATE_KHR;
        while (result == VK_TIMEOUT && !token.stop_requested() &&
               std::chrono::steady_clock::now() - began < WaitLimit) {
            result = swapchain.WaitForPresent(record.generation, record.id, WaitSliceNs);
        }
        // A present to a swapchain that is gone (VK_ERROR_OUT_OF_DATE_KHR), or that the driver
        // refused, holds nothing back: the game's next frame starts as after a shown one, without
        // a pause at each recreation.
        const bool shown = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
        const bool gone = result == VK_ERROR_OUT_OF_DATE_KHR;
        {
            std::scoped_lock lock{shown_mutex};
            completed_present_id.store(record.id, std::memory_order_release);
            if (shown || gone) {
                shown_present_id.store(record.id, std::memory_order_release);
            }
            if (shown) {
                display_silent.store(false, std::memory_order_release);
            } else if (!gone) {
                // Not shown in time, or no present waits (a driver that ignored the timeout).
                display_silent.store(true, std::memory_order_release);
            }
        }
        shown_cv.notify_all();
    }
}

} // namespace Vulkan
