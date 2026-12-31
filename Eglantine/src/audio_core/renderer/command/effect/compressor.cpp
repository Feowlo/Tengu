// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/command/effect/compressor.h"
#include "audio_core/renderer/effect/compressor.h"

namespace AudioCore::Renderer {
namespace {
constexpr f32 KneeWidth = 3.0f;         // dB, half of it on either side of the threshold
constexpr f32 SilenceLevel = -100.0f;   // dB, for a mean square too small for a logarithm
constexpr f32 SmallestMeanSquare = 1.0e-10f;
constexpr f32 GainStep = 0.08f;         // a wanted gain this far from the held one is an attack or a release
constexpr f32 GainReached = 0.001f;

f32 DecibelToLinear(f32 decibel) {
    return std::pow(10.0f, decibel / 20.0f);
}

/// 1 / ratio: how many dB come out for each one above the threshold.
f32 Slope(const CompressorInfo::ParameterVersion2& params) {
    return params.compressor_ratio > 0.0f ? 1.0f / params.compressor_ratio : 1.0f;
}

/// Only with EDEN_AUDIO_COMPRESSOR=1, until its curve was compared with the console's: else it copies its input, as before 2026-12-30.
bool CompressorWanted() {
    static const bool wanted = [] {
        const char* const value = std::getenv("EDEN_AUDIO_COMPRESSOR");
        return value != nullptr && value[0] == '1';
    }();
    return wanted;
}
} // Anonymous namespace

static void SetCompressorEffectParameter(const CompressorInfo::ParameterVersion2& params,
                                         CompressorInfo::State& state) {
    const auto slope{Slope(params)};
    auto makeup_gain{0.0f};
    if (params.makeup_gain_enabled) {
        makeup_gain = (params.threshold * 0.5f) * (slope - 1.0f) - 3.0f;
    }
    state.gain_coeff = params.attack_coeff;
    state.knee_start = params.threshold - KneeWidth / 2.0f;
    state.knee_end = params.threshold + KneeWidth / 2.0f;
    state.knee_curve = (1.0f - slope) / (2.0f * KneeWidth);
    state.output_gain = DecibelToLinear(params.out_gain + makeup_gain);
}

static void InitializeCompressorEffect(const CompressorInfo::ParameterVersion2& params,
                                       CompressorInfo::State& state) {
    state = {};
    state.held_gain = 1.0f;
    state.gain = 1.0f;
    state.ready = true;
    SetCompressorEffectParameter(params, state);
}

/// The gain for a mean square: 1 below the knee, then the ratio's slope.
static f32 WantedGain(const CompressorInfo::ParameterVersion2& params,
                      const CompressorInfo::State& state, const f32 mean_square) {
    const auto level{mean_square >= SmallestMeanSquare ? std::log10(mean_square) * 10.0f
                                                       : SilenceLevel};
    if (level < state.knee_start) {
        return 1.0f;
    }
    if (level >= state.knee_end) {
        return DecibelToLinear((Slope(params) - 1.0f) * (level - params.threshold));
    }
    const auto into_knee{level - state.knee_start};
    return DecibelToLinear(into_knee * into_knee * -state.knee_curve);
}

static void ApplyCompressorEffect(const CompressorInfo::ParameterVersion2& params,
                                  CompressorInfo::State& state, bool enabled,
                                  std::span<std::span<const s32>> input_buffers,
                                  std::span<std::span<s32>> output_buffers, u32 sample_count) {
    if (!enabled) {
        for (s16 channel = 0; channel < params.channel_count; channel++) {
            if (input_buffers[channel].data() != output_buffers[channel].data()) {
                std::memcpy(output_buffers[channel].data(), input_buffers[channel].data(),
                            output_buffers[channel].size_bytes());
            }
        }
        return;
    }

    constexpr f32 min{-2147483648.0f};
    constexpr f32 max{2147483520.0f}; // the largest f32 that an s32 holds
    for (u32 i = 0; i < sample_count; i++) {
        // Mix buffers hold 16-bit sound in 32 bits: the levels are relative to its full scale.
        auto mean_square{0.0f};
        for (s16 channel = 0; channel < params.channel_count; channel++) {
            const auto sample{static_cast<f32>(input_buffers[channel][i]) / 32768.0f};
            mean_square += sample * sample;
        }
        mean_square /= static_cast<f32>(params.channel_count);
        state.mean_square += params.average_coeff * (mean_square - state.mean_square);

        const auto wanted{WantedGain(params, state, state.mean_square)};
        auto held{wanted};
        if (state.held_gain - wanted > GainStep) {
            state.gain_coeff = params.attack_coeff;
        } else if (state.held_gain - wanted < -GainStep) {
            state.gain_coeff = params.release_coeff;
        } else if (std::abs(state.gain - wanted) >= GainReached) {
            held = state.held_gain; // still on the way: the coefficient stays the one it began with
        }
        state.held_gain = held;
        state.gain += (wanted - state.gain) * state.gain_coeff;

        const auto gain{state.gain * state.output_gain};
        for (s16 channel = 0; channel < params.channel_count; channel++) {
            output_buffers[channel][i] = static_cast<s32>(
                std::clamp(static_cast<f32>(input_buffers[channel][i]) * gain, min, max));
        }
    }

    if (!std::isfinite(state.gain) || !std::isfinite(state.mean_square)) {
        InitializeCompressorEffect(params, state); // a coefficient that was no number must not stay in it
    }
}

void CompressorCommand::Dump([[maybe_unused]] const AudioRenderer::CommandListProcessor& processor,
                             std::string& string) {
    string += fmt::format("CompressorCommand\n\tenabled {} \n\tinputs: ", effect_enabled);
    for (s16 i = 0; i < parameter.channel_count; i++) {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n\toutputs: ";
    for (s16 i = 0; i < parameter.channel_count; i++) {
        string += fmt::format("{:02X}, ", outputs[i]);
    }
    string += "\n";
}

void CompressorCommand::Process(const AudioRenderer::CommandListProcessor& processor) {
    std::array<std::span<const s32>, MaxChannels> input_buffers{};
    std::array<std::span<s32>, MaxChannels> output_buffers{};

    for (s16 i = 0; i < parameter.channel_count; i++) {
        input_buffers[i] = processor.mix_buffers.subspan(inputs[i] * processor.sample_count,
                                                         processor.sample_count);
        output_buffers[i] = processor.mix_buffers.subspan(outputs[i] * processor.sample_count,
                                                          processor.sample_count);
    }

    auto state_{reinterpret_cast<CompressorInfo::State*>(state)};
    if (state_ == nullptr) {
        return; // no valid channel count: nothing was filled in
    }

    const bool enabled_{effect_enabled && CompressorWanted()};
    if (enabled_) {
        if (parameter.state == CompressorInfo::ParameterState::Initialized || !state_->ready) {
            InitializeCompressorEffect(parameter, *state_);
        } else if (parameter.state == CompressorInfo::ParameterState::Updating) {
            SetCompressorEffectParameter(parameter, *state_);
        }
    }

    ApplyCompressorEffect(parameter, *state_, enabled_, input_buffers, output_buffers,
                          processor.sample_count);
}

bool CompressorCommand::Verify(const AudioRenderer::CommandListProcessor& processor) {
    return true;
}

} // namespace AudioCore::Renderer
