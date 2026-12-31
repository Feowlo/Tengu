// SPDX-License-Identifier: GPL-3.0-or-later
#include "devices.h"
#include "controller_applet.h"
#include "keyboard_applet.h"
#include <condition_variable>
#include <mutex>
#include "mock_devices.h"
#include "audio_out_init.h"
#include "settings_store.h"
#include "surround.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numbers>
#include <stdexcept>
#include <thread>
#include "common/fs/path_util.h"
#include "common/input.h"
#include "common/logging.h"
#include "common/settings.h"
#include "audio_core/sink/sink_details.h"
#include "core/core.h"
#include "hid_core/resources/shared_memory_format.h"
#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/renderer/voice/voice_info.h"
#include "audio_core/renderer/voice/voice_channel_resource.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/sink/sink_info_base.h"
#include "audio_core/renderer/performance/performance_manager.h"
#include "audio_core/renderer/memory/pool_mapper.h"
#include "audio_core/renderer/command/resample/resample.h"

// Freestanding renderer fixture layout must match the pinned core's IPC ABI.
static_assert(sizeof(AudioCore::AudioRendererParameterInternal) == 0x34);
using namespace AudioCore::Renderer;
static_assert(sizeof(BehaviorInfo::InParameter) == 0x10);
static_assert(sizeof(BehaviorInfo::OutStatus) == 0xb0);
static_assert(offsetof(BehaviorInfo::OutStatus, error_count) == 0xa0);
static_assert(sizeof(MemoryPoolInfo::InParameter) == 0x20);
static_assert(sizeof(MemoryPoolInfo::OutStatus) == 0x10);
static_assert(sizeof(VoiceChannelResource::InParameter) == 0x70);
static_assert(sizeof(VoiceInfo::InParameter) == 0x170);
static_assert(offsetof(VoiceInfo::InParameter, wave_buffer_internal) == 0x60);
static_assert(offsetof(VoiceInfo::InParameter, channel_resource_ids) == 0x140);
static_assert(offsetof(VoiceInfo::InParameter, flags) == 0x15c);
static_assert(offsetof(VoiceInfo::InParameter, src_quality) == 0x15e);
static_assert(static_cast<unsigned>(AudioCore::SrcQuality::Low) == 2);
static_assert(static_cast<unsigned>(AudioCore::SrcQuality::High) == 1);
static_assert(offsetof(VoiceChannelResource::InParameter, mix_volumes) == 4);
static_assert(offsetof(VoiceChannelResource::InParameter, in_use) == 0x64);
static_assert(offsetof(SinkInfoBase::InParameter, device) == 0x20);
static_assert(offsetof(SinkInfoBase::DeviceInParameter, inputs) == 0x104);
static_assert(static_cast<unsigned>(AudioCore::SampleFormat::PcmInt16) == 2);
static_assert(sizeof(VoiceInfo::OutStatus) == 0x10);
static_assert(sizeof(MixInfo::InParameter) == 0x930);
static_assert(offsetof(MixInfo::InParameter, dest_mix_id) == 0x924);
static_assert(sizeof(SinkInfoBase::InParameter) == 0x140);
static_assert(sizeof(SinkInfoBase::OutStatus) == 0x20);
static_assert(sizeof(PerformanceManager::InParameter) == 0x10);
static_assert(sizeof(PerformanceManager::OutStatus) == 0x10);

// Guest fixture reads this documented shared-memory ABI without linking a guest SDK.
static_assert(offsetof(Service::HID::SharedMemoryFormat, npad) == 0x9a00);
static_assert(offsetof(Service::HID::NpadInternalState, fullkey_lifo) == 0x28);
static_assert(sizeof(Service::HID::NPadGenericState) == 0x28);
static_assert(offsetof(Service::HID::NPadGenericState, npad_buttons) == 8);
static_assert(offsetof(Service::HID::NPadGenericState, connection_status) == 0x20);
using GuestPadRing = Service::HID::Lifo<Service::HID::NPadGenericState, 17>;
static_assert(offsetof(GuestPadRing, entries) == 0x20);
static_assert(sizeof(GuestPadRing::entries[0]) == 0x30);

#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
using Eden::Mock::state;
using namespace AudioCore::Sink;
using namespace std::chrono_literals;
template<class F> void Reject(F&& f) {
    bool rejected = false;
    try { f(); } catch (const std::exception&) { rejected = true; }
    CHECK(rejected);
}

// A game's "connect controllers" screen: every request gets an answer for player 1, so no game
// waits on that screen for a controller that never comes.
void CheckControllerStyle() {
    using Core::HID::NpadStyleIndex;
    Core::Frontend::ControllerParameters allowed{};
    // A game's own Controller type goes first when the game takes it, the handheld for player 1
    // only; one the game does not take is left aside.
    {
        Core::Frontend::ControllerParameters taken{};
        taken.allow_pro_controller = taken.allow_handheld = taken.allow_left_joycon = true;
        CHECK(Eden::ControllerStyle(taken, 0, -1) == NpadStyleIndex::Fullkey);
        CHECK(Eden::ControllerStyle(taken, 1, 3) == NpadStyleIndex::JoyconLeft);
        CHECK(Eden::ControllerStyle(taken, 0, 1) == NpadStyleIndex::Handheld);
        CHECK(!Eden::ControllerStyle(taken, 1, 1));
        CHECK(Eden::ControllerStyle(taken, 0, 4) == NpadStyleIndex::Fullkey);  // right small controller: not taken
        CHECK(Eden::ControllerStyle(taken, 0, 2) == NpadStyleIndex::Fullkey);  // pair: not taken
        CHECK(Eden::ControllerSetting(-1) == Settings::ControllerType::ProController &&
              Eden::ControllerSetting(1) == Settings::ControllerType::Handheld &&
              Eden::ControllerSetting(4) == Settings::ControllerType::RightJoycon);
    }
    // A game that names none of the styles: a Pro Controller for every player.
    CHECK(Eden::ControllerStyle(allowed, 0) == NpadStyleIndex::Fullkey);
    CHECK(Eden::ControllerStyle(allowed, 3) == NpadStyleIndex::Fullkey);
    // A handheld-only game: the handheld for player 1 (in either console mode), nobody else.
    allowed.allow_handheld = true;
    CHECK(Eden::ControllerStyle(allowed, 0) == NpadStyleIndex::Handheld);
    CHECK(!Eden::ControllerStyle(allowed, 1));
    allowed.allow_right_joycon = true;
    CHECK(Eden::ControllerStyle(allowed, 0) == NpadStyleIndex::JoyconRight);
    allowed.allow_right_joycon = false; allowed.allow_left_joycon = true;
    CHECK(Eden::ControllerStyle(allowed, 1) == NpadStyleIndex::JoyconLeft);
    allowed.allow_right_joycon = true;
    CHECK(Eden::ControllerStyle(allowed, 0) == NpadStyleIndex::JoyconLeft);
    CHECK(Eden::ControllerStyle(allowed, 1) == NpadStyleIndex::JoyconRight);
    CHECK(Eden::ControllerStyle(allowed, 2) == NpadStyleIndex::JoyconLeft);
    allowed.allow_dual_joycons = true;
    CHECK(Eden::ControllerStyle(allowed, 1) == NpadStyleIndex::JoyconDual);
    allowed.allow_pro_controller = true;
    CHECK(Eden::ControllerStyle(allowed, 3) == NpadStyleIndex::Fullkey);
    std::puts("Controller applet styles: pro, pair, single small controllers, handheld in either mode, and a Pro Controller when none is named PASS");
}

// A game's text entry (keyboard_applet.h) with a keyboard that answers as told.
void CheckKeyboard() {
    using Eden::TextOutcome;
    using Result = Service::AM::Frontend::SwkbdResult;
    using Reply = Service::AM::Frontend::SwkbdReplyType;
    std::mutex mutex;
    std::condition_variable changed;
    int answers_given = 0;
    Result result{};
    std::u16string text;
    bool confirmed = false;
    std::vector<Reply> replies;
    const auto wait = [&](int count) {
        std::unique_lock lock(mutex);
        CHECK(changed.wait_for(lock, 5s, [&] { return answers_given >= count; }));
    };
    const auto normal = [&](Result result_, std::u16string text_, bool confirmed_) {
        const std::lock_guard lock(mutex);
        result = result_; text = std::move(text_); confirmed = confirmed_;
        ++answers_given;
        changed.notify_all();
    };
    std::vector<Eden::TextAnswer> script;
    std::atomic<int> asked{0};
    std::atomic<bool> hold{false};
    Eden::TextRequest last;
    Eden::SystemKeyboardApplet applet([&](const Eden::TextRequest& request, const std::atomic<bool>& stop) {
        last = request;
        while (hold && !stop) std::this_thread::sleep_for(5ms);
        if (hold) return Eden::TextAnswer{TextOutcome::cancelled, {}};
        return script[std::min<std::size_t>(asked++, script.size() - 1)];
    });
    Core::Frontend::KeyboardInitializeParameters wanted{};
    wanted.header_text = u"Name"; wanted.initial_text = u"Alex"; wanted.max_text_length = 8; wanted.min_text_length = 2;
    const auto ask = [&](std::vector<Eden::TextAnswer> answers) {
        script = std::move(answers); asked = 0;
        applet.InitializeKeyboard(false, wanted, normal, {});
        applet.ShowNormalKeyboard();
    };
    // What the player enters is the game's to check.
    ask({{TextOutcome::accepted, u"Robin"}}); wait(1);
    CHECK(result == Result::Ok && text == u"Robin" && !confirmed);
    CHECK(last.title == u"Name" && last.initial == u"Alex" && last.max_length == 8 && !last.numbers && !last.password);
    // A text shorter than the game asks for is asked for again, from what was entered.
    ask({{TextOutcome::accepted, u"R"}, {TextOutcome::accepted, u"Ro"}}); wait(2);
    CHECK(result == Result::Ok && text == u"Ro" && asked == 2 && last.initial == u"R");
    // Closing the keyboard cancels the entry.
    ask({{TextOutcome::cancelled, {}}}); wait(3);
    CHECK(result == Result::Cancel && asked == 1);
    // A game without a cancel button is asked again, then gets the text it started from.
    wanted.disable_cancel_button = true;
    ask({{TextOutcome::cancelled, {}}}); wait(4);
    CHECK(result == Result::Ok && text == u"Alex" && confirmed && asked == Eden::SystemKeyboardApplet::kAttempts);
    wanted.disable_cancel_button = false;
    // No keyboard: the starting text, or "Eden" in the lengths the game asks for.
    ask({{TextOutcome::unavailable, {}}}); wait(5);
    CHECK(result == Result::Ok && text == u"Alex" && confirmed);
    wanted.initial_text.clear(); wanted.max_text_length = 3;
    ask({{TextOutcome::unavailable, {}}}); wait(6);
    CHECK(result == Result::Ok && text == u"Ede" && confirmed);
    wanted.max_text_length = 8; wanted.min_text_length = 6;
    ask({{TextOutcome::unavailable, {}}}); wait(7);
    CHECK(text == u"Eden00");
    wanted.min_text_length = 2;
    // The game refuses a text: asked again; and again: the entry is cancelled.
    ask({{TextOutcome::accepted, u"Robin"}}); wait(8);
    applet.ShowTextCheckDialog(Service::AM::Frontend::SwkbdTextCheckResult::Failure, u"Not this one"); wait(9);
    CHECK(result == Result::Ok && last.initial == u"Robin");
    applet.ShowTextCheckDialog(Service::AM::Frontend::SwkbdTextCheckResult::Failure, u"Not this one"); wait(10);
    applet.ShowTextCheckDialog(Service::AM::Frontend::SwkbdTextCheckResult::Failure, u"Not this one"); wait(11);
    CHECK(result == Result::Cancel && confirmed);
    // A text the game wants confirmed is confirmed.
    ask({{TextOutcome::accepted, u"Robin"}}); wait(12);
    applet.ShowTextCheckDialog(Service::AM::Frontend::SwkbdTextCheckResult::Confirm, u"Sure?"); wait(13);
    CHECK(result == Result::Ok && text == u"Robin" && confirmed);
    // A request closed while its keyboard is open: the keyboard is told to close, no answer comes.
    hold = true;
    applet.InitializeKeyboard(false, wanted, normal, {});
    applet.ShowNormalKeyboard();
    std::this_thread::sleep_for(50ms);
    applet.ExitKeyboard();
    std::this_thread::sleep_for(200ms);
    hold = false;
    { const std::lock_guard lock(mutex); CHECK(answers_given == 13); }
    // A keyboard inside the game's own screen: the text, then the decision.
    std::u16string inline_text;
    const auto inline_reply = [&](Reply reply, std::u16string text_, s32) {
        const std::lock_guard lock(mutex);
        replies.push_back(reply); inline_text = std::move(text_);
        ++answers_given;
        changed.notify_all();
    };
    script = {{TextOutcome::accepted, u"Hi"}}; asked = 0;
    applet.InitializeKeyboard(true, wanted, {}, inline_reply);
    applet.ShowInlineKeyboard({});
    wait(15);
    CHECK(replies.size() == 2 && replies[0] == Reply::ChangedString && replies[1] == Reply::DecidedEnter && inline_text == u"Hi");
    script = {{TextOutcome::cancelled, {}}}; asked = 0;
    applet.ShowInlineKeyboard({});
    wait(16);
    CHECK(replies.back() == Reply::DecidedCancel && inline_text == u"Hi");
    std::puts("Text entry: entered, too short, cancelled, no cancel button, no keyboard, refused, confirmed, closed while open, inline PASS");
}

// The audio-haptics route's other ways (pad_haptics.h): F32 when S16 is refused, the motors when
// the vibration port or advanced mode is refused or the port dies, and the retry that brings PCM
// back. Every vibration port opened is closed.
void CheckHaptics() {
    using Common::Input::DriverResult;
    using Side = Common::Input::VibrationSide;
    const auto output = [](const char* params) { return Common::Input::CreateOutputDeviceFromString(params); };
    // Without S16 the stream negotiates F32.
    state.haptic_fail_format = 1;
    {
        Eden::Pad pad;
        CHECK(pad.Open());
        CHECK(state.haptic_open_formats.back() == 4);
        auto left = output("engine:virtual_gamepad,port:0,pad:1");
        const int haptic = 300 + state.haptic_opens;
        CHECK(left->SetVibration({.low_amplitude = 1.0f, .low_frequency = 160.0f,
                                  .side = Side::Left}) == DriverResult::Success);
        CHECK(pad.Poll());
        std::unique_lock lock(state.mutex);
        state.haptic_audio[haptic].clear();
        CHECK(state.wake.wait_for(lock, 2s, [&] { return state.haptic_audio[haptic].size() >= 2; }));
        const auto& block = state.haptic_audio[haptic].back();
        CHECK(block.size() == 512 * sizeof(float));
        float loudest = 0;
        for (std::size_t i = 0; i < 512; ++i) {
            float value;
            std::memcpy(&value, block.data() + i * sizeof(float), sizeof(value));
            CHECK(value >= -1.0f && value <= 1.0f);
            loudest = std::max(loudest, std::abs(value));
        }
        CHECK(loudest > 0.3f);
    }
    state.haptic_fail_format = 0;
    // Without a vibration port the game rumbles the classic motors instead, as before haptics.
    state.fail_haptic_open = true;
    {
        Eden::Pad pad;
        CHECK(pad.Open());
        CHECK((state.vibration_modes.back() == std::pair<int, int>{7, 2}));
        auto left = output("engine:virtual_gamepad,port:0,pad:1");
        auto right = output("engine:virtual_gamepad,port:0,pad:2");
        auto handheld = output("engine:virtual_gamepad,port:8,pad:1");
        state.vibrations.clear();
        CHECK(pad.Poll()); CHECK(state.vibrations.empty());
        CHECK(left->SetVibration({.low_amplitude = 1.0f, .side = Side::Left}) == DriverResult::Success);
        CHECK(right->SetVibration({.high_amplitude = 0.5f, .side = Side::Right}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 1);
        CHECK(state.vibrations[0].large_motor == 255); CHECK(state.vibrations[0].small_motor == 128);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 1); // Unchanged levels are not resent.
        CHECK(left->SetVibration({.side = Side::Left}) == DriverResult::Success);
        CHECK(right->SetVibration({.side = Side::Right}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 2);
        CHECK(state.vibrations[1].large_motor == 0); CHECK(state.vibrations[1].small_motor == 0);
        CHECK(handheld->SetVibration({.high_amplitude = 1.0f, .side = Side::Left}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 3); CHECK(state.vibrations[2].small_motor == 255);
        // A pulse that begins and ends between two polls is felt for one, then ends.
        CHECK(handheld->SetVibration({.side = Side::Left}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 4); CHECK(state.vibrations[3].small_motor == 0);
        CHECK(left->SetVibration({.low_amplitude = 1.0f, .side = Side::Left}) == DriverResult::Success);
        CHECK(left->SetVibration({.side = Side::Left}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 5); CHECK(state.vibrations[4].large_motor == 255);
        CHECK(pad.Poll()); CHECK(state.vibrations.size() == 6); CHECK(state.vibrations[5].large_motor == 0);
        // One motor in the middle of the guest's controller (those of older consoles) is both sides.
        CHECK(left->SetVibration({.low_amplitude = 1.0f, .side = Side::Both}) == DriverResult::Success);
        CHECK(left->SetVibration({.side = Side::Left}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(pad.Poll()); CHECK(state.vibrations.back().large_motor == 255);
        // Stronger: the lifted curve on the motors too.
        Eden::rumble_feel = Eden::RumbleFeel::Stronger;
        CHECK(left->SetVibration({.side = Side::Both}) == DriverResult::Success);
        CHECK(right->SetVibration({.high_amplitude = 0.5f, .side = Side::Right}) == DriverResult::Success);
        CHECK(pad.Poll()); CHECK(pad.Poll());
        CHECK(state.vibrations.back().large_motor == 0); CHECK(state.vibrations.back().small_motor == 154);
        Eden::rumble_feel = Eden::RumbleFeel::Faithful;
    }
    state.fail_haptic_open = false;
    // When the pad refuses advanced mode the port is closed and the motors take over.
    state.vibration_mode_1_result = -1;
    {
        const int opens_before = state.haptic_opens, closes_before = state.haptic_closes;
        Eden::Pad pad;
        CHECK(pad.Open());
        CHECK(state.haptic_opens == opens_before + 1);
        CHECK(state.haptic_closes == closes_before + 1);
        CHECK((state.vibration_modes[state.vibration_modes.size() - 2] == std::pair<int, int>{7, 1}));
        CHECK((state.vibration_modes.back() == std::pair<int, int>{7, 2}));
        auto left = output("engine:virtual_gamepad,port:0,pad:1");
        state.vibrations.clear();
        CHECK(left->SetVibration({.low_amplitude = 1.0f, .side = Side::Left}) == DriverResult::Success);
        CHECK(pad.Poll());
        CHECK(state.vibrations.size() == 1);
        CHECK(state.vibrations[0].large_motor == 255);
    }
    state.vibration_mode_1_result = 0;
    // A dead port falls back to the motors at the last levels; a retry later restores PCM.
    {
        Eden::Pad pad;
        CHECK(pad.Open());
        const int closes_before = state.haptic_closes;
        auto left = output("engine:virtual_gamepad,port:0,pad:1");
        auto right = output("engine:virtual_gamepad,port:0,pad:2");
        CHECK(left->SetVibration({.low_amplitude = 1.0f, .side = Side::Left}) == DriverResult::Success);
        CHECK(right->SetVibration({.high_amplitude = 0.5f, .side = Side::Right}) == DriverResult::Success);
        CHECK(pad.Poll());
        const int haptic = 300 + state.haptic_opens;
        {
            std::unique_lock lock(state.mutex);
            CHECK(state.wake.wait_for(lock, 2s, [&] { return !state.haptic_audio[haptic].empty(); }));
            state.vibrations.clear();
            const std::size_t modes_before = state.vibration_modes.size();
            // A slow close, while the worker holds the routing lock, must not stall anything.
            state.haptic_close_delay = 100ms;
            state.fail_haptic_output = true;
            CHECK(state.wake.wait_for(lock, 2s, [&] {
                return !state.vibrations.empty() && state.haptic_closes == closes_before + 1;
            }));
            CHECK(state.vibrations.size() == 1);
            CHECK(state.vibrations[0].large_motor == 255); CHECK(state.vibrations[0].small_motor == 128);
            CHECK(state.vibration_modes.size() == modes_before + 1);
            CHECK((state.vibration_modes.back() == std::pair<int, int>{7, 2}));
            state.fail_haptic_output = false;
            state.haptic_close_delay = 0ms;
        }
        const int opens_before = state.haptic_opens;
        std::this_thread::sleep_for(2200ms); // the bring-up retry interval passes
        CHECK(pad.Poll());
        CHECK(state.haptic_opens == opens_before + 1);
        CHECK((state.vibration_modes.back() == std::pair<int, int>{7, 1}));
        const int revived = 300 + state.haptic_opens;
        std::unique_lock lock(state.mutex);
        CHECK(state.wake.wait_for(lock, 2s, [&] { return !state.haptic_audio[revived].empty(); }));
    }
    // The refused and the dead port close undrained; every other one drains first.
    CHECK(state.haptic_opens == state.haptic_closes);
    CHECK(state.haptic_drains == state.haptic_closes - 2);
    std::puts("Audio haptics: F32, motor fallback (no port, no advanced mode, dead port), retry PASS");
}

// The faithful rumble (RumbleMixer, pad_haptics.h) on a clock of the check's own: sides and bands
// apart, linear, unclipped, every value in its place, no jump in the wave.
void CheckRumbleMixer() {
    using Eden::RumbleValue;
    constexpr std::int64_t ms = 1'000'000;
    constexpr double full = 32700.0;
    struct Player {
        Eden::RumbleInbox inbox;
        Eden::RumbleMixer mixer{inbox};
        std::int64_t start = Eden::RumbleClock() + 1'000'000'000;
        std::int64_t now = start;
        std::vector<s16> channel[2];
        int block = 0;
        // Plays blocks until `until`, each a little early or late as a thread that waits for the
        // port is. What was sent by then is in the queue already, as `send` is called first.
        void Play(std::int64_t until, std::int64_t jitter = 0) {
            while (now < until) {
                s16 pcm[512];
                mixer.Render(now + (block++ % 3 - 1) * jitter, 256, pcm, nullptr);
                for (int i = 0; i < 256; ++i) {
                    channel[0].push_back(pcm[2 * i]);
                    channel[1].push_back(pcm[2 * i + 1]);
                }
                now += 256 * std::int64_t{1'000'000'000} / 48000;
            }
        }
        void Send(int side, std::int64_t at, float low, float low_hz, float high, float high_hz) {
            inbox.sides[side].Push({.time_ns = at, .low_amplitude = low, .low_hz = low_hz,
                                    .high_amplitude = high, .high_hz = high_hz});
        }
        // One channel's amplitude at a frequency over its last 9600 frames (0.2 s).
        double Energy(int side, double hz) const {
            const auto& pcm = channel[side];
            CHECK(pcm.size() >= 9600);
            double sine = 0, cosine = 0;
            for (std::size_t n = 0; n < 9600; ++n) {
                const double phase = 2 * std::numbers::pi * hz * static_cast<double>(n) / 48000;
                sine += pcm[pcm.size() - 9600 + n] * std::sin(phase);
                cosine += pcm[pcm.size() - 9600 + n] * std::cos(phase);
            }
            return 2 * std::sqrt(sine * sine + cosine * cosine) / 9600;
        }
        int Peak(int side, std::size_t frames) const {
            int most = 0;
            for (auto it = channel[side].end() - static_cast<std::ptrdiff_t>(frames); it != channel[side].end(); ++it)
                most = std::max(most, std::abs(int{*it}));
            return most;
        }
    };
    const auto near = [](double value, double wanted) { return std::abs(value - wanted) < full * 0.01; };
    {
        // Each side its own bands, at the amplitudes sent; nothing at other frequencies.
        Player player;
        player.Send(0, player.now, 0.1f, 160.0f, 0.2f, 320.0f);
        player.Send(1, player.now, 0.5f, 80.0f, 0.0f, 640.0f);
        player.Play(player.start + 400 * ms);
        CHECK(near(player.Energy(0, 160), 0.1 * full)); CHECK(near(player.Energy(0, 320), 0.2 * full));
        CHECK(near(player.Energy(0, 80), 0)); CHECK(near(player.Energy(1, 80), 0.5 * full));
        CHECK(near(player.Energy(1, 160), 0)); CHECK(near(player.Energy(1, 640), 0));
        CHECK(near(player.Energy(0, 500), 0)); CHECK(near(player.Energy(1, 500), 0));
        // Held without being sent again, however long, until the game sends another.
        player.Play(player.now + 5000 * ms);
        CHECK(near(player.Energy(1, 80), 0.5 * full));
        player.Send(1, player.now, 0.0f, 160.0f, 0.0f, 320.0f);
        player.Play(player.now + 20 * ms);
        CHECK(player.Peak(1, 256) == 0); CHECK(player.Peak(0, 1024) > 0);
        // A single small controller's side plays on both.
        player.inbox.single = true;
        player.Play(player.now + 300 * ms);
        CHECK(near(player.Energy(1, 160), 0.1 * full)); CHECK(near(player.Energy(0, 160), 0.1 * full));
    }
    {
        // The whole range, and never past it.
        Player player;
        player.Send(0, player.now, 1.0f, 160.0f, 0.0f, 320.0f);
        player.Send(1, player.now, 1.0f, 160.0f, 1.0f, 320.0f);
        player.Play(player.start + 300 * ms);
        CHECK(near(player.Energy(0, 160), full)); CHECK(player.Peak(0, 4800) <= 32700);
        CHECK(near(player.Energy(1, 160), full / 2)); CHECK(near(player.Energy(1, 320), full / 2));
        CHECK(player.Peak(1, 4800) <= 32700);
        // No third harmonic of either: nothing is cut off.
        CHECK(near(player.Energy(1, 480), 0)); CHECK(near(player.Energy(1, 960), 0));
        // Values that are no numbers are silence, a frequency of zero is the console's usual one.
        player.Send(0, player.now, NAN, 160.0f, INFINITY, 320.0f);
        player.Send(1, player.now, 0.5f, 0.0f, 0.0f, NAN);
        player.Play(player.now + 300 * ms);
        CHECK(player.Peak(0, 256) == 0); CHECK(near(player.Energy(1, 160), 0.5 * full));
    }
    {
        // Pulses closer than a block, on a thread that is early and late by 0.4 ms: each starts at
        // its own time, always the same delay after it was sent.
        Player player;
        std::vector<std::int64_t> sent;
        for (const double at : {50.0, 53.0, 55.5, 58.0, 61.7, 120.0, 122.5, 125.1}) {
            const auto time = player.start + static_cast<std::int64_t>(at * ms);
            sent.push_back(time);
            // Blocks are played as they fall due; a value is in the queue from its time on.
            player.Play(time, 400'000);
            player.Send(0, time, 0.5f, 1000.0f, 0.0f, 320.0f);
            player.Send(0, time + ms / 2, 0.0f, 160.0f, 0.0f, 320.0f);
        }
        player.Play(player.now + 50 * ms, 400'000);
        std::vector<std::size_t> starts;
        std::size_t quiet = 100;
        for (std::size_t i = 0; i < player.channel[0].size(); ++i) {
            // Up to 1 ms of fade leaves at least 0.7 ms between the closest pulses.
            if (player.channel[0][i] == 0) { ++quiet; continue; }
            if (quiet >= 24) starts.push_back(i);
            quiet = 0;
        }
        CHECK(starts.size() == sent.size());
        for (std::size_t i = 0; i < starts.size(); ++i) {
            // The first block played covers the send times from 5.8 ms before the start.
            const double wanted = (sent[i] - player.start + 5'833'333) * 48e-6;
            CHECK(std::abs(static_cast<double>(starts[i]) - wanted) < 20);  // 0.4 ms
            if (i > 0) {
                const double gap = (sent[i] - sent[i - 1]) * 48e-6;
                CHECK(std::abs(static_cast<double>(starts[i] - starts[i - 1]) - gap) < 20);
            }
        }
        const auto& queue = player.inbox.sides[0];
        CHECK(queue.received == 16); CHECK(queue.played == 16);
        CHECK(queue.replaced == 0); CHECK(queue.dropped == 0);
        CHECK(queue.shortest_gap_ns == ms / 2);
        CHECK(queue.longest_delay_ns > 5 * ms); CHECK(queue.longest_delay_ns < 7 * ms);
    }
    {
        // A new amplitude and frequency every 1.9 ms: the wave never jumps by more than its slope
        // and the 1 ms fade allow, inside blocks and between them.
        Player player;
        const float amplitudes[] = {0.9f, 0.2f, 0.7f, 0.0f, 0.5f};
        const float frequencies[] = {60.0f, 320.0f, 145.0f, 200.0f, 90.0f, 411.0f, 250.0f};
        for (int i = 0; i < 1000; ++i) {
            const auto time = player.start + i * 19 * ms / 10;
            player.Play(time, 300'000);
            player.Send(i % 2, time, amplitudes[i % 5], frequencies[i % 7], 0.0f, 320.0f);
        }
        player.Play(player.now + 50 * ms);
        const double steepest = full * (0.9 * 2 * std::numbers::pi * 411 / 48000 + 0.9 / 48) + 2;
        for (const auto& channel : player.channel)
            for (std::size_t i = 1; i < channel.size(); ++i) CHECK(std::abs(channel[i] - channel[i - 1]) <= steepest);
        for (const auto& queue : player.inbox.sides) {
            CHECK(queue.received == 500); CHECK(queue.played == 500);
            CHECK(queue.replaced == 0); CHECK(queue.dropped == 0);
        }
    }
    {
        // The game thread catches up: several values at one moment, the last one counts. And the
        // player's thread stood still for longer than the timeline can catch up with.
        Player player;
        player.Play(player.start + 20 * ms);
        for (int i = 0; i < 5; ++i) player.Send(0, player.now + i * 1000, 0.1f * i, 160.0f, 0.0f, 320.0f);
        player.Play(player.now + 300 * ms);
        CHECK(near(player.Energy(0, 160), 0.4 * full));
        CHECK(player.inbox.sides[0].played == 1); CHECK(player.inbox.sides[0].replaced == 4);
        player.Send(0, player.now + 10 * ms, 0.8f, 160.0f, 0.0f, 320.0f);
        player.Send(0, player.now + 500 * ms, 0.0f, 160.0f, 0.0f, 320.0f);
        player.now += 600 * ms;
        player.Play(player.now + 20 * ms);
        CHECK(player.Peak(0, 256) == 0);
        CHECK(player.inbox.sides[0].dropped == 0);
    }
    {
        // Nobody plays the queue: it keeps the newest, so a stopped rumble stays stopped.
        Eden::RumbleInbox inbox;
        for (int i = 1; i <= 1000; ++i)
            inbox.sides[0].Push({.time_ns = i, .low_amplitude = i == 1000 ? 0.0f : 1.0f});
        CHECK(inbox.sides[0].unheard == 1000 - Eden::RumbleQueue::kCapacity); CHECK(inbox.sides[0].dropped == 0);
        Eden::RumbleMixer mixer(inbox);
        CHECK(mixer.TakeMotors().large == 255); CHECK(mixer.TakeMotors().large == 0);
    }
    {
        // Threads that send at once, while another takes: every value arrives once.
        Eden::RumbleQueue queue;
        queue.attached = true;
        std::atomic<int> running{2};
        const auto send = [&](float mark) {
            for (int i = 0; i < 20000; ++i) {
                queue.Push({.time_ns = i, .low_amplitude = mark});
                if (i % 64 == 63) std::this_thread::sleep_for(10us);
            }
            --running;
        };
        std::uint64_t taken = 0;
        std::int64_t last[2] = {-1, -1};
        std::thread first(send, 0.0f), second(send, 1.0f);
        for (RumbleValue value;;) {
            const bool done = running == 0;
            if (queue.Pop(value)) {
                auto& before = last[value.low_amplitude == 1.0f];
                CHECK(value.time_ns > before);
                before = value.time_ns;
                ++taken;
            } else if (done) {
                break;
            }
        }
        first.join(); second.join();
        CHECK(queue.received == 40000); CHECK(taken + queue.dropped == 40000);
    }
    std::puts("Faithful rumble: sides and bands apart, linear, whole range unclipped, timing, held until changed, no loss, no jumps, single small controller PASS");
}

void CheckPad() {
    using namespace ps5::pad;
    Reject([] { Eden::Pad pad(1.0f); });
    {
        Eden::Pad pad;
        CHECK(pad.Open()); CHECK(pad.Open()); CHECK(state.pad_opens == 1);
        CHECK(state.last_pad_user == 84); // Foreground user differs from initial login (42).
        // The pad's vibration port opens for the same user, S16 first, in advanced mode.
        CHECK(state.haptic_opens == 1);
        CHECK(state.haptic_open_users == std::vector<int>{84});
        CHECK(state.haptic_open_formats == std::vector<int>{1});
        CHECK(state.vibration_modes.size() == 1);
        CHECK((state.vibration_modes[0] == std::pair<int, int>{7, 1}));
        auto sample = neutral_data(); sample.connected = 1;
        const auto consume = [&] { pad.Consume({&sample, 1}); };
        const std::pair<ButtonMask, int> mapping[] = {
            {kButtonCircle, 0}, {kButtonCross, 1}, {kButtonTriangle, 2}, {kButtonSquare, 3},
            {kButtonL3, 4}, {kButtonR3, 5}, {kButtonL1, 6}, {kButtonR1, 7},
            {kButtonL2, 8}, {kButtonR2, 9}, {kButtonOptions, 10}, {kButtonCreate, 11},
            {kButtonLeft, 12}, {kButtonUp, 13}, {kButtonRight, 14}, {kButtonDown, 15},
        };
        for (auto [mask, button] : mapping) {
            sample.buttons = mask; consume();
            // L1 and R1 are also SL and SR of a single small controller (left: 16 and 17, right: 20 and 21).
            const int sl_sr = mask == kButtonL1 ? 16 : mask == kButtonR1 ? 17 : -1;
            for (int i = 0; i < 22; ++i)
                CHECK(pad.Engine().GetButton({}, i) == (i == button || (sl_sr >= 0 && (i == sl_sr || i == sl_sr + 4))));
        }
        // Player 1's DualSense plays Eden's handheld controller (port 8) only while that is the
        // controller in use: a button that reached it at any other time would connect it.
        sample.buttons = kButtonCircle; sample.left_stick = {0, 255}; consume();
        CHECK(pad.Engine().GetButton({}, 0)); CHECK(!pad.Engine().GetButton({.port = 8}, 0));
        CHECK(pad.Engine().GetAxis({.port = 8}, 0) == 0);
        sample.buttons = 0; sample.left_stick = {128, 128}; consume();
        Eden::handheld_in_use = true;
        sample.buttons = kButtonCircle; consume();
        CHECK(pad.Engine().GetButton({.port = 8}, 0)); CHECK(!pad.Engine().GetButton({.port = 8}, 1));
        sample.buttons = 0;
        sample.left_stick = {0, 255}; sample.right_stick = {255, 0}; consume();
        CHECK(!pad.Engine().GetButton({.port = 8}, 0));
        CHECK(pad.Engine().GetAxis({.port = 8}, 0) == -1); CHECK(pad.Engine().GetAxis({.port = 8}, 3) == 1);
        Eden::handheld_in_use = false;
        CHECK(pad.Engine().GetAxis({}, 0) == -1); CHECK(pad.Engine().GetAxis({}, 1) == -1);
        CHECK(pad.Engine().GetAxis({}, 2) == 1); CHECK(pad.Engine().GetAxis({}, 3) == 1);
        sample.left_stick = {128, 132}; sample.triggers = {127, 128}; consume();
        CHECK(pad.Engine().GetAxis({}, 0) == 0); CHECK(pad.Engine().GetAxis({}, 1) == 0);
        CHECK(!pad.Engine().GetButton({}, 8)); CHECK(pad.Engine().GetButton({}, 9));
        // A trigger that reports travel is read by its travel: its digital bit, set from the first
        // touch, does not press (a finger resting on R2 held ZR), and a pressed one lets go below
        // 70% of the threshold.
        sample.buttons = kButtonL2 | kButtonR2; sample.triggers = {40, 100}; consume();
        CHECK(!pad.Engine().GetButton({}, 8)); CHECK(pad.Engine().GetButton({}, 9));
        sample.triggers = {40, 80}; consume();
        CHECK(!pad.Engine().GetButton({}, 8)); CHECK(!pad.Engine().GetButton({}, 9));
        sample.buttons = 0;

        const auto none_pressed = [&] {
            for (int i = 0; i < 22; ++i) if (pad.Engine().GetButton({}, i)) return false;
            return true;
        };
        sample.triggers = {};
        sample.buttons = kButtonTouchPad | kButtonL1; consume();
        CHECK(pad.TakeReturnToMenu()); CHECK(!pad.TakeReturnToMenu());
        CHECK(none_pressed());
        consume(); CHECK(!pad.TakeReturnToMenu());
        sample.buttons = 0; consume();
        sample.buttons = kButtonTouchPad | kButtonR1; consume();
        CHECK(pad.TakeHudToggle()); CHECK(!pad.TakeHudToggle());
        CHECK(none_pressed());
        sample.buttons = 0; consume();
        // A shortcut is never a press of Minus, however long its keys take to come up.
        for (int i = 0; i < 80; ++i) { consume(); CHECK(none_pressed()); }

        // The touchpad as Minus (the usual mapping): a tap presses it (11) on release, for about 100 ms...
        sample.buttons = kButtonTouchPad; consume(); CHECK(none_pressed());
        for (int i = 0; i < 20; ++i) { consume(); CHECK(none_pressed()); }
        sample.buttons = 0; consume();
        for (int i = 0; i < 24; ++i) { CHECK(pad.Engine().GetButton({}, 11)); consume(); }
        consume(); CHECK(none_pressed());
        // ...a long press holds it until the release...
        sample.buttons = kButtonTouchPad;
        for (int i = 0; i < 59; ++i) { consume(); CHECK(none_pressed()); }
        consume(); CHECK(pad.Engine().GetButton({}, 11));
        for (int i = 0; i < 30; ++i) { consume(); CHECK(pad.Engine().GetButton({}, 11)); }
        sample.buttons = 0; consume(); CHECK(none_pressed());
        for (int i = 0; i < 30; ++i) { consume(); CHECK(none_pressed()); }
        // ...a shortcut started slowly gives none, and a controller that goes away is not a tap.
        sample.buttons = kButtonTouchPad; consume(); consume();
        sample.buttons = kButtonTouchPad | kButtonR1; consume(); CHECK(pad.TakeHudToggle());
        sample.buttons = kButtonTouchPad; consume();
        sample.buttons = 0; consume(); CHECK(none_pressed());
        sample.buttons = kButtonTouchPad; consume();
        sample.connected = 0; consume(); CHECK(none_pressed());
        sample.connected = 1; sample.buttons = 0; consume(); CHECK(none_pressed());
        // Create is Minus directly, also while the touchpad is down.
        sample.buttons = kButtonCreate | kButtonTouchPad; consume(); CHECK(pad.Engine().GetButton({}, 11));
        sample.buttons = kButtonTouchPad; consume(); CHECK(none_pressed());
        sample.buttons = kButtonTouchPad | kButtonL1; consume(); CHECK(pad.TakeReturnToMenu());
        sample.buttons = 0; consume(); CHECK(none_pressed());

        // A button mapping (button_mapping.h): A on Cross and B on Circle, ZL on the touchpad
        // (tap and hold as for Minus) and Minus on L2 with its analog trigger; Create, which has
        // no game button of its own, presses the touchpad's.
        auto custom = Eden::Assign(Eden::kDefaultMapping, Eden::game_a, Eden::pad_cross);
        custom = Eden::Assign(custom, Eden::game_zl, Eden::pad_touchpad);
        CHECK(custom[Eden::game_minus] == Eden::pad_l2 && custom[Eden::game_b] == Eden::pad_circle);
        pad.SetMapping(custom);
        sample.buttons = kButtonCross; consume();
        CHECK(pad.Engine().GetButton({}, 0)); CHECK(!pad.Engine().GetButton({}, 1));
        sample.buttons = kButtonCircle; consume();
        CHECK(pad.Engine().GetButton({}, 1)); CHECK(!pad.Engine().GetButton({}, 0));
        sample.buttons = 0; sample.triggers = {200, 0}; consume();
        CHECK(pad.Engine().GetButton({}, 11)); CHECK(!pad.Engine().GetButton({}, 8));
        sample.triggers = {};
        sample.buttons = kButtonTouchPad; consume(); CHECK(none_pressed());
        sample.buttons = 0; consume(); CHECK(pad.Engine().GetButton({}, 8)); CHECK(!pad.Engine().GetButton({}, 11));
        for (int i = 0; i < 30; ++i) consume();
        CHECK(none_pressed());
        sample.buttons = kButtonCreate; consume(); CHECK(pad.Engine().GetButton({}, 8));
        sample.buttons = kButtonTouchPad | kButtonL1; consume(); CHECK(pad.TakeReturnToMenu());
        sample.buttons = 0; consume(); CHECK(none_pressed());
        // A mapping that names a button twice is not taken: the usual one stays.
        auto twice = Eden::kDefaultMapping;
        twice[Eden::game_x] = twice[Eden::game_y];
        pad.SetMapping(twice);
        sample.buttons = kButtonTriangle; consume(); CHECK(pad.Engine().GetButton({}, 2));
        sample.buttons = 0; consume();
        pad.SetMapping(Eden::kDefaultMapping);

        // Motion: Eden's SDL mapping of a DualSense (G, turns per second, microsecond deltas).
        constexpr float pi = std::numbers::pi_v<float>;
        sample.acceleration = {0.25f, 1.0f, -0.5f};
        sample.angular_velocity = {pi, 0.0f, -2.0f * pi};
        auto motion_device = Common::Input::CreateInputDeviceFromString("engine:virtual_gamepad,port:0,motion:0");
        int motion_updates = 0;
        motion_device->SetCallback({[&](const auto&) { ++motion_updates; }});
        sample.timestamp_us = 1000; consume(); // The first sample only starts the clock.
        CHECK(motion_updates == 0);
        sample.timestamp_us = 5000; consume();
        CHECK(motion_updates == 1);
        auto motion = pad.Engine().GetMotion({}, 0);
        CHECK(motion.delta_timestamp == 4000);
        CHECK(motion.accel_x == -0.25f); CHECK(motion.accel_y == -0.5f); CHECK(motion.accel_z == -1.0f);
        CHECK(motion.gyro_x == 0.5f); CHECK(motion.gyro_y == 1.0f); CHECK(motion.gyro_z == 0.0f);
        consume(); CHECK(motion_updates == 1); // A repeated sample is not new motion.
        sample.connected = 0; consume(); // Away: at rest instead of turning on.
        CHECK(motion_updates == 2);
        motion = pad.Engine().GetMotion({}, 0);
        CHECK(motion.gyro_x == 0.0f); CHECK(motion.gyro_y == 0.0f); CHECK(motion.accel_z == -1.0f);
        sample.connected = 1; sample.acceleration = {}; sample.angular_velocity = {}; sample.timestamp_us = 0;

        // A single small controller held sideways, on a DualSense held as usual: the places of the arrows
        // and shapes, either stick and the motion are turned by a quarter (left small controller: top to
        // the left; right small controller: top to the right).
        {
            using Grip = Eden::Pad::Grip;
            const auto pressed = [&](ButtonMask mask, std::initializer_list<int> buttons) {
                sample.buttons = mask; consume();
                for (const int button : {0, 1, 2, 3, 12, 13, 14, 15})
                    if (pad.Engine().GetButton({}, button) !=
                        (std::find(buttons.begin(), buttons.end(), button) != buttons.end())) return false;
                return true;
            };
            pad.SetGrip(0, Grip::sideways_left);
            // Top is the small controller's Right (14), right its Down (15), bottom its Left (12), left its
            // Up (13); the shapes still press the game's own buttons, which a left small controller has not.
            CHECK(pressed(kButtonUp, {14})); CHECK(pressed(kButtonRight, {15}));
            CHECK(pressed(kButtonDown, {12})); CHECK(pressed(kButtonLeft, {13}));
            CHECK(pressed(kButtonTriangle, {14, 2})); CHECK(pressed(kButtonCircle, {15, 0}));
            CHECK(pressed(kButtonCross, {12, 1})); CHECK(pressed(kButtonSquare, {13, 3}));
            sample.buttons = 0;
            sample.left_stick = {128, 0}; sample.right_stick = {128, 128}; consume(); // up
            CHECK(pad.Engine().GetAxis({}, 0) == 1); CHECK(pad.Engine().GetAxis({}, 1) == 0);
            sample.left_stick = {128, 128}; sample.right_stick = {255, 128}; consume(); // right, other stick
            CHECK(pad.Engine().GetAxis({}, 0) == 0); CHECK(pad.Engine().GetAxis({}, 1) == -1);
            sample.right_stick = {128, 128};
            sample.acceleration = {0.25f, 1.0f, -0.5f};
            sample.angular_velocity = {pi, 0.0f, -2.0f * pi};
            sample.timestamp_us = 1000; consume(); sample.timestamp_us = 5000; consume();
            motion = pad.Engine().GetMotion({}, 0);
            CHECK(motion.accel_x == -0.5f); CHECK(motion.accel_y == 0.25f); CHECK(motion.accel_z == -1.0f);
            CHECK(motion.gyro_x == 1.0f); CHECK(motion.gyro_y == -0.5f); CHECK(motion.gyro_z == 0.0f);

            pad.SetGrip(0, Grip::sideways_right);
            // Top is Y (3), right X (2), bottom A (0), left B (1); the arrows also stay the arrows,
            // which a right small controller has not.
            CHECK(pressed(kButtonTriangle, {3})); CHECK(pressed(kButtonCircle, {2}));
            CHECK(pressed(kButtonCross, {0})); CHECK(pressed(kButtonSquare, {1}));
            CHECK(pressed(kButtonUp, {3, 13})); CHECK(pressed(kButtonRight, {2, 14}));
            CHECK(pressed(kButtonDown, {0, 15})); CHECK(pressed(kButtonLeft, {1, 12}));
            sample.buttons = 0;
            sample.left_stick = {128, 0}; consume(); // up
            CHECK(pad.Engine().GetAxis({}, 2) == -1); CHECK(pad.Engine().GetAxis({}, 3) == 0);
            sample.left_stick = {255, 128}; consume(); // right
            CHECK(pad.Engine().GetAxis({}, 2) == 0); CHECK(pad.Engine().GetAxis({}, 3) == 1);
            sample.left_stick = {128, 128};
            sample.timestamp_us = 9000; consume();
            motion = pad.Engine().GetMotion({}, 0);
            CHECK(motion.accel_x == 0.5f); CHECK(motion.accel_y == -0.25f); CHECK(motion.accel_z == -1.0f);
            CHECK(motion.gyro_x == -1.0f); CHECK(motion.gyro_y == 0.5f); CHECK(motion.gyro_z == 0.0f);

            pad.SetGrip(0, Grip::usual);
            sample.acceleration = {}; sample.angular_velocity = {}; sample.timestamp_us = 0;
            sample.buttons = 0; sample.connected = 0; consume(); sample.connected = 1; consume();
            std::puts("Single small controller held sideways: button places, either stick and motion turned for both sides PASS");

            // A single small controller held upright: nothing is turned, and the whole DualSense is that
            // small controller. A left one's four buttons are its arrows (13 Up, 14 Right, 15 Down,
            // 12 Left), pressed by the shapes at the same places; the shapes still press A, B,
            // X and Y, which a left small controller has not. The DualSense's arrows press none of them:
            // they move the stick.
            const auto near = [](float value, float wanted) { return std::abs(value - wanted) < 0.001f; };
            const auto tilted = [&](ButtonMask mask, int axis_x, float x, float y) {
                sample.buttons = mask; consume();
                return near(pad.Engine().GetAxis({}, axis_x), x) && near(pad.Engine().GetAxis({}, axis_x + 1), y);
            };
            const auto others = [&](ButtonMask mask, int button) {
                sample.buttons = mask; consume();
                return pad.Engine().GetButton({}, button);
            };
            pad.SetGrip(0, Grip::upright_left);
            CHECK(pressed(kButtonUp, {})); CHECK(pressed(kButtonRight, {}));
            CHECK(pressed(kButtonDown, {})); CHECK(pressed(kButtonLeft, {}));
            CHECK(pressed(kButtonTriangle, {13, 2})); CHECK(pressed(kButtonCircle, {14, 0}));
            CHECK(pressed(kButtonCross, {15, 1})); CHECK(pressed(kButtonSquare, {12, 3}));
            CHECK(tilted(kButtonUp, 0, 0, 1)); CHECK(tilted(kButtonRight, 0, 1, 0));
            CHECK(tilted(kButtonDown, 0, 0, -1)); CHECK(tilted(kButtonLeft, 0, -1, 0));
            CHECK(tilted(kButtonUp | kButtonRight, 0, 0.7071f, 0.7071f)); CHECK(tilted(0, 0, 0, 0));
            // Its L (6), ZL (8), Minus (11) and stick click (4) from either side of the DualSense.
            CHECK(others(kButtonR1, 6)); CHECK(others(kButtonL1, 6)); CHECK(others(kButtonOptions, 11));
            CHECK(others(kButtonR3, 4)); CHECK(others(kButtonL3, 4)); CHECK(!others(0, 6)); CHECK(!others(0, 11));
            sample.buttons = 0; sample.triggers.r2 = 255; consume();
            CHECK(pad.Engine().GetButton({}, 8));
            sample.triggers.r2 = 0; consume();
            CHECK(!pad.Engine().GetButton({}, 8));
            sample.left_stick = {128, 128}; sample.right_stick = {255, 128}; consume(); // right, other stick
            CHECK(pad.Engine().GetAxis({}, 0) == 1); CHECK(pad.Engine().GetAxis({}, 1) == 0);
            sample.left_stick = {128, 0}; sample.right_stick = {128, 128}; consume(); // up
            CHECK(pad.Engine().GetAxis({}, 0) == 0); CHECK(pad.Engine().GetAxis({}, 1) == 1);
            sample.left_stick = {128, 128};

            // A right one's four buttons are A (0), B (1), X (2) and Y (3), pressed by the
            // shapes and by the arrows at the same places; its stick is the right one.
            pad.SetGrip(0, Grip::upright_right);
            CHECK(pressed(kButtonTriangle, {2})); CHECK(pressed(kButtonCircle, {0}));
            CHECK(pressed(kButtonCross, {1})); CHECK(pressed(kButtonSquare, {3}));
            // The arrows stay the arrows, which a right small controller has not, and move its stick.
            CHECK(pressed(kButtonUp, {13})); CHECK(pressed(kButtonRight, {14}));
            CHECK(pressed(kButtonDown, {15})); CHECK(pressed(kButtonLeft, {12}));
            CHECK(tilted(kButtonUp, 2, 0, 1)); CHECK(tilted(kButtonLeft, 2, -1, 0));
            CHECK(tilted(kButtonDown | kButtonLeft, 2, -0.7071f, -0.7071f)); CHECK(tilted(0, 2, 0, 0));
            // Its R (7), ZR (9), Plus (10) and stick click (5).
            CHECK(others(kButtonL1, 7)); CHECK(others(kButtonR1, 7)); CHECK(others(kButtonCreate, 10));
            CHECK(others(kButtonOptions, 10)); CHECK(others(kButtonL3, 5)); CHECK(!others(0, 7)); CHECK(!others(0, 10));
            sample.buttons = 0; sample.triggers.l2 = 255; consume();
            CHECK(pad.Engine().GetButton({}, 9));
            sample.triggers.l2 = 0; consume();
            sample.left_stick = {128, 0}; consume(); // up, on the stick a right small controller has not
            CHECK(pad.Engine().GetAxis({}, 2) == 0); CHECK(pad.Engine().GetAxis({}, 3) == 1);
            sample.left_stick = {255, 128}; consume(); // right
            CHECK(pad.Engine().GetAxis({}, 2) == 1); CHECK(pad.Engine().GetAxis({}, 3) == 0);
            sample.left_stick = {128, 128};

            pad.SetGrip(0, Grip::usual);
            sample.buttons = 0; sample.connected = 0; consume(); sample.connected = 1; consume();
            std::puts("Single small controller held upright: its four buttons from the shapes, its stick from the arrows and either stick, shoulder buttons PASS");
        }

        // HD rumble over audio haptics: each guest side on its own actuator (left
        // channel, right channel), and no motor levels while the PCM route is up.
        {
            using Common::Input::DriverResult;
            using Type = Common::Input::VibrationAmplificationType;
            using Side = Common::Input::VibrationSide;
            auto left = Common::Input::CreateOutputDeviceFromString("engine:virtual_gamepad,port:0,pad:1");
            auto right = Common::Input::CreateOutputDeviceFromString("engine:virtual_gamepad,port:0,pad:2");
            auto handheld = Common::Input::CreateOutputDeviceFromString("engine:virtual_gamepad,port:8,pad:1");
            CHECK(left->IsVibrationEnabled());
            CHECK(left->IsVibrationStreamed()); // Eden drops no value (emulated_controller.cpp)
            const int haptic = 300 + state.haptic_opens;
            // Cleared once new values had time to be played (they start 5.8 ms after they are sent).
            const auto clear_blocks = [&] {
                std::this_thread::sleep_for(30ms);
                std::scoped_lock lock(state.mutex);
                state.haptic_audio[haptic].clear();
            };
            const auto wait_blocks = [&](std::size_t count) {
                std::unique_lock lock(state.mutex);
                CHECK(state.wake.wait_for(lock, 2s, [&] { return state.haptic_audio[haptic].size() >= count; }));
            };
            const auto last_peak = [&] {
                std::scoped_lock lock(state.mutex);
                const auto& blocks = state.haptic_audio[haptic];
                CHECK(!blocks.empty() && blocks.back().size() == 512 * sizeof(s16));
                int loudest = 0;
                for (std::size_t i = 0; i < 512; ++i) {
                    s16 value;
                    std::memcpy(&value, blocks.back().data() + i * sizeof(s16), sizeof(value));
                    loudest = std::max(loudest, std::abs(int{value}));
                }
                return loudest;
            };
            // A channel's amplitude at one frequency over the last captured blocks.
            const auto band_energy = [&](float hz, std::size_t blocks, std::size_t side = 0) {
                std::vector<s16> channel;
                {
                    std::scoped_lock lock(state.mutex);
                    const auto& captured = state.haptic_audio[haptic];
                    CHECK(captured.size() >= blocks);
                    for (auto it = captured.end() - static_cast<std::ptrdiff_t>(blocks); it != captured.end(); ++it) {
                        CHECK(it->size() == 512 * sizeof(s16));
                        for (std::size_t frame = 0; frame < 256; ++frame) {
                            s16 value;
                            std::memcpy(&value, it->data() + (frame * 2 + side) * sizeof(s16), sizeof(value));
                            channel.push_back(value);
                        }
                    }
                }
                double sine = 0, cosine = 0;
                for (std::size_t n = 0; n < channel.size(); ++n) {
                    const double phase = 2 * std::numbers::pi * hz * static_cast<double>(n) / 48000;
                    sine += channel[n] * std::sin(phase);
                    cosine += channel[n] * std::cos(phase);
                }
                return 2 * std::sqrt(sine * sine + cosine * cosine) / static_cast<double>(channel.size());
            };
            state.vibrations.clear();
            // No poll is needed: the values go to the haptics' own thread.
            CHECK(left->SetVibration({.low_amplitude = 0.5f, .low_frequency = 160.0f,
                                      .type = Type::Exponential, .side = Side::Left}) == DriverResult::Success);
            CHECK(right->SetVibration({.high_amplitude = 0.2f, .high_frequency = 320.0f,
                                       .type = Type::Exponential, .side = Side::Right}) == DriverResult::Success);
            clear_blocks();
            wait_blocks(32);
            CHECK(std::abs(band_energy(160.0f, 32, 0) - 16350) < 700); CHECK(band_energy(320.0f, 32, 0) < 300);
            CHECK(std::abs(band_energy(320.0f, 32, 1) - 6540) < 300); CHECK(band_energy(160.0f, 32, 1) < 300);
            // A value every 2 ms, five of them between two polls: every one is played.
            const auto count = [&](std::atomic<std::uint64_t> Eden::RumbleQueue::*field) {
                const auto& sides = pad.Engine().Inbox(0).sides;
                return (sides[0].*field).load() + (sides[1].*field).load();
            };
            const auto played_before = count(&Eden::RumbleQueue::played);
            for (int i = 0; i < 100; ++i) {
                CHECK(left->SetVibration({.low_amplitude = i % 2 ? 0.0f : 0.3f, .low_frequency = 160.0f,
                                          .side = Side::Left}) == DriverResult::Success);
                std::this_thread::sleep_for(2ms);
                if (i % 5 == 4) CHECK(pad.Poll());
            }
            CHECK(left->SetVibration({.side = Side::Left}) == DriverResult::Success);
            CHECK(right->SetVibration({.side = Side::Right}) == DriverResult::Success);
            clear_blocks();
            wait_blocks(4);
            CHECK(last_peak() == 0);
            CHECK(count(&Eden::RumbleQueue::played) - played_before == 102);
            CHECK(count(&Eden::RumbleQueue::replaced) == 0); CHECK(count(&Eden::RumbleQueue::dropped) == 0);
            CHECK(state.vibrations.empty());

            // Stronger (Settings > Controls > Vibration feel): the sides merged, the curve that lifts
            // weak values, low band -> large voice, high band -> small voice.
            Eden::rumble_feel = Eden::RumbleFeel::Stronger;
            state.vibrations.clear();
            CHECK(pad.Poll()); CHECK(state.vibrations.empty());
            CHECK(left->SetVibration({.low_amplitude = 1.0f, .low_frequency = 160.0f,
                                      .type = Type::Exponential, .side = Side::Left}) == DriverResult::Success);
            CHECK(right->SetVibration({.high_amplitude = 0.5f, .high_frequency = 320.0f,
                                       .type = Type::Linear, .side = Side::Right}) == DriverResult::Success);
            CHECK(pad.Poll()); CHECK(state.vibrations.empty());
            clear_blocks();
            wait_blocks(32);
            CHECK(band_energy(160.0f, 32) > 9000);
            CHECK(band_energy(320.0f, 32) > 3500);
            CHECK(band_energy(600.0f, 32) < 3000);
            // The perceptual curve lifts small amplitudes on the PCM route too: 0.2 exponential
            // plays near 0.39 (about 7000), not 0.2 (about 3640).
            CHECK(left->SetVibration({.low_amplitude = 0.2f, .low_frequency = 160.0f,
                                      .type = Type::Exponential, .side = Side::Left}) == DriverResult::Success);
            CHECK(right->SetVibration({.side = Side::Right}) == DriverResult::Success);
            CHECK(pad.Poll()); CHECK(state.vibrations.empty());
            clear_blocks();
            wait_blocks(32);
            CHECK(band_energy(160.0f, 32) > 5000);
            CHECK(band_energy(160.0f, 32) < 11000);
            CHECK(pad.Poll()); CHECK(state.vibrations.empty()); // Unchanged levels are not resent.
            CHECK(left->SetVibration({.side = Side::Left}) == DriverResult::Success);
            CHECK(right->SetVibration({.side = Side::Right}) == DriverResult::Success);
            CHECK(pad.Poll()); CHECK(state.vibrations.empty());
            clear_blocks();
            wait_blocks(8);
            CHECK(last_peak() < 2000);
            CHECK(handheld->SetVibration({.high_amplitude = 1.0f, .high_frequency = 320.0f,
                                          .type = Type::Exponential, .side = Side::Left}) == DriverResult::Success);
            CHECK(pad.Poll());
            clear_blocks();
            wait_blocks(4);
            CHECK(band_energy(320.0f, 4) > 3500);
            CHECK(handheld->SetVibration({.side = Side::Left}) == DriverResult::Success);
            CHECK(pad.Poll()); CHECK(state.vibrations.empty());
            Eden::rumble_feel = Eden::RumbleFeel::Faithful;
        }

        auto button = Common::Input::CreateInputDeviceFromString("engine:virtual_gamepad,port:0,button:0");
        std::vector<bool> changes;
        button->SetCallback({[&](const auto& status) { changes.push_back(status.button_status.value); }});
        for (int i = 0; i < 64; ++i) {
            sample.buttons = i % 2 == 0 ? kButtonCircle : 0;
            state.pad_samples.push_back(sample);
        }
        CHECK(pad.Poll()); CHECK(changes.size() == 64);
        for (int i = 0; i < 64; ++i) CHECK(changes[i] == (i % 2 == 0));
        sample.buttons = kButtonCircle; consume(); CHECK(pad.Poll());
        CHECK(pad.Engine().GetButton({}, 0)); // Empty reads preserve the last sample.
        sample.connected = 0; consume(); CHECK(!pad.Engine().GetButton({}, 0));
        sample.connected = 1; consume(); CHECK(pad.Engine().GetButton({}, 0));
        sample.buttons |= kButtonIntercepted; consume(); CHECK(!pad.Engine().GetButton({}, 0));
        sample.buttons = kButtonCircle;
        for (int error : {-1, 65}) {
            consume(); state.read_result = error; CHECK(!pad.Poll());
            CHECK(!pad.Engine().GetButton({}, 0)); CHECK(!pad.Engine().GetButton({}, 9));
        }
        state.read_result = 0; consume(); pad.Close(); pad.Close();
        CHECK(!pad.Engine().GetButton({}, 9));
        // Closing leaves the pad on the compatible path with still motors.
        CHECK(state.vibrations.size() == 1);
        CHECK(state.vibrations[0].large_motor == 0); CHECK(state.vibrations[0].small_motor == 0);
        CHECK((state.vibration_modes.back() == std::pair<int, int>{7, 2}));
        CHECK(state.pad_closes == 1); CHECK(state.user_terminations == 1);
    }
    state.user_init_result = -1; // A service owned by the embedding application.
    { Eden::Pad pad; CHECK(pad.Open()); }
    CHECK(state.pad_closes == 2); CHECK(state.user_terminations == 1);
    state.user_init_result = 0; state.user_result = -1;
    { Eden::Pad pad; CHECK(!pad.Open()); }
    CHECK(state.user_terminations == 2);
    state.user_result = 0; state.pad_open_result = -1;
    { Eden::Pad pad; CHECK(!pad.Open()); }
    CHECK(state.user_terminations == 3); CHECK(state.pad_closes == 2);
    state.pad_open_result = 7;
    CheckHaptics();
    CheckRumbleMixer();
    std::puts("Pad mappings, a changed button mapping, calibration, motion, rumble, 64-sample edges, disconnect and ownership PASS");
}

// Waits until the stream plays to a port (or no longer does), within the deadline.
bool WaitHealthy(Eden::AudioStream& stream, bool healthy, std::chrono::milliseconds limit = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (stream.Healthy() != healthy && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    return stream.Healthy() == healthy;
}

// No port, or a port that stops, never ends the game: the stream plays on silently at the port's
// pace (the guest's buffers are still consumed), tries the port again and comes back by itself.
void CheckAudioPortFailures(Core::System& system, AudioCore::Sink::Sink& sink) {
    Eden::AudioStream::retry_interval_ms = 50;
    // The mock's counters, read under its lock: the streams' threads write them meanwhile.
    auto mock = [](const int& counter) { std::scoped_lock lock(state.mutex); return counter; };
    auto played = [](SinkStream& stream, u64 tag) {
        std::vector<s16> pcm(512, 700);
        SinkBuffer buffer{256, 0, tag, false};
        stream.AppendBuffer(buffer, pcm);
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (stream.GetQueueSize() != 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        return stream.GetQueueSize() == 0;
    };
    // A refused open, once: the quick retries get the port and the game never notices.
    {
        { std::scoped_lock lock(state.mutex); state.fail_audio_opens = 1; }
        auto* stream = static_cast<Eden::AudioStream*>(sink.AcquireSinkStream(system, 2, "one refusal", StreamType::Out));
        stream->Start();
        CHECK(WaitHealthy(*stream, true)); CHECK(mock(state.audio_open_refusals) == 1);
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 1);
        CHECK(played(*stream, 1));
        stream->Stop(); sink.CloseStream(stream);
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
    }
    // No port at all (the crash of 2026-12-12: sceAudioOutOpen failed when a racing game opened its audio):
    // the stream is made, plays silently, and gets its port once the system gives one.
    {
        { std::scoped_lock lock(state.mutex); state.fail_audio_open = true; }
        auto* stream = static_cast<Eden::AudioStream*>(sink.AcquireSinkStream(system, 2, "no port", StreamType::Out));
        stream->Start();
        CHECK(played(*stream, 2)); CHECK(!stream->Healthy());
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
        const int refusals = mock(state.audio_open_refusals);
        std::this_thread::sleep_for(150ms); // a few retry intervals
        CHECK(mock(state.audio_open_refusals) > refusals);
        CHECK(played(*stream, 3));
        { std::scoped_lock lock(state.mutex); state.fail_audio_open = false; }
        CHECK(WaitHealthy(*stream, true));
        const int handle = 100 + mock(state.audio_opens);
        CHECK(played(*stream, 4));
        {
            std::unique_lock lock(state.mutex);
            CHECK(state.wake.wait_for(lock, 2s, [&] { return !state.audio[handle].empty(); }));
        }
        stream->Stop(); sink.CloseStream(stream);
    }
    // The volume refused: the port is given back and the stream plays silently until it works.
    {
        { std::scoped_lock lock(state.mutex); state.fail_volume = true; }
        auto* stream = static_cast<Eden::AudioStream*>(sink.AcquireSinkStream(system, 2, "volume refused", StreamType::Out));
        stream->Start();
        CHECK(played(*stream, 5)); CHECK(!stream->Healthy());
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0); // each refused port given back
        { std::scoped_lock lock(state.mutex); state.fail_volume = false; }
        CHECK(WaitHealthy(*stream, true));
        stream->Stop(); sink.CloseStream(stream);
    }
    // The port stops taking audio mid-game: the stream gives it back, the guest's buffers are
    // still taken (no "stream is unavailable"), and a new port is opened when one works again.
    {
        auto* stream = static_cast<Eden::AudioStream*>(sink.AcquireSinkStream(system, 2, "output failure", StreamType::Out));
        stream->Start();
        CHECK(WaitHealthy(*stream, true));
        const int closes = mock(state.audio_closes);
        { std::scoped_lock lock(state.mutex); state.fail_output = true; state.fail_audio_open = true; }
        CHECK(WaitHealthy(*stream, false)); CHECK(mock(state.audio_closes) == closes + 1);
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
        CHECK(played(*stream, 6)); CHECK(played(*stream, 7));
        { std::scoped_lock lock(state.mutex); state.fail_output = false; state.fail_audio_open = false; }
        CHECK(WaitHealthy(*stream, true));
        CHECK(played(*stream, 8));
        // Paused and resumed while live: the same port carries on.
        const int opens = mock(state.audio_opens);
        stream->Stop(); stream->Start(true); CHECK(played(*stream, 9)); CHECK(mock(state.audio_opens) == opens);
        stream->Stop(); sink.CloseStream(stream);
    }
    // A second-generation sysmix output stream: ready as soon as it is made (nx2_sysmix.cpp opens no other),
    // with a port or without one, and its 240-frame blocks are taken and played.
    for (const bool port : {true, false}) {
        { std::scoped_lock lock(state.mutex); state.fail_audio_open = !port; }
        auto* stream = static_cast<Eden::AudioStream*>(sink.AcquireSinkStream(system, 2, "sysmix", StreamType::Sysmix));
        CHECK(stream->IsReady()); CHECK(stream->IsPaused());
        stream->Start();
        CHECK(stream->IsReady()); CHECK(!stream->IsPaused());
        if (port) CHECK(WaitHealthy(*stream, true));
        std::vector<s16> pcm(480, 700);
        SinkBuffer buffer{240, 0, 10, false};
        CHECK(stream->TryAppendOutputBlock(buffer, pcm));
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (stream->HasPendingAudio() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        CHECK(!stream->HasPendingAudio()); CHECK(stream->Healthy() == port);
        stream->MarkFaulted(); CHECK(!stream->IsReady());
        stream->Stop(); sink.CloseStream(stream);
        { std::scoped_lock lock(state.mutex); state.fail_audio_open = false; }
    }
    CHECK(state.audio_opens == state.audio_closes);
    CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
    Eden::AudioStream::retry_interval_ms = 2000;
}

// 5.1: what each Sound output choice makes of the console's answer, the channel order on the
// 8-channel port, a stereo stream beside it, stereo then six channels, and a refused wide port.
void CheckSurround(Core::System& system) {
    using namespace Eden::Surround;
    static_assert(Enabled(Mode::Automatic, {true, true, 6}) && Enabled(Mode::Automatic, {true, true, 8}));
    static_assert(!Enabled(Mode::Automatic, {true, true, 2}) && !Enabled(Mode::Automatic, {true, false, 6}));
    static_assert(Enabled(Mode::Surround, {true, true, 2}) && Enabled(Mode::Surround, {true, false, 0}));
    static_assert(!Enabled(Mode::Surround, {}) && !Enabled(Mode::Stereo, {true, true, 8}));
    static_assert(int(std::size(Eden::kSoundOutputKeys)) == int(Mode::Surround) + 1);
    const auto told = [](const char* setting, int connected, bool wide_port) {
        setenv("EDEN_SOUND_OUTPUT", setting, 1);
        { std::scoped_lock lock(state.mutex); state.connected_channels = connected; state.fail_wide_open = !wide_port; }
        auto sink = CreateSinkFromID(Settings::AudioEngine::Null, "ps5");
        CHECK(sink->GetSystemChannels() == sink->GetDeviceChannels());
        CHECK(state.audio_opens == state.audio_closes); // the port asked was given back
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
        return sink->GetSystemChannels();
    };
    CHECK(told("auto", 2, true) == 2); CHECK(told("auto", 6, true) == 6); CHECK(told("auto", 8, true) == 6);
    CHECK(told("auto", 6, false) == 2); CHECK(told("stereo", 8, true) == 2);
    CHECK(told("surround", 2, true) == 6); CHECK(told("surround", 6, false) == 2);
    state.fail_port_state = true;
    CHECK(told("auto", 6, true) == 2); CHECK(told("surround", 6, true) == 6);
    state.fail_port_state = false;

    CHECK(told("auto", 6, true) == 6);
    auto sink = CreateSinkFromID(Settings::AudioEngine::Null, "ps5");
    // Each channel and frame its own value: FL FR FC LFE RL RR.
    std::vector<s16> six(256 * 6);
    for (std::size_t i = 0; i < six.size(); ++i) six[i] = s16((i % 6 + 1) * 1000 + i / 6);
    const auto wait = [](auto& blocks, int handle) {
        std::unique_lock lock(state.mutex);
        CHECK(state.wake.wait_for(lock, 2s, [&] { return !blocks[handle].empty(); }));
        return blocks[handle][0];
    };
    for (const auto type : {StreamType::Out, StreamType::Render}) {
        auto* stream = static_cast<Eden::AudioStream*>(sink->AcquireSinkStream(system, 6, "surround", type));
        const int handle = 100 + state.audio_opens + 1;
        auto pcm = six;
        SinkBuffer buffer{256, 0, 1, false};
        stream->AppendBuffer(buffer, pcm); CHECK(stream->GetDeviceChannels() == 6);
        stream->Start();
        const auto block = wait(state.wide_audio, handle);
        for (std::size_t i = 0; i < block.size(); ++i)
            CHECK(block[i] == (i % 8 < 6 ? s16((i % 8 + 1) * 1000 + i / 8) : 0));
        stream->Stop(); sink->CloseStream(stream);
        CHECK(state.audio_opens == state.audio_closes);
    }
    // A stereo game (the renderer's stream, told six) keeps a stereo port, and moves to the wide
    // one when it begins to send six channels. What the game is told stays.
    {
        auto* stream = static_cast<Eden::AudioStream*>(sink->AcquireSinkStream(system, 6, "stereo game", StreamType::Render));
        stream->SetSystemChannels(2);
        const int handle = 100 + state.audio_opens + 1;
        std::vector<s16> pcm(512, 700);
        SinkBuffer buffer{256, 0, 1, false};
        stream->AppendBuffer(buffer, pcm); stream->Start();
        const auto block = wait(state.audio, handle);
        CHECK(std::all_of(block.begin(), block.end(), [](s16 value) { return value == 700; }));
        CHECK(sink->GetSystemChannels() == 6);
        pcm = six;
        stream->SetSystemChannels(6);
        stream->AppendBuffer(buffer, pcm);
        wait(state.wide_audio, handle + 1);
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 1);
        stream->Stop(); sink->CloseStream(stream);
        CHECK(state.audio_opens == state.audio_closes);
    }
    // The wide port refused after the game was told six: Eden's downmix on a stereo port.
    {
        { std::scoped_lock lock(state.mutex); state.fail_wide_open = true; }
        auto* stream = static_cast<Eden::AudioStream*>(sink->AcquireSinkStream(system, 6, "wide refused", StreamType::Out));
        const int handle = 100 + state.audio_opens + 1;
        auto pcm = six;
        SinkBuffer buffer{256, 0, 1, false};
        stream->AppendBuffer(buffer, pcm); stream->Start();
        const auto block = wait(state.audio, handle);
        for (int f = 0; f < 256; ++f) {
            const double shared = 0.596 * (3000 + f) + 0.354 * (4000 + f);
            CHECK(std::abs(block[f * 2] - (1000 + f + shared + 0.707 * (5000 + f))) <= 1);
            CHECK(std::abs(block[f * 2 + 1] - (2000 + f + shared + 0.707 * (6000 + f))) <= 1);
        }
        std::this_thread::sleep_for(30ms);
        CHECK(state.audio_opens == handle - 100); // the port is not opened again and again
        stream->Stop(); sink->CloseStream(stream);
        std::scoped_lock lock(state.mutex); state.fail_wide_open = false;
    }
    std::array<s16, 2 * 6 + 2> loud{};
    std::array<s16, 4> clipped{};
    for (int i = 0; i < 6; ++i) { loud[i] = 32767; loud[6 + i] = -32768; }
    ToStereo(loud.data(), clipped.data(), 2);
    CHECK((clipped == std::array<s16, 4>{32767, 32767, -32768, -32768}));
    CHECK(state.audio_opens == state.audio_closes);
    CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
    unsetenv("EDEN_SOUND_OUTPUT");
    state.connected_channels = 2;
    std::puts("Surround: setting and console, channel order, stereo beside it, refused 8-channel port PASS");
}

void CheckAudio() {
    Core::System system;
    Settings::values.volume = 100;
    auto selected_sink = CreateSinkFromID(Settings::AudioEngine::Null, "ps5");
    auto& sink = *selected_sink;
    Reject([&] { sink.AcquireSinkStream(system, 3, "invalid", StreamType::Out); });
    // A stream holds no port until it plays: the renderer's second, unused stream never does.
    {
        auto* idle = sink.AcquireSinkStream(system, 2, "never played", StreamType::Out);
        std::this_thread::sleep_for(20ms);
        CHECK(state.audio_opens == 0); CHECK(!static_cast<Eden::AudioStream*>(idle)->Healthy());
        sink.CloseStream(idle); CHECK(state.audio_closes == 0);
    }
    CheckAudioPortFailures(system, sink);
    CheckSurround(system);
    CHECK(state.audio_closes == state.audio_opens);
    const int drains_before = state.audio_drains;
    // Games' streams are stereo or 5.1: audio out turns a mono request into stereo.
    for (u32 channels : {2u, 6u}) {
        sink.SetDeviceVolume(0.5f); sink.SetSystemVolume(1);
        auto* stream = sink.AcquireSinkStream(system, channels, "PCM check", StreamType::Out);
        const int handle = 100 + state.audio_opens + 1; // opened when it first plays
        CHECK(stream->IsPaused()); CHECK(stream->GetDeviceChannels() == 2);
        std::vector<s16> pcm(256 * channels, 1000);
        SinkBuffer buffer{256, 0, channels, false};
        SinkBuffer invalid{257, 0, 0, false};
        Reject([&] { stream->AppendBuffer(invalid, pcm); });
        stream->AppendBuffer(buffer, pcm);
        CHECK(stream->GetQueueSize() == 1);
        stream->Start();
        {
            std::unique_lock lock(state.mutex);
            CHECK(state.wake.wait_for(lock, 2s, [&] { return state.audio[handle].size() >= 2; }));
        }
        stream->Stop(); CHECK(stream->IsPaused()); CHECK(stream->GetQueueSize() == 0);
        {
            std::scoped_lock lock(state.mutex);
            const s16 expected = channels == 6 ? 1328 : 500;
            for (auto value : state.audio[handle][0]) CHECK(std::abs(value - expected) <= 1);
            // No sound left: it fades from the last frame to silence, without a step (underrun_fade.h).
            const auto& fade = state.audio[handle][1];
            CHECK(fade[0] > 0 && fade[0] < expected && fade.back() == 0);
            for (std::size_t i = 2; i < fade.size(); ++i) CHECK(fade[i] <= fade[i - 2] && fade[i] >= 0);
        }
        pcm.assign(256 * channels, 2000); buffer.tag += 10;
        stream->AppendBuffer(buffer, pcm); CHECK(stream->GetQueueSize() == 1);
        std::size_t count;
        { std::scoped_lock lock(state.mutex); count = state.audio[handle].size(); }
        stream->Start(true);
        {
            std::unique_lock lock(state.mutex);
            CHECK(state.wake.wait_for(lock, 2s, [&] { return state.audio[handle].size() > count; }));
        }
        stream->Stop(); CHECK(stream->GetQueueSize() == 0);
        stream->Finalize(); stream->Finalize();
        // A closed stream takes no more audio, and says so without ending the game.
        stream->AppendBuffer(buffer, pcm); CHECK(stream->GetQueueSize() == 0);
        sink.CloseStream(stream);
        CHECK(state.audio_closes == state.audio_opens);
    }
    {
        auto* stream = sink.AcquireSinkStream(system, 2, "queue capacity", StreamType::Out);
        const int handle = 100 + state.audio_opens + 1;
        sink.SetDeviceVolume(1);
        for (int i = 1; i <= 4; ++i) {
            std::vector<s16> pcm(512, i * 1000);
            SinkBuffer buffer{256, 0, static_cast<u64>(i), false};
            stream->AppendBuffer(buffer, pcm);
        }
        CHECK(stream->GetQueueSize() == 4); stream->Start();
        {
            std::unique_lock lock(state.mutex);
            CHECK(state.wake.wait_for(lock, 2s, [&] { return state.audio[handle].size() >= 4; }));
        }
        stream->Stop();
        for (int i = 0; i < 4; ++i)
            for (auto value : state.audio[handle][i]) CHECK(value == (i + 1) * 1000);
        stream->ClearQueue();
        std::vector<s16> full(65536, 1234); SinkBuffer large{32768, 0, 10, false};
        stream->AppendBuffer(large, full);
        std::array<s16, 2> extra{}; SinkBuffer one{1, 0, 11, false};
        Reject([&] { stream->AppendBuffer(one, extra); });
        CHECK(stream->GetQueueSize() == 1); stream->ClearQueue();
        CHECK(stream->GetQueueSize() == 0); sink.CloseStream(stream);
    }
    {
        auto* stream = sink.AcquireSinkStream(system, 2, "partial block tail", StreamType::Out);
        const int handle = 100 + state.audio_opens + 1;
        std::vector<s16> pcm(257 * 2, 1000);
        pcm[512] = pcm[513] = 0;
        SinkBuffer buffer{257, 0, 98, false};
        stream->AppendBuffer(buffer, pcm); stream->Start();
        {
            std::unique_lock lock(state.mutex);
            CHECK(state.wake.wait_for(lock, 2s, [&] { return state.audio[handle].size() >= 3; }));
        }
        stream->Stop();
        for (auto value : state.audio[handle][0]) CHECK(value == 1000);
        for (int block : {1, 2})
            for (auto value : state.audio[handle][block]) CHECK(value == 0);
        sink.CloseStream(stream);
    }
    const int opened = state.audio_opens;
    sink.AcquireSinkStream(system, 2, "input null", StreamType::In);
    sink.CloseStreams(); CHECK(state.audio_opens == opened);
    // Every port that played was drained and closed; the counters agree with the mock.
    CHECK(state.audio_opens == state.audio_closes); CHECK(state.audio_drains - drains_before == 4);
    CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Main) == 0);
    std::puts("Audio PCM stereo/6-channel, volume, queue, underrun, pause/resume, lazy ports and failure cleanup PASS");
}
void CheckVoiceFlags() {
    VoiceInfo voice;
    VoiceInfo::InParameter parameter{};
    PoolMapper mapper(nullptr, false);
    BehaviorInfo behavior;
    BehaviorInfo::ErrorInfo error{};
    behavior.SetUserLibRevision(0x35564552);
    for (unsigned mask : {0, 1, 2, 3, 0}) {
        parameter.flags.IsVoicePlayedSampleCountResetAtLoopPointSupported = mask & 1;
        parameter.flags.IsVoicePitchAndSrcSkippedSupported = (mask >> 1) & 1;
        voice.UpdateParameters(error, parameter, mapper, behavior);
        CHECK(error.error_code.IsSuccess()); CHECK(voice.flags == mask);
    }
    behavior.SetUserLibRevision(0x34564552);
    parameter.flags = {1, 1};
    voice.UpdateParameters(error, parameter, mapper, behavior);
    CHECK(voice.flags == 0);
    std::vector<std::int16_t> pcm(960);
    for (unsigned i = 0; i < 480; ++i) {
        const auto sign = i % 96 < 48 ? 1 : -1;
        const auto second = i % 48 < 24 ? 1 : -1;
        pcm[i * 2] = sign * 512 + second * 128;
        pcm[i * 2 + 1] = sign * 256 + second * 256;
    }
    CHECK(Eden::Mock::RendererPcmMatches(pcm));
    CHECK(!Eden::Mock::RendererPcmMatches(pcm, true)); // High filter must not silently use Low.
    auto high = Eden::Mock::HighRendererReference();
    CHECK(Eden::Mock::RendererPcmMatches(high, true));
    CHECK(!Eden::Mock::RendererPcmMatches(high));
    high[100] += 1; CHECK(!Eden::Mock::RendererPcmMatches(high, true));
    high = Eden::Mock::HighRendererReference();
    for (unsigned i = 0; i < 480; ++i) std::swap(high[2*i], high[2*i+1]);
    CHECK(!Eden::Mock::RendererPcmMatches(high, true));
    high.fill(0); CHECK(!Eden::Mock::RendererPcmMatches(high, true));
    const auto valid = pcm;
    for (unsigned i = 0; i < 480; ++i) std::swap(pcm[i * 2], pcm[i * 2 + 1]);
    CHECK(!Eden::Mock::RendererPcmMatches(pcm));
    pcm = valid; pcm[100] = 0; CHECK(!Eden::Mock::RendererPcmMatches(pcm));
    for (unsigned missing = 0; missing < 2; ++missing) {
        for (unsigned i = 0; i < 480; ++i) {
            const auto sign = i % (missing ? 96 : 48) < (missing ? 48 : 24) ? 1 : -1;
            pcm[i * 2] = sign * (missing ? 512 : 128);
            pcm[i * 2 + 1] = sign * 256;
        }
        CHECK(!Eden::Mock::RendererPcmMatches(pcm));
    }
    for (unsigned i = 0; i < 480; ++i) {
        const auto first = i % 48 < 24 ? 1 : -1;
        const auto second = i % 24 < 12 ? 1 : -1;
        pcm[i * 2] = first * 512 + second * 128;
        pcm[i * 2 + 1] = first * 256 + second * 256;
    }
    CHECK(!Eden::Mock::RendererPcmMatches(pcm)); // Bypassing SRC doubles both frequencies.
    pcm.assign(960, 0); CHECK(!Eden::Mock::RendererPcmMatches(pcm));
    CHECK(!Eden::Mock::RendererPcmMatches({}));
    std::puts("Two-voice PCM window rejects missing voices, silence, swapped gains and corruption PASS");
    std::puts("Renderer voice flags remain independent and revision-gated PASS");
}
void CheckResampling() {
    using Fixed = Common::FixedPoint<49, 15>;
    constexpr unsigned count = 2400, split = 137;
    constexpr s32 sentinel = 123456789;
    for (auto quality : {AudioCore::SrcQuality::Low, AudioCore::SrcQuality::Medium,
                         AudioCore::SrcQuality::High}) {
        for (unsigned rate : {24000, 32000, 44100, 48000, 57600, 96000}) {
            const std::int64_t step = std::int64_t(rate) * 32768 / 48000;
            const auto ratio = Fixed::from_base(step);
            for (bool tone : {false, true}) {
                std::vector<s16> input(8192);
                if (tone) for (unsigned i = 0; i < input.size(); ++i)
                    input[i] = static_cast<s16>(std::lround(10000 * std::sin(
                        2 * std::numbers::pi * 500 * i / rate)));
                std::vector<s32> whole(count + 2, sentinel), chunks(count + 2, sentinel);
                auto fraction = Fixed::from_base(8192); // Start at one quarter sample.
                Resample(std::span{whole}.subspan(1, count), input, ratio, fraction, count, quality);
                CHECK(whole.front() == sentinel && whole.back() == sentinel);
                CHECK(fraction.get_frac() == (8192 + step * count) % 32768);
                auto partial = Fixed::from_base(8192);
                Resample(std::span{chunks}.subspan(1, split), input, ratio, partial, split, quality);
                const auto consumed = (8192 + step * split) / 32768;
                Resample(std::span{chunks}.subspan(1 + split, count - split),
                         std::span<const s16>{input}.subspan(consumed), ratio, partial,
                         count - split, quality);
                CHECK(chunks == whole && partial == fraction);
                // An empty output request must preserve phase and surrounding samples.
                Resample(std::span{chunks}.subspan(1, 0), input, ratio, partial, 0, quality);
                CHECK(chunks == whole && partial == fraction);
                if (!tone) {
                    CHECK(std::all_of(whole.begin() + 1, whole.end() - 1,
                                      [](auto value) { return value == 0; }));
                    continue;
                }
                if (quality == AudioCore::SrcQuality::Low) {
                    for (unsigned i = 0; i < count; ++i)
                        CHECK(whole[i + 1] == input[(8192 + step * i + 16384) / 32768]);
                }
                unsigned crossings = 0;
                double energy = 0;
                for (unsigned i = 1; i <= count; ++i) {
                    energy += double(whole[i]) * whole[i];
                    if (i > 1 && (whole[i] >= 0) != (whole[i - 1] >= 0)) ++crossings;
                }
                // 50 ms of a 500 Hz tone: approximately 25 cycles, unity RMS gain.
                CHECK(crossings >= 49 && crossings <= 51);
                CHECK(energy / count >= 45000000 && energy / count <= 55000000);
            }
        }
    }
    std::puts("SRC 3 qualities x 6 rates: silence, 500 Hz level/frequency, exact low-quality samples, split continuity and phase PASS");
}
int main() {
    Common::FS::CreateEdenPaths(); Common::Log::Initialize(); Common::Log::Start();
    int status = 0;
    try { CheckResampling(); CheckVoiceFlags(); CheckControllerStyle(); CheckKeyboard(); CheckPad(); CheckAudio(); }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); status = 1; }
    Common::Log::Stop();
    return status;
}
