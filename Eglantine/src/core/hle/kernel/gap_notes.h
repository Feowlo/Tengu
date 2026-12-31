// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// (EglantinePS5) What the game was at while it showed no picture, for the renderer's hitch lines
// (vka_hitch_gap.h): "hitch:   the game meanwhile: ...". A pause with an idle renderer and no new shader or texture
// said only whether all guest cores idled: a party game's 0.63 s (runs/jam472, 540 ms of it idle in 2810
// stretches) and a digging game's 0.39 and 0.57 s (runs/dkb478_1, never idle) had no name. Now, for each frame:
//  - the guest threads found in game code on the cores, looked at every 10 ms once the frame is 40 ms late;
//  - what the presenting thread waited for at the same looks;
//  - the service calls that took the most time, their count and time (from the request to the reply's making).
// Cost: two reads of the TSC and three additions a service call; the looks only in a late frame.
// DM_VK_HITCH_GAP=0 (live): no looks and no line.

#include <string>

#include "common/common_types.h"

namespace Kernel {
class KThread;
class PhysicalCore;
} // namespace Kernel

namespace Kernel::GapNotes {

/// A core lives from Add to Remove: the looks go to these.
void AddCore(PhysicalCore* core);
void RemoveCore(PhysicalCore* core);

/// The thread whose present this is (on itself).
void Presents(const KThread& thread);

/// A service call done. `service`: the service's name, a string constant.
void Call(const char* service, u32 command, s64 ns);

/// Times a service call from here to the end of the scope.
class CallScope {
public:
    CallScope(const char* service_, u32 command_);
    ~CallScope();
    CallScope(const CallScope&) = delete;
    CallScope& operator=(const CallScope&) = delete;

private:
    const char* service;
    s64 start;
    u32 command;
};

} // namespace Kernel::GapNotes
