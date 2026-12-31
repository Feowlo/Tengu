// SPDX-License-Identifier: GPL-3.0-or-later
#include "devices.h"
#include "preferences.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include "audio_core/sink/null_sink.h"
#include "common/logging.h"
#include "native_audio.hpp"
#include "audio_out_init.h"
#include "surround.h"

namespace Eden {
using namespace AudioCore::Sink;
using namespace ps5::native_audio;

namespace {
using Clock = std::chrono::steady_clock;
// One 256-frame block at 48 kHz: how long a silent stream waits per block, as the port would.
constexpr auto kBlockPeriod = std::chrono::microseconds(kAudioOutGrain * 1'000'000ULL / kAudioOutRate);
// A refused open is tried again a few times at once (a port another stream is closing comes
// free within milliseconds), then every retry_interval_ms while the stream plays silently.
constexpr int kOpenAttempts = 4;
constexpr auto kOpenAttemptGap = std::chrono::milliseconds(25);
// Output errors in a row before the port is given up and the stream goes silent.
constexpr int kOutputFailuresToSilence = 3;

// One main port, with the volume set on each of its channels.
int OpenMainPort(bool wide, const int* volumes, int& rc, const char*& step) {
    const int opened = sceAudioOutOpen(0xff, 0, 0, kAudioOutGrain, kAudioOutRate,
                                       wide ? kAudioOut8ChannelS16 : kAudioOutStereoS16);
    if (opened < 0) {
        step = "sceAudioOutOpen";
        rc = opened;
        return -1;
    }
    const int volume = sceAudioOutSetVolume(opened, wide ? 0xff : 3, volumes);
    if (volume < 0) {
        sceAudioOutClose(opened);
        step = "sceAudioOutSetVolume";
        rc = volume;
        return -1;
    }
    AudioPortOpened(AudioPortKind::Main);
    return opened;
}
} // namespace

// Development: EDEN_AUDIO_DUMP=<from>,<seconds> (env.txt) writes what the game plays, 16-bit 48 kHz, into
// logs/audio-<channels>ch.raw, counted from the first block: to compare sounds with, on the PC.
static void DumpSound(const std::int16_t* block, std::size_t frames, std::size_t channels) {
    static std::mutex lock;
    static std::FILE* file = nullptr;
    static std::uint64_t at = 0, from = 0, to = 0;
    static const bool wanted = [] {
        double begin = 0, seconds = 0;
        const char* value = std::getenv("EDEN_AUDIO_DUMP");
        if (!value || std::sscanf(value, "%lf,%lf", &begin, &seconds) != 2 || seconds <= 0) return false;
        from = static_cast<std::uint64_t>(begin * 48000);
        to = from + static_cast<std::uint64_t>((std::min)(seconds, 600.0) * 48000);
        return true;
    }();
    if (!wanted) return;
    const std::scoped_lock guard(lock);
    const std::uint64_t now = at;
    at += frames;
    if (now >= from && now < to) {
        if (!file) {
            file = std::fopen(("/data/Tengu/logs/audio-" + std::to_string(channels) + "ch.raw").c_str(), "wb");
            if (file) std::setvbuf(file, nullptr, _IOFBF, 1u << 20);
        }
        if (file) std::fwrite(block, 2 * channels, frames, file);
    } else if (file) {
        std::fclose(file);
        file = nullptr;
    }
}

/// A thread made with the sink, while there is memory for its stack, that waits for a stream whose own could not start.
class SpareThread {
public:
    using Body = std::function<void(std::stop_token)>;
    SpareThread() : state{std::make_shared<State>()}, thread{[state = state](std::stop_token stop) {
        Common::SetCurrentThreadName("AudioSpare");
        Body body;
        {
            std::unique_lock lock(state->mutex);
            if (!state->wake.wait(lock, stop, [&] { return static_cast<bool>(state->body); })) return;
            body = std::move(state->body);
        }
        body(stop);
    }} {}
    /// The thread, running body: joined and stopped by its new owner.
    std::jthread Take(Body body) {
        {
            std::scoped_lock lock(state->mutex);
            state->body = std::move(body);
        }
        state->wake.notify_all();
        return std::move(thread);
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable_any wake;
        Body body;
    };
    std::shared_ptr<State> state;
    std::jthread thread;
};
static std::shared_ptr<SpareThread> MakeSpareThread() {
    try {
        return std::make_shared<SpareThread>();
    } catch (const std::system_error&) {
        return {};
    }
}

AudioStream::AudioStream(Core::System& system, u32 channels, const std::string& name_, StreamType type,
                         bool surround_, std::shared_ptr<SpareThread>& spare)
    : SinkStream{system, type}, surround{surround_} {
    if (type == StreamType::In || (channels != 1 && channels != 2 && channels != 6))
        throw std::invalid_argument("Unsupported AudioOut stream format");
    name = name_;
    system_channels = channels;
    // The renderer makes its streams before the game's sound exists: such a stream goes wide with
    // its first six-channel block (AppendBuffer), so a stereo game keeps a plain stereo port.
    device_channels = surround && channels == 6 && type != StreamType::Render ? 6 : 2;
    SetRingSize(4);
    // The port opens when the stream first plays, on the stream's own thread.
    auto body = [this](std::stop_token stop) {
        // A block is due every 5.3 ms and takes microseconds to make: it must not wait for a busy thread's turn.
        Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
        alignas(32) std::array<s16, kAudioOutGrain * Surround::kPortChannels> block{};
        alignas(32) std::array<s16, kAudioOutGrain * Surround::kGameChannels + 2> six{};
        auto next_block = Clock::now();
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            if (!wake.wait(lock, stop, [this] { return !IsPaused(); })) break;
            if (handle >= 0 && device_channels == 6 && port_channels == 2 && !wide_refused) {
                ClosePort(false); // the game went from stereo to six channels
                next_try = {};
            }
            if (handle < 0 && Clock::now() >= next_try) {
                const bool wide = device_channels == 6;
                u32 opened_channels = 2;
                int rc = 0;
                const char* step = "";
                in_flight = true;
                lock.unlock();
                const int opened = OpenPort(wide, opened_channels, rc, step);
                lock.lock();
                in_flight = false;
                wake.notify_all();
                if (opened >= 0) {
                    handle = opened;
                    port_channels = opened_channels;
                    wide_refused = wide && opened_channels == 2;
                    if (wide_refused)
                        LOG_WARNING(Audio_Sink, "EDEN_AUDIO_SURROUND_REFUSED {}: {} returned 0x{:08x} for the "
                                    "8-channel port; its six channels are mixed to stereo",
                                    name, step, static_cast<unsigned>(rc));
                    output_failures = 0;
                    port_failures = 0;
                    if (port == Port::Silent) {
                        LOG_INFO(Audio_Sink, "EDEN_AUDIO_RESTORED {}: sound is back after {:.1f} s silent (main ports open: {})",
                                 name, std::chrono::duration<double>(Clock::now() - silent_since).count(),
                                 AudioPortsOpen(AudioPortKind::Main));
                    } else {
                        LOG_INFO(Audio_Sink, "EDEN_AUDIO_PORT_OPEN {} handle=0x{:08x} main_ports={} vibration_ports={} "
                                 "game_channels={} port_channels={} format={} surround={}",
                                 name, static_cast<unsigned>(opened), AudioPortsOpen(AudioPortKind::Main),
                                 AudioPortsOpen(AudioPortKind::Vibration), system_channels, port_channels,
                                 port_channels == 8 ? kAudioOut8ChannelS16 : kAudioOutStereoS16, surround);
                    }
                    port = Port::Live;
                    live = true;
                } else {
                    GoSilent(step, rc);
                }
                if (stop.stop_requested() || IsPaused()) continue;
            }
            if (device_channels == 6) {
                ProcessAudioOutAndRender(six, kAudioOutGrain);
                if (port_channels == 8) Surround::ToPort(six.data(), block.data(), kAudioOutGrain);
                else Surround::ToStereo(six.data(), block.data(), kAudioOutGrain);
            } else {
                ProcessAudioOutAndRender(block, kAudioOutGrain);
            }
            DumpSound(block.data(), kAudioOutGrain, port_channels);
            if (handle >= 0) {
                // AudioOut paces complete 256-frame, 48 kHz blocks.
                in_flight = true;
                lock.unlock();
                const int result = sceAudioOutOutput(handle, block.data());
                lock.lock();
                in_flight = false;
                wake.notify_all();
                next_block = Clock::now();
                if (result >= 0) {
                    output_failures = 0;
                    output_frames += kAudioOutGrain;
                    for (std::size_t frame = 0; frame < kAudioOutGrain; ++frame) {
                        int any = 0;
                        for (std::size_t i = 0; i < port_channels; ++i) any |= block[frame * port_channels + i];
                        nonzero_frames += any != 0;
                    }
                    continue;
                }
                ++port_failures;
                if (++output_failures >= kOutputFailuresToSilence) {
                    ClosePort(false);
                    GoSilent("sceAudioOutOutput", result);
                }
            } else {
                silent_frames += kAudioOutGrain;
            }
            // No port, or a block the port refused: keep the guest's pace as the port would (a late
            // wake-up is made up, but after a pause or a stall at most 4 blocks of it).
            next_block = (std::max)(next_block + kBlockPeriod, Clock::now() - 4 * kBlockPeriod);
            wake.wait_until(lock, stop, next_block, [] { return false; });
        }
    };
    try {
        worker = std::jthread(body);
    } catch (const std::system_error& error) {
        // (src/thread_start.c has tried for 0.2 s by now.)
        if (!spare) throw;
        worker = spare->Take(body);
        spare.reset();
        LOG_WARNING(Audio_Sink, "EDEN_AUDIO_SPARE {}: no new thread ({}); the stream plays on the sink's spare one",
                    name, error.what());
    }
}
AudioStream::~AudioStream() { Finalize(); }
int AudioStream::OpenPort(bool wide, u32& opened_channels, int& rc, const char*& step) {
    // Called on the worker without the lock; in_flight keeps Stop waiting meanwhile.
    if (!AudioOutReady()) {
        step = "sceAudioOutInit";
        rc = 0;
        return -1;
    }
    std::array<int, 8> volumes;
    volumes.fill(AudioVolume(PreferencesFor(session_title.load())));
    for (int attempt = 0; attempt < kOpenAttempts; ++attempt) {
        if (attempt) std::this_thread::sleep_for(kOpenAttemptGap);
        for (const bool eight : {true, false}) {
            if (eight && !wide) continue;
            const int opened = OpenMainPort(eight, volumes.data(), rc, step);
            if (opened < 0) continue;
            opened_channels = eight ? 8 : 2;
            return opened;
        }
    }
    return -1;
}
void AudioStream::ClosePort(bool drain) {
    // With the lock held and no output in flight.
    if (handle < 0) return;
    const int drained = drain ? sceAudioOutOutput(handle, nullptr) : 0;
    const int closed = sceAudioOutClose(handle);
    AudioPortClosed(AudioPortKind::Main);
    LOG_INFO(Audio_Sink, "EDEN_AUDIO_PORT_CLOSED frames={} nonzero={} failed={} drain={} close={}",
             output_frames, nonzero_frames, port_failures != 0, drained, closed);
    handle = -1;
    live = false;
}
void AudioStream::GoSilent(const char* step, int rc) {
    next_try = Clock::now() + std::chrono::milliseconds(retry_interval_ms.load());
    if (port == Port::Silent) return; // logged when the stream went silent
    port = Port::Silent;
    live = false;
    silent_since = Clock::now();
    LOG_ERROR(Audio_Sink,
              "EDEN_AUDIO_SILENT {}: {} returned 0x{:08x} (this process holds {} main and {} vibration "
              "ports); the game plays on without sound, trying the port again every {} ms",
              name, step, static_cast<unsigned>(rc), AudioPortsOpen(AudioPortKind::Main),
              AudioPortsOpen(AudioPortKind::Vibration), retry_interval_ms.load());
}
void AudioStream::Start(bool) {
    std::scoped_lock lock(mutex);
    if (!finalized) { paused = false; wake.notify_all(); }
}
void AudioStream::Stop() {
    SignalPause();
    std::unique_lock lock(mutex);
    wake.wait(lock, [this] { return !in_flight; });
}
void AudioStream::Finalize() {
    worker.request_stop();
    wake.notify_all();
    if (worker.joinable()) worker.join();
    std::scoped_lock lock(mutex);
    SignalPause();
    if (finalized) return;
    finalized = true;
    ClosePort(true);
    if (silent_frames)
        LOG_INFO(Audio_Sink, "EDEN_AUDIO_SILENT_FRAMES {} frames={}", name, silent_frames);
}
void AudioStream::ClearQueue() {
    std::scoped_lock lock(mutex); // the worker may be taking samples out of it
    SinkStream::ClearQueue();
}
void AudioStream::AppendBuffer(SinkBuffer& buffer, std::span<s16> samples) {
    std::scoped_lock lock(mutex); // Publish PCM and its descriptor before the consumer runs.
    if (buffer.frames == 0 || buffer.frames > 0x8000 || buffer.frames_played != 0 ||
        samples.size() != buffer.frames * system_channels)
        throw std::invalid_argument("Invalid PCM buffer dimensions");
    // A closed stream has nothing to play it on; a silent one plays it into nothing.
    if (finalized) return;
    if (surround && system_channels == 6 && device_channels == 2) {
        SinkStream::ClearQueue(); // stereo blocks still waiting: the ring holds one layout
        device_channels = 6;
    }
    SinkStream::AppendBuffer(buffer, samples);
}
AudioSink::AudioSink() {
    spare = MakeSpareThread();
    const Preferences preferences = PreferencesFor(session_title.load());
    auto mode = static_cast<Surround::Mode>(preferences.sound_output);
    // Development: EDEN_SOUND_OUTPUT (env.txt) = auto, stereo or surround.
    if (const char* forced = std::getenv("EDEN_SOUND_OUTPUT"))
        mode = static_cast<Surround::Mode>(KeyIndex(forced, kSoundOutputKeys, int(std::size(kSoundOutputKeys)),
                                                    preferences.sound_output));
    // Try an 8-channel port, and ask it what the console plays on; nothing is played on it.
    Surround::Console console;
    SceAudioOutPortState state{};
    int rc = 0;
    const char* step = "";
    if (mode != Surround::Mode::Stereo && AudioOutReady()) {
        const std::array<int, 8> silent{};
        for (int attempt = 0; attempt < kOpenAttempts && !console.opened; ++attempt) {
            if (attempt) std::this_thread::sleep_for(kOpenAttemptGap);
            const int opened = OpenMainPort(true, silent.data(), rc, step);
            if (opened < 0) continue;
            console.opened = true;
            rc = sceAudioOutGetPortState(opened, &state);
            step = rc < 0 ? "sceAudioOutGetPortState" : "";
            console.known = rc >= 0;
            console.channels = state.channel;
            sceAudioOutClose(opened);
            AudioPortClosed(AudioPortKind::Main);
        }
    }
    surround = Surround::Enabled(mode, console);
    device_channels = system_channels = surround ? 6 : 2;
    LOG_INFO(Audio_Sink, "EDEN_AUDIO_MODE setting={} wide_port={} connected_channels={} output=0x{:x} "
             "refused={} rc=0x{:08x}: games are told {} channels",
             kSoundOutputKeys[static_cast<int>(mode)], console.opened, console.channels, state.output,
             *step ? step : "none", static_cast<unsigned>(rc), system_channels);
}
SinkStream* AudioSink::AcquireSinkStream(Core::System& system, u32 channels,
                                        const std::string& name, StreamType type) {
    // system_channels stays what the game is told: a stereo stream (a movie's) beside the renderer
    // must not turn the answer to stereo, nor a six-channel one to surround.
    // Microphone capture is outside this output adapter.
    SinkStreamPtr stream;
    if (type != StreamType::In) {
        if (!spare) spare = MakeSpareThread(); // (an earlier stream took it)
        try {
            stream = std::make_unique<AudioStream>(system, channels, name, type, surround, spare);
        } catch (const std::system_error& error) {
            // No thread for the stream: it plays into nothing rather than end the game.
            LOG_ERROR(Audio_Sink, "EDEN_AUDIO_SILENT {}: no stream thread ({}); the game plays on without sound",
                      name, error.what());
        }
    }
    if (!stream) {
        stream = std::make_unique<NullSinkStreamImpl>(system, type);
        if (type != StreamType::In) stream->SetSystemChannels(channels);
    }
    stream->SetDeviceVolume(device_volume);
    stream->SetSystemVolume(system_volume);
    auto* result = stream.get();
    streams.push_back(std::move(stream));
    return result;
}
void AudioSink::CloseStream(SinkStream* stream) {
    std::erase_if(streams, [stream](const auto& item) { return item.get() == stream; });
}
void AudioSink::SetDeviceVolume(f32 value) {
    device_volume = std::clamp(value, 0.0f, 1.0f);
    for (auto& stream : streams) stream->SetDeviceVolume(device_volume);
}
void AudioSink::SetSystemVolume(f32 value) {
    system_volume = std::clamp(value, 0.0f, 1.0f);
    for (auto& stream : streams) stream->SetSystemVolume(system_volume);
}
}
