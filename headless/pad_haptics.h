// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from ProsperoEden (headless/pad_haptics.h, GPL-3.0-or-later).
#pragma once
// DualSense HD rumble through audio haptics: one HapticStream per pad.
//
// This module depends only on the C++ standard library and the native ABI contracts
// (third_party/); in particular it never logs, so it also compiles into a standalone
// host harness. The caller (headless/pad.cpp) reports route changes from Stats.
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace Eden {
// How a game's rumble is played (Settings > Controls > Vibration feel), set when a game starts.
// Faithful: each side of the guest's controller on its own actuator, both bands at the amplitudes
// and frequencies the game sent, nothing added. Stronger: the stronger side on both actuators, weak
// values lifted, with some noise.
enum class RumbleFeel : int { Faithful = 0, Stronger = 1 };
inline std::atomic<RumbleFeel> rumble_feel{RumbleFeel::Faithful};

// The clock of RumbleValue::time_ns (steady, in nanoseconds).
std::int64_t RumbleClock();

// One vibration value a game sent to one side of its controller, and when.
struct RumbleValue {
    std::int64_t time_ns = 0;
    float low_amplitude = 0.0f;
    float low_hz = 160.0f;
    float high_amplitude = 0.0f;
    float high_hz = 320.0f;
    bool linear = false;  // which curve Stronger lifts it by (VibrationAmplificationType)
};

// The values of one side on their way to whoever plays them. Lock-free, any number of threads on
// either end (a bounded ring with a sequence number per cell). A side has a ring of its own, so when
// nobody takes values out and the ring is full, giving up the oldest never loses the newest: a
// rumble the game stopped cannot stay on.
class RumbleQueue {
public:
    static constexpr std::size_t kCapacity = 256;  // 1.3 s of a value every 5 ms
    RumbleQueue();
    void Push(const RumbleValue& value);
    bool Pop(RumbleValue& value);

    std::atomic<bool> attached{false};  // a controller plays this queue
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> played{0};
    std::atomic<std::uint64_t> replaced{0};  // by one sent at the same moment (same audio frame)
    std::atomic<std::uint64_t> dropped{0};   // the ring was full
    std::atomic<std::uint64_t> unheard{0};   // the ring was full, with no controller to play it
    std::atomic<std::int64_t> shortest_gap_ns{INT64_MAX};
    std::atomic<std::int64_t> longest_delay_ns{0};  // from the send to its place in the PCM

private:
    bool TryPush(const RumbleValue& value);
    struct Cell {
        std::atomic<std::size_t> sequence;
        RumbleValue value;
    };
    std::array<Cell, kCapacity> cells_;
    std::atomic<std::size_t> head_{0}, tail_{0};
    std::atomic<std::int64_t> last_push_ns_{INT64_MIN};
};

// A short pattern of the app's own over a game's rumble (an achievement earned). What it points to
// stays for the whole run, and starts and ends at zero.
struct RumbleExtra {
    const std::int16_t* pcm = nullptr;  // stereo frames at 48 kHz, left actuator, right actuator
    std::uint32_t frames = 0;
    // Without PCM: one pulse of the small motor, and only while the game leaves both still.
    std::uint8_t motor = 0;
    std::int64_t motor_ns = 0;
};

// A player's rumble, left and right. It outlives the player's controllers.
struct RumbleInbox {
    std::array<RumbleQueue, 2> sides;
    // Plays `what` once, over what the game plays now. From any one thread; without a controller to
    // play it, nothing. One asked for while another plays starts anew once that is over.
    void Add(const RumbleExtra& what, float gain) {
        if (!sides[0].attached.load(std::memory_order_relaxed)) return;
        extra_gain.store(gain, std::memory_order_relaxed);
        extra.store(&what, std::memory_order_release);
    }
    std::atomic<const RumbleExtra*> extra{nullptr};
    std::atomic<float> extra_gain{1.0f};
    // The guest's controller is a single small controller: it has one actuator, and the DualSense stands in
    // for the whole of it, so both of the DualSense's play what it gets.
    std::atomic<bool> single{false};
};

// The motor bytes for the values both sides hold: the low band on the large (left) motor, the high
// band on the small one, each from the side that asks for more. The motors have no frequency.
struct MotorLevels {
    std::uint8_t large = 0;
    std::uint8_t small = 0;
    bool operator==(const MotorLevels&) const = default;
};
MotorLevels RumbleMotors(const RumbleValue& left, const RumbleValue& right, RumbleFeel feel);

// Stronger: threaded through every block; rendering stays continuous across block boundaries.
struct HapticVoice {
    double phase_large = 0.0;
    double phase_small = 0.0;
    float envelope_large = 0.0f;
    float envelope_small = 0.0f;
    float noise_left = 0.0f;
    float noise_right = 0.0f;
    std::uint32_t rng = 0x9e3779b9u;
};

// Stronger: renders `frames` stereo frames at 48 kHz into `s16_out`; `f32_out` (nullable) gets
// S16/32768. Amplitudes clamp to 0..1 (non-finite to 0) and frequencies to 20..1200 Hz
// (bad values to 55/190 Hz): a zero frequency would freeze an oscillator into a DC
// offset on a voice coil.
void RenderHapticBlock(HapticVoice& voice, float large_amplitude, float large_hz,
                       float small_amplitude, float small_hz, std::uint32_t frames,
                       std::int16_t* s16_out, float* f32_out);

// What a HapticStream plays: a game's rumble (RumbleMixer) or the menu's (MenuRumble,
// eglantineps5/pe/platform/menu_rumble.hpp). Used by one thread at a time.
class HapticSource {
public:
    virtual ~HapticSource() = default;
    // Writes a block of `frames` stereo frames at 48 kHz (left actuator, right actuator); `f32_out`
    // (nullable) gets S16/32768.
    virtual void Render(std::int64_t now_ns, std::uint32_t frames, std::int16_t* s16_out, float* f32_out) = 0;
    // The motors while there is no PCM route: what to set them to now, and what is held after that.
    virtual MotorLevels TakeMotors() = 0;
    virtual MotorLevels HeldMotors() const = 0;
    // The port opened: the next Render starts a timeline of its own.
    virtual void Restart() = 0;
    virtual void Silence() = 0;
};

// Turns the values of an inbox into the pad's PCM (or motor bytes). Used by one thread at a time.
class RumbleMixer final : public HapticSource {
public:
    // Behind the block being written, so that a value sent just as it is written is still in time.
    static constexpr std::int64_t kMarginNs = 500'000;

    explicit RumbleMixer(RumbleInbox& inbox) : inbox_{inbox} {}
    // Writes a block of `frames` stereo frames at 48 kHz. Every value starts at the frame its time
    // says, a block and kMarginNs after it was sent: that delay is the shortest that keeps the
    // spacing of values that arrive while the block before is played. A side holds its value until
    // the next one, as on the console, where a game ends a rumble by sending zero.
    void Render(std::int64_t now_ns, std::uint32_t frames, std::int16_t* s16_out, float* f32_out) override;
    // The motors: the most that was asked for since the last call, so that a pulse shorter than a
    // poll is felt; the next call gives what is held.
    MotorLevels TakeMotors() override;
    MotorLevels HeldMotors() const override;
    // The next Render starts its timeline at its own time (the port opened).
    void Restart() override;
    void Silence() override;

private:
    struct Band {
        double phase = 0.0;
        float envelope = 0.0f, target = 0.0f, step = 0.0f;
        float hz = 160.0f;
        int ramp = 0;  // frames left until the envelope is at its target
        void Set(float amplitude, float new_hz, float default_hz);
        float Next();
    };
    int NextSide();
    void Apply(std::size_t side, std::int64_t delay_ns);
    void RenderSpan(std::uint32_t frames, std::int16_t* s16_out, float* f32_out);
    void AddExtra(std::uint32_t frames, std::int16_t* s16_out, float* f32_out);

    RumbleInbox& inbox_;
    const RumbleExtra* extra_ = nullptr;  // being played
    std::uint32_t extra_at_ = 0;          // its next frame
    float extra_gain_ = 1.0f;
    std::array<float, 2> game_level_{};   // the game's, per actuator: up at once, down slowly
    std::int64_t pulse_end_ns_ = 0;       // the motors' stand-in for it
    std::uint8_t pulse_ = 0;
    std::array<std::optional<RumbleValue>, 2> next_;  // taken out of the queue, not yet due
    std::array<RumbleValue, 2> held_{};
    std::array<std::array<Band, 2>, 2> bands_{};  // [side][low, high]
    HapticVoice stronger_;
    std::int64_t cursor_ns_ = 0;  // the send time that the next block's first frame plays
    // Values from before (sent while no controller was there) do not count as delayed.
    std::int64_t started_ns_ = RumbleClock();
    bool running_ = false;
};

// Called first on each thread that feeds a vibration port (pad.cpp: its priority), when set.
inline std::atomic<void (*)()> haptic_thread_begins{nullptr};

class HapticStream final {
public:
    explicit HapticStream(RumbleInbox& inbox);
    explicit HapticStream(HapticSource& source);
    ~HapticStream();
    HapticStream(const HapticStream&) = delete;
    HapticStream& operator=(const HapticStream&) = delete;

    struct Stats {
        bool active = false;
        int port = -1;            // open vibration audio port, -1 when none
        bool float_format = false;
        int vibration_mode = -1;  // 1 advanced, 2 compatible, -1 neither selected yet
        std::uint64_t outputs = 0;
        std::uint64_t output_errors = 0;
        std::uint64_t fallbacks = 0;  // worker/thread failures that fell back to motors
    };
    Stats GetStats() const;

    // Brings up the PCM route, else the motor path. Returns true while PCM is active.
    // Only the pad poll thread may call Ensure/RetryTick/PollMotors/Stop; the worker only
    // signals through atomics and the routing mutex.
    bool Ensure(int user_id, int pad_handle);
    // Retries a failed bring-up after a successful pad poll, at most every 2 s.
    void RetryTick();
    // At every pad poll: while the PCM route is down, plays the rumble on the motors. Returns the
    // pad's error, 0 otherwise.
    int PollMotors();
    // Closes the port and leaves the pad on the compatible path with still motors, as whoever
    // opens the pad next expects it (a game after the launcher, the launcher after a game).
    // Idempotent.
    void Stop();
    bool Active() const { return active_.load(std::memory_order_acquire); }

private:
    void Worker(std::stop_token stop);
    void FallbackFromWorker();
    // Compatible mode, selected once until the next advanced bring-up. Call with mutex_
    // held.
    int SelectCompatibleLocked();

    mutable std::mutex mutex_;
    RumbleInbox* inbox_ = nullptr;        // a game's; the menu's rumble has none
    std::optional<RumbleMixer> game_;     // what plays inbox_
    // The worker's while active_, the pad poll thread's otherwise (active_ hands them over).
    HapticSource& source_;
    MotorLevels motors_;  // what the motors were last set to
    std::atomic<bool> active_{false};
    std::atomic<int> port_{-1};
    std::atomic<bool> float_format_{false};
    int user_id_ = -1;  // guarded by mutex_
    int pad_handle_ = -1;
    bool compatible_selected_ = false;
    bool thread_start_failed_ = false;
    bool attempted_ = false;
    std::chrono::steady_clock::time_point last_attempt_{};
    std::jthread worker_;
    Stats stats_;
};
} // namespace Eden
