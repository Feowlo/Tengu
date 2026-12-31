// SPDX-License-Identifier: GPL-3.0-or-later
// A game's sound from what it hands over to the port, on the PC: each channel arrives at its own place and once, sound
// that runs out fades, a session that is stopped, flushed or fed too much goes on, and the effects do what they are asked.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/audio_core.h"
#include "audio_core/audio_manager.h"
#include "audio_core/adsp/adsp.h"
#include "audio_core/common/feature_support.h"
#include "audio_core/out/audio_out_system.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_list_header.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/command/commands.h"
#include "audio_core/renderer/command/data_source/decode.h"
#include "audio_core/renderer/effect/compressor.h"
#include "audio_core/renderer/effect/light_limiter.h"
#include "audio_core/renderer/effect/reverb.h"
#include "audio_core/sink/sink.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/audio/sysmix_gain.h"
#include "core/memory.h"
#include "surround.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "sound_check.cpp:%d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {
// Stands for an object of the emulator that the sound's code holds a reference to and asks nothing of.
template <typename T>
T& Stand() {
    alignas(T) static std::byte bytes[sizeof(T)]{};
    return *reinterpret_cast<T*>(bytes);
}
s64 now_ns = 0;
std::shared_ptr<Core::Timing::EventType> tick;
AudioCore::Sink::Sink* host_sink = nullptr;
} // namespace

// What core.cpp, core_timing.cpp and others answer in the emulator.
namespace Core {
bool System::IsPaused() const { return false; }
bool System::IsShuttingDown() const { return false; }
Timing::CoreTiming& System::CoreTiming() { return Stand<Timing::CoreTiming>(); }
Kernel::KernelCore& System::Kernel() { return Stand<Kernel::KernelCore>(); }
AudioCore::AudioCore& System::AudioCore() { return Stand<AudioCore::AudioCore>(); }
namespace Timing {
std::chrono::nanoseconds CoreTiming::GetGlobalTimeNs() const noexcept { return std::chrono::nanoseconds{now_ns}; }
void CoreTiming::ScheduleLoopingEvent(std::chrono::nanoseconds, std::chrono::nanoseconds,
                                      const std::shared_ptr<EventType>& event, bool) { tick = event; }
void CoreTiming::UnscheduleEvent(const std::shared_ptr<EventType>&, UnscheduleEventType) { tick.reset(); }
std::shared_ptr<EventType> CreateEvent(std::string name, TimedCallback&& callback) {
    return std::make_shared<EventType>(std::move(callback), std::move(name));
}
} // namespace Timing
namespace Memory {
u8* Memory::GetSpan(const VAddr address, std::size_t) { return reinterpret_cast<u8*>(address); }
bool Memory::ReadBlockUnsafe(Common::ProcessAddress, void*, std::size_t) { std::abort(); }
bool Memory::WriteBlockUnsafe(Common::ProcessAddress, const void*, std::size_t) { std::abort(); }
} // namespace Memory
} // namespace Core
namespace Kernel {
Result KEvent::Signal(KernelCore&) { return ResultSuccess; }
void KAutoObject::UnregisterWithKernel(KernelCore&, KAutoObject*) {}
} // namespace Kernel
namespace AudioCore {
Sink::Sink& AudioCore::GetOutputSink() { return *host_sink; }
Sink::Sink& AudioCore::GetInputSink() { return *host_sink; }
AudioManager& AudioCore::GetAudioManager() { return Stand<AudioManager>(); }
void AudioManager::SetEvent(Event::Type, bool) {}
Sink::SinkStream* ADSP::AudioRenderer::CommandListProcessor::GetOutputSinkStream() const { return stream; }
} // namespace AudioCore
namespace Settings { float Volume() { return 1.0f; } }

namespace {
using namespace AudioCore;
using namespace AudioCore::Renderer;
using Processor = ::AudioCore::ADSP::AudioRenderer::CommandListProcessor;
constexpr u32 Frames = TargetSampleCount;

struct TestStream : Sink::SinkStream {
    TestStream(Sink::StreamType kind, u32 system, u32 device) : SinkStream{Stand<Core::System>(), kind} {
        system_channels = system;
        device_channels = device;
        SetRingSize(4);
    }
    void Start(bool) override { paused = false; }
    void Stop() override { SignalPause(); }
    std::vector<s16> Play(std::size_t frames) {
        std::vector<s16> out(frames * GetDeviceChannels() + 2);
        ProcessAudioOutAndRender(std::span{out}.first(out.size() - 2), frames);
        now_ns += static_cast<s64>(frames) * 1'000'000'000 / 48000;
        return out;
    }
};
struct TestSink : Sink::Sink {
    explicit TestSink(u32 channels) { device_channels = system_channels = channels; }
    void CloseStream(::AudioCore::Sink::SinkStream*) override { stream.reset(); }
    void CloseStreams() override { stream.reset(); }
    ::AudioCore::Sink::SinkStream* AcquireSinkStream(Core::System&, u32 channels, const std::string&,
                                                     ::AudioCore::Sink::StreamType kind) override {
        stream = std::make_unique<TestStream>(kind, channels, device_channels);
        return stream.get();
    }
    f32 GetDeviceVolume() const override { return 1.0f; }
    void SetDeviceVolume(f32) override {}
    void SetSystemVolume(f32) override {}
    std::unique_ptr<TestStream> stream;
};

// Mix buffers of one frame of the renderer: buffer b holds (b + 1) * 1000 + sample.
struct Mix {
    explicit Mix(u32 buffers) : samples(buffers * Frames) {
        for (u32 i = 0; i < samples.size(); ++i) samples[i] = static_cast<s32>((i / Frames + 1) * 1000 + i % Frames);
        processor.mix_buffers = samples;
        processor.sample_count = Frames;
        processor.target_sample_rate = 48000;
        processor.buffer_count = buffers;
    }
    s32* operator[](u32 buffer) { return samples.data() + buffer * Frames; }
    std::vector<s32> samples;
    Processor processor;
};

void SendToSink(Mix& mix, TestStream& stream, u32 channels) {
    mix.processor.stream = &stream;
    DeviceSinkCommand sink{};
    sink.input_count = channels;
    sink.sample_buffer = mix.samples;
    for (u32 i = 0; i < channels; ++i) sink.inputs[i] = static_cast<s16>(i);
    sink.Process(mix.processor);
}

// The renderer's channels at the port: 1, 2 and 6 of them, on a stereo and on an 8-channel port.
void CheckChannels() {
    for (const u32 channels : {1u, 2u}) {
        for (const u32 device : {2u, 6u}) {
            Mix mix{6};
            const auto held = std::make_unique<TestStream>(Sink::StreamType::Render, 6, device);
            auto& stream = *held;
            SendToSink(mix, stream, channels);
            const auto out = stream.Play(Frames);
            for (u32 f = 0; f < Frames; ++f)
                for (u32 c = 0; c < device; ++c)
                    CHECK(out[f * device + c] == (c < 2 ? s32((channels == 1 ? 1 : c + 1) * 1000 + f) : 0));
        }
    }
    {
        Mix mix{6};
        const auto held = std::make_unique<TestStream>(Sink::StreamType::Render, 6, 6);
        auto& stream = *held;
        SendToSink(mix, stream, 6);
        const auto six = stream.Play(Frames);
        std::vector<s16> port(Frames * 8, 77);
        Eden::Surround::ToPort(six.data(), port.data(), Frames);
        for (u32 f = 0; f < Frames; ++f)
            for (u32 c = 0; c < 8; ++c) CHECK(port[f * 8 + c] == (c < 6 ? s32((c + 1) * 1000 + f) : 0));
    }
    // A game that asks the renderer for the downmix gets its own weights, and the stream adds nothing to them.
    {
        Mix mix{6};
        DownMix6chTo2chCommand down{};
        for (u32 i = 0; i < 6; ++i) down.inputs[i] = down.outputs[i] = static_cast<s16>(i);
        down.down_mix_coeff = {0.5f, 0.25f, 0.125f, 0.0625f};
        down.Process(mix.processor);
        const auto held = std::make_unique<TestStream>(Sink::StreamType::Render, 2, 2);
        auto& stream = *held;
        SendToSink(mix, stream, 6);
        const auto out = stream.Play(Frames);
        for (u32 f = 0; f < Frames; ++f)
            for (u32 c = 0; c < 2; ++c) {
                const f32 want = 0.5f * ((c + 1) * 1000 + f) + 0.25f * (3000 + f) + 0.125f * (4000 + f) + 0.0625f * ((c + 5) * 1000 + f);
                CHECK(std::abs(out[f * 2 + c] - want) <= 2);
            }
    }
    // Counts no stream can have are left out, and a stream that does not play is not filled up.
    Mix mix{6};
    const auto held = std::make_unique<TestStream>(Sink::StreamType::Render, 2, 2);
    auto& stream = *held;
    SendToSink(mix, stream, 0);
    CHECK(stream.GetQueueSize() == 0);
    for (int i = 0; i < 400; ++i) SendToSink(mix, stream, 6);
    CHECK(stream.GetQueueSize() == 16);
    std::puts("Channels from the renderer to the port: 1, 2, 6, downmix once PASS");
}

void CheckUnderrun() {
    const auto held = std::make_unique<TestStream>(Sink::StreamType::Render, 2, 2);
    auto& stream = *held;
    std::vector<s16> pcm(Frames * 2);
    for (u32 f = 0; f < Frames; ++f) { pcm[f * 2] = 20000; pcm[f * 2 + 1] = -20000; }
    Sink::SinkBuffer buffer{Frames, 0, 1, false};
    stream.AppendBuffer(buffer, pcm);
    const auto out = stream.Play(Frames * 3);
    for (u32 f = Frames; f < Frames * 3; ++f) {
        CHECK(out[f * 2] <= out[f * 2 - 2] && out[f * 2 - 2] - out[f * 2] <= 700);
        CHECK(out[f * 2 + 1] == -out[f * 2]);
    }
    CHECK(out[Frames * 6 - 2] == 0);
    std::puts("Sound that runs out fades to silence PASS");
}

struct OutSession {
    TestSink sink{2};
    std::unique_ptr<AudioOut::System> out;
    u64 next_tag = 1;
    explicit OutSession(u16 channels) {
        host_sink = &sink;
        out = std::make_unique<AudioOut::System>(Stand<Core::System>(), &Stand<Kernel::KEvent>(), 0);
        AudioOut::AudioOutParameter parameter{};
        parameter.sample_rate = 48000;
        parameter.channel_count = channels;
        CHECK(out->Initialize("DeviceOut", parameter, &Stand<Kernel::KProcess>(), 0).IsSuccess());
    }
    bool Append(std::vector<s16>& pcm) {
        AudioOut::AudioOutBuffer buffer{};
        buffer.samples = reinterpret_cast<u64>(pcm.data());
        buffer.capacity = buffer.size = pcm.size() * sizeof(s16);
        return out->AppendBuffer(buffer, next_tag++);
    }
    u32 Released() {
        std::array<u64, 32> tags{};
        return out->GetReleasedBuffers(tags);
    }
    // 5 ms of the console: the port plays, the count goes on, what was played is released.
    std::vector<s16> Step() {
        auto played = sink.stream->Play(Frames);
        played.resize(Frames * 2);
        tick->callback(0, {});
        out->ReleaseBuffers();
        out->RegisterBuffers();
        return played;
    }
};

void CheckOutSessions() {
    // Stopped and started again, and flushed with more queued than the host holds: buffers still come back.
    {
        OutSession session{2};
        std::vector<s16> pcm(1024 * 2, 500);
        const auto plays = [&](int buffers) {
            u32 back = 0;
            int sent = 0;
            for (int step = 0; step < buffers * 8 && back < static_cast<u32>(buffers); ++step) {
                while (sent < buffers && session.out->GetBufferCount() < 4) { CHECK(session.Append(pcm)); ++sent; }
                session.Step();
                back += session.Released();
            }
            return back == static_cast<u32>(buffers);
        };
        CHECK(session.out->Start().IsSuccess());
        CHECK(plays(100));
        for (int again = 0; again < 3; ++again) {
            CHECK(session.out->Stop().IsSuccess());
            session.Released();
            CHECK(session.out->Start().IsSuccess());
            CHECK(plays(20));
        }
        for (int i = 0; i < 12; ++i) CHECK(session.Append(pcm));
        CHECK(session.out->FlushAudioOutBuffers());
        CHECK(session.Released() == 12);
        CHECK(plays(20));
        CHECK(session.out->GetPlayedSampleCount() >= 180 * 1024);
    }
    // Buffers of half a second, more than the stream's ring: all of it is played, in order, and the game's memory stays.
    {
        OutSession session{6};
        std::vector<std::vector<s16>> pcm(4);
        for (int b = 0; b < 4; ++b) pcm[b].assign(24000 * 6 + 1, static_cast<s16>((b + 1) * 100)); // (an odd sample too many)
        const auto before = pcm;
        for (auto& buffer : pcm) CHECK(session.Append(buffer));
        CHECK(session.out->Start().IsSuccess());
        // Six equal channels on stereo: 1 + 0.596 + 0.354 + 0.707 of each.
        for (int step = 0; step < 400; ++step) {
            const auto played = session.Step();
            const int want = static_cast<int>((step / 100 + 1) * 100 * 2.657f);
            CHECK(std::abs(played.front() - want) <= 1 && std::abs(played.back() - want) <= 1);
        }
        CHECK(session.Released() == 4);
        CHECK(pcm == before);
    }
    std::puts("Audio out: started again, flushed, long buffers, the game's memory untouched PASS");
}

bool Near(double value, double want, double part) { return std::abs(value - want) <= std::abs(want) * part + 1; }
double Linear(double decibel) { return std::pow(10.0, decibel / 20.0); }

void CheckCompressor() {
    setenv("EDEN_AUDIO_COMPRESSOR", "1", 1); // (off unless asked for)
    CompressorInfo::State state{};
    CompressorCommand command{};
    auto& p = command.parameter;
    p.channel_count = p.channel_count_max = 2;
    p.threshold = -20.0f; p.compressor_ratio = 4.0f; p.average_coeff = 1.0f; p.attack_coeff = 0.5f; p.release_coeff = 0.5f;
    p.out_gain = 3.0f;
    command.inputs = {0, 1}; command.outputs = {2, 3};
    command.state = CpuAddr(&state);
    const auto play = [&](s32 level, bool on, CompressorInfo::ParameterState asked) {
        Mix mix{4};
        for (u32 i = 0; i < Frames * 2; ++i) mix.samples[i] = i % 2 ? level : -level;
        command.effect_enabled = on;
        p.state = asked;
        command.Process(mix.processor);
        CHECK(mix[2][Frames - 1] == mix[3][Frames - 1]);
        return std::abs(mix[2][Frames - 1]);
    };
    using Asked = CompressorInfo::ParameterState;
    CHECK(play(16384, false, Asked::Initialized) == 16384); // off: the sound goes through, to other buffers too
    // -6.02 dB in, a quarter of what is above -20 dB comes out.
    const double loud = 16384 * Linear((0.25 - 1) * (20 - 6.0206) + 3);
    CHECK(Near(play(16384, true, Asked::Updated), loud, 0.01)); // (never told to begin: it does all the same)
    CHECK(Near(play(16384, true, Asked::Initialized), loud, 0.01));
    CHECK(Near(play(300, true, Asked::Updated), 300 * Linear(3), 0.01));
    p.makeup_gain_enabled = true;
    CHECK(Near(play(300, true, Asked::Updating), 300 * Linear(3 + 7.5 - 3), 0.01));
    std::puts("Compressor: slope, output and make-up gain, off PASS");
}

void CheckLimiterAndReverb() {
    using Limiter = LightLimiterInfo;
    for (const f32 level : {0.5f, 1.5f, 3.0f, 8.0f}) {
        for (const auto mode : {Limiter::ProcessingMode::Mode0, Limiter::ProcessingMode::Mode1}) {
            auto state = std::make_unique<Limiter::State>();
            LightLimiterVersion2Command command{};
            auto& p = command.parameter;
            p.channel_count = p.channel_count_max = 1;
            p.attack_coeff = p.release_coeff = 1.0f; p.threshold = 0.9f; p.input_gain = p.output_gain = 1.0f;
            p.look_ahead_samples_min = level == 0.5f ? 0 : 8; p.look_ahead_samples_max = p.look_ahead_samples_min;
            p.processing_mode = mode;
            p.state = Limiter::ParameterState::Initialized;
            command.effect_enabled = true;
            command.state = CpuAddr(state.get());
            Mix mix{1};
            const s32 in = static_cast<s32>(level * 32768);
            std::fill(mix.samples.begin(), mix.samples.end(), in);
            command.Process(mix.processor);
            CHECK(Near(mix[0][Frames - 1], std::min(level, 0.9f) * 32768.0, 0.03));
        }
    }
    auto state = std::make_unique<ReverbInfo::State>();
    ReverbCommand command{};
    auto& p = command.parameter;
    constexpr s32 One = 1 << 14;
    p.channel_count = p.channel_count_max = 2;
    p.sample_rate = 48 * One; p.early_gain = One; p.base_gain = One; p.wet_gain = One; p.decay_time = One;
    p.high_freq_decay_ratio = One / 2;
    p.state = ReverbInfo::ParameterState::Initialized;
    command.effect_enabled = true;
    command.long_size_pre_delay_supported = true;
    command.inputs = command.outputs = {0, 1};
    command.state = CpuAddr(state.get());
    Mix mix{2};
    std::fill(mix.samples.begin(), mix.samples.end(), 0);
    mix[0][0] = 10000;
    command.Process(mix.processor);
    // The first echoes of early mode 0: at once with 0.70, 3.5 ms later with 0.68.
    CHECK(Near(mix[0][2], 7000, 0.01));
    CHECK(Near(mix[0][2 + 168], 6800, 0.01) || Near(mix[0][1 + 168], 6800, 0.01));
    std::puts("Light limiter above full scale, reverb as asked from its first frame PASS");
}

void CheckScratch() {
    VoiceState voice{};
    std::array<WaveBufferVersion2, MaxWaveBuffers> waves{};
    for (const bool skip : {false, true}) {
        for (const f32 pitch : {1.0f, 200.0f}) {
            std::vector<s32> scratch(Frames, 1234); // the voice before it
            DecodeFromWaveBuffersArgs args{};
            args.sample_format = SampleFormat::PcmInt16;
            args.output = scratch; args.voice_state = &voice; args.wave_buffers = waves;
            args.channel_count = 1; args.src_quality = SrcQuality::Medium; args.pitch = pitch;
            args.source_sample_rate = args.target_sample_rate = 48000; args.sample_count = Frames;
            args.IsVoicePitchAndSrcSkippedSupported = skip;
            DecodeFromWaveBuffers(Stand<Core::Memory::Memory>(), args);
            for (const s32 value : scratch) CHECK(value == 0);
        }
    }
    std::puts("A voice with nothing to play does not repeat the one before it PASS");
}

void CheckCommandSpace() {
    alignas(16) std::array<u8, 0x2000> list{};
    CommandProcessingTimeEstimatorVersion1 estimator{Frames, 6};
    auto commands = std::make_unique<CommandBuffer>();
    commands->command_list = list;
    commands->size = sizeof(CommandListHeader);
    commands->time_estimator = &estimator;
    commands->reserve = 0x1000;
    for (int i = 0; i < 500; ++i) commands->GenerateMixCommand(1, 0, 1, 0, 0.5f, 15);
    CHECK(commands->dropped > 0 && commands->count + commands->dropped == 500 && commands->size < 0x1000);
    const u32 count = commands->count;
    commands->reserve = 0;
    commands->GenerateVolumeCommand(1, 0, 0, 0.5f, 15);
    CHECK(commands->count == count + 1);
    using namespace AudioCore;
    CHECK(CheckValidRevision(EncodeRevision(16, true)) && !IsUnknownRevision(EncodeRevision(16, true)));
    CHECK(CheckValidRevision(EncodeRevision(18, true)) && IsUnknownRevision(EncodeRevision(18, true)));
    CHECK(CheckFeatureSupported(SupportTags::VoiceInParameterV2, EncodeRevision(18, true)));
    CHECK(!CheckValidRevision(0x31564552u ^ 0xffu));
    std::puts("A full command list drops what has no room and keeps the end; newer revisions PASS");
}

void CheckGain() {
    Service::Audio::SysmixGain gain;
    CHECK(gain.Next() == 1.0f);
    gain.Set(0.0f, 10'000'000); // 480 frames
    CHECK(gain.Target() == 0.0f);
    f32 last = 1.0f;
    for (int i = 0; i < 480; ++i) {
        const f32 now = gain.Next();
        CHECK(now <= last && last - now < 0.0025f);
        last = now;
    }
    CHECK(last == 0.0f);
    gain.Set(0.5f, 0);
    CHECK(gain.Next() == 0.5f);
    std::puts("A stream's fade PASS");
}
} // namespace

int main() {
    CheckChannels();
    CheckUnderrun();
    CheckOutSessions();
    CheckCompressor();
    CheckLimiterAndReverb();
    CheckScratch();
    CheckCommandSpace();
    CheckGain();
}
