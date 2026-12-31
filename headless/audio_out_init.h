// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <mutex>

extern "C" int sceAudioOutInit(void);

namespace Eden {
// AudioOut is initialised once per process: the launcher's sounds and each game's audio both need
// it, and a second sceAudioOutInit reports "already initialised" as an error.
inline bool AudioOutReady() {
    static std::once_flag once;
    static int result = -1;
    std::call_once(once, [] { result = sceAudioOutInit(); });
    return result >= 0 || result == static_cast<int>(0x8026000e);
}

// The sceAudioOut ports this process holds, by kind: main ports (a game's streams, the launcher's
// sounds) and the pads' vibration ports. Every open and close goes through these, and a refused
// open logs them with its code: that tells "this process had used its ports up" from "the system
// gave none".
enum class AudioPortKind : int { Main = 0, Vibration = 1 };
inline std::atomic<int> audio_ports_open[2]{};
inline void AudioPortOpened(AudioPortKind kind) {
    audio_ports_open[static_cast<int>(kind)].fetch_add(1, std::memory_order_relaxed);
}
inline void AudioPortClosed(AudioPortKind kind) {
    audio_ports_open[static_cast<int>(kind)].fetch_sub(1, std::memory_order_relaxed);
}
inline int AudioPortsOpen(AudioPortKind kind) {
    return audio_ports_open[static_cast<int>(kind)].load(std::memory_order_relaxed);
}
} // namespace Eden
