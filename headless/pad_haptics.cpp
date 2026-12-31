// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from ProsperoEden (headless/pad_haptics.cpp, GPL-3.0-or-later).
#include "pad_haptics.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <numbers>
#include "audio_out_init.h"
#include "native_audio.hpp"
#include "ps5_pad.hpp"

namespace Eden {
namespace {
// The pad's vibration audio port: PCM written here reaches the haptic actuators
// rather than the compatible-mode motor emulation.
constexpr int kHapticPortType = 10;
// sceAudioOut format low byte: 1 is S16 stereo, 4 is F32 stereo.
constexpr std::uint32_t kHapticFormatF32Stereo = 4;
constexpr int kOutputFailuresToFallback = 40;
constexpr auto kRetryInterval = std::chrono::seconds(2);
// Each band is a sine plus low-passed decorrelated noise; the envelopes keep level steps from
// clicking, and the headroom below full scale keeps the actuators out of clipping.
constexpr float kEnvelopeRate = 0.02f;
constexpr float kNoiseLowPass = 0.08f;
constexpr float kOutputHeadroom = 26000.0f;
constexpr float kDefaultLargeHz = 55.0f;
constexpr float kDefaultSmallHz = 190.0f;

float SanitizeAmplitude(float amplitude) {
    if (!std::isfinite(amplitude)) return 0.0f;
    return std::clamp(amplitude, 0.0f, 1.0f);
}

float SanitizeHz(float hz, float fallback_hz) {
    if (!std::isfinite(hz) || hz <= 0.0f) return fallback_hz;
    return std::clamp(hz, 20.0f, 1200.0f);
}

float HapticNoise(std::uint32_t& rng) {
    rng = rng * 1664525u + 1013904223u;
    return static_cast<float>((rng >> 9) & 0xffffu) / 32768.0f - 1.0f;
}

// Faithful: the range of the console's own HD rumble frequencies (41 to 1253 Hz; second-generation
// controllers go down to 10 Hz). Full amplitude is full scale; see RenderSpan for both bands.
constexpr float kLowestHz = 10.0f;
constexpr float kHighestHz = 1300.0f;
constexpr float kFullScale = 32700.0f;
constexpr int kRampFrames = 48;  // 1 ms from one amplitude to the next: enough against clicks
constexpr std::int64_t kSecond = 1'000'000'000;
// A timeline further off than this (the thread stood still) starts anew instead of catching up.
constexpr std::int64_t kLostTimeline = kSecond / 10;

// Stronger: the curve of Eden's SDL driver, which lifts weak values.
float Lift(float amplitude, bool linear) {
    amplitude = SanitizeAmplitude(amplitude);
    return (amplitude + std::pow(amplitude, linear ? 0.5f : 0.35f)) * 0.5f;
}

// Stronger: each band follows the side that asks for more of it after the curve (ties go to the
// left), frequency included.
struct Merged {
    float low = 0.0f, low_hz = 0.0f, high = 0.0f, high_hz = 0.0f;
};
Merged Merge(const RumbleValue& left, const RumbleValue& right) {
    const float left_low = Lift(left.low_amplitude, left.linear);
    const float right_low = Lift(right.low_amplitude, right.linear);
    const float left_high = Lift(left.high_amplitude, left.linear);
    const float right_high = Lift(right.high_amplitude, right.linear);
    return {.low = std::max(left_low, right_low),
            .low_hz = right_low > left_low ? right.low_hz : left.low_hz,
            .high = std::max(left_high, right_high),
            .high_hz = right_high > left_high ? right.high_hz : left.high_hz};
}

std::int16_t ToS16(float sample) {
    const float scaled = sample * kOutputHeadroom;
    if (scaled >= 32767.0f) return 32767;
    if (scaled <= -32768.0f) return -32768;
    return static_cast<std::int16_t>(scaled);
}
} // namespace

void RenderHapticBlock(HapticVoice& voice, float large_amplitude, float large_hz,
                       float small_amplitude, float small_hz, std::uint32_t frames,
                       std::int16_t* s16_out, float* f32_out) {
    using ps5::native_audio::kAudioOutRate;
    large_amplitude = SanitizeAmplitude(large_amplitude);
    small_amplitude = SanitizeAmplitude(small_amplitude);
    large_hz = SanitizeHz(large_hz, kDefaultLargeHz);
    small_hz = SanitizeHz(small_hz, kDefaultSmallHz);
    for (std::uint32_t i = 0; i < frames; ++i) {
        voice.envelope_large += (large_amplitude - voice.envelope_large) * kEnvelopeRate;
        voice.envelope_small += (small_amplitude - voice.envelope_small) * kEnvelopeRate;
        const float random_left = HapticNoise(voice.rng);
        const float random_right = HapticNoise(voice.rng);
        voice.noise_left += kNoiseLowPass * (random_left - voice.noise_left);
        voice.noise_right += kNoiseLowPass * (random_right - voice.noise_right);
        voice.phase_large += large_hz / kAudioOutRate;
        voice.phase_small += small_hz / kAudioOutRate;
        if (voice.phase_large >= 1.0) voice.phase_large -= 1.0;
        if (voice.phase_small >= 1.0) voice.phase_small -= 1.0;
        constexpr double kTwoPi = 2.0 * std::numbers::pi;
        const auto large_sine = static_cast<float>(std::sin(kTwoPi * voice.phase_large));
        const auto small_sine = static_cast<float>(std::sin(kTwoPi * voice.phase_small));
        // Both actuators carry both bands; the decorrelated noise keeps textures from
        // reading as one monotone buzz.
        const float left = voice.envelope_large * (0.70f * large_sine + 0.50f * voice.noise_left) +
                           voice.envelope_small * (0.55f * small_sine + 0.45f * voice.noise_right);
        const float right = voice.envelope_large * (0.70f * large_sine + 0.50f * voice.noise_right) +
                            voice.envelope_small * (0.55f * small_sine + 0.45f * voice.noise_left);
        s16_out[2 * i] = ToS16(left);
        s16_out[2 * i + 1] = ToS16(right);
        if (f32_out) {
            f32_out[2 * i] = s16_out[2 * i] / 32768.0f;
            f32_out[2 * i + 1] = s16_out[2 * i + 1] / 32768.0f;
        }
    }
}

std::int64_t RumbleClock() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

RumbleQueue::RumbleQueue() {
    for (std::size_t i = 0; i < kCapacity; ++i) cells_[i].sequence.store(i, std::memory_order_relaxed);
}

bool RumbleQueue::TryPush(const RumbleValue& value) {
    std::size_t tail = tail_.load(std::memory_order_relaxed);
    for (;;) {
        Cell& cell = cells_[tail % kCapacity];
        const auto ahead = static_cast<std::ptrdiff_t>(cell.sequence.load(std::memory_order_acquire) - tail);
        if (ahead < 0) return false;
        if (ahead > 0) {
            tail = tail_.load(std::memory_order_relaxed);
        } else if (tail_.compare_exchange_weak(tail, tail + 1, std::memory_order_relaxed)) {
            cell.value = value;
            cell.sequence.store(tail + 1, std::memory_order_release);
            return true;
        }
    }
}

bool RumbleQueue::Pop(RumbleValue& value) {
    std::size_t head = head_.load(std::memory_order_relaxed);
    for (;;) {
        Cell& cell = cells_[head % kCapacity];
        const auto ahead =
            static_cast<std::ptrdiff_t>(cell.sequence.load(std::memory_order_acquire) - (head + 1));
        if (ahead < 0) return false;
        if (ahead > 0) {
            head = head_.load(std::memory_order_relaxed);
        } else if (head_.compare_exchange_weak(head, head + 1, std::memory_order_relaxed)) {
            value = cell.value;
            cell.sequence.store(head + kCapacity, std::memory_order_release);
            return true;
        }
    }
}

void RumbleQueue::Push(const RumbleValue& value) {
    received.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t last = last_push_ns_.exchange(value.time_ns, std::memory_order_relaxed);
    if (last != INT64_MIN && value.time_ns >= last &&
        value.time_ns - last < shortest_gap_ns.load(std::memory_order_relaxed))
        shortest_gap_ns.store(value.time_ns - last, std::memory_order_relaxed);
    while (!TryPush(value)) {
        RumbleValue oldest;
        if (Pop(oldest))
            (attached.load(std::memory_order_relaxed) ? dropped : unheard).fetch_add(1, std::memory_order_relaxed);
    }
}

MotorLevels RumbleMotors(const RumbleValue& left, const RumbleValue& right, RumbleFeel feel) {
    const auto byte = [](float amplitude) {
        return static_cast<std::uint8_t>(std::lround(SanitizeAmplitude(amplitude) * 255.0f));
    };
    if (feel == RumbleFeel::Stronger) {
        const Merged merged = Merge(left, right);
        return {.large = byte(merged.low), .small = byte(merged.high)};
    }
    return {.large = std::max(byte(left.low_amplitude), byte(right.low_amplitude)),
            .small = std::max(byte(left.high_amplitude), byte(right.high_amplitude))};
}

void RumbleMixer::Band::Set(float amplitude, float new_hz, float default_hz) {
    amplitude = SanitizeAmplitude(amplitude);
    if (amplitude > 0.0f) {
        // From silence the wave starts at its zero, so sides that start together are in step.
        // Otherwise it goes on from where it is, at the new frequency.
        if (envelope == 0.0f && target == 0.0f) phase = 0.0;
        hz = std::isfinite(new_hz) && new_hz > 0.0f ? std::clamp(new_hz, kLowestHz, kHighestHz)
                                                    : default_hz;
    }
    if (amplitude == target) return;
    target = amplitude;
    ramp = kRampFrames;
    step = (target - envelope) / kRampFrames;
}

float RumbleMixer::Band::Next() {
    if (ramp > 0) {
        envelope += step;
        if (--ramp == 0) envelope = target;
    }
    if (envelope <= 0.0f) return 0.0f;
    const auto sine = static_cast<float>(std::sin(2.0 * std::numbers::pi * phase));
    phase += hz / static_cast<double>(ps5::native_audio::kAudioOutRate);
    if (phase >= 1.0) phase -= 1.0;
    return envelope * sine;
}

void RumbleMixer::RenderSpan(std::uint32_t frames, std::int16_t* s16_out, float* f32_out) {
    if (rumble_feel.load(std::memory_order_relaxed) == RumbleFeel::Stronger) {
        const Merged merged = Merge(held_[0], held_[1]);
        RenderHapticBlock(stronger_, merged.low, merged.low_hz, merged.high, merged.high_hz, frames,
                          s16_out, f32_out);
        return;
    }
    const bool single = inbox_.single.load(std::memory_order_relaxed);
    for (std::uint32_t i = 0; i < frames; ++i) {
        float sample[2], level[2];
        for (std::size_t side = 0; side < 2; ++side) {
            auto& [low, high] = bands_[side];
            sample[side] = low.Next() + high.Next();
            level[side] = low.envelope + high.envelope;
        }
        if (single) {
            sample[0] = sample[1] = sample[0] + sample[1];
            level[0] = level[1] = level[0] + level[1];
        }
        for (std::size_t side = 0; side < 2; ++side) {
            // One band at full amplitude is full scale. Two that together ask for more are lowered
            // together, by their level and not by the wave: nothing is cut off.
            const float out = sample[side] / std::max(1.0f, level[side]);
            const auto s16 =
                static_cast<std::int16_t>(std::lround(std::clamp(out, -1.0f, 1.0f) * kFullScale));
            s16_out[2 * i + side] = s16;
            if (f32_out) f32_out[2 * i + side] = s16 / 32768.0f;
        }
    }
}

// The side whose next value was sent first, -1 when neither has one.
int RumbleMixer::NextSide() {
    int first = -1;
    for (int side = 0; side < 2; ++side) {
        if (!next_[side]) {
            RumbleValue value;
            if (!inbox_.sides[side].Pop(value)) continue;
            next_[side] = value;
        }
        if (first < 0 || next_[side]->time_ns < next_[first]->time_ns) first = side;
    }
    return first;
}

void RumbleMixer::Apply(std::size_t side, std::int64_t delay_ns) {
    const RumbleValue value = *next_[side];
    next_[side].reset();
    held_[side] = value;
    bands_[side][0].Set(value.low_amplitude, value.low_hz, 160.0f);
    bands_[side][1].Set(value.high_amplitude, value.high_hz, 320.0f);
    auto& queue = inbox_.sides[side];
    if (value.time_ns >= started_ns_ && delay_ns > queue.longest_delay_ns.load(std::memory_order_relaxed))
        queue.longest_delay_ns.store(delay_ns, std::memory_order_relaxed);
}

void RumbleMixer::Render(std::int64_t now_ns, std::uint32_t frames, std::int16_t* s16_out, float* f32_out) {
    constexpr std::int64_t rate = ps5::native_audio::kAudioOutRate;
    const std::int64_t block = frames * kSecond / rate;
    const std::int64_t wanted = now_ns - kMarginNs - block;
    if (!running_ || std::abs(wanted - cursor_ns_) > kLostTimeline) {
        running_ = true;
        cursor_ns_ = wanted;
    }
    // The span of send times this block plays: a block's length, a little more or less while the
    // timeline is brought back to its place behind the clock (a late thread, clocks that drift),
    // and never past now, where values may still come.
    const std::int64_t corrected = block + std::clamp((wanted - cursor_ns_) / 8, -block / 4, block);
    const std::int64_t span = std::clamp<std::int64_t>(now_ns - cursor_ns_, 1, corrected);
    const std::int64_t end = cursor_ns_ + span;
    std::uint32_t frame = 0;
    std::array<std::int64_t, 2> changed_at{-1, -1};
    for (;;) {
        const int side = NextSide();
        const bool due = side >= 0 && next_[side]->time_ns < end;
        std::uint32_t at = frames;
        if (due) {
            const std::int64_t offset = std::max<std::int64_t>(0, next_[side]->time_ns - cursor_ns_);
            at = std::clamp(static_cast<std::uint32_t>(offset * frames / span), frame, frames - 1);
        }
        RenderSpan(at - frame, s16_out + 2 * frame, f32_out ? f32_out + 2 * frame : nullptr);
        frame = at;
        if (!due) break;
        // A value that another follows within its frame was never heard.
        auto& queue = inbox_.sides[side];
        (changed_at[side] == at ? queue.replaced : queue.played).fetch_add(1, std::memory_order_relaxed);
        changed_at[side] = at;
        Apply(side, now_ns - next_[side]->time_ns + at * kSecond / rate);
    }
    cursor_ns_ = end;
    AddExtra(frames, s16_out, f32_out);
}

// The app's pattern goes into the room the game leaves: the game's samples are never lowered nor
// cut, and where they need the whole range the pattern gives way.
void RumbleMixer::AddExtra(std::uint32_t frames, std::int16_t* s16_out, float* f32_out) {
    if (!extra_) {
        if (!inbox_.extra.load(std::memory_order_relaxed)) return;
        extra_ = inbox_.extra.exchange(nullptr, std::memory_order_acquire);
        extra_gain_ = std::clamp(inbox_.extra_gain.load(std::memory_order_relaxed), 0.0f, 1.0f);
        extra_at_ = 0;
        game_level_ = {};
    }
    constexpr float kFall = 0.999f;  // to a third in about 20 ms: the pattern does not follow the wave
    for (std::uint32_t i = 0; i < frames && extra_at_ < extra_->frames; ++i, ++extra_at_) {
        for (std::size_t side = 0; side < 2; ++side) {
            std::int16_t& out = s16_out[2 * i + side];
            const float game = std::abs(static_cast<float>(out));
            float& level = game_level_[side];
            level = std::max(game, level * kFall);
            const float room = std::max(0.0f, kFullScale - level);
            // Whole while the game is below half of the range, then eased off as the room goes.
            const float added = extra_->pcm[2 * extra_at_ + side] * extra_gain_ * std::min(1.0f, 2.0f * room / kFullScale);
            out = static_cast<std::int16_t>(out + std::lround(std::clamp(added, -room, room)));
            if (f32_out) f32_out[2 * i + side] = out / 32768.0f;
        }
    }
    if (extra_at_ >= extra_->frames) extra_ = nullptr;
}

MotorLevels RumbleMixer::TakeMotors() {
    MotorLevels most;
    for (int side; (side = NextSide()) >= 0;) {
        inbox_.sides[side].played.fetch_add(1, std::memory_order_relaxed);
        Apply(side, RumbleClock() - next_[side]->time_ns);
        const MotorLevels asked =
            RumbleMotors(held_[side], held_[side], rumble_feel.load(std::memory_order_relaxed));
        most = {.large = std::max(most.large, asked.large), .small = std::max(most.small, asked.small)};
    }
    const MotorLevels held = HeldMotors();
    most = {.large = std::max(most.large, held.large), .small = std::max(most.small, held.small)};
    const bool idle = most == MotorLevels{};
    if (inbox_.extra.load(std::memory_order_relaxed)) {
        const RumbleExtra* what = inbox_.extra.exchange(nullptr, std::memory_order_acquire);
        if (idle) {
            pulse_ = static_cast<std::uint8_t>(what->motor * std::clamp(inbox_.extra_gain.load(std::memory_order_relaxed), 0.0f, 1.0f));
            pulse_end_ns_ = RumbleClock() + what->motor_ns;
        }
    }
    // The game's come first: its first value ends the pulse.
    if (!idle || RumbleClock() >= pulse_end_ns_) pulse_end_ns_ = 0;
    if (pulse_end_ns_ != 0) most.small = pulse_;
    return most;
}

MotorLevels RumbleMixer::HeldMotors() const {
    return RumbleMotors(held_[0], held_[1], rumble_feel.load(std::memory_order_relaxed));
}

void RumbleMixer::Restart() {
    running_ = false;
    extra_ = nullptr;
}

void RumbleMixer::Silence() {
    held_ = {};
    bands_ = {};
    stronger_ = {};
    running_ = false;
    extra_ = nullptr;
    inbox_.extra.store(nullptr, std::memory_order_relaxed);
    pulse_end_ns_ = 0;
    started_ns_ = RumbleClock();
}

HapticStream::HapticStream(RumbleInbox& inbox) : inbox_{&inbox}, source_{game_.emplace(inbox)} {
    for (auto& side : inbox.sides) side.attached.store(true, std::memory_order_relaxed);
}

HapticStream::HapticStream(HapticSource& source) : source_{source} {}

HapticStream::~HapticStream() {
    Stop();
    if (!inbox_) return;
    for (auto& side : inbox_->sides) side.attached.store(false, std::memory_order_relaxed);
}

HapticStream::Stats HapticStream::GetStats() const {
    std::scoped_lock lock(mutex_);
    Stats stats = stats_;
    stats.active = active_.load(std::memory_order_acquire);
    return stats;
}

int HapticStream::SelectCompatibleLocked() {
    if (compatible_selected_) return 0;
    const int result = scePadSetVibrationMode(pad_handle_, ps5::pad::kVibrationModeCompatible);
    compatible_selected_ = result == 0;
    stats_.vibration_mode = compatible_selected_ ? ps5::pad::kVibrationModeCompatible : -1;
    return result;
}

bool HapticStream::Ensure(int user_id, int pad_handle) {
    if (active_.load(std::memory_order_acquire)) return true;
    // Reap a worker that fell back by itself; no lock is held while joining it.
    if (worker_.joinable()) worker_.join();
    std::scoped_lock lock(mutex_);
    user_id_ = user_id;
    pad_handle_ = pad_handle;
    if (thread_start_failed_) {
        SelectCompatibleLocked();
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (attempted_ && now - last_attempt_ < kRetryInterval) {
        SelectCompatibleLocked();
        return false;
    }
    attempted_ = true;
    last_attempt_ = now;
    using ps5::native_audio::kAudioOutGrain, ps5::native_audio::kAudioOutRate,
        ps5::native_audio::kAudioOutStereoS16;
    if (!AudioOutReady()) {
        SelectCompatibleLocked();
        return false;
    }
    int port = sceAudioOutOpen(user_id, kHapticPortType, 0, kAudioOutGrain, kAudioOutRate,
                               kAudioOutStereoS16);
    bool float_format = false;
    if (port < 0) {
        port = sceAudioOutOpen(user_id, kHapticPortType, 0, kAudioOutGrain, kAudioOutRate,
                               kHapticFormatF32Stereo);
        float_format = port >= 0;
    }
    if (port < 0) {
        SelectCompatibleLocked();
        return false;
    }
    AudioPortOpened(AudioPortKind::Vibration);
    if (scePadSetVibrationMode(pad_handle, ps5::pad::kVibrationModeAdvanced) != 0) {
        sceAudioOutClose(port);
        AudioPortClosed(AudioPortKind::Vibration);
        SelectCompatibleLocked();
        return false;
    }
    port_.store(port, std::memory_order_release);
    float_format_.store(float_format, std::memory_order_release);
    compatible_selected_ = false;
    stats_.port = port;
    stats_.float_format = float_format;
    stats_.vibration_mode = ps5::pad::kVibrationModeAdvanced;
    source_.Restart();
    motors_ = {};  // still, until the compatible mode is selected again
    // Publish the routing state under the lock; the worker reads it there.
    active_.store(true, std::memory_order_release);
    try {
        worker_ = std::jthread([this](std::stop_token stop) { Worker(stop); });
    } catch (...) {
        active_.store(false, std::memory_order_release);
        port_.store(-1, std::memory_order_release);
        sceAudioOutClose(port);
        AudioPortClosed(AudioPortKind::Vibration);
        stats_.port = -1;
        thread_start_failed_ = true;
        ++stats_.fallbacks;
        SelectCompatibleLocked();
        return false;
    }
    return true;
}

void HapticStream::RetryTick() {
    if (active_.load(std::memory_order_acquire)) return;
    int user_id, pad_handle;
    {
        std::scoped_lock lock(mutex_);
        user_id = user_id_;
        pad_handle = pad_handle_;
    }
    if (pad_handle < 0) return;
    (void)Ensure(user_id, pad_handle);
}

int HapticStream::PollMotors() {
    if (active_.load(std::memory_order_acquire)) return 0;
    std::scoped_lock lock(mutex_);
    if (pad_handle_ < 0) return 0; // stopped: nowhere to route to
    const MotorLevels levels = source_.TakeMotors();
    if (levels == motors_) return 0;
    const int mode = SelectCompatibleLocked();
    if (mode != 0) return mode;
    const ps5::pad::Vibration vibration{.large_motor = levels.large, .small_motor = levels.small};
    const int result = scePadSetVibration(pad_handle_, &vibration);
    if (result >= 0) motors_ = levels;  // else again at the next poll: a stop must arrive
    return result;
}

void HapticStream::Stop() {
    worker_.request_stop();
    if (worker_.joinable()) worker_.join();
    std::scoped_lock lock(mutex_);
    active_.store(false, std::memory_order_release);
    const int port = port_.exchange(-1, std::memory_order_acq_rel);
    if (port >= 0) {
        sceAudioOutOutput(port, nullptr);
        sceAudioOutClose(port);
        AudioPortClosed(AudioPortKind::Vibration);
        stats_.port = -1;
    }
    if (pad_handle_ >= 0) {
        (void)scePadSetVibrationMode(pad_handle_, ps5::pad::kVibrationModeCompatible);
        const ps5::pad::Vibration stop{};
        (void)scePadSetVibration(pad_handle_, &stop);
        stats_.vibration_mode = ps5::pad::kVibrationModeCompatible;
    }
    user_id_ = -1;
    pad_handle_ = -1;
    compatible_selected_ = false;
    attempted_ = false;  // opened again (the menu's rumble turned back on), it tries at once
    source_.Silence();
    motors_ = {};
}

void HapticStream::Worker(std::stop_token stop) {
    if (const auto begins = haptic_thread_begins.load()) begins();
    using ps5::native_audio::kAudioOutGrain;
    alignas(16) std::int16_t pcm_s16[kAudioOutGrain * 2];
    alignas(16) float pcm_f32[kAudioOutGrain * 2];
    int failures = 0;
    const int port = port_.load(std::memory_order_acquire);
    const bool float_format = float_format_.load(std::memory_order_acquire);
    while (!stop.stop_requested()) {
        source_.Render(RumbleClock(), kAudioOutGrain, pcm_s16, float_format ? pcm_f32 : nullptr);
        const void* samples = float_format ? static_cast<const void*>(pcm_f32)
                                           : static_cast<const void*>(pcm_s16);
        if (sceAudioOutOutput(port, samples) < 0) {
            std::scoped_lock lock(mutex_);
            ++stats_.output_errors;
            if (++failures >= kOutputFailuresToFallback) {
                FallbackFromWorker();
                return;
            }
        } else {
            failures = 0;
            std::scoped_lock lock(mutex_);
            ++stats_.outputs;
        }
        if (failures > 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void HapticStream::FallbackFromWorker() {
    // Called with mutex_ held, from the worker only.
    const int failed_port = port_.exchange(-1, std::memory_order_acq_rel);
    int mode_result = -1;
    if (pad_handle_ >= 0) {
        mode_result = scePadSetVibrationMode(pad_handle_, ps5::pad::kVibrationModeCompatible);
        compatible_selected_ = mode_result == 0;
        if (compatible_selected_) {
            const MotorLevels held = source_.HeldMotors();
            const ps5::pad::Vibration levels{.large_motor = held.large, .small_motor = held.small};
            if (scePadSetVibration(pad_handle_, &levels) >= 0) motors_ = held;
        }
    }
    stats_.vibration_mode =
        compatible_selected_ ? ps5::pad::kVibrationModeCompatible : -1;
    stats_.port = -1;
    ++stats_.fallbacks;
    active_.store(false, std::memory_order_release);
    if (failed_port >= 0) {
        sceAudioOutClose(failed_port);
        AudioPortClosed(AudioPortKind::Vibration);
    }
}
} // namespace Eden
