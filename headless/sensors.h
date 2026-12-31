// SPDX-License-Identifier: GPL-3.0-or-later
// The console's own sensors: temperatures, what the chip draws, the fan and the processor's clock.
//
// The console refuses an app these readings, so a small payload reads them (sensor_helper/sensor_helper.c): a thread at a
// low priority sends it to the ELF loader (port 9021) while a heat field is shown or the log is on, not in the app's first
// seconds, and keeps the connection; closing it, or the app's end, ends the helper. Without a loader, or if the helper
// does not answer, the fields stay hidden, one line says why, and it is not tried again in this run of the app.
// EDEN_SENSOR_HELPER=0: never sent.
//
// For the overlay's heat fields (hud.h) in a game and in the menu, and logs/heat-log.txt: a line every 5 s, for every
// session, the oldest dropped past 2 MiB.
//   time,where,fps,cpu_c,chip_c,watts,fan_percent,cpu_mhz
// where: the menu's page or the game's title ID. A value that is not known is left empty.
// EDEN_HEAT_LOG: 1 writes it, 0 does not; by default while hud.h's kHeatByDefault holds, whatever Settings > Logs says.
#pragma once
#include <algorithm>

namespace Eden::Sensors {
struct Reading {
    int cpu = -1, chip = -1;  // C: the processor, and the hottest of the chip's six
    int milliwatts = -1;      // the chip as a whole
    int fan = -1;             // percent
    int mhz = -1;             // the processor's clock
    // The overlay's three (hud.h, HudMachine).
    template <class Machine>
    void To(Machine& machine) const {
        machine.temperature = std::max(cpu, chip);
        machine.fan = fan;
        machine.watts = milliwatts < 0 ? -1 : (milliwatts + 500) / 1000;
    }
};
// Starts the thread, the first time. Off the console there is none, and nothing is known.
void Start();
// The last reading, unknown when older than 3 s; any thread. Asking is what keeps the helper running: ask only for a
// field that is shown.
Reading Now();
// What is on the screen, for the log: called about once a second. fps below 0: not known.
void Place(const char* where, double fps);
} // namespace Eden::Sensors
