// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <thread>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include "common/fs/path_util.h"

#include "common/logging.h"
#include "common/memory_detect.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/kernel/gap_notes.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/nx2_loop_probe.h"
#include "core/hle/kernel/nx2_thread_stats.h"
#include "core/hle/kernel/svc.h"
#include "core/arm/debug.h"
#include "common/thread.h"
#include "core/arm/symbols.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "core/nvn_direct_choice.h"
#include "core/nvn_host_pages.h"
#include "core/nvn_history_trace.h"
#include "core/nvn_hook.h"
#if !defined(__PROSPERO__) // not PS5
#else // PS5
#include "src/fastmem.h"
#include <x86intrin.h>
#endif // PS5
#include "core/hle/service/nx2_display_times.h"
#include "core/hle/service/nx2_image_layout.h"
#include "core/hle/service/nx2_native_image_lookup.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/nvn_direct_nvmap.h"
#include "core/hle/kernel/k_page_table.h"
#include "common/alignment.h"
#include "video_core/host1x/host1x.h"
#include "core/hle/service/nx2_present.h"
#include "core/nvn_present_line.h"
#include "video_core/framebuffer_config.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#ifdef LICHII_NVN_DIRECT
#include "video_core/nvn_direct/nvn_direct.h"
#include "video_core/nvn_direct/nvn_direct_nvrm.h"
// EglantinePS5 (measurement): a window present, for the replay's hitch report (vka_perf.c, DM_VK_HITCH_MS). Declared here: nvn_direct.h is in the shader-cache stamp
extern "C" void nvn_direct_hitch_window_present(void);
#endif
// EglantinePS5 (measurement): the 600-present report's window for the CPU time by thread group (headless/cpu_seconds.cpp,
// EDEN_CPU_SECONDS); weak: the PS5 executable has it
extern "C" void eden_cpu_seconds_window(double speed_pct) __attribute__((weak));

namespace Core::NvnHook {
namespace {
#if !defined(__PROSPERO__) // not PS5
inline void ReportStrictWrites() {}
#else // PS5
/// The console protects 16 KiB at once: a front-end write beside write-tracked pool pages opened
/// them with the written page (src/host_memory.cpp, Window64::FaultStrict). The replay takes them
/// as written, as a guest write to them would have had it do.
void ReportStrictWrites() {
    std::array<std::uint64_t, 64> pages;
    for (std::size_t count; (count = Eden::Fastmem::TakeStrictWrites(pages.data(), pages.size())) != 0;) {
#ifdef LICHII_NVN_DIRECT
        for (std::size_t i = 0; i < count; ++i) {
            nvn_direct_cpu_written(pages[i], 0x1000);
        }
#endif
    }
}
#endif // PS5

#if !defined(__PROSPERO__) // not PS5
struct CallScope {
    explicit CallScope(int) {}
};
inline void StallWatchPresent(Core::System&, u64) {}
#else // PS5
#include "core/nvn_stall_watch.inc"
// EDEN_NVN_CALL_TIMES=1: each NVN function's calls and host time a frame (TSC), logged with the 600-present line
const bool g_call_times = [] {
    const char* value = std::getenv("EDEN_NVN_CALL_TIMES");
    return value != nullptr && value[0] == '1';
}();
constexpr int CallTimeSlots = 4096;
std::array<std::atomic<u64>, CallTimeSlots> g_call_ticks{}, g_call_count{};
std::atomic<u64> g_entry_ticks{}, g_entry_count{};   // the whole DirectEntry (the hook's own cost around the calls)
// Each thread's totals, added to the shared ones every 1024 entries (shared atomics on every call cost as much as the calls)
struct CallTally {
    std::array<u64, CallTimeSlots> ticks{}, count{};
    u64 entry_ticks{}, entries{};
    std::vector<int> touched;
    std::unordered_map<u64, std::pair<u64, u64>> by_thread;   // guest thread id: hook ticks, entries
    void Flush() {
        for (const int slot : touched) {
            g_call_ticks[slot].fetch_add(ticks[slot], std::memory_order_relaxed);
            g_call_count[slot].fetch_add(count[slot], std::memory_order_relaxed);
            ticks[slot] = count[slot] = 0;
        }
        touched.clear();
        g_entry_ticks.fetch_add(entry_ticks, std::memory_order_relaxed);
        g_entry_count.fetch_add(entries, std::memory_order_relaxed);
        entry_ticks = entries = 0;
        std::scoped_lock lock{g_thread_tally_mutex};
        for (const auto& [id, v] : by_thread) {
            g_thread_tally[id].first += v.first;
            g_thread_tally[id].second += v.second;
        }
        by_thread.clear();
    }
    static inline std::mutex g_thread_tally_mutex;
    static inline std::unordered_map<u64, std::pair<u64, u64>> g_thread_tally;
};
thread_local CallTally* t_tally{};
CallTally& Tally() {
    if (t_tally == nullptr) t_tally = new CallTally();
    return *t_tally;
}
#endif // PS5


using Dynarmic::A64::BlockEntryHook;

constexpr u32 MaxSlots = 4096;
/// What the game gets for nvnDeviceGetProcAddress (not exported: games get it from
/// nvnBootstrapLoader): a lookup like nvnBootstrapLoader's.
constexpr u32 LookupSlot = 0;
/// Where a guest call the hook makes after an NVN call returns (CallGuest).
constexpr u32 GuestCallReturnSlot = 1;
constexpr u32 FirstNameSlot = 2;

struct Slot {
    /// The front end's slot (-1: no implementation, the stub answers 0) and whether the call
    /// leaves the JIT first (it may block: HaltedCallSvc).
    s32 front = -1;
    bool halts{};
    /// EglantinePS5: nvn_direct_implemented / nvn_direct_float_args of front, asked once (0 not yet, 1 no, 2 yes)
    mutable std::atomic<u8> implemented{}, floats{};
};

/// The calls that may block. They run from the kernel (RunHaltedCall), not inside the JIT's
/// callback: a kernel wait or signal there would switch fibers under a live Jit::Run.
constexpr std::array HaltingCalls{
    std::string_view{"nvnQueueSubmitCommands"}, std::string_view{"nvnQueuePresentTexture"},
    std::string_view{"nvnQueueFinish"},         std::string_view{"nvnSyncWait"},
    std::string_view{"nvnWindowAcquireTexture"}, std::string_view{"nvnQueueAcquireTexture"},
    std::string_view{"nvnMemoryPoolFinalize"},  std::string_view{"nvnTextureReadTexels"},
    std::string_view{"nvnTextureReadTexelsStrided"},
};

/// A direct present in the layer's frame history (ListFrameHistory): its frame number (the
/// numbering of GetLatestFrameNumber, from 1) and its guest ticks when the game queued it and when
/// it was shown (0 while it is not yet).
struct PresentedFrame {
    u64 number{};
    u64 queued_tick{};
    u64 latched_tick{}; ///< when the display took it (EglantinePS5)
    u64 shown_tick{};
};

/// How many presents nn::vi's layer history keeps: the SDK's ListFrameHistory answers this for a
/// null buffer.
constexpr size_t FrameHistorySize = 8;

struct State {
    u64 program_id{}; ///< DirectProgramId()
    std::map<u64, std::string> modules; ///< by base
    bool replay_started{};
    bool direct_ready{}; ///< nvn_direct_init ran
    bool first_image{};
    std::atomic<u64> halted_calls{};
    std::optional<Service::Nx2PresentBookkeeping> present;
    u64 presents{};

    Kernel::KProcess* process{};
    Core::System* system{};   // (EglantinePS5: the guest thread of a call, for EDEN_NVN_CALL_TIMES)
    /// Lichii's guest memory (its memfd and backing views, for the replay's pool imports)
    Common::HostMemory* host_memory{};
    u64 synthetic_base{};
    /// nvnBootstrapLoader, every module's export: an adventure game (Switch 1) exports it from a
    /// subsdk (nnSdkEn) and from nnSdk.
    std::vector<u64> bootstrap_entries;
    int sdk_major{-1}; ///< NintendoSDK major of the game's sdk (-1 unknown)
    u64 private0_address{};
    u64 private0_size{};

    std::array<Slot, MaxSlots> slots{};
    std::array<std::atomic<u64>, MaxSlots> stub_calls{};
    std::atomic<u32> slot_count{FirstNameSlot};

    std::mutex mutex; ///< slots' creation, lookups
    std::unordered_map<std::string, u32> slot_by_name;

    /// nn::vi::ListFrameHistory and nn::vi::GetLatestFrameNumber in the game's SDK (0: none),
    /// answered from the direct presents (ListFrameHistory, GetLatestFrameNumber)
    u64 list_frame_history{};
    u64 get_latest_frame_number{};
    std::mutex frames_mutex;
    std::array<PresentedFrame, FrameHistorySize> frames{}; ///< by number % FrameHistorySize
    u64 latest_frame{};
    Service::Nx2DisplayTimes display_times; ///< under frames_mutex, as the frames
    bool frame_history_logged{};

    /// EglantinePS5: the game's NVN driver's own functions of DriverNames (its lookup's answers,
    /// StartDriverLookup; 0 unknown), under mutex, and whether each was looked up; the
    /// nvnBootstrapLoader the game called last (the driver whose lookup answers).
    std::array<u64, 2> driver_functions{};
    std::array<bool, 2> driver_lookup_tried{};
    u64 last_bootstrap{};
};

/// EglantinePS5: the NVN names whose calls run the game's driver's own code (the NvRm sync
/// conversions, hle_nvn.c): the driver's lookup is run for them when the game resolves them.
constexpr std::array<std::string_view, 2> DriverNames{"nvnSyncGetNvRmSyncNVX",
                                                    "nvnSyncInitializeFromNvRmSyncNVX"};
[[maybe_unused]] int DriverNameIndex(std::string_view name) {
    for (size_t i = 0; i < DriverNames.size(); ++i) {
        if (DriverNames[i] == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// EDEN_NX2_NVN_DIRECT=0/1 overrides the nvn_direct_renderer setting for a launch.
std::optional<bool> DirectOverride() {
    const char* const value = std::getenv("EDEN_NX2_NVN_DIRECT");
    if (value == nullptr || (std::strcmp(value, "0") != 0 && std::strcmp(value, "1") != 0)) {
        return std::nullopt;
    }
    return value[0] == '1';
}

/// Whether this boot asks for the direct renderer (it may still fall back: Install).
bool DirectAsked() {
    return DirectOverride().value_or(Settings::values.nvn_direct_renderer.GetValue());
}

/// The boot's state, from Install to Uninstall (none unless the boot runs the direct renderer).
std::unique_ptr<State> g_state;
/// The direct renderer failed to start on the device in this process (DirectFailed).
bool g_replay_failed{};
bool g_not_reset{}; ///< an earlier boot's direct renderer state could not be reset (Uninstall)
bool g_relaunched{}; ///< this process was started for a game by a relaunch (MarkRelaunched)
RendererChoice g_choice{RendererChoice::SettingOff};

State* Get() {
    return g_state.get();
}

u64 SyntheticAddress(const State& state, u32 slot) {
    return state.synthetic_base + u64{slot} * 4;
}

bool IsBootstrap(const State& state, u64 address) {
    return std::ranges::find(state.bootstrap_entries, address) != state.bootstrap_entries.end();
}

BlockEntryHook HookOf(u64 pc) {
    const State* const state_pointer = Get();
    if (state_pointer == nullptr) {
        return BlockEntryHook::None;
    }
    const State& state = *state_pointer;
    if (IsBootstrap(state, pc)) {
        // nvnBootstrapLoader is answered here and the driver's never runs.
        return BlockEntryHook::Thunk;
    }
    if (pc != 0 && (pc == state.list_frame_history || pc == state.get_latest_frame_number)) {
        return BlockEntryHook::Thunk;
    }
    // EglantinePS5: three regions of stubs, MaxSlots each: the functions' own (what the game calls), the store blocks of the records the JIT writes,
    // and the callbacks those fall back to (the plain hook)
    const u64 region_bytes = u64{MaxSlots} * 4;
    const u64 rel = pc - state.synthetic_base;
    const u64 region = rel / region_bytes;
    if (pc >= state.synthetic_base && (pc & 3) == 0 && state.synthetic_base != 0 && region < 3 &&
        (rel % region_bytes) / 4 < state.slot_count.load(std::memory_order_acquire)) {
        if (region == 2) {
            return BlockEntryHook::Thunk;
        }
#ifdef LICHII_NVN_DIRECT
        // EglantinePS5: two pure functions the game calls ~6,500 times a frame (a racing game's race) are answered in the JIT's own code, without the
        // hook (the same arithmetic as hle_nvn.c's; EDEN_NVN_INLINE_HANDLES=0: through the hook)
        static const bool inline_handles = [] {
            const char* value = std::getenv("EDEN_NVN_INLINE_HANDLES");
            return value == nullptr || value[0] != '0';
        }();
        const int front = state.slots[(rel % region_bytes) / 4].front;
        // EDEN_NVN_INLINE_RECORDS=0: texture and uniform buffer binds through the hook
        static const bool inline_records = [] {
            const char* value = std::getenv("EDEN_NVN_INLINE_RECORDS");
            return value == nullptr || value[0] != '0';
        }();
        const bool records = inline_records && Dynarmic::A64::nvn_record_layout.region != 0;
        if (front >= 0 && nvn_direct_implemented(front)) {
            const std::string_view name = nvn_direct_name(front);
            if (records && name == "nvnCommandBufferBindTexture") {
                return region == 0 ? BlockEntryHook::BindTex1Check : BlockEntryHook::BindTex1Store;
            }
            if (records && name == "nvnCommandBufferBindUniformBuffer") {
                return region == 0 ? BlockEntryHook::BindUboCheck : BlockEntryHook::BindUboStore;
            }
            if (records && (name == "nvnCommandBufferCallCommands" || name == "nvnCommandBufferCopyCommands")) {
                return region == 0 ? BlockEntryHook::CallCheck : BlockEntryHook::CallStore;
            }
            if (const auto* described = Dynarmic::A64::nvn_templates[(rel % region_bytes) / 4]; records && described != nullptr) {
                if (described->type == 1 || described->type == 3) {
                    if (region == 0) return BlockEntryHook::Fields;
                } else {
                    return region == 0 ? BlockEntryHook::RecordCheck : BlockEntryHook::RecordStore;
                }
            }
        }
        if (region != 0) {
            return BlockEntryHook::Thunk;   // (a store block of a function without one: never reached)
        }
        if (inline_handles && front >= 0 && nvn_direct_implemented(front)) {
            const std::string_view name = nvn_direct_name(front);
            if (name == "nvnDeviceGetTextureHandle") return BlockEntryHook::TextureHandle;
            if (name == "nvnDeviceGetImageHandle") return BlockEntryHook::ImageHandle;
            // (hle_nvn.c's: the same 4 bits, its state object is the mask alone: chmask_st; a target past 7 is masked, not ignored)
            if (name == "nvnChannelMaskStateSetChannelMask") return BlockEntryHook::ChannelMask;
        }
#endif
        return BlockEntryHook::Thunk;
    }
    return BlockEntryHook::None;
}

/// The game's inline NVN encoding stays off: its commands come through the proc table (the driver
/// sets nvnPrivate0 to 1 only once its lookup ran, which it never does now; written at each lookup).
void ClearPrivate0(const State& state, Core::Memory::Memory& memory) {
    if (state.private0_address == 0) {
        return;
    }
    switch (state.private0_size) {
    case 1:
        memory.Write8(state.private0_address, 0);
        break;
    case 2:
        memory.Write16(state.private0_address, 0);
        break;
    case 8:
        memory.Write64(state.private0_address, 0);
        break;
    default:
        memory.Write32(state.private0_address, 0);
        break;
    }
}

/// The NintendoSDK major [begin, end) was built with, from its version string
/// ("NintendoSdk_nnSdk-7_3_2-Release", a variant name such as "Generic_" may precede the version):
/// -1 when it has none. Read as upstream's loader.c dm_sdk_major does, but a prerelease SDK 0.x
/// (an open-world game 1.6.0: "nnSdk-0_12_14") is 0, not unknown.
int SdkMajor(Core::Memory::Memory& memory, u64 begin, u64 end) {
    constexpr std::string_view Tag{"_nnSdk-"};
    constexpr std::string_view Sdk{"nintendosdk"};
    std::string bytes;
    for (u64 address = begin; address < end; address += Core::Memory::LICHII_PAGESIZE) {
        const u8* const page = memory.GetPointerSilent(Common::ProcessAddress{address});
        if (page == nullptr) {
            break;
        }
        bytes.append(reinterpret_cast<const char*>(page), Core::Memory::LICHII_PAGESIZE);
    }
    for (size_t at = bytes.find(Tag); at != std::string::npos; at = bytes.find(Tag, at + 1)) {
        if (at < Sdk.size() ||
            !std::ranges::equal(std::string_view{bytes}.substr(at - Sdk.size(), Sdk.size()), Sdk,
                                [](char a, char b) { return std::tolower(a) == b; })) {
            continue;
        }
        size_t version = at + Tag.size();
        while (version < bytes.size() && std::isalpha(static_cast<unsigned char>(bytes[version]))) {
            ++version;
        }
        if (version > at + Tag.size() && version < bytes.size() && bytes[version] == '_') {
            ++version;
        }
        if (version < bytes.size() && std::isdigit(static_cast<unsigned char>(bytes[version]))) {
            return std::atoi(bytes.c_str() + version);
        }
    }
    return -1;
}

bool ReadGuest(Core::Memory::Memory& memory, u64 address, void* out, size_t size) {
    auto* bytes = static_cast<u8*>(out);
    while (size != 0) {
        const size_t chunk = std::min<size_t>(size, 0x1000 - (address & 0xfff));
        const u8* const pointer = memory.GetPointerSilent(Common::ProcessAddress{address});
        if (pointer == nullptr) {
            return false;
        }
        std::memcpy(bytes, pointer, chunk);
        bytes += chunk;
        address += chunk;
        size -= chunk;
    }
    return true;
}

#ifdef LICHII_NVN_DIRECT
/// The answers of NVN2's own nvnDeviceGetInteger that are constants in its code, given to the front
/// end as device integers (dm_sdk_nvn2_item), read from the module at `base` that holds the driver
/// as upstream's loader.c nvn2_find_switch reads them. Its API and GPU code versions move with the
/// SDK and games check them: an adventure game (SDK 22.2.8) requires API 231.40 (main+0x346c118)
/// and otherwise makes no graphics system. The driver's switch over the items loads w0 with the
/// major first, then jumps through a byte table: mov w0, #231 / adr (the cases) / adrp + add (the
/// table) / ldrb / br, with cmp wN, #<last item> before it; a constant case is mov w0, #v; b.
/// Returns how many items it found.
u32 ReadNvn2Constants(Kernel::KProcess& process, u64 base) {
    Kernel::KMemoryInfo info{};
    Kernel::Svc::PageInfo page{};
    if (process.GetPageTable()
            .QueryInfo(std::addressof(info), std::addressof(page), base)
            .IsError()) {
        return 0;
    }
    const u64 text_end = info.GetSvcMemoryInfo().base_address + info.GetSvcMemoryInfo().size;
    const u64 end = GetInteger(Core::GetModuleEnd(&process, base)) + 1;
    std::vector<u32> words((end - base) / 4);
    if (text_end <= base || !ReadGuest(process.GetMemory(), base, words.data(), words.size() * 4)) {
        return 0;
    }
    const auto* const bytes = reinterpret_cast<const u8*>(words.data());
    const s64 text_size = static_cast<s64>(text_end - base);
    const s64 size = static_cast<s64>(words.size() * 4);
    // adr and adrp's signed 21-bit immediate
    const auto immediate = [](u32 word) {
        const s64 value = ((word >> 3) & 0x1ffffc) | ((word >> 29) & 3);
        return (value & 0x100000) != 0 ? value - 0x200000 : value;
    };
    for (s64 p = 8; p + 9 < text_size / 4; ++p) {
        if (words[p] != 0x52801ce0) { // mov w0, #231
            continue;
        }
        s64 table = -1, cases = -1, last = -1;
        bool ldrb = false, br = false;
        for (s64 q = p - 8; q <= p + 8; ++q) {
            const u32 word = words[q];
            if ((word & 0xffc0001f) == 0x7100001f) { // cmp wN, #imm
                last = (word >> 10) & 0xfff;
            } else if ((word & 0x9f000000) == 0x90000000 &&
                       (words[q + 1] & 0xffc00000) == 0x91000000) { // adrp + add
                table = ((q * 4) & ~s64{0xfff}) + immediate(word) * 4096 +
                        ((words[q + 1] >> 10) & 0xfff);
            } else if ((word & 0x9f000000) == 0x10000000) { // adr
                cases = q * 4 + immediate(word);
            } else if ((word & 0xffe0fc00) == 0x38606800) { // ldrb wK, [xT, xI]
                ldrb = true;
            } else if ((word & 0xfffffc1f) == 0xd61f0000) { // br
                br = true;
            }
        }
        if (last <= 1 || !ldrb || !br || table < text_size || table + last >= size || cases < 0 ||
            cases % 4 != 0 || cases + 255 * 4 + 8 > text_size) {
            continue;
        }
        u32 found = 0;
        for (s64 item = 0; item <= last; ++item) {
            const s64 at = cases / 4 + bytes[table + item];
            if ((words[at] & 0xffe0001f) == 0x52800000 &&     // mov w0, #imm16
                (words[at + 1] & 0xfc000000) == 0x14000000) { // b
                nvn_direct_set_device_integer(static_cast<unsigned>(item),
                                              static_cast<int>((words[at] >> 5) & 0xffff));
                ++found;
            }
        }
        return found;
    }
    return 0;
}
#endif

/// At Install: a slot per name the front end knows (upstream's names.txt) and, for NVN2, the
/// device integers that are constants in the driver's code.
void InstallDirect(State& state) {
#ifdef LICHII_NVN_DIRECT
    for (int front = 0; front < nvn_direct_name_count(); ++front) {
        const std::string name = nvn_direct_name(front);
        const u32 slot = state.slot_count.load(std::memory_order_relaxed);
        state.slots[slot].front = front;
        state.slots[slot].halts = std::ranges::find(HaltingCalls, name) != HaltingCalls.end();
        state.slots[slot].implemented.store(0, std::memory_order_relaxed);
        state.slots[slot].floats.store(0, std::memory_order_relaxed);
        if (state.slots[slot].halts && nvn_direct_float_args(front)) {
            LOG_CRITICAL(Core, "NVN direct: {} takes floats, which a halted call loses", name);
        }
        state.slot_by_name.emplace(name, slot);
        state.slot_count.store(slot + 1, std::memory_order_release);
    }
    // NVN2 is compiled into the module that exports nvnBootstrapLoader.
    u32 constants = 0;
    if (state.process->IsSwitch2()) {
        for (const u64 entry : state.bootstrap_entries) {
            constants = ReadNvn2Constants(*state.process,
                                          std::prev(state.modules.upper_bound(entry))->first);
            if (constants != 0) {
                break;
            }
        }
        if (constants == 0) {
            LOG_WARNING(Core, "NVN direct: NVN2's nvnDeviceGetInteger switch is not in the game's "
                              "driver: the device answers the newest versions known");
        }
    }
    LOG_INFO(Core,
             "NVN direct: the game's NVN driver is replaced: {} names in the front end, {} device "
             "integers from its code",
             state.slot_count.load() - FirstNameSlot, constants);
#endif
}

#ifdef LICHII_NVN_DIRECT
/// Direct mode: the slot answering `name` (a stub slot for a name the front end lacks).
u32 DirectSlotOf(State& state, const std::string& name) {
    if (name == "nvnDeviceGetProcAddress") {
        return LookupSlot;
    }
    if (const auto it = state.slot_by_name.find(name); it != state.slot_by_name.end()) {
        return it->second;
    }
    const u32 slot = state.slot_count.load(std::memory_order_relaxed);
    if (slot == MaxSlots) {
        return MaxSlots;
    }
    state.slots[slot].front = -1;
    state.slots[slot].halts = false;
    state.slots[slot].implemented.store(0, std::memory_order_relaxed);
    state.slots[slot].floats.store(0, std::memory_order_relaxed);
    state.slot_by_name.emplace(name, slot);
    state.slot_count.store(slot + 1, std::memory_order_release);
    LOG_WARNING(Core, "NVN direct: the game asks for {}, which the front end lacks: a stub", name);
    return slot;
}

/// nvn_direct_memory.map_view: the pages behind guest [address, address + size)
/// mapped once more at a range of their own, for the replay to import: each run of pages that lie
/// one after the other in the backing memory is one mapping of it (HostMemory::MapBackingView);
/// pages the guest has not mapped are zero pages of the view.
void* MapPoolView(void* context, u64 address, u64 size, u64* unmapped) {
    State& state = *static_cast<State*>(context);
    auto& memory = state.process->GetMemory();
    const u8* const backing_base = state.host_memory->BackingBasePointer();
    constexpr u64 PageSize = Core::Memory::LICHII_PAGESIZE;
    std::vector<Common::HostMemory::BackingRun> runs;
    for (u64 offset = 0; offset < size; offset += PageSize) {
        const u8* const backing = memory.GetPointerSilent(address + offset);
        if (backing == nullptr) {
            *unmapped += PageSize;
            continue;
        }
        if (backing < backing_base ||
            static_cast<size_t>(backing - backing_base) >= state.host_memory->BackingSize()) {
            LOG_ERROR(Core, "NVN direct: view of guest {:#x}+{:#x}: page {:#x} is outside the "
                      "backing memory", address, size, address + offset);
            return nullptr;
        }
        const size_t host_offset = static_cast<size_t>(backing - backing_base);
        if (!runs.empty() && runs.back().view_offset + runs.back().length == offset &&
            runs.back().host_offset + runs.back().length == host_offset) {
            runs.back().length += PageSize;
            continue;
        }
        runs.push_back({.view_offset = offset, .host_offset = host_offset, .length = PageSize});
    }
#if defined(__PROSPERO__) // PS5
    runs = JoinHostPages(runs, size, state.host_memory->BackingSize());
#endif
    u8* const view = state.host_memory->MapBackingView(size, runs);
    if (view == nullptr) {
        LOG_ERROR(Core, "NVN direct: no view of guest {:#x}+{:#x} ({} runs)", address, size,
                  runs.size());
#if !defined(__PROSPERO__) // not PS5
#else // PS5
        // Which memory it is, and how its pages lie in the backing (the console maps 16 KiB).
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page_info{};
        if (state.process->GetPageTable().QueryInfo(&info, &page_info, address).IsSuccess()) {
            LOG_ERROR(Core, "NVN direct: guest {:#x} is in block {:#x}+{:#x}, state {:#x}, permission {:#x}, attribute {:#x}",
                      address, info.m_address, info.m_size, static_cast<u32>(info.m_state),
                      static_cast<u32>(info.m_permission), static_cast<u32>(info.m_attribute));
        }
        for (size_t i = 0; i < runs.size() && i < 8; ++i) {
            LOG_ERROR(Core, "NVN direct:   run {}: view {:#x}, backing {:#x}, {:#x} bytes", i,
                      runs[i].view_offset, runs[i].host_offset, runs[i].length);
        }
#endif // PS5
    }
    return view;
}

/// nvn_direct_memory.unmap_view: takes down a view MapPoolView made.
void UnmapPoolView(void* context, void* view, u64 size) {
    static_cast<State*>(context)->host_memory->UnmapBackingView(static_cast<u8*>(view), size);
}

/// nvn_direct_memory.track_pages: arms or disarms the write tracking of pool pages by guest
/// address: rasterizer-cached pages, which stay readable in direct mode (Core::Memory); a write
/// to one reaches OnDirectCpuWrite. The pools stay out of the SMMU: with them mapped there a racing game
/// stalls.
int TrackPages(void* context, u64 address, u64 size, int armed) {
    return static_cast<State*>(context)->process->GetMemory().RasterizerMarkRegionCached(
        address, size, armed != 0);
}

/// nvn_direct_memory.backing: the backing memory of a guest page (never write-protected).
void* Backing(void* context, u64 address) {
    State& state = *static_cast<State*>(context);
    return state.process->GetMemory().GetPointerSilent(address);
}

/// nvn_direct_memory's native_image: nx2:gsv's images.
int NativeImage(void*, u64 handle, u64* address, u64* size) {
    auto& lookup = Service::g_nx2_native_image_lookup;
    std::scoped_lock lock{lookup.mutex};
    if (!lookup.range || handle > UINT32_MAX) {
        return 0;
    }
    const auto range = lookup.range(lookup.ImageOf(static_cast<u32>(handle)));
    if (!range) {
        return 0;
    }
    *address = range->first;
    *size = range->second;
    return 1;
}

#if defined(_WIN32) || defined(__PROSPERO__)
/// nvn_direct_memory's alias calls: HostMemory's alias regions.
void* AliasReserve(void* context, u64 size) {
    return static_cast<State*>(context)->host_memory->ReserveAliasRegion(size);
}
int AliasMap(void* context, void* address, u64 backing_offset, u64 size) {
    return static_cast<State*>(context)->host_memory->MapAlias(static_cast<u8*>(address),
                                                               backing_offset, size);
}
void AliasUnmap(void* context, void* address, u64 size) {
    static_cast<State*>(context)->host_memory->UnmapAlias(static_cast<u8*>(address), size);
}
void AliasRelease(void* context, void* region) {
    static_cast<State*>(context)->host_memory->ReleaseAliasRegion(static_cast<u8*>(region));
}
#endif

/// EglantinePS5: NVIDIA's NvRm interop (video_core/nvn_direct/nvn_direct_nvrm.h). The nvmap
/// handles made for the game's pools (nvn_direct_nvrm.nvmap_create), by id, with the guest range
/// each covers: VIC's writes through one (VideoWritten) are found by its host1x pin. Kept across
/// the boot's state (a VIC thread may report a write while the boot ends): cleared by Uninstall.
struct PoolHandle {
    u32 id;
    u64 address;
    u64 size;
    std::shared_ptr<Service::Nvidia::NvCore::NvMap::Handle> handle;
};
std::mutex g_pool_handles_mutex;
std::vector<PoolHandle> g_pool_handles;

/// nvn_direct_nvrm.nvmap_create: a handle of the game's nvdrv session over [address, address +
/// size), allocated at that address as the console's driver allocates a pool's (IocCreate and
/// IocAlloc, the memory locked for the device address space as IocAlloc locks it).
u32 NvmapCreate(void* context, u64 address, u64 size) {
    using Service::Nvidia::NvResult;
    using Handle = Service::Nvidia::NvCore::NvMap::Handle;
    State& state = *static_cast<State*>(context);
    constexpr u64 PageSize = Core::Memory::LICHII_PAGESIZE;
    if (size == 0 || address % PageSize != 0) {
        LOG_WARNING(Core, "NVN direct: no nvmap handle for pool memory {:#x}+{:#x}: not page aligned", address, size);
        return 0;
    }
    auto& access = Service::Nvidia::g_direct_nvmap;
    std::scoped_lock lock{access.mutex};
    if (access.container == nullptr) {
        LOG_WARNING(Core, "NVN direct: no nvmap handle for pool memory {:#x}+{:#x}: nvdrv is not running", address, size);
        return 0;
    }
    const auto session = access.container->FindSession(state.process);
    if (!session) {
        LOG_WARNING(Core, "NVN direct: no nvmap handle for pool memory {:#x}+{:#x}: the game has no nvdrv session", address, size);
        return 0;
    }
    auto& nvmap = access.container->GetNvMapFile();
    std::shared_ptr<Handle> handle;
    if (nvmap.CreateHandle(Common::AlignUp(size, PageSize), handle) != NvResult::Success) {
        return 0;
    }
    handle->orig_size = size;
    Handle::Flags flags{};
    flags.raw = 0;
    bool is_io{};
    if (handle->Alloc(flags, static_cast<u32>(PageSize), 0, address, *session) != NvResult::Success ||
        state.process->GetPageTable()
            .LockForMapDeviceAddressSpace(&is_io, address, handle->size, Kernel::KMemoryPermission::None, true, false)
            .IsError()) {
        LOG_WARNING(Core, "NVN direct: no nvmap handle for pool memory {:#x}+{:#x}: it cannot be mapped for a device", address, size);
        static_cast<void>(nvmap.FreeHandle(handle->id, false));
        return 0;
    }
    const u32 id = handle->id;
    std::scoped_lock handles_lock{g_pool_handles_mutex};
    g_pool_handles.push_back({id, address, handle->size, std::move(handle)});
    LOG_INFO(Core, "NVN direct: nvmap handle {} for pool memory {:#x}+{:#x} (an NvRm surface's; {} such handles)", id, address,
             size, g_pool_handles.size());
    return id;
}

/// nvn_direct_nvrm.nvmap_drop: the pool is finalized. A decoder still holding the handle (a
/// duplicate of the game's) keeps it until it frees it; nvdrv frees what is left with the session.
void NvmapDrop(void* context, u32 id) {
    State& state = *static_cast<State*>(context);
    {
        std::scoped_lock handles_lock{g_pool_handles_mutex};
        const auto it = std::ranges::find(g_pool_handles, id, &PoolHandle::id);
        if (it == g_pool_handles.end()) {
            return;
        }
        g_pool_handles.erase(it);
    }
    auto& access = Service::Nvidia::g_direct_nvmap;
    std::scoped_lock lock{access.mutex};
    if (access.container == nullptr) {
        return;
    }
    if (const auto freed = access.container->GetNvMapFile().FreeHandle(id, false); freed && freed->can_unlock) {
        static_cast<void>(state.process->GetPageTable().UnlockForDeviceAddressSpace(freed->address, freed->size));
    }
}

/// Host1x::VideoWriteObserver: VIC wrote [address, address + size) of its GMMU; the part a pool
/// handle's pin covers is that pool's guest memory, whose textures the replay uploads again.
void VideoWritten(GPUVAddr address, u64 size) {
    std::array<std::pair<u64, u64>, 4> written{};
    size_t count = 0;
    {
        std::scoped_lock handles_lock{g_pool_handles_mutex};
        for (const PoolHandle& pool : g_pool_handles) {
            std::scoped_lock handle_lock{pool.handle->mutex};
            const u64 pin = pool.handle->pin_virt_address;
            if (pin == 0 || address < pin || address - pin >= pool.size) {
                continue;
            }
            const u64 offset = address - pin;
            written[count++] = {pool.address + offset, (std::min)(size, pool.size - offset)};
            if (count == written.size()) {
                break;
            }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        nvn_direct_video_written(written[i].first, written[i].second);
    }
}

/// nvn_direct_nvrm.syncpoint_reached: the guest's view of a host1x syncpoint (the fences nvhost
/// hands the game are of it).
int SyncpointReached(void* context, u32 id, u32 value) {
    State& state = *static_cast<State*>(context);
    using Tegra::Host1x::SyncpointManager;
    if (id >= SyncpointManager::NUM_MAX_SYNCPOINTS) {
        return 1;
    }
    return state.system->Host1x().GetSyncpointManager().IsReadyGuest(id, value) ? 1 : 0;
}

/// nvn_direct_nvrm.driver_function.
u64 DriverFunction(void* context, const char* name) {
    State& state = *static_cast<State*>(context);
    const int index = DriverNameIndex(name);
    if (index < 0) {
        return 0;
    }
    std::scoped_lock lock{state.mutex};
    return state.driver_functions[index];
}

/// Runs the guest function at entry from here, a block entry the JIT answers (the hook): the JIT
/// goes on at x16. The driver's nvnBootstrapLoader is a hook block itself (HookOf), so its first
/// instruction, which no block of the JIT holds, is done here and the JIT goes on after it: the
/// prologue's forms only (a branch, CBZ / CBNZ, a hint, a stack store or adjustment, a register
/// move or an ADRP); false for any other, the registers then unchanged.
bool EnterPastHook(const State& state, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory, u64 entry, int depth = 0) {
    const u32 w = memory.Read32(entry);
    const auto reg = [&](u32 r) -> u64 { return r == 31 ? 0 : jit.GetRegister(r); };
    const auto sext = [](u64 v, int bits) { return static_cast<s64>(v << (64 - bits)) >> (64 - bits); };
    if ((w & 0xFC000000) == 0x14000000) { // B imm26
        const u64 target = entry + static_cast<u64>(sext(w & 0x3FFFFFF, 26) * 4);
        if (IsBootstrap(state, target)) {
            return depth < 4 && EnterPastHook(state, jit, memory, target, depth + 1);
        }
        jit.SetRegister(16, target);
        return true;
    }
    if ((w & 0x7E000000) == 0x34000000) { // CBZ / CBNZ Rt, label (a null name's check)
        const u64 value = (w >> 31) != 0 ? reg(w & 31) : static_cast<u32>(reg(w & 31));
        const bool taken = ((w >> 24) & 1) == 0 ? value == 0 : value != 0;
        jit.SetRegister(16, taken ? entry + static_cast<u64>(sext((w >> 5) & 0x7FFFF, 19) * 4) : entry + 4);
        return true;
    }
    if ((w & 0xFFFFF01F) == 0xD503201F) { // HINT (NOP, BTI, PACIASP...)
        jit.SetRegister(16, entry + 4);
        return true;
    }
    if ((w & 0xFFC003E0) == 0xA98003E0 || (w & 0xFFC003E0) == 0xA90003E0) { // STP Xt, Xt2, [SP, #imm]! / [SP, #imm]
        const bool pre = (w & 0x01800000) == 0x01800000;
        const s64 imm = sext((w >> 15) & 0x7F, 7) * 8;
        const u64 address = jit.GetSP() + static_cast<u64>(imm);
        memory.Write64(address, reg(w & 31));
        memory.Write64(address + 8, reg((w >> 10) & 31));
        if (pre) {
            jit.SetSP(address);
        }
        jit.SetRegister(16, entry + 4);
        return true;
    }
    if ((w & 0xFF8003FF) == 0xD10003FF) { // SUB SP, SP, #imm{, LSL #12}
        jit.SetSP(jit.GetSP() - (static_cast<u64>((w >> 10) & 0xFFF) << ((w >> 22) & 1 ? 12 : 0)));
        jit.SetRegister(16, entry + 4);
        return true;
    }
    if ((w & 0xFFE00FE0) == 0xF8000FE0) { // STR Xt, [SP, #imm]!
        const u64 address = jit.GetSP() + static_cast<u64>(sext((w >> 12) & 0x1FF, 9));
        memory.Write64(address, reg(w & 31));
        jit.SetSP(address);
        jit.SetRegister(16, entry + 4);
        return true;
    }
    if ((w & 0xFFE0FFE0) == 0xAA0003E0 && (w & 31) != 31) { // MOV Xd, Xm
        jit.SetRegister(w & 31, reg((w >> 16) & 31));
        jit.SetRegister(16, entry + 4);
        return true;
    }
    if ((w & 0x9F000000) == 0x90000000 && (w & 31) != 31) { // ADRP Xd, label
        const u64 imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3);
        jit.SetRegister(w & 31, (entry & ~u64{0xFFF}) + static_cast<u64>(sext(imm, 21) << 12));
        jit.SetRegister(16, entry + 4);
        return true;
    }
    LOG_WARNING(Core, "NVN direct: the driver's nvnBootstrapLoader at {:#x} starts with {:#010x}, which the hook cannot run past", entry, w);
    return false;
}

/// The guest's x0-x7 and the low halves of v0-v7.
// (EglantinePS5, diagnosis: nvn_direct_front.h, nvn_direct_guest_trace) What the game's side looked like at an NVN
// call the front end asked to see: the registers at the call, the frame-pointer chain, the code before each return
// address (to read where an argument came from) and the memory the registers point at. Hex in the log; the
// scratchpad's libcrash/guest_trace.py disassembles it.
extern "C" {
extern volatile int nvn_direct_guest_trace_pending;
const char* nvn_direct_guest_trace_take(void);
}
// DM_NVN_GUEST_DUMP=1 (diagnosis, off when unset or 0): with the first guest trace, the game's side as a file to read on
// the PC (tools/guest_image.py): the modules its call chain goes through, whole, and the pages its registers and stack
// lead to, pointer by pointer, nearest first. The trace shows where a bad argument was passed; this has the code and the
// objects that made it. At most 32 MiB of pages beside the modules, or <n> MiB for a value above 1. The guest thread
// waits while it is written, a few seconds. The file: "EGIMG1", padded to 8 bytes, then {u64 address, u64 size, bytes}.
// It goes out in writes of 4 MiB (the console's storage takes ~5 ms for one of any size: a write a page would hold the
// thread for minutes), and its path, size and time are logged, also to stderr. The objects the call chain's code names
// through the modules' globals (a manager behind the GOT) are followed as well: no register need hold one at the call.
void GuestImage(Core::Memory::Memory& memory, const std::array<u64, 31>& regs, u64 sp, const u64* returns, size_t frames) {
    const char* const wanted = std::getenv("DM_NVN_GUEST_DUMP");
    const u64 value = wanted ? std::strtoull(wanted, nullptr, 10) : 0;
    const State* const state = Get();
    if (value == 0 || state == nullptr) return;
    const size_t most_pages = static_cast<size_t>(value == 1 ? 32 : std::min<u64>(value, 512)) * 256;
    const std::string path = Common::FS::PathToUTF8String(Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "guest-image.bin");
    std::FILE* const file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        LOG_ERROR(Core, "GUEST_IMAGE: {} could not be made", path);
        return;
    }
    std::vector<char> buffer(4 << 20); // (outlives the file: closed below)
    std::setvbuf(file, buffer.data(), _IOFBF, buffer.size());
    const auto began = std::chrono::steady_clock::now();
    LOG_INFO(Core, "GUEST_IMAGE begin: {}, the guest thread waits for it", path);
    u64 written = 8;
    constexpr u64 Page = 0x1000;
    const auto host = [&](u64 page) -> const u8* {
        return page >= 0x10000 && page < (1ULL << 39) ? memory.GetPointerSilent(Common::ProcessAddress{page}) : nullptr;
    };
    bool good = std::fwrite("EGIMG1\0", 1, 8, file) == 8;
    const auto put = [&](u64 address, const u8* bytes) {
        const u64 head[2] = {address, Page};
        good = good && std::fwrite(head, sizeof head, 1, file) == 1 && std::fwrite(bytes, Page, 1, file) == 1;
        written += sizeof head + Page;
    };
    // Every module's range (its pages are not followed to), and those of the call chain written.
    std::vector<std::pair<u64, u64>> ranges;
    size_t module_pages = 0;
    for (auto it = state->modules.begin(); it != state->modules.end(); ++it) {
        const auto next = std::next(it);
        const u64 begin = it->first, limit = next != state->modules.end() ? next->first : begin + 0x10000000;
        u64 end = begin;
        while (end < limit && host(end) != nullptr) end += Page;
        ranges.emplace_back(begin, end);
        const bool on_chain = std::any_of(returns, returns + frames, [&](u64 at) { return at >= begin && at < end; });
        LOG_INFO(Core, "GUEST_IMAGE module {} {:x} {:x} {}", it->second, begin, end, on_chain ? "written" : "left out");
        for (u64 page = begin; on_chain && good && page < end; page += Page) {
            if (const u8* const bytes = host(page)) put(page, bytes), ++module_pages;
        }
    }
    std::unordered_map<u64, bool> seen;
    std::vector<u64> pages; // breadth first
    const auto follow = [&](u64 pointer) {
        // (an object that begins near the end of its page goes on in the next)
        for (u64 page = pointer & ~(Page - 1); page < pointer + 0x400 && pages.size() < most_pages; page += Page) {
            if (std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) { return page >= range.first && page < range.second; })) break;
            if (host(page) != nullptr && seen.emplace(page, true).second) pages.push_back(page);
        }
    };
    for (u64 at = sp; at < sp + 0x4000; at += Page) follow(at);
    for (const u64 value_of : regs) follow(value_of);
    // The globals the code around each return address names: ADRP, then LDR / ADD off its register (a GOT entry's
    // pointer, the global it leads to, the object that holds). Their pages in the modules are in the file already.
    const auto word_at = [&](u64 address, auto& out) {
        const u8* const bytes = host(address & ~(Page - 1));
        if (bytes == nullptr || (address & (Page - 1)) + sizeof out > Page) return false;
        std::memcpy(&out, bytes + (address & (Page - 1)), sizeof out);
        return true;
    };
    size_t globals = 0;
    const auto global = [&](u64 at) {
        for (int depth = 0; depth < 3; ++depth) {
            u64 value_at = 0;
            const bool in_module = std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) { return at >= range.first && at < range.second; });
            if (!in_module) {
                follow(at), ++globals;
                return;
            }
            if ((at & 7) != 0 || !word_at(at, value_at) || value_at < 0x10000 || value_at >= (1ULL << 39)) return;
            at = value_at;
        }
    };
    for (size_t frame = 0; frame < frames; ++frame) {
        std::array<u64, 32> page_of{};
        const u64 ret = returns[frame] & ~3ULL;
        for (u64 at = ret < 0x2000 ? 0 : ret - 0x2000; at < ret + 0x800; at += 4) {
            u32 w = 0;
            if (!word_at(at, w)) continue;
            const u32 rd = w & 31, rn = (w >> 5) & 31;
            if ((w & 0x9F000000) == 0x90000000) { // ADRP
                const u64 imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3);
                page_of[rd] = (at & ~(Page - 1)) + (static_cast<u64>(static_cast<s64>(imm << 43) >> 43) << 12);
            } else if ((w & 0xFFC00000) == 0xF9400000 && page_of[rn] != 0) { // LDR Xt, [Xn, #imm]
                global(page_of[rn] + ((w >> 10) & 0xFFF) * 8);
                if (rd != rn) page_of[rd] = 0;
            } else if ((w & 0xFFC00000) == 0x91000000 && page_of[rn] != 0) { // ADD Xd, Xn, #imm
                global(page_of[rn] + ((w >> 10) & 0xFFF));
            }
        }
    }
    for (size_t i = 0; i < pages.size() && good; ++i) {
        const u8* const from = host(pages[i]);
        if (from == nullptr) continue;
        std::array<u8, Page> bytes;   // a copy: the game's other threads run on
        std::memcpy(bytes.data(), from, Page);
        put(pages[i], bytes.data());
        for (size_t at = 0; at < Page && pages.size() < most_pages; at += 8) {
            u64 pointer;
            std::memcpy(&pointer, bytes.data() + at, 8);
            if (pointer >= 0x10000 && pointer < (1ULL << 39)) follow(pointer);
        }
    }
    good = std::fclose(file) == 0 && good;
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    const std::string line = fmt::format("GUEST_IMAGE {}: {} bytes in {} ms: {} module pages and {} pages reached from the registers, the stack and {} globals{}",
                                         path, written, took, module_pages, pages.size(), globals, good ? "" : "; NOT whole: a write failed");
    LOG_INFO(Core, "{}", line);
    std::fprintf(stderr, "%s\n", line.c_str());
}

void GuestTrace(Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory, u64 lr, const char* what) {
    static std::atomic<int> number{0};
    const int id = ++number;
    std::array<u64, 31> regs{};
    for (size_t i = 0; i < regs.size(); ++i) regs[i] = jit.GetRegister(i);
    std::string line;
    for (size_t i = 0; i < regs.size(); ++i) line += fmt::format(" x{}={:x}", i, regs[i]);
    LOG_INFO(Core, "GUEST_TRACE {} begin: {}; lr={:x} sp={:x}{}", id, what, lr, jit.GetSP(), line);
    const auto readable = [&](u64 address, u64 size) {
        return address >= 0x10000 && address < (1ULL << 39) && memory.IsValidVirtualAddressRange(address, size);
    };
    const auto dump = [&](const char* kind, int index, u64 address, u64 size) {
        for (u64 at = address; at < address + size; at += 64) {
            std::string hex;
            for (u64 word = at; word < at + 64 && word < address + size; word += 4) hex += fmt::format("{:08x} ", memory.Read32(word));
            LOG_INFO(Core, "GUEST_TRACE {} {} {} {:x}: {}", id, kind, index, at, hex);
        }
    };
    std::array<u64, 10> returns{};
    size_t frames = 0;
    returns[frames++] = lr;
    for (u64 fp = regs[29]; frames < returns.size() && (fp & 7) == 0 && readable(fp, 16);) {
        const u64 next = memory.Read64(fp), ret = memory.Read64(fp + 8);
        returns[frames++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    line.clear();
    for (size_t i = 0; i < frames; ++i) line += fmt::format(" {:x}", returns[i]);
    LOG_INFO(Core, "GUEST_TRACE {} frames:{}", id, line);
    // DM_NVN_GUEST_TRACE=<n>, n above 1: n KiB of code before each return address instead of one
    const char* const kib_env = std::getenv("DM_NVN_GUEST_TRACE");
    const u64 kib = std::clamp<u64>(kib_env ? std::strtoull(kib_env, nullptr, 10) : 1, 1, 16);
    for (size_t i = 0; i < frames && i < 7; ++i) {
        const u64 before = kib * 0x400, from = (returns[i] & ~3ULL) - before;
        if (readable(from, before + 0x40)) dump("code", static_cast<int>(i), from, before + 0x40);
    }
    for (size_t i = 0; i < regs.size(); ++i) {
        if ((i >= 8 && i < 19) || i >= 29) continue;
        if (readable(regs[i] & ~7ULL, 0x100)) dump("mem", static_cast<int>(i), regs[i] & ~7ULL, 0x100);
    }
    if (const u64 sp = jit.GetSP(); readable(sp, 0x200)) dump("stack", 0, sp, 0x200);
    LOG_INFO(Core, "GUEST_TRACE {} end", id);
    if (id == 1) GuestImage(memory, regs, jit.GetSP(), returns.data(), frames);
}

void ReadArguments(Dynarmic::A64::Jit& jit, std::array<u64, 8>& x, std::array<u64, 8>& v, bool floats) {
#if defined(__x86_64__) || defined(_M_X64)
    std::memcpy(x.data(), jit.RegisterArray(), sizeof x);   // (EglantinePS5: in place, not 8 calls)
#else
    for (size_t i = 0; i < 8; ++i) {
        x[i] = jit.GetRegister(i);
    }
#endif
    if (floats) {   // (EglantinePS5: only for the functions with float arguments or results: the dispatch reads v for no other)
        for (size_t i = 0; i < 8; ++i) {
            v[i] = jit.GetVector(i)[0];
        }
    }
}

/// The slot of a call that halted the JIT (HaltedCallSvc), on the host thread that runs it: the
/// kernel runs it (RunHaltedCall) right after the JIT returns, on the same host thread.
thread_local u32 t_halted_slot = MaxSlots;
thread_local u64 t_halted_lr = 0;

/// nn::vi::ListFrameHistory(FrameInfo* out, int count, const Layer*) of the game's SDK, answered
/// from the direct presents (port of seedds/nxnative's dm/gfx/hle_vi.c). The SDK's version reads
/// the history its layer's native window keeps as the NVN driver presents to it, which a replaced
/// driver never does: Unreal's Switch RHI (Orbitals' Viewport Thread, main+0x1540460) learns its
/// flips only from it, so with no frames listed its frame-end sync waited for ever right after the
/// Unreal logo. A 40-byte FrameInfo per present, newest first: status (2 shown, 1 queued), frame
/// number, queued tick, and when the display took it and showed it (Service::Nx2DisplayTimes). A null buffer asks for the history's size.
int ListFrameHistory(State& state, Core::Memory::Memory& memory, u64 lr, u64 fp, u64 out, s32 count) {
    if (out == 0 || count <= 0) {
        return static_cast<int>(FrameHistorySize);
    }
    std::array<std::array<u64, 5>, FrameHistorySize> infos{};
    int listed = 0;
    const u64 now = state.system != nullptr ? state.system->CoreTiming().GetClockTicks() : ~u64{0};
    {
        std::scoped_lock lock{state.frames_mutex};
        for (u64 number = state.latest_frame;
             number > 0 && state.latest_frame - number < FrameHistorySize && listed < count;
             --number) {
            const PresentedFrame& frame = state.frames[number % FrameHistorySize];
            if (frame.number != number) {
                continue;
            }
            const bool shown = frame.shown_tick != 0 && frame.shown_tick <= now;
            infos[listed++] = {shown ? 2U : 1U, number, frame.queued_tick,
                               shown ? frame.latched_tick : 0, shown ? frame.shown_tick : 0};
        }
        if (listed != 0 && !std::exchange(state.frame_history_logged, true)) {
            LOG_INFO(Core, "NVN direct: nn::vi::ListFrameHistory answered from the direct "
                           "presents ({} of the last {}, up to frame {})",
                     listed, FrameHistorySize, state.latest_frame);
        }
    }
    memory.WriteBlock(out, infos.data(), listed * sizeof(infos[0]));
    if (state.system != nullptr) {
        TraceFrameHistory(*state.system, memory, lr, fp, count, infos.data(), listed);
    }
    return listed;
}

/// nn::vi::GetLatestFrameNumber(u64* out, const Layer*): the frames presented so far, numbered as
/// ListFrameHistory lists them.
void GetLatestFrameNumber(State& state, Core::Memory::Memory& memory, u64 out) {
    u64 latest;
    {
        std::scoped_lock lock{state.frames_mutex};
        latest = state.latest_frame;
    }
    memory.Write64(out, latest);
}

/// Runs the guest call an NVN call owes the game (nvn_direct_guest_call_take) as the call returns:
/// the JIT goes on at the guest function, on the calling guest thread, with the call's x0 and the
/// return address (lr) its caller expects pushed on the guest's stack, and returns to
/// GuestCallReturnSlot, which pops them and returns to the caller as the NVN call would have. The
/// guest function may make NVN calls and block like any guest code. The caller sees the call's
/// x0 but not its v0: the calls that owe one (command recording) return no float.
///
/// EglantinePS5: the frame below the stack pointer is 32 bytes, and the stack copy of an NvRm
/// conversion's call after it (CallGuestNvrm): the call's x0, the return address, how the caller's
/// x0 comes back (GuestReturn, with the copy's bytes from bit 32) and its argument.
enum class GuestReturn : u8 {
    Call = 0,         ///< the NVN call's own x0 (the command memory callback)
    Guest = 1,        ///< the guest function's x0 (NVN_DIRECT_NVRM_RESULT_GUEST)
    Done = 2,         ///< nvn_direct_nvrm_call_done's (NVN_DIRECT_NVRM_RESULT_DONE; kind from bit 8)
    DriverLookup = 3, ///< the NVN call's (a synthetic address); the guest's is the driver's function of DriverNames[argument]
};
constexpr u64 GuestFrame = 32;
void PushGuestFrame(State& state, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory, u64 result, u64 lr,
                    GuestReturn how, u32 kind, u64 argument, const u8* stack, u32 stack_bytes) {
    const u64 copy = Common::AlignUp(u64{stack_bytes}, 16);
    const u64 sp = jit.GetSP() - GuestFrame - copy;
    memory.Write64(sp, result);
    memory.Write64(sp + 8, lr);
    memory.Write64(sp + 16, static_cast<u64>(how) | u64{kind & 0xFFFFFF} << 8 | copy << 32);
    memory.Write64(sp + 24, argument);
    if (stack_bytes != 0) {
        memory.WriteBlock(sp + GuestFrame, stack, stack_bytes);
    }
    jit.SetSP(sp);
    jit.SetRegister(30, SyntheticAddress(state, GuestCallReturnSlot));
}
void CallGuest(State& state, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory,
               const nvn_direct_guest_call& call, u64 result, u64 lr) {
    PushGuestFrame(state, jit, memory, result, lr, GuestReturn::Call, 0, 0, nullptr, 0);
    for (size_t i = 0; i < std::size(call.x); ++i) {
        jit.SetRegister(i, call.x[i]);
    }
    jit.SetRegister(16, call.function);
}

/// EglantinePS5: an NvRm conversion's call of the driver's own code (hle_nvn.c), with its stack
/// copy below the frame.
void CallGuestNvrm(State& state, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory,
                   const nvn_direct_nvrm_call& call, u64 result, u64 lr) {
    const u32 bytes = (std::min)(call.stack_bytes, u32{NVN_DIRECT_NVRM_STACK});
    const GuestReturn how = call.result == NVN_DIRECT_NVRM_RESULT_GUEST  ? GuestReturn::Guest
                            : call.result == NVN_DIRECT_NVRM_RESULT_DONE ? GuestReturn::Done
                                                                         : GuestReturn::Call;
    PushGuestFrame(state, jit, memory, result, lr, how, call.done_kind, call.done_arg, call.stack, bytes);
    const u64 copy = jit.GetSP() + GuestFrame;
    for (size_t i = 0; i < std::size(call.x); ++i) {
        jit.SetRegister(i, (call.stack_args >> i & 1) != 0 ? copy : call.x[i]);
    }
    jit.SetRegister(16, call.function);
}

/// EglantinePS5: the game resolves one of DriverNames (lr, answer: its return address and the
/// synthetic address it gets). The driver's lookup (its nvnBootstrapLoader, loader) runs first, on
/// the game's thread with the game's name, and its answer is kept (GuestReturn::DriverLookup).
/// NVN1 only. False when the loader's first instruction is not one EnterPastHook runs.
bool StartDriverLookup(State& state, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory, u64 loader,
                       u64 name, int index, u64 answer, u64 lr) {
    const u64 sp = jit.GetSP();
    PushGuestFrame(state, jit, memory, answer, lr, GuestReturn::DriverLookup, 0, static_cast<u64>(index), nullptr, 0);
    jit.SetRegister(0, name);
    if (!EnterPastHook(state, jit, memory, loader)) {
        jit.SetSP(sp);
        jit.SetRegister(0, answer);
        jit.SetRegister(30, lr);
        jit.SetRegister(16, lr);
        return false;
    }
    return true;
}

/// GuestCallReturnSlot: the guest function CallGuest (or CallGuestNvrm, StartDriverLookup) ran
/// returned.
void ReturnFromGuestCall(State& state, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory) {
    const u64 sp = jit.GetSP();
    const u64 result = memory.Read64(sp);
    const u64 lr = memory.Read64(sp + 8);
    const u64 word = memory.Read64(sp + 16);
    const u64 argument = memory.Read64(sp + 24);
    const u64 copy = word >> 32;
    const u64 guest = jit.GetRegister(0);
    u64 x0 = result;
    switch (static_cast<GuestReturn>(word & 0xFF)) {
    case GuestReturn::Call:
        break;
    case GuestReturn::Guest:
        x0 = guest;
        break;
    case GuestReturn::Done: {
        std::array<u8, NVN_DIRECT_NVRM_STACK> stack{};
        const u32 bytes = static_cast<u32>((std::min)(copy, u64{stack.size()}));
        memory.ReadBlock(sp + GuestFrame, stack.data(), bytes);
        x0 = nvn_direct_nvrm_call_done(static_cast<u32>(word >> 8 & 0xFFFFFF), argument, guest, stack.data(), bytes);
        break;
    }
    case GuestReturn::DriverLookup: {
        // The driver's lookup sets nvnPrivate0 once it ran: the game's inline encoding stays off.
        ClearPrivate0(state, memory);
        const bool ours = guest >= state.synthetic_base && guest - state.synthetic_base < u64{MaxSlots} * 4 * 3;
        if (argument < state.driver_functions.size()) {
            std::scoped_lock lock{state.mutex};
            state.driver_functions[argument] = ours ? 0 : guest;
        }
        if (guest == 0 || ours) {
            LOG_WARNING(Core, "NVN direct: the driver's lookup answered {:#x} for {}: its NvRm conversion fails", guest,
                        argument < DriverNames.size() ? DriverNames[argument] : "?");
        } else {
            LOG_INFO(Core, "NVN direct: the driver's {} is at {:#x}: NvRm syncs are converted by its code", DriverNames[argument], guest);
        }
        break;
    }
    }
    jit.SetRegister(0, x0);
    jit.SetSP(sp + GuestFrame + copy);
    jit.SetRegister(30, lr);
    jit.SetRegister(16, lr);
}

/// EglantinePS5: the game's counter for the GPU's clock (nvn_direct_guest_clock).
void TellGuestClock(Core::System& system) {
    const u64 ticks = system.CoreTiming().GetClockTicks(), frequency = Common::g_wall_clock.GetGuestCNTFRQ();
    nvn_direct_guest_clock(ticks / frequency * 1'000'000'000 + ticks % frequency * 1'000'000'000 / frequency);
}
/// Direct mode's block entries. Returns whether the JIT halts for the call (HaltedCallSvc).
bool DirectEntryInner(State& state, u64 pc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory);
bool DirectEntry(State& state, u64 pc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory) {
#if defined(__PROSPERO__)
    if (g_call_times) {
        const u64 start = __rdtsc();
        const bool halted = DirectEntryInner(state, pc, jit, memory);
        CallTally& tally = Tally();
        const u64 ticks = __rdtsc() - start;
        tally.entry_ticks += ticks;
        if (state.system != nullptr) {
            // (guest thread id << 16 | the function's slot: which thread pays for which call)
            const u64 rel = pc - state.synthetic_base;
            const u64 slot = rel < u64{MaxSlots} * 4 * 3 ? (rel / 4) % MaxSlots : 0xffff;
            const s32 front = slot < MaxSlots ? state.slots[slot].front : -1;
            auto& v = tally.by_thread[Kernel::GetCurrentThread(state.system->Kernel()).GetThreadId() << 16 | static_cast<u16>(front)];
            v.first += ticks;
            ++v.second;
        }
        if (++tally.entries == 1024) tally.Flush();
        return halted;
    }
#endif
    if (Kernel::FramePath::Enabled() && state.system != nullptr) {
        // (EglantinePS5) EDEN_NX2_FRAME_PATH_MS: the guest thread's time in NVN calls (not the halted
        // ones: those run from the kernel, and count as their SVC)
        const s64 start = Kernel::FramePath::Now();
        const bool halted = DirectEntryInner(state, pc, jit, memory);
        Kernel::FramePath::g_cores[state.system->Kernel().CurrentPhysicalCoreIndex()].nvn +=
            Kernel::FramePath::Now() - start;
        return halted;
    }
    return DirectEntryInner(state, pc, jit, memory);
}
bool DirectEntryInner(State& state, u64 pc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory) {
    const u64 lr = jit.GetRegister(30);
    if (pc == state.list_frame_history || pc == state.get_latest_frame_number) {
        if (pc == state.list_frame_history) {
            jit.SetRegister(0, static_cast<u64>(ListFrameHistory(
                                   state, memory, lr, jit.GetRegister(29), jit.GetRegister(0),
                                   static_cast<s32>(jit.GetRegister(1)))));
        } else {
            GetLatestFrameNumber(state, memory, jit.GetRegister(0));
            jit.SetRegister(0, 0); // ResultSuccess
        }
        jit.SetRegister(16, lr);
        return false;
    }
    // (EglantinePS5: a stub address first, the common case, before the bootstrap entries' search)
    const bool stub = pc >= state.synthetic_base && pc - state.synthetic_base < u64{MaxSlots} * 4 * 3;
    const bool bootstrap = !stub && IsBootstrap(state, pc);
    // (the third region's stubs are the callbacks of the records the JIT writes: the same slots)
    const u32 slot = bootstrap ? MaxSlots : static_cast<u32>(((pc - state.synthetic_base) / 4) % MaxSlots);
    if (bootstrap || slot == LookupSlot) {
        // nvnBootstrapLoader(name) or nvnDeviceGetProcAddress(device, name): the name's
        // synthetic address, without the driver.
        const std::string name = memory.ReadCString(jit.GetRegister(bootstrap ? 0 : 1), 128);
        std::scoped_lock lock{state.mutex};
        if (!state.direct_ready) {
            auto& page_table = state.process->GetPageTable();
            const nvn_direct_memory views{.map_view = MapPoolView,
                                          .unmap_view = UnmapPoolView,
                                          .track_pages = TrackPages,
                                          .backing = Backing,
                                          .native_image = NativeImage,
                                          .context = &state,
                                          .backing_fd = state.host_memory->BackingFd(),
                                          .backing_base = state.host_memory->BackingBasePointer(),
#if defined(_WIN32) || defined(__PROSPERO__)
                                          .alias_reserve = AliasReserve,
                                          .alias_map = AliasMap,
                                          .alias_unmap = AliasUnmap,
                                          .alias_release = AliasRelease,
#endif
            };
            nvn_direct_init(page_table.GetImpl().fastmem_arena,
                            u64{1} << page_table.GetAddressSpaceWidth(), &views,
                            state.process->IsSwitch2(), state.sdk_major);
            // EglantinePS5: NVIDIA's NvRm interop (the game's video decoders write into NVN textures)
            const nvn_direct_nvrm nvrm{.nvmap_create = NvmapCreate,
                                       .nvmap_drop = NvmapDrop,
                                       .syncpoint_reached = SyncpointReached,
                                       .driver_function = DriverFunction,
                                       .context = &state};
            nvn_direct_nvrm_init(&nvrm);
            state.system->Host1x().SetVideoWriteObserver(&VideoWritten);
            // EglantinePS5: the layout the JIT writes texture and uniform buffer binds with (HookOf), before any game call reaches a stub
            if (uint32_t l[10]; page_table.GetImpl().fastmem_arena != nullptr && nvn_direct_record_layout(l)) {
                auto& layout = Dynarmic::A64::nvn_record_layout;
                layout.arena = reinterpret_cast<u64>(page_table.GetImpl().fastmem_arena);
                layout.guest_size = u64{1} << page_table.GetAddressSpaceWidth();
                layout.off_recording = l[0]; layout.off_cur = l[1]; layout.off_end = l[2]; layout.off_used = l[3]; layout.off_bases = l[4];
                layout.op_tex1 = l[5]; layout.op_ubo_small = l[6]; layout.tex1_nobase = l[7]; layout.reserve = l[8]; layout.op_call = l[9];
                layout.region = u64{MaxSlots} * 4;
                layout.base = state.synthetic_base;
                LOG_INFO(Core, "NVN direct: texture and uniform buffer binds written by the JIT (EDEN_NVN_INLINE_RECORDS=0: through the hook)");
                // The calls the front end describes (nvn_direct_templates), by their stubs' slots
                const nvn_direct_template* described = nullptr;
                const int count = nvn_direct_templates(&described);
                static std::vector<Dynarmic::A64::NvnTemplate> templates;
                templates.assign(static_cast<size_t>(count), {});
                std::string names;
                for (int i = 0; i < count; ++i) {
                    const nvn_direct_template& c = described[i];
                    Dynarmic::A64::NvnTemplate& d = templates[i];
                    d.type = c.type; d.op = c.op; d.bytes = c.bytes; d.nfield = c.nfield; d.ncheck = c.ncheck;
                    d.guest_reg = c.guest_reg; d.no_bases = c.no_bases != 0; d.word_bytes = c.word_bytes; d.nbit = c.nbit;
                    d.word_set = c.word_set != 0; d.word_value = c.word_value;
                    d.idx_reg = c.idx_reg; d.idx_limit = c.idx_limit; d.idx_off = c.idx_off; d.val_reg = c.val_reg;
                    for (int k = 0; k < c.nfield; ++k) {
                        d.field[k] = {c.field[k].kind, c.field[k].reg, c.field[k].bytes, c.field[k].dst, c.field[k].src, c.field[k].imm};
                    }
                    for (int k = 0; k < c.ncheck; ++k) d.check[k] = {c.check[k].reg, c.check[k].wide != 0, c.check[k].below};
                    for (int k = 0; k < c.nbit; ++k) d.bit[k] = {c.bit[k].reg, c.bit[k].off, c.bit[k].width};
                    if (const auto it = state.slot_by_name.find(c.name); it != state.slot_by_name.end() && it->second < MaxSlots) {
                        Dynarmic::A64::nvn_templates[it->second] = &d;
                        names += fmt::format(" {}", c.name + 3);
                    }
                }
                LOG_INFO(Core, "NVN direct: answered by the JIT from the front end's descriptions:{}", names);
            }
            if (state.system != nullptr) {
                TellGuestClock(*state.system);
            }
            state.direct_ready = true;
        }
        const u64 name_address = jit.GetRegister(bootstrap ? 0 : 1);
        const u32 found = DirectSlotOf(state, name);
        const u64 answer = found == MaxSlots ? 0 : SyntheticAddress(state, found);
        jit.SetRegister(0, answer);
        ClearPrivate0(state, memory);
        jit.SetRegister(16, lr);
        if (bootstrap) {
            state.last_bootstrap = pc;
        }
        // EglantinePS5: a name whose calls run the driver's own code (the NvRm sync conversions,
        // NVN1): the driver's lookup answers it first (StartDriverLookup)
        if (const int index = DriverNameIndex(name); index >= 0 && !state.process->IsSwitch2() &&
                                                     !state.driver_lookup_tried[index] && !state.bootstrap_entries.empty()) {
            state.driver_lookup_tried[index] = true;
            const u64 loader = state.last_bootstrap != 0 ? state.last_bootstrap : state.bootstrap_entries.front();
            static_cast<void>(StartDriverLookup(state, jit, memory, loader, name_address, index, answer, lr));
        }
        return false;
    }
    if (slot == GuestCallReturnSlot) {
        ReturnFromGuestCall(state, jit, memory);
        return false;
    }
    const Slot& target = state.slots[slot];
#if defined(__x86_64__) || defined(_M_X64)
    u64* const regs = jit.RegisterArray();
    regs[16] = lr;
#else
    jit.SetRegister(16, lr);
#endif
    u8 implemented = target.implemented.load(std::memory_order_relaxed);
    if (implemented == 0 && target.front >= 0) {
        implemented = nvn_direct_implemented(target.front) ? 2 : 1;
        target.implemented.store(implemented, std::memory_order_relaxed);
        target.floats.store(nvn_direct_float_args(target.front) ? 2 : 1, std::memory_order_relaxed);
    }
    if (target.front < 0 || implemented != 2) {
        if (state.stub_calls[slot].fetch_add(1, std::memory_order_relaxed) == 0) {
            std::scoped_lock lock{state.mutex};
            for (const auto& [name, index] : state.slot_by_name) {
                if (index == slot) {
                    LOG_WARNING(Core, "NVN direct: {} has no implementation: answered 0", name);
                }
            }
        }
        jit.SetRegister(0, 0);
        return false;
    }
    if (target.halts) {
        t_halted_slot = slot;
        t_halted_lr = lr;
        return true;
    }
    std::array<u64, 8> x, v{};
    const bool floats = target.floats.load(std::memory_order_relaxed) == 2;
    ReadArguments(jit, x, v, floats);
    u64 v0 = 0;
    u64 result;
    {
        const CallScope call_scope{target.front};
#if defined(__PROSPERO__)
        const u64 call_start = g_call_times ? __rdtsc() : 0;
#endif
        result = nvn_direct_call(target.front, x.data(), v.data(), jit.GetSP(), lr, &v0);
#if defined(__PROSPERO__)
        if (g_call_times && target.front >= 0 && target.front < CallTimeSlots) {
            CallTally& tally = Tally();
            if (tally.count[target.front]++ == 0) tally.touched.push_back(target.front);
            tally.ticks[target.front] += __rdtsc() - call_start;
        }
#endif
    }
    ReportStrictWrites();
    if (nvn_direct_guest_trace_pending) [[unlikely]] {
        if (const char* what = nvn_direct_guest_trace_take()) GuestTrace(jit, memory, lr, what);
    }
#if defined(__x86_64__) || defined(_M_X64)
    regs[0] = result;
#else
    jit.SetRegister(0, result);
#endif
    if (floats) {
        jit.SetVector(0, {v0, 0});
    }
    if (nvn_direct_guest_call call; nvn_direct_guest_call_take(&call)) {
        CallGuest(state, jit, memory, call, result, lr);
    } else if (nvn_direct_nvrm_call nvrm; nvn_direct_nvrm_call_take(&nvrm)) {
        CallGuestNvrm(state, jit, memory, nvrm, result, lr);
    }
    return false;
}
#endif

} // namespace

void OnNullRead(Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory, u64 address) {
    static const bool wanted{[] {
        const char* const value = std::getenv("EDEN_NULL_TRACE");
        return value != nullptr && *value == '1';
    }()};
    static std::atomic<bool> done{false};
    if (!wanted || address >= 0x100000 || done.exchange(true)) {
        return;
    }
    LOG_ERROR(Core, "EDEN_NULL_TRACE: read of {:#x} at pc {:#x}", address, jit.GetPC());
    GuestTrace(jit, memory, jit.GetRegister(30), "a read through a null object");
}

#ifdef LICHII_NVN_DIRECT
extern "C" void nvn_direct_rc_preload(const char* dir);
#endif
void PreloadCaches(u64 program_id) {
#ifdef LICHII_NVN_DIRECT
    if (program_id == 0 || !DirectAsked()) {
        return;
    }
    // (the folder renderer_vulkan.cpp sets DM_TEMP to, unless it was given)
    const char* const temp = std::getenv("DM_TEMP");
    const std::string dir = temp != nullptr && *temp != '\0'
                                ? std::string(temp)
                                : Common::FS::PathToUTF8String(Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                                                               "nvn_direct" / fmt::format("{:016x}", program_id));
    nvn_direct_rc_preload(dir.c_str());
#else
    (void)program_id;
#endif
}

bool DirectMode() {
    return Get() != nullptr;
}

u64 DirectProgramId() {
    const State* const state = Get();
    return state != nullptr ? state->program_id : 0;
}

void StopDirect() {
#ifdef LICHII_NVN_DIRECT
    if (const auto* state = Get(); state && state->replay_started) {
        nvn_direct_stop();
    }
#endif
}

void TraceStartup(std::string_view phase) {
#ifdef LICHII_NVN_DIRECT
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_NVN_STARTUP_TRACE");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (!enabled || !DirectAsked()) {
        return;
    }
    const auto memory = Common::GetProcessMemoryUsage();
    const auto physical = Common::GetAvailablePhysicalMemory();
    constexpr auto mib = [](u64 bytes) { return bytes >> 20; };
    const auto commit_room = memory.system_commit_limit != 0
                                 ? fmt::to_string(mib(memory.system_commit_limit -
                                                      std::min(memory.system_commit,
                                                               memory.system_commit_limit)))
                                 : "unavailable";
#ifdef _WIN32
    constexpr auto process_counter = "private commit";
#else
    constexpr auto process_counter = "data size";
#endif
    LOG_INFO(Core,
             "NVN startup memory ({}): process {} {} MiB, working set {} MiB, "
             "system commit headroom {} MiB, available physical RAM {} MiB",
             phase, process_counter, memory.commit ? fmt::to_string(mib(memory.commit)) : "unavailable",
             memory.working_set ? fmt::to_string(mib(memory.working_set)) : "unavailable",
             commit_room, physical ? fmt::to_string(mib(physical)) : "unavailable");
#else
    (void)phase;
#endif
}

namespace {

/// The NVN driver's exports in the process's modules, the game's SDK and the synthetic
/// addresses' range.
void ScanModules(Core::System& system, Kernel::KProcess& process, State& state) {
    auto& memory = process.GetMemory();
    const auto modules = Core::FindModules(&process);
    for (const auto& [base, module] : modules) {
        state.modules.emplace(base, module);
        const auto symbols = Core::Symbols::GetSymbols(base, memory, true);
        const auto find = [&](std::string_view name) -> std::pair<u64, u64> {
            const auto it = symbols.find(name);
            if (it == symbols.end() || it->second.first == 0) {
                return {0, 0};
            }
            return {base + it->second.first, it->second.second};
        };
        if (const auto [address, size] = find("nvnBootstrapLoader"); address != 0) {
            state.bootstrap_entries.push_back(address);
            if (state.sdk_major < 0) {
                state.sdk_major =
                    SdkMajor(memory, base, GetInteger(Core::GetModuleEnd(&process, base)));
            }
            LOG_INFO(Core, "NVN hook: nvnBootstrapLoader in module {} at {:#x}: {:#x}", module,
                     base, address);
        }
        if (const auto [address, size] = find("nvnPrivate0"); address != 0) {
            state.private0_address = address;
            state.private0_size = size;
        }
        if (const auto [address, size] =
                find("_ZN2nn2vi16ListFrameHistoryEPNS0_9FrameInfoEiPKNS0_5LayerE");
            address != 0) {
            state.list_frame_history = address;
        }
        if (const auto [address, size] = find("_ZN2nn2vi20GetLatestFrameNumberEPmPKNS0_5LayerE");
            address != 0) {
            state.get_latest_frame_number = address;
        }
    }
    // Older SDKs ship the driver as a module of its own (an open-world game 1.6.0: "nvn", which
    // exports nvnBootstrapLoader); the version string is then in nnSdk's module.
    for (auto it = modules.begin(); state.sdk_major < 0 && !state.bootstrap_entries.empty() &&
                                    it != modules.end();
         ++it) {
        state.sdk_major =
            SdkMajor(memory, it->first, GetInteger(Core::GetModuleEnd(&process, it->first)));
    }
    // The synthetic addresses: in the first unmapped range from 64 KiB that holds every slot.
    // Nothing is ever mapped executable there, and the JIT reads no guest code for them.
    auto& page_table = process.GetPageTable();
    for (u64 address = 0x10000;;) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page{};
        if (page_table.QueryInfo(std::addressof(info), std::addressof(page), address).IsError()) {
            break;
        }
        const auto svc = info.GetSvcMemoryInfo();
        const u64 end = svc.base_address + svc.size;
        if (svc.state == Kernel::Svc::MemoryState::Free && end - address >= u64{MaxSlots} * 4 * 3) {
            state.synthetic_base = address;
            break;
        }
        if (end <= address) {
            break;
        }
        address = end;
    }
    state.process = &process;
    state.host_memory = &system.DeviceMemory().buffer;
    state.system = &system;
    state.program_id = process.GetProgramId();
}

} // namespace

void Install(Core::System& system, Kernel::KProcess& process) {
#ifdef LICHII_NVN_DIRECT
    constexpr bool built = true;
#else
    constexpr bool built = false;
#endif
    g_state.reset();
    const bool asked = DirectAsked();
    // The hook's block entries are A64 only (ArmDynarmic64): a 32-bit game gets no state.
    std::unique_ptr<State> state_owner =
        built && asked && process.Is64Bit() ? std::make_unique<State>() : nullptr;
    if (state_owner != nullptr) {
        ScanModules(system, process, *state_owner);
#if !defined(__PROSPERO__) // not PS5
#else // PS5
        {
            // Where the game's kinds of memory are (for the 64-bit window's refusals).
            const auto& table = process.GetPageTable().GetBasePageTable();
            LOG_INFO(Core, "NVN direct: regions: heap {:#x}+{:#x}, alias {:#x}+{:#x}, stack {:#x}+{:#x}, kernel map {:#x}+{:#x}, code {:#x}+{:#x}",
                     GetInteger(table.GetHeapRegionStart()), table.GetHeapRegionSize(),
                     GetInteger(table.GetAliasRegionStart()), table.GetAliasRegionSize(),
                     GetInteger(table.GetStackRegionStart()), table.GetStackRegionSize(),
                     GetInteger(table.GetKernelMapRegionStart()), table.GetKernelMapRegionSize(),
                     GetInteger(table.GetAliasCodeRegionStart()), table.GetAliasCodeRegionSize());
        }
#endif // PS5
    }
    g_choice = ChooseRenderer({
        .built = built,
        .override_ = DirectOverride(),
        .setting = Settings::values.nvn_direct_renderer.GetValue(),
        .vulkan = Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Vulkan,
        .is_64bit = process.Is64Bit(),
        .has_nvn = state_owner != nullptr && !state_owner->bootstrap_entries.empty(),
        .fastmem = process.GetPageTable().GetImpl().fastmem_arena != nullptr,
        .replay_failed = g_replay_failed,
        .not_reset = g_not_reset,
    });
    if (state_owner == nullptr || !IsDirect(g_choice)) {
        if (built || IsFallback(g_choice)) {
            LOG_INFO(Core, "Renderer: GPU emulation ({})", Describe(g_choice));
        }
        return;
    }
    LOG_INFO(Core, "Renderer request: NVN direct renderer ({})", Describe(g_choice));
    State& state = *state_owner;
    InstallDirect(state);
    LOG_INFO(Core,
             "NVN hook: {} nvnBootstrapLoader exports (SDK {}), nvnPrivate0 {:#x} ({} bytes), "
             "synthetic addresses from {:#x}",
             state.bootstrap_entries.size(), state.sdk_major, state.private0_address,
             state.private0_size, state.synthetic_base);
    g_state = std::move(state_owner);
}

void DirectStarted() {
    Get()->replay_started = true;
    LOG_INFO(Core, "Renderer: NVN direct renderer ({})", Describe(g_choice));
    TraceStartup("replay started");
}

void DirectFailed() {
    g_replay_failed = true;
    g_choice = RendererChoice::ReplayFailed;
    LOG_WARNING(Core, "Renderer: GPU emulation ({})", Describe(g_choice));
    TraceStartup("replay refused");
    // The game has not run yet: without a state its NVN driver runs, on GPU emulation.
    g_state.reset();
}

void Uninstall() {
#ifdef LICHII_NVN_DIRECT
    {
        // (nvdrv freed the handles with the game's session; a VIC write reported now finds none)
        std::scoped_lock lock{g_pool_handles_mutex};
        g_pool_handles.clear();
    }
#endif
    g_state.reset();
#ifdef LICHII_NVN_DIRECT
    // The front end and the replay as before the first boot (their threads were joined and their
    // objects destroyed with the renderer): the next boot starts them again. When they cannot be
    // reset, later boots fall back to GPU emulation.
    if (IsDirect(g_choice) && !nvn_direct_reset()) {
        g_not_reset = true;
    }
#endif
}

RendererChoice Choice() {
    return g_choice;
}

bool DirectRequested() {
#ifdef LICHII_NVN_DIRECT
    return DirectAsked() &&
           Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Vulkan;
#else
    return false;
#endif
}

void MarkRelaunched() {
    g_relaunched = true;
}

bool DirectNeedsFreshProcess() {
#ifdef LICHII_NVN_DIRECT
    return NeedsFreshProcess({
        .direct_asked = DirectAsked(),
        .vulkan = Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Vulkan,
        .replay_failed = g_replay_failed,
        .not_reset = g_not_reset,
        .relaunched = g_relaunched,
    });
#else
    return false;
#endif
}

Dynarmic::A64::BlockEntryHook (*BlockEntryHookFunction())(u64 pc) {
    // Asked for when the process's JIT is made, before Install decides: HookOf answers nothing
    // while the boot has no state.
    return DirectAsked() ? &HookOf : nullptr;
}

bool OnBlockEntry(u64 pc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory,
                  Kernel::KProcess* process) {
    State& state = *Get();
    if (process != state.process) {
        return false;
    }
#ifdef LICHII_NVN_DIRECT
    return DirectEntry(state, pc, jit, memory);
#else
    return false;
#endif
}

#ifdef LICHII_NVN_DIRECT
namespace {
/// Every 600 presents: the halted calls and the stub census (names called without an
/// implementation).
void LogStubCensus(State& state, u64 present) {
    if (present % 600 != 0) {
        return;
    }
    std::string census;
    std::scoped_lock lock{state.mutex};
    for (const auto& [name, slot] : state.slot_by_name) {
        if (const u64 calls = state.stub_calls[slot].load(std::memory_order_relaxed); calls) {
            census += fmt::format(" {}={}", name, calls);
        }
    }
    LOG_INFO(Core, "NVN direct: present {}: halted calls {}, stubs called:{}", present,
             state.halted_calls.load(), census.empty() ? " none" : census);
}

/// Direct mode's present (nvnQueuePresentTexture): the replay's image goes to
/// Lichii's presenter as a layer whose address names the frame (AccelerateDisplay finds it), and
/// the present's bookkeeping is nx2:vi2's (Service::Nx2PresentBookkeeping): counts, capture,
/// speed limiter, perf stats, pacing to the vblank, and as nx2:vi2's Composite the display
/// HDR-change check.
// (EglantinePS5) Where the game's threads waited, in ns since the last 600-present line: [0]
// nvnSyncWait, [1] nvnQueueFinish, [2] a texture acquire, [3] other blocking calls, [4] the
// present's pacing to its vblank.
std::atomic<u64> g_wait_ns[7]{}; // [5] the present waiting for the replay to fill its frame, [6] for the composite before
// EDEN_NVN_COMPOSITE_WAIT_US=<n> (250; 0: as before, on the host alone): the present waits for the composite before
// it in sleeps of n us in the guest kernel, for 100 ms at most, and only then on the host. A wait on the host keeps
// the presenting thread's guest core, for up to a whole frame when the composite ends at the display's vblank: a
// thread scheduled on that core runs only between presents (a digging game frees a scene in 55 s, not 3).
const int g_composite_wait_us = [] {
    const char* value = std::getenv("EDEN_NVN_COMPOSITE_WAIT_US");
    return value != nullptr ? std::atoi(value) : 250;
}();
bool WaitForComposite(Core::System& system, Service::Nx2PresentBookkeeping& present) {
    const auto step = std::chrono::microseconds{g_composite_wait_us};
    for (auto waited = step; g_composite_wait_us > 0 && waited <= std::chrono::milliseconds{100} &&
                             system.GPU().CompositePending(); waited += step) {
        present.SleepFor(step);
    }
    return system.GPU().WaitForComposite();
}
/// The frame handed over now, once paced to its vblank (as nx2:vi2's present records its timestamp recorder).
/// EDEN_NVN_HISTORY_MODEL=0: shown at that moment, as before; 2: a refresh earlier (EglantinePS5)
void NoteShown(Core::System& system, State& state, u64 number, u32 interval) {
    static const int model = [] {
        const char* value = std::getenv("EDEN_NVN_HISTORY_MODEL");
        return value != nullptr ? std::atoi(value) : 1;
    }();
    const u64 now = system.CoreTiming().GetClockTicks();
    std::scoped_lock lock{state.frames_mutex};
    PresentedFrame& frame = state.frames[number % FrameHistorySize];
    const auto times = state.display_times.Show(now, Common::g_wall_clock.GetGuestCNTFRQ(), interval);
    frame.latched_tick = model == 0 || model == 2 ? now : times.latched;
    frame.shown_tick = model == 0 ? now : model == 2 ? times.latched : times.shown;
}
/// Holds present own until its deadline (EDEN_NVN_DISPLAY_PACE=1: only the display holds one that comes every vblank)
void PaceDirect(Core::System& system, Service::Nx2PresentBookkeeping& present, u64 own, u32 swap_interval,
                Common::HostClock::time_point at, std::chrono::nanoseconds composite, bool shown) {
    using namespace std::chrono_literals;
    const auto start = Common::HostClock::now();
    const auto pacing = present.PresentInterval((swap_interval << 16) | 60, system.ApplicationProcess(), own, nullptr);
    const bool by_display = Service::DisplayPaceMode() == 1 && shown && pacing && pacing->interval < 17ms &&
                            Service::OutputTime(1s) != std::chrono::nanoseconds{1s};
    if (!by_display) {
        present.PaceToVblank(pacing);
    }
    const auto paced = std::chrono::duration_cast<std::chrono::nanoseconds>(Common::HostClock::now() - start);
    g_wait_ns[4].fetch_add(static_cast<u64>(paced.count()), std::memory_order_relaxed);
    PresentLine(own, at, composite, paced);
}
void PresentDirect(Core::System& system, State& state) {
    TellGuestClock(system);
    Service::Nx2NotifyHdrChange(system.Kernel());
    if (!state.present) {
        state.present.emplace(system);
    }
    auto& present = *state.present;
    const u64 own = ++state.presents;
#if !defined(__PROSPERO__) // not PS5
    const auto step = [](const char*) {};
#else // PS5
    // EDEN_NVN_PRESENT_TRACE=1: each step of the first 400 presents (where a present stops).
    static const bool trace_steps = [] {
        const char* value = std::getenv("EDEN_NVN_PRESENT_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    const auto step = [own](const char* what) {
        if (trace_steps && own <= 400) {
            LOG_INFO(Core, "NVN direct: present #{} {}", own, what);
        }
    };
#endif // PS5
    step("begins");
    StallWatchPresent(system, own);
    const u64 number = present.Count(Kernel::GetCurrentThread(system.Kernel()));
    {
        std::scoped_lock lock{state.frames_mutex};
        state.frames[own % FrameHistorySize] = {.number = own,
                                                .queued_tick = system.CoreTiming().GetClockTicks()};
        state.latest_frame = own;
    }
    nvn_direct_frame frame{};
    // (EglantinePS5) The present's waits and frame times on HostClock (the TSC): steady_clock::now()
    // is a system call on the console (~0.9 us), read six times a present here.
    using PresentClock = Common::HostClock;
    PresentSteps steps;
    const auto take_start = steps.Now(PresentSteps::Start);
    const bool acquired = nvn_direct_present_take(&frame) != 0;
    const auto take_end = steps.Now(PresentSteps::Taken);
    g_wait_ns[5].fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(take_end - take_start).count()),
                           std::memory_order_relaxed);
    step(acquired ? "took an image" : "took no image");
    if (own <= 4 || own % 600 == 0) {
        LOG_INFO(Core, "NVN direct: present #{} ({}x{} VkFormat {}, {})", own, frame.width,
                 frame.height, static_cast<int>(frame.format),
                 acquired ? "image acquired" : "no image");
    }
    if (acquired) {
        if (!std::exchange(state.first_image, true)) {
            LOG_INFO(Core, "NVN direct: first replay image acquired at guest present #{}", own);
            TraceStartup("first replay image");
        }
    }
    // The game's present waits for the previous frame's composite (as many images as the window
    // has are in flight between the replay and Lichii's presenter). The wait fails once the GPU
    // stopped (a sync request failed), and nothing is composited then, as in HardwareComposer.
    const bool composite_ready = acquired && WaitForComposite(system, present);
    const auto composite_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(steps.Now(PresentSteps::Shown) - take_end);
    g_wait_ns[6].fetch_add(static_cast<u64>(composite_ns.count()), std::memory_order_relaxed);
    if (Service::DisplayPaceMode() == 2 && composite_ns > std::chrono::microseconds{300}) {
        present.Pacer().Shift((std::min)(composite_ns, std::chrono::nanoseconds{16'683'350}));
    }
    if (composite_ready) {
        u32 crop_width = frame.crop[2] > 0 ? static_cast<u32>(frame.crop[2]) : frame.width;
        u32 crop_height = frame.crop[3] > 0 ? static_cast<u32>(frame.crop[3]) : frame.height;
        if (frame.crop[2] <= 0 && !Settings::IsDockedMode()) {
            // As nx2:vi2: a handheld frame is the top-left 1920x1080 of the image.
            crop_width = (std::min)(crop_width, 1920U);
            crop_height = (std::min)(crop_height, 1080U);
        }
        // As nx2:vi2, the presenter converts by the image's format and colour space: a racing
        // game told HDR presents PQ in RGB10A2.
        const auto image_format =
            frame.format == VK_FORMAT_R16G16B16A16_SFLOAT ? Service::Nx2NativeImageFormat::Rgba16Float
            : frame.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32
                ? Service::Nx2NativeImageFormat::Rgb10A2
                : Service::Nx2NativeImageFormat::Rgba8;
        std::vector<Tegra::FramebufferConfig> layers{Tegra::FramebufferConfig{
            .address = NVN_DIRECT_FRAME_TAG | frame.id,
            .width = frame.width,
            .height = frame.height,
            .stride = frame.width,
            .pixel_format = image_format == Service::Nx2NativeImageFormat::Rgba16Float
                                ? Service::android::PixelFormat::RgbaFp16
                            : image_format == Service::Nx2NativeImageFormat::Rgb10A2
                                ? Service::android::PixelFormat::Rgba1010102
                                : Service::android::PixelFormat::Rgba8888,
            .transform_flags = Service::android::BufferTransformFlags::Unset,
            .crop_rect = {frame.crop[0], frame.crop[1],
                          frame.crop[0] + static_cast<int>(crop_width),
                          frame.crop[1] + static_cast<int>(crop_height)},
            .blending = Tegra::BlendMode::Opaque,
            .color_space = Service::Nx2NativeImageColorSpace(image_format,
                                                             Service::g_nx2_told_hdr.load()),
        }};
        step("waited for the composite before it");
        system.GPU().RequestComposite(std::move(layers), {});
        step("asked for its composite");
    } else if (acquired) {
        step("the wait for the composite before it failed");
    }
    steps.Now(PresentSteps::Asked);
    present.Finish(own);
    steps.Now(PresentSteps::Finished);
    step("finished its bookkeeping");
    PaceDirect(system, present, own, frame.interval, take_start, composite_ns, composite_ready);
    steps.Now(PresentSteps::Paced);
    PresentLate(own, steps);
    step("paced");
    nvn_direct_hitch_window_present();
#if !defined(__PROSPERO__) // not PS5
#else // PS5
    {
        // The port's frame-time line, as nx2:vi2 logs it for presents of the game's own driver
        // (the port's tools read "last 600 presents: frame N us" and the game speed at its end).
        static PresentClock::time_point last{}, window_start{};
        static u64 max_us = 0, over_100_ms = 0, window_game_ns = 0;
        const auto now = PresentClock::now();
        if (last == PresentClock::time_point{}) {
            window_start = now;
            window_game_ns = present.game_time_ns;
        } else {
            const u64 us = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - last).count());
            max_us = (std::max)(max_us, us);
            over_100_ms += us > 100'000 ? 1 : 0;
            // EglantinePS5: each present gap over 50 ms, at its time (the first 40), to set it beside what the log shows then
            if (us > 50'000) {
                static int logged;
                if (logged++ < 40) LOG_INFO(Service, "NVN direct present {} came {:.1f} ms after the one before", own, static_cast<double>(us) / 1000.0);
            }
        }
        last = now;
        if (own % 600 == 0) {
            const u64 total_us = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - window_start).count());
            const double speed_pct = total_us != 0 ? static_cast<double>(present.game_time_ns - window_game_ns) / 10.0 /
                                                         static_cast<double>(total_us)
                                                   : 0.0;
            LOG_INFO(Service,
                     "NVN direct last 600 presents: frame {} us (max {}, {} over 100 ms), game speed {:.1f}%",
                     total_us / 600, max_us, over_100_ms, speed_pct);
            if (eden_cpu_seconds_window) eden_cpu_seconds_window(speed_pct);  // (its line follows within 10 ms)
            {
                u64 w[7];
                for (int i = 0; i < 7; ++i) w[i] = g_wait_ns[i].exchange(0, std::memory_order_relaxed);
                LOG_INFO(Service,
                         "NVN direct waits a frame (all threads): sync {:.2f} ms, queue finish {:.2f} ms, "
                         "texture acquire {:.2f} ms, other {:.2f} ms; present paced to its vblank {:.2f} ms, "
                         "waited for its frame's replay {:.2f} ms, for the composite before {:.2f} ms",
                         w[0] / 600e6, w[1] / 600e6, w[2] / 600e6, w[3] / 600e6, w[4] / 600e6, w[5] / 600e6,
                         w[6] / 600e6);
                // (EglantinePS5) The sync waits by where the fence was meanwhile (nvn_dispatch.c)
                u64 sw[6];
                nvn_direct_sync_wait_take(sw);
                LOG_INFO(Service,
                         "NVN direct sync waits a frame by where the fence was: not queued yet {:.2f} ms, "
                         "on the GPU {:.2f} ms, published until the game saw it {:.2f} ms, not split {:.2f} ms; "
                         "window acquire syncs {:.2f} ms of it; {:.1f} waits",
                         sw[0] / 600e6, sw[1] / 600e6, sw[2] / 600e6, sw[3] / 600e6, sw[4] / 600e6, sw[5] / 600.0);
            }
            if (g_call_times) {
                std::vector<std::pair<u64, std::pair<int, u64>>> top;
                u64 all = 0, calls = 0;
                for (int i = 0; i < CallTimeSlots; ++i) {
                    const u64 ticks = g_call_ticks[i].exchange(0, std::memory_order_relaxed);
                    const u64 n = g_call_count[i].exchange(0, std::memory_order_relaxed);
                    all += ticks;
                    calls += n;
                    if (ticks != 0) top.emplace_back(ticks, std::make_pair(i, n));
                }
                std::sort(top.rbegin(), top.rend());
                std::string text;
                for (size_t i = 0; i < top.size() && i < 14; ++i) {
                    const int slot = top[i].second.first;
                    const char* name = nvn_direct_name(slot);
                    text += fmt::format("; {} {:.0f} x {:.2f} ms", name ? name : "?",
                                        static_cast<double>(top[i].second.second) / 600.0,
                                        static_cast<double>(top[i].first) / 1.5963e6 / 600.0);
                }
                const u64 entry_ticks = g_entry_ticks.exchange(0, std::memory_order_relaxed);
                const u64 entries = g_entry_count.exchange(0, std::memory_order_relaxed);
                {
                    std::vector<std::pair<u64, std::pair<u64, u64>>> threads;
                    {
                        std::scoped_lock lock{CallTally::g_thread_tally_mutex};
                        threads.assign(CallTally::g_thread_tally.begin(), CallTally::g_thread_tally.end());
                        CallTally::g_thread_tally.clear();
                    }
                    // by thread (summed over its functions), then the top thread-function pairs
                    std::unordered_map<u64, std::pair<u64, u64>> sums;
                    for (const auto& [key, v] : threads) { sums[key >> 16].first += v.first; sums[key >> 16].second += v.second; }
                    std::vector<std::pair<u64, std::pair<u64, u64>>> by(sums.begin(), sums.end());
                    std::sort(by.begin(), by.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
                    std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
                    std::string per;
                    for (size_t i = 0; i < by.size() && i < 6; ++i) {
                        per += fmt::format("; t{} {:.0f} x {:.2f} ms", by[i].first, static_cast<double>(by[i].second.second) / 600.0,
                                           static_cast<double>(by[i].second.first) / 1.5963e6 / 600.0);
                    }
                    per += " | by thread and function";
                    for (size_t i = 0; i < threads.size() && i < 12; ++i) {
                        const u16 front = static_cast<u16>(threads[i].first & 0xffff);
                        const char* name = front != 0xffff ? nvn_direct_name(front) : "?";
                        per += fmt::format("; t{} {} {:.0f} x {:.2f} ms", threads[i].first >> 16, name ? name + (std::strncmp(name, "nvn", 3) == 0 ? 3 : 0) : "?",
                                           static_cast<double>(threads[i].second.second) / 600.0, static_cast<double>(threads[i].second.first) / 1.5963e6 / 600.0);
                    }
                    LOG_INFO(Service, "NVN direct hook a frame by guest thread{}", per);
                }
                LOG_INFO(Service, "NVN direct calls a frame: {:.0f} calls, {:.2f} ms host time; the hook {:.0f} entries, {:.2f} ms with its own work{}",
                         static_cast<double>(calls) / 600.0, static_cast<double>(all) / 1.5963e6 / 600.0,
                         static_cast<double>(entries) / 600.0, static_cast<double>(entry_ticks) / 1.5963e6 / 600.0, text);
            }
            window_start = now;
            window_game_ns = present.game_time_ns;
            max_us = 0;
            over_100_ms = 0;
        }
    }
#endif // PS5
    NoteShown(system, state, own, frame.interval);
    LogStubCensus(state, number);
}
} // namespace
#endif

void OnDirectCpuWrite(u64 address, u64 size) {
#ifdef LICHII_NVN_DIRECT
    nvn_direct_cpu_written(address, size);
#else
    (void)address;
    (void)size;
#endif
}

void OnDirectHostFill(u64 address, u64 size) {
#ifdef LICHII_NVN_DIRECT
    nvn_direct_host_fill_begin(address, size);
#else
    (void)address;
    (void)size;
#endif
}

bool OnGuestUnmap(const Common::PageTable& page_table, u64 address, u64 size) {
#ifdef LICHII_NVN_DIRECT
    const State* const state = Get();
    if (state != nullptr && state->direct_ready &&
        &page_table == &state->process->GetPageTable().GetImpl()) {
        nvn_direct_guest_unmap(address, size);
        return true;
    }
#else
    (void)page_table;
    (void)address;
    (void)size;
#endif
    return false;
}

void OnGuestUnmapDone() {
#ifdef LICHII_NVN_DIRECT
    nvn_direct_guest_unmap_done();
#endif
}

void RunHaltedCall(Core::System& system, std::array<u64, 8>& args) {
#ifdef LICHII_NVN_DIRECT
    State& state = *Get();
    const u32 slot = std::exchange(t_halted_slot, MaxSlots);
    if (slot == MaxSlots) {
        LOG_CRITICAL(Core, "NVN direct: a halted call without its slot");
        return;
    }
    state.halted_calls.fetch_add(1, std::memory_order_relaxed);
    const Slot& target = state.slots[slot];
    // A wait for the replay's GPU (SyncWait, QueueFinish) or for a composite still reading the
    // image a window acquire hands out sleeps in the guest kernel until it would not wait: a host
    // wait here held the guest core, so the game's other threads there stopped (one of them may
    // be the one whose submission the GPU waits for).
    const bool sync_wait = std::string_view{nvn_direct_name(target.front)} == "nvnSyncWait";
    bool waited = false;
    // (EglantinePS5) On HostClock (the TSC): read for every halted call, steady_clock::now() is a
    // system call on the console (~0.9 us).
    const auto wait_start = Common::HostClock::now();
    if (nvn_direct_call_blocks(target.front, args.data())) {
        auto& kernel = system.Kernel();
        const s64 start = kernel.HardwareTimer().GetTick();
        const u64 timeout = sync_wait ? args[1] : ~u64{0};
        const u64 replay_t0 = sync_wait ? nvn_direct_now_ns() : 0; // (EglantinePS5: the sync wait's split, nvn_dispatch.c)
        // (EglantinePS5) EDEN_NVN_WAIT_SLICE_US=n (read once; default 200, 20 to 1000000): the
        // longest guest sleep between two checks (ticks are ns). The sleeps start at 50 us (or n
        // if smaller) and double up to it, and the wait ends up to one sleep after the fence was
        // published (the sync waits line's "published until the game saw it"). At 1000, the default
        // before, a wait past ~1.5 ms checked once a ms: in the 300-frame windows of 2P races where the
        // game waits on a fence every other frame (bench-ftl-2p, 0.5-0.6 waits a frame), 0.20-0.27 ms a
        // frame of its 1.1-2.3 ms of waits were after the publish, ~0.45 ms a wait, against 0.7-2.2 ms
        // a frame of late presents there. At 200 a waiting thread wakes five times a ms instead of once
        // (a timer event and a switch to it each, on a core that idles meanwhile).
        static const s64 max_slice = [] {
            const char* value = std::getenv("EDEN_NVN_WAIT_SLICE_US");
            const long us = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
            return us > 0 ? std::clamp<s64>(static_cast<s64>(us), 20, 1'000'000) * 1000 : s64{200'000};
        }();
        s64 slice = (std::min)(s64{50'000}, max_slice);
        while (nvn_direct_call_blocks(target.front, args.data())) {
            const s64 now = kernel.HardwareTimer().GetTick();
            if (timeout != ~u64{0} && static_cast<u64>(now - start) >= timeout) {
                break;
            }
            static_cast<void>(Kernel::GetCurrentThread(kernel).Sleep(kernel, now + slice));
            slice = (std::min)(slice * 2, max_slice);
        }
        waited = true;
        if (sync_wait) {
            nvn_direct_sync_wait_note(args.data(), replay_t0);
            args[1] = 0; // (answered from the state now, without a host wait)
        }
        const std::string_view name{nvn_direct_name(target.front)};
        g_wait_ns[sync_wait ? 0 : name == "nvnQueueFinish" ? 1 : name.ends_with("AcquireTexture") ? 2 : 3].fetch_add(
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Common::HostClock::now() - wait_start).count()),
            std::memory_order_relaxed);
    }
    // No halting call takes or returns floats (checked at the first one), and none of HaltingCalls
    // takes arguments on the stack (sp 0).
    const std::array<u64, 8> v{};
    u64 v0 = 0;
    {
        const CallScope call_scope{target.front};
        args[0] = nvn_direct_call(target.front, args.data(), v.data(), 0, t_halted_lr, &v0);
    }
    ReportStrictWrites();
    if (sync_wait && waited && args[0] == 0) {
        args[0] = 1; // NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED: it was signalled while waiting
    }
    if (std::string_view{nvn_direct_name(target.front)} != "nvnQueuePresentTexture") {
        return;
    }
    PresentDirect(system, state);
#else
    (void)system;
    (void)args;
#endif
}

} // namespace Core::NvnHook
