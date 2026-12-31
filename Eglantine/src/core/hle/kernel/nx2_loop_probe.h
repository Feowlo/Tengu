// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstddef>

namespace Core {
class ArmInterface;
}

namespace Kernel {
class KernelCore;
class KProcess;
class KThread;
}

// The blank watch's closer look (EDEN_NVN_BLANK_WATCH, nvn_stall_watch.inc) at a guest thread that computes
// without end. Run compares the application's threads with the look before (the first Run looks twice, a
// second apart). A thread that is runnable both times below the same callers is sampled: its core is
// interrupted 64 times in a second and each time the JIT has left the thread's code, its registers are kept.
// A thread whose samples all stand behind an SVC only waits and is passed over. For the others the log gets
// the PCs with their counts, the registers that change and those that do not, how much of the second the
// thread had a core and how long that core has run without a switch. logs/guest-loop.bin (text) gets every
// sample, the 4 KiB pages of code round every PC and caller, 256 bytes at every register that points to
// memory, the stack's top, and for every thread that waits on an address the 256 bytes round it in each look.
// tools/guest-loop-disasm.py reads that file.
namespace Kernel::Nx2LoopProbe {

/// The thread whose JIT exits are sampled; nullptr but for the second a probe takes.
inline std::atomic<const KThread*> g_target{};

/// One relaxed load at a JIT exit.
inline bool Wanted(const KThread* thread) {
    return g_target.load(std::memory_order_relaxed) == thread;
}

/// On the core's host thread, after the JIT returned from the wanted thread: keeps its registers.
void Sample(const Core::ArmInterface& jit, size_t core);

/// On a host thread that runs no guest code. Takes one to five seconds.
void Run(KernelCore& kernel, KProcess* process);

} // namespace Kernel::Nx2LoopProbe
