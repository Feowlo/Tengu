// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>
#include "audio_core/sink/sink.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/input_engine.h"
#include "button_mapping.h"
#include "joycon_mouse.h"
#include "pad_haptics.h"
#include "ps5_pad.hpp"

namespace Eden {
// The PS5 controllers as the "virtual_gamepad" input engine that Eden binds every guest
// controller to (buttons, sticks, motion), plus DualSense rumble: Eden's controllers send each
// player's vibration here (hid_core output params, headless/CMakeLists.txt), one device per side.
// Whether Eden's handheld controller is the one in use this session: chosen for the game
// (Game settings > Controls > Controller type) or given to a game that takes nothing else
// (controller_applet.h). Only then does player 1's DualSense play it as well (pad.cpp). Eden
// connects its handheld controller by itself as soon as a button reaches it, so fed all the time
// it appeared beside the player's own controller at the first press, in every game.
inline std::atomic<bool> handheld_in_use{false};

class PadEngine final : public InputCommon::InputEngine {
public:
    using VirtualButton = InputCommon::VirtualGamepad::VirtualButton;
    static constexpr std::size_t kPlayers = 10;
    explicit PadEngine(std::string name);
    void SetButtonState(std::size_t player, int button, bool value);
    void SetButtonState(std::size_t player, VirtualButton button, bool value);
    void SetStickPosition(std::size_t player, int axis, float x, float y);
    // Gyro in turns per second, acceleration in G (Eden's convention), delta in microseconds.
    void SetMotionState(std::size_t player, u64 delta_us, float gyro_x, float gyro_y, float gyro_z,
                        float accel_x, float accel_y, float accel_z);
    void SetMotionAtRest(std::size_t player);
    void ResetControllers();
    Common::Input::DriverResult SetVibration(const PadIdentifier& identifier,
                                             const Common::Input::VibrationStatus& vibration) override;
    bool IsVibrationEnabled(const PadIdentifier&) override { return true; }
    // Every value is queued with its time and played at it (pad_haptics.h): Eden need not drop the
    // ones that come within 15 ms of the last.
    bool IsVibrationStreamed(const PadIdentifier&) override { return true; }
    // What the game sent to a player's controller, for the player's DualSense to play.
    RumbleInbox& Inbox(std::size_t player) { return rumble[player]; }
private:
    PadIdentifier Identifier(std::size_t player) const;
    std::array<RumbleInbox, kPlayers> rumble;
};

// DualSense controllers as guest Pro Controllers. Player 1 is the controller of the user who
// launched the game; controllers of other signed-in users become players 2-4 as they appear.
class Pad final {
public:
    static constexpr std::size_t kMaxPlayers = 4;
    explicit Pad(float deadzone = 0.08f, float trigger_threshold = 0.5f);
    ~Pad();
    Pad(const Pad&) = delete;
    Pad& operator=(const Pad&) = delete;
    bool Open();
    bool Poll();
    bool TakeReturnToMenu() { return return_to_menu.exchange(false); }
    bool TakeHudToggle() { return hud_toggle.exchange(false); }
    bool TakeUsers() { return users_asked.exchange(false); } // who is playing (player_window.h)
    // The DualSense buttons down on any controller at the last poll (ps5::pad masks), read on the
    // thread that polls: what the app's own screen reads while a game starts (boot_monitor.h).
    u32 Buttons() const {
        u32 down = 0;
        for (const auto& slot : slots) down |= slot.last_buttons;
        return down;
    }
    // The left stick of any controller as the arrow buttons, for the app's own windows over a game (player_window.h).
    u32 StickArrows() const {
        u32 down = 0;
        for (const auto& slot : slots) down |= slot.stick_arrows;
        return down;
    }
    // The PS5 user whose controller a player has, or -1. Any thread.
    int UserOf(std::size_t player) const { return player < kMaxPlayers ? users[player].load(std::memory_order_relaxed) : -1; }
    // Players with a controller (bit per player), and those whose controller came or went.
    // EglantinePS5 (testing): EDEN_DEV_PLAYERS=N counts players 1..N as connected without a controller each, so
    // split-screen can be driven by scripted input (development_input.h: a command's player)
    static unsigned DevPlayers() {
        static const unsigned mask = [] {
            const char* value = std::getenv("EDEN_DEV_PLAYERS");
            const int n = value != nullptr ? std::atoi(value) : 0;
            return n > 0 ? (1u << (n < static_cast<int>(kMaxPlayers) ? n : static_cast<int>(kMaxPlayers))) - 1u : 0u;
        }();
        return mask;
    }
    unsigned ConnectedPlayers() const { return connected_players.load() | DevPlayers(); }
    unsigned TakeConnectionChanges() { return connection_changes.exchange(0); }
    void Close();
    // Which DualSense button presses each of the game's buttons (button_mapping.h), for every
    // controller. Set before the first poll of a session.
    void SetMapping(const ButtonMapping& value) { mapping = ValidMapping(value) ? value : kDefaultMapping; }
    // How a player's controller is used: as usual, or in place of a single left or right small controller.
    // A single small controller has one stick and one cluster of four buttons, and its game reads nothing
    // else. Held upright, Consume makes the whole DualSense that controller: the shapes are its four
    // buttons, the arrows and either stick its stick, both pairs of shoulder buttons its two.
    // Held sideways (the game says so), the
    // DualSense is still held as usual, and Consume also turns what it sends by a quarter
    // (stick, button places, motion).
    enum class Grip : u8 { usual, sideways_left, sideways_right, upright_left, upright_right };
    void SetGrip(std::size_t player, Grip grip) {
        if (player < kMaxPlayers) grips[player].store(grip);
    }
    // While a screen of the app's own is over the game (controller_applet.h, PadAsk) the game gets
    // no input; after it each controller is heard again once all its buttons were let go, so the
    // press that closed the screen does not reach the game. The shortcuts work throughout.
    // Motion from another clock comes next (a command file's samples, or the controller's again):
    // its first sample only starts the clock, as after a controller connects.
    void RestartMotionClock(std::size_t player) {
        if (player < kMaxPlayers) slots[player].last_motion_us = 0;
    }
    void HoldFromGame(bool value) { held_from_game.store(value, std::memory_order_relaxed); }
    void Consume(std::span<const ps5::pad::Data> samples) { Consume(0, samples); }
    void Consume(std::size_t player, std::span<const ps5::pad::Data> samples);
    PadEngine& Engine() { return *engine; }
private:
    struct Slot {
        int user = -1;
        int handle = -1;
        u32 last_buttons = 0;
        u64 last_motion_us = 0;
        // HD rumble through audio haptics, else the motors; present whenever the handle is.
        std::unique_ptr<HapticStream> haptics;
        HapticStream::Stats last_haptic_stats;  // what Poll last reported (route changes)
        // The touchpad as a game button (the guest's Minus unless mapped otherwise), see Consume.
        bool touch_chord = false;  // this press was part of a shortcut
        bool select_held = false;  // a long press: its button stays down until the release
        unsigned touch_polls = 0;  // polls the touchpad has been down
        unsigned select_pulse = 0; // polls left of a tap's press
        // The analog triggers as buttons (TriggerDown): whether each counts as pressed.
        bool l2_down = false;
        bool r2_down = false;
        bool held_back = false;    // the game gets nothing from it (HoldFromGame)
        JoyConMouse mouse;         // the touchpad and the lean as a second-generation small controller on a table (joycon_mouse.h)
        u32 stick_arrows = 0;      // StickArrows
        u32 traced_game = ~0u;     // EDEN_PAD_TRACE: the game buttons last logged
    };
    // An analog trigger as a button: down from the threshold, up again below 70% of it.
    bool TriggerDown(bool was_down, u8 analog, bool digital) const;
    void Rescan();
    void OpenSlot(std::size_t player, int user);
    void CloseSlot(std::size_t player);
    void ReportRumble(std::size_t player);
    std::shared_ptr<PadEngine> engine;
    float deadzone;
    float trigger_threshold;
    ButtonMapping mapping = kDefaultMapping;
    std::array<Slot, kMaxPlayers> slots{};
    std::array<std::atomic<Grip>, kMaxPlayers> grips{};
    bool owns_user_service = false;
    std::atomic<bool> return_to_menu = false;
    std::atomic<bool> hud_toggle = false;
    std::atomic<bool> users_asked = false;
    std::atomic<bool> held_from_game = false;
    std::array<std::atomic<int>, kMaxPlayers> users{-1, -1, -1, -1};
    std::atomic<unsigned> connected_players = 0;
    std::atomic<unsigned> connection_changes = 0;
    unsigned polls_since_scan = 0;
    u64 polls = 0, samples_read = 0, usable_samples = 0, intercepted_samples = 0, circle_samples = 0, read_errors = 0;
    u64 rumble_errors = 0;
    std::array<u64, kMaxPlayers> rumble_reported{};  // values received at the last EDEN_RUMBLE line
    int rumble_last_error = 0;
    int last_result = 0;
    // When the controllers were last read, and how many late reads were logged (Poll).
    std::chrono::steady_clock::time_point last_poll{};
    unsigned poll_gap_logs = 0;
};

// A game's audio stream on a main sceAudioOut port. The port opens when the stream first plays
// (the audio renderer makes two streams and plays one, so the other never holds a port). A port
// the system refuses, or one that stops taking audio, never ends the game: the stream plays on
// in silence at the same pace and tries the port again every retry_interval until it works.
class SpareThread; // audio.cpp
class AudioStream final : public AudioCore::Sink::SinkStream {
public:
    // surround: six channels go to an 8-channel port as they are, else they are mixed to stereo.
    // spare: the sink's waiting thread, taken when no new one starts for the stream.
    AudioStream(Core::System&, u32 channels, const std::string&, AudioCore::Sink::StreamType,
                bool surround, std::shared_ptr<SpareThread>& spare);
    ~AudioStream() override;
    void Start(bool resume = false) override;
    void Stop() override;
    void Finalize() override;
    void AppendBuffer(AudioCore::Sink::SinkBuffer&, std::span<s16>) override;
    void ClearQueue() override;
    // Whether the stream takes audio: also with no port open, as it then plays on silently. The base
    // class answers no, which made every second-generation sysmix output stream (nn::audio OutputStream,
    // nx2_sysmix.cpp) fail to open with 2153-0002: a sports game aborted at its opening
    // movie. No lock: the worker asks while it holds the stream's mutex.
    bool IsReady() const override { return !finalized && !failed; }
    // True while the stream's audio reaches a port; false before it first plays and while silent.
    bool Healthy() const { return live; }
    // How long a silent stream waits between tries of the port (shortened by the host check).
    static inline std::atomic<int> retry_interval_ms{2000};
private:
    enum class Port { None, Live, Silent };
    // Opens an 8-channel port where asked for and given, else a stereo one; sets opened_channels.
    int OpenPort(bool wide, u32& opened_channels, int& rc, const char*& step);
    void ClosePort(bool drain);
    void GoSilent(const char* step, int rc);
    const bool surround;
    int handle = -1;
    u32 port_channels = 2;             // of the port now open: 2 or 8
    bool wide_refused = false;         // the 8-channel port was refused and stereo opened instead
    Port port = Port::None;
    std::atomic<bool> live = false;
    std::atomic<bool> finalized = false;
    bool in_flight = false;
    int output_failures = 0;           // in a row, on the open port
    u64 port_failures = 0;             // output failures on the port now open (its closing line)
    u64 output_frames = 0;
    u64 nonzero_frames = 0;
    u64 silent_frames = 0;
    std::chrono::steady_clock::time_point next_try{};
    std::chrono::steady_clock::time_point silent_since{};
    std::mutex mutex;
    std::condition_variable_any wake;
    std::jthread worker;
};

class AudioSink final : public AudioCore::Sink::Sink {
public:
    // Chooses stereo or 5.1 for the session (Settings > Audio > Sound output, surround.h) before
    // the game asks: device_channels is what the audio renderer mixes for, system_channels what
    // the game is told (IAudioDevice GetActiveChannelCount, the second generation's device properties).
    AudioSink();
    AudioCore::Sink::SinkStream* AcquireSinkStream(Core::System&, u32, const std::string&,
                                                  AudioCore::Sink::StreamType) override;
    void CloseStream(AudioCore::Sink::SinkStream*) override;
    void CloseStreams() override { streams.clear(); }
    f32 GetDeviceVolume() const override { return device_volume; }
    void SetDeviceVolume(f32) override;
    void SetSystemVolume(f32) override;
private:
    std::vector<AudioCore::Sink::SinkStreamPtr> streams;
    std::shared_ptr<SpareThread> spare;
    bool surround = false;
    float device_volume = 1.0f;
    float system_volume = 1.0f;
};
}
