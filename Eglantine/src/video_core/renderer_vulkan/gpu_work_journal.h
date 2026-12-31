// SPDX-License-Identifier: GPL-3.0-or-later

// The last compute dispatches and large draws, by the GPU tick (submission) they were recorded in.
// When the GPU is lost (a submission that has not finished in the driver's 10 s), the ones of the
// ticks that never finished are logged: which shader, how many work groups or vertices, direct or
// indirect. A racing game lost the GPU 45 s in, as a race loaded, three runs out of three, with
// nothing in the log to say what the stuck submission held.
#pragma once

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan::GpuWorkJournal {

// Texture cache work (Upload..Accelerated): `shader` is the image's GPU address, a/b/c its width,
// height and format.
enum class Kind : u8 {
    Dispatch,
    DispatchIndirect,
    Draw,
    DrawIndirect,
    Upload,
    Download,
    Copy,
    Blit,
    Reinterpret,
    ClearTiles,
    BindTiles,
    BindLayers,
    Accelerated,
    MeshDraw,         // a native task/mesh draw: a = workgroups, b = 1 with a task program
    MeshDrawEmulated, // the mesh emulation's draw: a = workgroups, b = vertices per workgroup
};

struct Entry {
    u64 tick;
    u64 shader;  // the compute shader, or a draw's fragment shader
    u64 shader2; // a draw's vertex shader
    u32 a, b, c; // work groups x/y/z, or count/instances/first
    Kind kind;
};

inline constexpr std::size_t Size = 8192;

struct Ring {
    std::array<Entry, Size> entries{};
    std::atomic<u64> next{};
};

inline Ring& Get() {
    static Ring ring;
    return ring;
}

// EDEN_GPU_BREADCRUMBS=1: the GPU writes each piece of work's number to host memory as it
// starts (marks[1], top of pipe) and once everything before it has finished (marks[0], bottom of
// pipe), with VK_AMD_buffer_marker. After a device loss the report shows where the GPU stopped.
inline bool BreadcrumbsWanted() {
    static const bool wanted = [] {
        const char* value = std::getenv("EDEN_GPU_BREADCRUMBS");
        return value != nullptr && value[0] == '1';
    }();
    return wanted;
}
inline VkBuffer g_mark_buffer = VK_NULL_HANDLE;
inline volatile u32* g_marks = nullptr;

// From the GPU thread: one piece of work in the submission `tick`. Returns its number.
inline u64 Note(u64 tick, Kind kind, u64 shader, u32 a, u32 b, u32 c) {
    auto& ring = Get();
    const u64 index = ring.next.fetch_add(1, std::memory_order_relaxed);
    ring.entries[index % Size] = Entry{tick, shader, 0, a, b, c, kind};
    return index;
}

// With the breadcrumbs, every command the scheduler's worker records gets a number too, written as
// it starts (marks[4]) and once it and all before it finished (marks[5]); the ring keeps each
// number's command type (its vtable address, eboot-relative: symbolize as DATA) and the newest
// piece of work then. A hang between two pieces of work then names the command it stopped in.
struct CommandMark {
    u32 seq;
    u64 vtable;
    u64 work;
};
inline constexpr std::size_t CommandRingSize = 4096;
inline std::array<CommandMark, CommandRingSize> g_command_ring{};
inline u32 g_command_seq = 0;
// The presentation's own submissions (the blit to the swapchain), numbered: marks[6] as one
// starts, marks[7] when it and all before it finished.
inline std::atomic<u32> g_present_seq{0};

// From the scheduler's worker, before recording `command` (a polymorphic object).
inline u32 NoteCommand(const void* command) {
    const u32 seq = ++g_command_seq;
    const u64 next = Get().next.load(std::memory_order_relaxed);
    g_command_ring[seq % CommandRingSize] =
        CommandMark{seq, *static_cast<const u64*>(command), next ? next - 1 : 0};
    return seq;
}

// Note plus the breadcrumbs (EDEN_GPU_BREADCRUMBS) recorded before the work.
template <typename Scheduler>
inline u64 NoteWork(Scheduler& scheduler, Kind kind, u64 shader, u32 a, u32 b, u32 c) {
    const u64 index = Note(scheduler.CurrentTick(), kind, shader, a, b, c);
    if (const VkBuffer buffer = g_mark_buffer; buffer != VK_NULL_HANDLE) {
        scheduler.Record([buffer, mark = static_cast<u32>(index)](vk::CommandBuffer cmdbuf) {
            cmdbuf.WriteBufferMarkerAMD(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, buffer, 0, mark);
            cmdbuf.WriteBufferMarkerAMD(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, buffer, 4, mark);
        });
    }
    return index;
}

// A draw's shaders, once its pipeline is known.
inline void SetShaders(u64 index, u64 fragment, u64 vertex) {
    auto& ring = Get();
    Entry& e = ring.entries[index % Size];
    e.shader = fragment;
    e.shader2 = vertex;
}

// A draw found to be a mesh draw once its pipeline is known: its kind and arguments.
inline void SetMeshDraw(u64 index, bool emulated, u32 groups, u32 detail, u32 pipeline_low) {
    auto& ring = Get();
    Entry& e = ring.entries[index % Size];
    e.kind = emulated ? Kind::MeshDrawEmulated : Kind::MeshDraw;
    e.a = groups;
    e.b = detail;
    e.c = pipeline_low;
}

// After a device loss waiting for `tick`: the work of the ticks from `first_unfinished` on.
inline void Report(u64 first_unfinished, u64 waited_tick) {
    static const char* const kNames[] = {"dispatch", "dispatch (indirect)", "draw", "draw (indirect)",
                                         "image upload", "image download", "image copy",
                                         "image blit", "image reinterpret", "sparse clear",
                                         "sparse tile bind", "sparse layer bind",
                                         "accelerated upload", "mesh draw (native)",
                                         "mesh draw (emulated)"};
    auto& ring = Get();
    const u64 end = ring.next.load(std::memory_order_relaxed);
    const u64 begin = end > Size ? end - Size : 0;
    u64 shown = 0, matching = 0;
    u64 largest_groups = 0;
    for (u64 i = begin; i < end; ++i) {
        const Entry& e = ring.entries[i % Size];
        if (e.tick < first_unfinished) {
            continue;
        }
        ++matching;
        if (e.kind == Kind::Dispatch) {
            const u64 groups = u64{e.a} * e.b * e.c;
            largest_groups = groups > largest_groups ? groups : largest_groups;
        }
    }
    LOG_CRITICAL(Render_Vulkan,
                 "GPU work journal: {} recorded pieces of work in ticks {}..{} (waited for {}); "
                 "largest direct dispatch {} work groups",
                 matching, first_unfinished, end ? ring.entries[(end - 1) % Size].tick : 0, waited_tick,
                 largest_groups);
    if (g_marks != nullptr) {
        // Numbers are 32 bits on the GPU: widen them next to the ring's newest.
        const auto widen = [end](u32 mark) {
            const u64 full = (end & ~u64{0xffffffff}) | mark;
            return full > end ? full - (u64{1} << 32) : full;
        };
        const u64 finished_mark = widen(g_marks[0]);
        const u64 started_mark = widen(g_marks[1]);
        LOG_CRITICAL(Render_Vulkan,
                     "GPU breadcrumbs: everything before work #{} finished; work #{} started "
                     "(newest recorded #{})",
                     finished_mark, started_mark, end ? end - 1 : 0);
        LOG_CRITICAL(Render_Vulkan,
                     "GPU breadcrumbs: last dispatch command reached #{}, last dispatch finished "
                     "(with all before it) #{}",
                     widen(g_marks[2]), widen(g_marks[3]));
        {
            const u32 started_command = g_marks[4];
            const u32 finished_command = g_marks[5];
            LOG_CRITICAL(Render_Vulkan,
                         "GPU breadcrumbs: command #{} started, every command through #{} finished "
                         "(newest recorded #{}); vtables are eboot+ offsets",
                         started_command, finished_command, g_command_seq);
            LOG_CRITICAL(Render_Vulkan,
                         "GPU breadcrumbs: presentation blit #{} started, #{} finished, #{} "
                         "submitted",
                         g_marks[6], g_marks[7], g_present_seq.load(std::memory_order_relaxed));
            for (u32 seq = finished_command > 6 ? finished_command - 6 : 1;
                 seq <= started_command + 4 && seq <= g_command_seq; ++seq) {
                const CommandMark& mark = g_command_ring[seq % CommandRingSize];
                if (mark.seq != seq) {
                    continue;
                }
                LOG_CRITICAL(Render_Vulkan, "  {} command #{} vtable eboot+{:#x} after work #{}",
                             seq <= finished_command ? "done"
                                                     : (seq <= started_command ? "RUNNING" : "queued"),
                             seq, mark.vtable - 0x400000, mark.work);
            }
        }
        for (u64 i = finished_mark > 8 ? finished_mark - 8 : 0;
             i < end && i <= started_mark + 8 && i < finished_mark + 64; ++i) {
            if (end - i > Size) {
                continue;
            }
            const Entry& e = ring.entries[i % Size];
            LOG_CRITICAL(Render_Vulkan, "  {} #{} tick {} {} shader {:016x} vs {:016x} {} {} {}",
                         i < finished_mark ? "done" : (i <= started_mark ? "RUNNING" : "queued"), i,
                         e.tick, kNames[static_cast<int>(e.kind)], e.shader, e.shader2, e.a, e.b,
                         e.c);
        }
    }
    for (u64 i = begin; i < end && shown < 160; ++i) {
        const Entry& e = ring.entries[i % Size];
        if (e.tick < first_unfinished) {
            continue;
        }
        // The first 32 of the unfinished work, then the largest kinds only.
        const bool large = (e.kind == Kind::Dispatch && u64{e.a} * e.b * e.c >= 65536) ||
                           e.kind == Kind::DispatchIndirect || e.kind == Kind::DrawIndirect ||
                           (e.kind == Kind::Draw && u64{e.a} * (e.b ? e.b : 1) >= (u64{1} << 20));
        if (shown >= 120 && !large) {
            continue;
        }
        ++shown;
        LOG_CRITICAL(Render_Vulkan, "  tick {} {} shader {:016x} vs {:016x} {} {} {}", e.tick,
                     kNames[static_cast<int>(e.kind)], e.shader, e.shader2, e.a, e.b, e.c);
    }
}

} // namespace Vulkan::GpuWorkJournal
