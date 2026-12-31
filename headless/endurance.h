// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace Eden::Endurance {
// Called every 30 s of a game by the alive record's thread (performance.cpp). The first call after a minute and then one
// every ten write an "endurance:" line to eden_log.txt: the sizes and counts that could grow through a day, for
// a test tool of the author's to carry on to 24 h. EDEN_ENDURANCE_S=<s>: another period; 0: no lines.
void Tick(double seconds, int threads, int fds, int vm_entries);
} // namespace Eden::Endurance
