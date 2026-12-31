// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <deque>
#include <mutex>
#include <span>
#include <vector>

#include "audio_core/sink/sink_stream.h"
#include "common/common_types.h"

namespace AudioCore {

/**
 * The sound a program handed to an audio out session on its way to the host stream, whose ring holds less than a
 * program may queue (0.7 s of stereo, a third of that in six channels). In order, in pieces, each when it fits.
 *
 * The samples are copied: a stream applies the volume and mixes channels in place, and in the program's own memory
 * that would be done again each time the program plays the same buffer.
 */
class OutputBacklog {
public:
    static constexpr std::size_t PieceFrames = 0x1000;

    /// Queue a buffer, and hand on what fits. A last frame that is not whole is left out.
    template <typename Stream>
    void Append(Stream& stream, std::span<const s16> samples, std::size_t channels, u64 tag) {
        std::scoped_lock lock{mutex};
        const std::size_t frames = samples.size() / channels;
        for (std::size_t at = 0; at < frames; at += PieceFrames) {
            const auto piece =
                samples.subspan(at * channels, (std::min)(PieceFrames, frames - at) * channels);
            waiting.push_back({{piece.begin(), piece.end()}, channels, tag});
        }
        FeedLocked(stream);
    }

    /// Hand on what fits by now.
    template <typename Stream>
    void Feed(Stream& stream) {
        std::scoped_lock lock{mutex};
        FeedLocked(stream);
    }

    void Clear() {
        std::scoped_lock lock{mutex};
        waiting.clear();
    }

private:
    struct Piece {
        std::vector<s16> samples;
        std::size_t channels;
        u64 tag;
    };

    template <typename Stream>
    void FeedLocked(Stream& stream) {
        while (!waiting.empty()) {
            auto& piece = waiting.front();
            const std::size_t frames = piece.samples.size() / piece.channels;
            if (!stream.HasRoomFor(frames)) {
                return;
            }
            Sink::SinkBuffer buffer{
                .frames = frames, .frames_played = 0, .tag = piece.tag, .consumed = false};
            stream.AppendBuffer(buffer, piece.samples);
            waiting.pop_front();
        }
    }

    std::mutex mutex;
    std::deque<Piece> waiting;
};

} // namespace AudioCore
