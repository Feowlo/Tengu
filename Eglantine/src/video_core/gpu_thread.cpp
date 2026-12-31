#if !defined(__PROSPERO__) // not PS5
#elif defined(EDEN_DEV_PROFILE) // PS5 development build
#include <cstdlib>
#include "headless/performance.h"
namespace VideoCore { class RendererBase; }
namespace Eden { bool LoadingTick(VideoCore::RendererBase&, bool idle); }
#else // PS5
namespace VideoCore { class RendererBase; }
namespace Eden { bool LoadingTick(VideoCore::RendererBase&, bool idle); }
#endif // PS5
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>
#include <chrono>
#include <thread>

#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "common/assert.h"
#include "common/dkb_cpu_trace.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/frontend/graphics_context.h"
#include "video_core/control/scheduler.h"
#include "video_core/dma_pusher.h"
#include "video_core/front_qmd.h"
#include "video_core/gpu.h"
#include "video_core/gpu_trace/recorder.h"
#include "video_core/gpu_thread.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2.h"
#include "video_core/nx2_back_idle_trace.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_profile.h"
#include "video_core/host1x/host1x.h"
#include "video_core/renderer_base.h"

namespace VideoCommon::GPUThread {

namespace {

// Tells a CPU thread waiting in PushCommand that its command ran.
void SignalCommand(SynchState& state, u64 fence, bool block) {
    state.signaled_fence.store(fence);
    if (block) {
        // We have to lock the write_lock to ensure that the condition_variable wait not get a
        // race between the check and the lock itself.
        std::scoped_lock lk{state.write_lock};
        state.cv.notify_all();
    }
}

} // Anonymous namespace

ThreadManager::ThreadManager(Core::System& system_)
    : system{system_}
{}

#if !defined(__PROSPERO__) // not PS5
ThreadManager::~ThreadManager() = default;
#else // PS5
ThreadManager::~ThreadManager() { Stop(); }
#endif // PS5

#if !defined(__PROSPERO__) // not PS5
void ThreadManager::StartThread(VideoCore::RendererBase& renderer, Core::Frontend::GraphicsContext& context, Tegra::Control::Scheduler& scheduler) {
    rasterizer = renderer.ReadRasterizer();
    thread = std::jthread([&](std::stop_token stop_token) {
#else // PS5
void ThreadManager::RunWorker(VideoCore::RendererBase& renderer, Core::Frontend::GraphicsContext& context, Tegra::Control::Scheduler& scheduler) {
    const auto stop_token = stop_source.get_token();
#endif // PS5
        const Common::DkbCpuTrace::Registration cpu_trace{Common::DkbCpuTrace::Role::GpuCommand};
        const VideoCommon::StutterTrace::ThreadScope stutter_thread{
            VideoCommon::StutterTrace::Thread::Front};
        Common::SetCurrentThreadName("GPU");
        VideoCommon::GpuSplit::MarkGpuThread();
#ifdef __linux__
        // The pending-channel waits below sleep 500 us; the default timer slack adds up to 50 more.
        prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
#endif
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
        Common::SetCurrentThreadToPerformanceCores();
        if (Settings::values.pin_gpu_threads.GetValue()) {
            Common::PinCurrentThread(Common::PinnedRole::GpuFront);
        }
        system.RegisterHostThread();

        auto current_context = context.Acquire();
#if !defined(__PROSPERO__) // not PS5
#else // PS5
        unsigned dispatches = 0;
#endif // PS5
        CommandDataContainer next;
        // When a pending channel last moved or a command arrived (see the waits below). On
        // HostClock (EglantinePS5: the TSC): steady_clock::now() is a system call on the console
        // (~0.9 us), read after every command and in every 2 us round of the pending poll below.
        using WaitClock = Common::HostClock;
        auto last_progress = WaitClock::now();
        // For this long after that the thread waits in hardware, then it blocks in the OS. In
        // hardware it looks at the words the channels wait on every WordCheckPeriod and polls the
        // channels in full every PendingPollPeriod.
        constexpr std::chrono::nanoseconds PendingPoll = std::chrono::microseconds{500};
        constexpr std::chrono::nanoseconds PendingPollPeriod = std::chrono::microseconds{20};
        constexpr std::chrono::nanoseconds WordCheckPeriod = std::chrono::microseconds{2};
        // How the last wait ended, counted when a channel moves after it.
        enum class WaitEnd { None, Woken, PollTimedOut, SleepTimedOut };
        WaitEnd last_wait = WaitEnd::None;
        auto& wake = Tegra::Nx2PendingWake::Get();
        auto& waiters = Tegra::Nx2SemaphoreWaiters::Get();
        auto& acquire_stats = VideoCommon::g_acquire_stats;
        namespace Profile = VideoCommon::Nx2Profile;
        auto& split = VideoCommon::GpuSplit::Get();
        namespace BackIdleTrace = VideoCommon::BackIdleTrace;
        using FrontState = BackIdleTrace::FrontState;
        while (!stop_token.stop_requested()) {
            Profile::Report();
            split.MaybeStart(system);
            if (VideoCommon::g_acquire_counting) {
                split.ReportAcquire();
            }
            if (scheduler.HasPendingChannels()) {
                // Suspended channels wait on semaphores and list copies: a new command, a GPU
                // release or a finished copy wakes the wait below at once (Nx2PendingWake), so
                // arm it before looking.
                wake.Arm();
                bool resumed = false;
                {
                    Profile::Scope scope{Profile::Zone::ResumePending};
                    resumed = scheduler.ResumePending(system.GPU());
                }
                if (split.Active()) {
                    VideoCommon::FrontQmdView::Get().MaybeTakeOver(split);
                }
                const bool popped = state.queue.TryPop(next);
                if (popped) {
                    BackIdleTrace::SetFrontState(FrontState::Parse);
                }
                if (resumed || popped) {
                    if (last_wait == WaitEnd::PollTimedOut) {
                        VideoCommon::Count(acquire_stats.front_found_polling);
                    } else if (last_wait == WaitEnd::SleepTimedOut) {
                        VideoCommon::Count(acquire_stats.front_found_late);
                    }
                    last_wait = WaitEnd::None;
                    last_progress = WaitClock::now();
                }
                if (!popped) {
                    if (!scheduler.HasPendingChannels()) {
                        continue;
                    }
                    if (BackIdleTrace::Enabled()) {
                        BackIdleTrace::SetFrontState(scheduler.WaitsForListCopy()
                                                         ? FrontState::PendingCopy
                                                         : FrontState::PendingSemaphore);
                    }
                    // A racing game's channels wait for semaphores its CPU releases, stores
                    // that send no wake, and the CPU usually releases soon after: for half a
                    // millisecond wait in hardware, watching the semaphore words, then block in
                    // the OS for 500 us at a time. A full poll every 20 us catches what sends no
                    // wake and changes no word, such as a release a shader wrote to the caches.
                    // An adventure game waits here ~330 times a second and its present waits for the
                    // work behind them: with 1 ms sleeps the present waited ~17 ms a frame in
                    // A village, with 50 us ~1 ms.
                    Profile::Scope scope{Profile::Zone::PendingSleep};
                    split.SettleIdleBack();
                    const auto now = WaitClock::now();
                    bool woken = false;
                    if (now - last_progress < PendingPoll) {
                        VideoCommon::Count(acquire_stats.front_polls);
                        last_wait = WaitEnd::PollTimedOut;
                        const auto poll_end =
                            std::min(now + PendingPollPeriod, last_progress + PendingPoll);
                        auto until = now;
                        do {
                            until = std::min(WaitClock::now() + WordCheckPeriod,
                                             poll_end);
                            if (wake.Poll(until)) {
                                woken = true;
                                break;
                            }
                            if (waiters.WordStored()) {
                                VideoCommon::Count(acquire_stats.front_stored);
                                last_wait = WaitEnd::Woken;
                                break;
                            }
                        } while (until < poll_end);
                    } else {
                        VideoCommon::Count(acquire_stats.front_sleeps);
                        last_wait = WaitEnd::SleepTimedOut;
                        woken = wake.Sleep(std::chrono::microseconds{500});
                    }
                    if (woken) {
                        VideoCommon::Count(acquire_stats.front_woken);
                        last_wait = WaitEnd::Woken;
                    }
                    continue;
                }
            } else {
#if !defined(__PROSPERO__) // not PS5
#elif defined(EDEN_DEV_PROFILE) // PS5 development build
                if (Eden::LoadingTick(renderer, false)) {
                    if (!state.queue.TryPop(next)) {
                        Eden::LoadingTick(renderer, true);
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        continue;
                    }
                } else {
                { ::Eden::Performance::Timer idle_timer(::Eden::Performance::gpu_queue_wait);
#else // PS5
                if (Eden::LoadingTick(renderer, false)) {
                    if (!state.queue.TryPop(next)) {
                        Eden::LoadingTick(renderer, true);
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        continue;
                    }
                } else {
#endif // PS5
                Profile::Scope scope{Profile::Zone::Idle};
                BackIdleTrace::SetFrontState(FrontState::QueueEmpty);
                state.queue.PopWait(next, stop_token);
#if !defined(__PROSPERO__) // not PS5
#elif defined(EDEN_DEV_PROFILE) // PS5 development build
                }
                }
#else // PS5
                }
#endif // PS5
                BackIdleTrace::SetFrontState(FrontState::Parse);
            }
            if (stop_token.stop_requested()) {
                break;
            }
            if (VideoCommon::GpuTrace::g_requested.load(std::memory_order_relaxed) ||
                VideoCommon::GpuTrace::g_file_trigger) {
                const auto* const submit = std::get_if<SubmitListCommand>(&next.data);
                VideoCommon::GpuTrace::OnCommand(
                    system, scheduler.HasPendingChannels(), submit ? &submit->entries : nullptr,
                    submit ? submit->channel : -1, std::holds_alternative<GPUTickCommand>(next.data));
            }
            if (split.Active()) {
                VideoCommon::FrontQmdView::Get().MaybeTakeOver(split);
                // Only command lists are parsed here; everything else runs on the back thread
                // in order, and so does the signal that the command ran.
                auto* const rasterizer_ptr = renderer.ReadRasterizer();
                if (!std::holds_alternative<SubmitListCommand>(next.data)) {
                    // Maps and flushes may change what the snapshot copier reads.
                    Tegra::DmaPusher::WaitForSnapshotCopies();
                }
                if (auto* submit_list = std::get_if<SubmitListCommand>(&next.data)) {
                    // The guest may have written pages the caches don't watch since the lists
                    // before it: uniform keeps end here, in order on the back. It writes no guest
                    // memory.
                    split.Defer([] { VideoCommon::Nx2FastDraw::NoteSync(); },
                                VideoCommon::GpuSplit::FastDrawNeutral,
                                VideoCommon::GpuSplit::Writes::Noted);
                    Profile::Scope scope{Profile::Zone::Push};
                    scheduler.Push(system.GPU(), submit_list->channel, std::move(submit_list->entries));
                } else if (std::holds_alternative<GPUTickCommand>(next.data)) {
                    // TickWork ends fast draw reuse itself when it runs a request.
                    split.Defer([gpu = &system.GPU()] { gpu->TickWork(); },
                                VideoCommon::GpuSplit::FastDrawNeutral,
                                VideoCommon::GpuSplit::Writes::Caches);
                } else if (auto* run = std::get_if<RunCommand>(&next.data)) {
                    if (run->before_later_reads) {
                        // GPU memory maps unmap caches (UnmapMemory downloads): the back's state.
                        split.DeferFunction(std::move(run->func));
                        split.Drain(VideoCommon::DrainSite::Map);
                    } else {
                        split.DeferFunction(std::move(run->func));
                    }
                } else if (const auto* flush = std::get_if<FlushRegionCommand>(&next.data)) {
                    split.Defer([rasterizer_ptr, addr = flush->addr,
                                 size = flush->size] { rasterizer_ptr->FlushRegion(addr, size); },
                                0, VideoCommon::GpuSplit::Writes::Caches);
                } else if (const auto* invalidate = std::get_if<InvalidateRegionCommand>(&next.data)) {
                    split.Defer(
                        [rasterizer_ptr, addr = invalidate->addr, size = invalidate->size] {
                            rasterizer_ptr->OnCacheInvalidation(addr, size);
                        },
                        0, VideoCommon::GpuSplit::Writes::Noted);
                } else {
                    ASSERT(false);
                }
                split.Defer([state_ptr = &state, fence = next.fence,
                             block = next.block] { SignalCommand(*state_ptr, fence, block); },
                            VideoCommon::GpuSplit::FastDrawNeutral,
                            VideoCommon::GpuSplit::Writes::Noted);
                split.Publish();
                last_progress = WaitClock::now();
                continue;
            }
            // Match split Call boundaries before callbacks, flushes and invalidations, and
            // conservatively end reuse at each submitted list, including channel changes.
            VideoCommon::Nx2FastDraw::BreakUnsplit(VideoCommon::Nx2FastDraw::Reason::Call);
            if (!std::holds_alternative<SubmitListCommand>(next.data)) {
                Tegra::DmaPusher::WaitForSnapshotCopies();
            }
            if (auto* submit_list = std::get_if<SubmitListCommand>(&next.data)) {
                VideoCommon::Nx2FastDraw::NoteSync();
#if !defined(__PROSPERO__) // not PS5
#elif defined(EDEN_DEV_PROFILE) // PS5 development build
                const auto count = ++dispatches;
                if (count <= 3 || ::Eden::Performance::BootTrace()) LOG_INFO(Render_OpenGL, "EDEN_GPU_DISPATCH_BEGIN count={}", count);
                { ::Eden::Performance::Timer dispatch_timer(::Eden::Performance::gpu_dispatch);
#else // PS5
                const auto count = ++dispatches;
                if (count <= 3) LOG_INFO(Render_OpenGL, "EDEN_GPU_DISPATCH_BEGIN count={}", count);
#endif // PS5
                Profile::Scope scope{Profile::Zone::Push};
                scheduler.Push(system.GPU(), submit_list->channel, std::move(submit_list->entries));
#if !defined(__PROSPERO__) // not PS5
#elif defined(EDEN_DEV_PROFILE) // PS5 development build
                }
                if (count <= 3 || ::Eden::Performance::BootTrace()) LOG_INFO(Render_OpenGL, "EDEN_GPU_DISPATCH_END count={}", count);
#else // PS5
                if (count <= 3) LOG_INFO(Render_OpenGL, "EDEN_GPU_DISPATCH_END count={}", count);
#endif // PS5
            } else if (std::holds_alternative<GPUTickCommand>(next.data)) {
                Profile::Scope scope{Profile::Zone::Tick};
                system.GPU().TickWork();
            } else if (auto* run = std::get_if<RunCommand>(&next.data)) {
                Profile::Scope scope{Profile::Zone::Run};
                run->func();
            } else if (const auto* flush = std::get_if<FlushRegionCommand>(&next.data)) {
                Profile::Scope scope{Profile::Zone::FlushInvalidate};
                renderer.ReadRasterizer()->FlushRegion(flush->addr, flush->size);
            } else if (const auto* invalidate = std::get_if<InvalidateRegionCommand>(&next.data)) {
                Profile::Scope scope{Profile::Zone::FlushInvalidate};
                renderer.ReadRasterizer()->OnCacheInvalidation(invalidate->addr, invalidate->size);
            } else {
                ASSERT(false);
            }
            SignalCommand(state, next.fence, next.block);
            last_progress = WaitClock::now();
        }
#if !defined(__PROSPERO__) // not PS5
    });
#else // PS5
#endif // PS5
}

void ThreadManager::SubmitList(s32 channel, Tegra::CommandList&& entries, bool is_async) {
    PushCommand(SubmitListCommand(channel, std::move(entries)), false, is_async);
}

void ThreadManager::FlushRegion(DAddr addr, u64 size, bool is_async) {
    if (!is_async) {
        // Always flush with synchronous GPU mode
        PushCommand(FlushRegionCommand(addr, size), false, is_async);
    }
}

void ThreadManager::TickGPU(bool is_async) {
    PushCommand(GPUTickCommand(), false, is_async);
}

void ThreadManager::Run(std::function<void()>&& func, bool is_async, bool before_later_reads) {
    PushCommand(RunCommand{std::move(func), before_later_reads}, false, is_async);
}

void ThreadManager::InvalidateRegion(DAddr addr, u64 size) {
    rasterizer->OnCacheInvalidation(addr, size);
}

void ThreadManager::FlushAndInvalidateRegion(DAddr addr, u64 size, bool is_async) {
    if (Settings::IsGPULevelHigh()) {
        if (!is_async) {
            PushCommand(FlushRegionCommand(addr, size), false, is_async);
        } else {
            auto& gpu = system.GPU();
            const u64 fence = gpu.RequestFlush(addr, size);
            if (fence == 0) {
                return;
            }
            TickGPU(is_async);
            if (!gpu.WaitForSyncOperation(fence)) {
                return;
            }
        }
    }
    rasterizer->OnCacheInvalidation(addr, size);
}

u64 ThreadManager::PushCommand(CommandData&& command_data, bool block, bool is_async) {
    if (!is_async) {
        // In synchronous GPU mode, block the caller until the command has executed
        block = true;
    }

    std::unique_lock lk(state.write_lock);
#if !defined(__PROSPERO__) // not PS5
    const u64 fence{++state.last_fence};
    state.queue.EmplaceWait(std::move(command_data), fence, block);
#else // PS5
    // The guest's threads wait while GuestQueueLimit commands are queued (the port's back-pressure:
    // the game must not run far ahead of the GPU thread). The GPU threads' own commands use the
    // room beyond: GPURender and the back post a tick for a reached present while the front waits
    // for them in a drain and pops nothing, and with the queue full of the guest's commands
    // neither moved (upstream's queue has 4096 entries and never fills).
    // A thread that waits for room does not hold write_lock meanwhile: a guest thread asleep with
    // it kept the back's tick out, and the front waited for the back. A command's fence is taken
    // when it is queued, under the lock, so fences stay in queue order.
    const bool own_thread = VideoCommon::GpuSplit::OnGpuThread() ||
                            VideoCommon::GpuSplit::OnBackThread() ||
                            VideoCommon::GpuSplit::PlayingUnlent();
    u64 fence{};
    for (;;) {
        if (stop_source.stop_requested()) {
            return state.signaled_fence.load(std::memory_order_relaxed);
        }
        if (own_thread || state.queue.Size() < SynchState::GuestQueueLimit) {
            fence = state.last_fence + 1;
            if (state.queue.TryEmplace(std::move(command_data), fence, block)) {
                state.last_fence = fence;
                break;
            }
        }
        lk.unlock();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        lk.lock();
    }
#endif // PS5
    Tegra::Nx2PendingWake::Get().Notify();

    if (block) {
#if !defined(__PROSPERO__) // not PS5
        state.cv.wait(lk, thread.get_stop_token(), [this, fence] {
#else // PS5
        state.cv.wait(lk, stop_source.get_token(), [this, fence] {
#endif // PS5
            return fence <= state.signaled_fence.load(std::memory_order_relaxed);
        });
    }

    return fence;
}

void ThreadManager::NotifyShutdown() {
#if !defined(__PROSPERO__) // not PS5
    if (thread.joinable()) {
        thread.request_stop();
        thread.join();
    }
#else // PS5
    Stop();
#endif // PS5
    // Queued snapshot copies read the channels' memory managers, which services free next.
    Tegra::DmaPusher::WaitForSnapshotCopies();
    VideoCommon::GpuSplit::Get().Stop();
}

} // namespace VideoCommon::GPUThread

#if !defined(__PROSPERO__) // not PS5
#else // PS5
// SPDX-License-Identifier: GPL-3.0-or-later
// PS5-only ThreadManager lifecycle; RunWorker retains Eden's worker body.
#include <memory>
#include <cstdio>
#include <system_error>
#include "headless/diagnostics.h"
#include "headless/gpu_failure.h"

namespace VideoCommon::GPUThread {
void ThreadManager::StartThread(VideoCore::RendererBase& renderer,
        Core::Frontend::GraphicsContext& context, Tegra::Control::Scheduler& scheduler) {
    Stop();
    (void)Eden::TakeGpuFailure();
    stop_source = std::stop_source{};
    rasterizer = renderer.ReadRasterizer();
    const auto check = [](int result) {
        if (result) throw std::system_error(result, std::generic_category(), "PS5 GPU worker");
    };
    pthread_attr_t attributes;
    check(pthread_attr_init(&attributes));
    struct DestroyAttributes {
        pthread_attr_t* attributes;
        ~DestroyAttributes() {
            if (pthread_attr_destroy(attributes)) std::terminate();
        }
    } cleanup{&attributes};
    check(pthread_attr_setstacksize(&attributes, 1024 * 1024));
    struct StartData {
        ThreadManager* owner;
        VideoCore::RendererBase& renderer;
        Core::Frontend::GraphicsContext& context;
        Tegra::Control::Scheduler& scheduler;
    };
    auto data = std::make_unique<StartData>(StartData{this, renderer, context, scheduler});
    check(pthread_create(&thread, &attributes, [](void* opaque) noexcept -> void* {
        const std::unique_ptr<StartData> start{static_cast<StartData*>(opaque)};
        try {
            start->owner->RunWorker(start->renderer, start->context, start->scheduler);
        } catch (const std::exception& error) {
            Eden::Report("GPU worker", error.what());
            Eden::RecordGpuFailure(std::current_exception());
            start->owner->stop_source.request_stop();
        } catch (...) {
            Eden::Report("GPU worker", "Unknown exception");
            Eden::RecordGpuFailure(std::current_exception());
            start->owner->stop_source.request_stop();
        }
        return nullptr;
    }, data.get()));
    data.release();
    thread_joinable = true;
    std::puts("EDEN_GPU_WORKER_STACK bytes=1048576");
}

void ThreadManager::Stop() {
    stop_source.request_stop();
    if (thread_joinable) {
        if (pthread_join(thread, nullptr)) std::terminate();
        thread_joinable = false;
    }
}
} // namespace VideoCommon::GPUThread

#endif // PS5