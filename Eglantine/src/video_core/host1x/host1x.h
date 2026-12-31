// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/container/unordered_map.h"
#include <atomic>
#include <unordered_map>
#include <variant>

#include "common/common_types.h"

// fd types?
#include "video_core/host1x/nvdec.h"
#include "video_core/host1x/vic.h"

#include "common/address_space.h"
#include "video_core/cdma_pusher.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/memory_manager.h"

namespace Core {
class System;
} // namespace Core

namespace FFmpeg {
class Frame;
} // namespace FFmpeg

namespace Tegra::Host1x {
class Nvdec;

class FrameQueue {
public:
    struct FrameDevice {
        std::deque<std::pair<u64, std::shared_ptr<FFmpeg::Frame>>> m_presentation_order;
        // The picture each surface holds, the newest last: one stays until its surface is decoded into again
        std::deque<std::pair<u64, std::shared_ptr<FFmpeg::Frame>>> m_decode_order;
    };

    void Open(s32 fd) {
        std::scoped_lock l{m_mutex};
        m_frame_devices.insert_or_assign(fd, FrameDevice{});
    }

    void Close(s32 fd) {
        std::scoped_lock l{m_mutex};
        m_frame_devices.erase(fd);
    }

    s32 VicFindNvdecFdFromOffset(u64 search_offset) {
        std::scoped_lock l{m_mutex};
        for (auto const& [fd, dev] : m_frame_devices) {
            for (auto const& [offset, frame] : dev.m_presentation_order)
                if (offset == search_offset)
                    return fd;
            for (auto const& [offset, frame] : dev.m_decode_order)
                if (offset == search_offset)
                    return fd;
        }
        return -1;
    }

    void PushPresentOrder(s32 fd, u64 offset, std::shared_ptr<FFmpeg::Frame>&& frame) {
        std::scoped_lock l{m_mutex};
        if (auto const it = m_frame_devices.find(fd); it != m_frame_devices.end()) {
            if (it->second.m_presentation_order.size() >= MAX_PRESENT_QUEUE)
                it->second.m_presentation_order.pop_front();
            it->second.m_presentation_order.emplace_back(offset, std::move(frame));
        }
    }

    void PushDecodeOrder(s32 fd, u64 offset, std::shared_ptr<FFmpeg::Frame>&& frame) {
        std::scoped_lock l{m_mutex};
        if (auto const it = m_frame_devices.find(fd); it != m_frame_devices.end()) {
            auto& pictures = it->second.m_decode_order;
            std::erase_if(pictures, [offset](const auto& picture) { return picture.first == offset; });
            pictures.emplace_back(offset, std::move(frame));
            if (pictures.size() > MAX_DECODE_PICTURES) {
                pictures.pop_front();
            }
        }
    }

    std::shared_ptr<FFmpeg::Frame> GetFrame(s32 fd, u64 offset) {
        if (fd != -1) {
            std::scoped_lock l{m_mutex};
            if (auto const it = m_frame_devices.find(fd); it != m_frame_devices.end()) {
                if (it->second.m_presentation_order.size() > 0)
                    return GetPresentOrderLocked(fd);
                if (it->second.m_decode_order.size() > 0)
                    return GetDecodeOrderLocked(fd, offset);
            }
        }
        return {};
    }

    /// Pictures asked for by an address nothing was decoded into (EDEN_VIDEO's line)
    u64 NotThere() {
        std::scoped_lock l{m_mutex};
        return m_not_there;
    }

private:
    std::shared_ptr<FFmpeg::Frame> GetPresentOrderLocked(s32 fd) {
        if (auto const it = m_frame_devices.find(fd); it != m_frame_devices.end()) {
            auto frame = std::move(it->second.m_presentation_order.front().second);
            it->second.m_presentation_order.pop_front();
            return frame;
        }
        return {};
    }

    std::shared_ptr<FFmpeg::Frame> GetDecodeOrderLocked(s32 fd, u64 offset) {
        if (auto const it = m_frame_devices.find(fd); it != m_frame_devices.end()) {
            for (auto const& [surface, frame] : it->second.m_decode_order) {
                if (surface == offset) {
                    return frame;
                }
            }
            ++m_not_there;
            return it->second.m_decode_order.back().second; // no surface of that address: the newest
        }
        return {};
    }

    std::mutex m_mutex{};
    ::Common::unordered_map<s32, FrameDevice> m_frame_devices;
    u64 m_not_there{};

    static constexpr size_t MAX_PRESENT_QUEUE = 100;
    static constexpr size_t MAX_DECODE_PICTURES = 32;
};

enum class ChannelType : u32 {
    MsEnc = 0,
    VIC = 1,
    GPU = 2,
    NvDec = 3,
    Display = 4,
    NvJpg = 5,
    TSec = 6,
    Max = 7,
};

class Host1x {
public:
    explicit Host1x(Core::System& system);
    ~Host1x();

    Core::System& System() {
        return system;
    }

    SyncpointManager& GetSyncpointManager() {
        return syncpoint_manager;
    }

    const SyncpointManager& GetSyncpointManager() const {
        return syncpoint_manager;
    }

    Tegra::MaxwellDeviceMemoryManager& MemoryManager() {
        return memory_manager;
    }

    const Tegra::MaxwellDeviceMemoryManager& MemoryManager() const {
        return memory_manager;
    }

    Common::FlatAllocator<u32, 0, 32>& Allocator() {
        return allocator;
    }

    const Common::FlatAllocator<u32, 0, 32>& Allocator() const {
        return allocator;
    }

    void StartDevice(s32 fd, ChannelType type, u32 syncpt);
    void StopDevice(s32 fd, ChannelType type);

    /// Whether fd indexes the devices. One past them has no device (StartDevice refuses it).
    [[nodiscard]] bool ValidFd(s32 fd) const {
        return fd >= 0 && static_cast<size_t>(fd) < devices.size();
    }

    void PushEntries(s32 fd, ChCommandHeaderList&& entries) {
        if (!ValidFd(fd)) {
            return;
        }
        if (auto const nvdec = std::get_if<Tegra::Host1x::Nvdec>(&devices[fd])) {
            nvdec->PushEntries(std::move(entries));
        } else if (auto const vic = std::get_if<Tegra::Host1x::Vic>(&devices[fd])) {
            vic->PushEntries(std::move(entries));
        }
    }

    /// EglantinePS5: NVN direct mode is told of every range VIC writes through the GMMU (a
    /// decoded frame into an NVN texture's pool, mapped by its nvmap handle): the direct
    /// renderer's copy of the texture is uploaded again (core/nvn_hook.cpp). Any thread.
    using VideoWriteObserver = void (*)(GPUVAddr address, u64 size);
    void SetVideoWriteObserver(VideoWriteObserver observer) {
        video_write_observer.store(observer, std::memory_order_release);
    }
    void NotifyVideoWrite(GPUVAddr address, u64 size) const {
        if (const auto observer = video_write_observer.load(std::memory_order_acquire)) {
            observer(address, size);
        }
    }

    Core::System& system;
    std::atomic<VideoWriteObserver> video_write_observer{};
    SyncpointManager syncpoint_manager;
    Tegra::MaxwellDeviceMemoryManager memory_manager;
    Tegra::MemoryManager gmmu_manager;
    Common::FlatAllocator<u32, 0, 32> allocator;
    FrameQueue frame_queue;
    std::array<std::variant<
        std::monostate,
        Tegra::Host1x::Nvdec,
        Tegra::Host1x::Vic
    >, 1024> devices;
#ifdef LICHII_LEGACY
    std::once_flag nvdec_first_init;
    std::once_flag vic_first_init;
#endif
};

} // namespace Tegra::Host1x
