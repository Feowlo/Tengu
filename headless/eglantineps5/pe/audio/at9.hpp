// EglantinePS5 - ATRAC9 (.at9) files streamed and decoded on the CPU, for the launcher's music.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace pe::audio
{

// An .at9 file: a RIFF WAVE whose WAVE_FORMAT_EXTENSIBLE "fmt " names ATRAC9 and carries its 4
// bytes of configuration, a "fact" with the sample count and the encoder's delay, a "smpl" with
// the loop (if it loops) and the "data": superframes of a fixed size. The console's own music
// (/system_ex/vsh_asset/bgm_*.at9) is 48 kHz 5.1.
//
// The file is read a superframe at a time (800 bytes there, 1024 samples), never whole: what is in
// memory is LibAtrac9's state (third_party/libatrac9, 90 KB), a superframe and its
// decoded samples (12 KB for 5.1). read() gives stereo (5.1 is folded down: centre and surrounds
// at -3 dB, the LFE left out; the console's files are mastered far below full scale, so the sum
// is not lowered) and plays the file from its start, then loops: at the loop's end it goes on at
// the loop's start, sample-exact (the superframe before is decoded and thrown away, so the
// decoder's overlap is right), with a 10 ms blend over the seam: what the file has after the loop
// fades out over the loop's start, or, when the loop ends with the file, the loop's start fades in
// over its last 10 ms. A file without a loop loops whole.
class At9Stream
{
  public:
    At9Stream() = default;
    At9Stream(const At9Stream &) = delete;
    At9Stream &operator=(const At9Stream &) = delete;
    ~At9Stream();

    // false and why if the file cannot be opened, is not ATRAC9 at 48 kHz, or its decoder does
    // not start.
    bool open(const std::string &path, std::string *error);
    // Up to frames stereo frames (-1..1, interleaved) into out; fewer only when the file stops
    // making sense (failed() then).
    int read(float *out, int frames);
    bool failed() const
    {
        return failed_;
    }

    int channels() const
    {
        return channels_;
    }
    // Samples per channel in the file (after the encoder's delay), and the loop (end one past its
    // last sample; the whole file when it names none).
    long long length() const
    {
        return length_;
    }
    long long loop_start() const
    {
        return loop_start_;
    }
    long long loop_end() const
    {
        return loop_end_;
    }
    // The sample read() gives next.
    long long position() const
    {
        return position_;
    }

  private:
    bool decode_superframe(); // the next superframe into pcm_, false at the data's end or on an error
    bool seek(long long sample);
    // Up to frames stereo frames, from position_ up to end at most, without looping.
    int pull(float *out, int frames, long long end);

    static constexpr int kSeamBlend = 480; // 10 ms

    std::FILE *file_ = nullptr;
    void *decoder_ = nullptr;
    long data_offset_ = 0;
    long long data_size_ = 0;
    int channels_ = 0;
    int superframe_bytes_ = 0;
    int superframe_samples_ = 0;
    int frame_samples_ = 0;
    long long superframes_ = 0;
    long long delay_ = 0; // the encoder's delay: decoded samples before the first of the file
    long long length_ = 0;
    long long loop_start_ = 0;
    long long loop_end_ = 0;

    long long next_superframe_ = 0; // the one decode_superframe() reads next
    long long position_ = 0;        // in the file's samples (after the delay)
    long long discard_ = 0;         // decoded samples still to throw away (the delay, or a seek's preroll)
    std::vector<unsigned char> superframe_;
    std::vector<short> pcm_; // one decoded superframe, interleaved in the file's channels
    int pcm_frames_ = 0;
    int pcm_at_ = 0;
    float tail_[kSeamBlend * 2]{}; // what follows the loop's end, blended into its start
    float head_[kSeamBlend * 2]{}; // the loop's start, blended into its end when nothing follows it
    int head_frames_ = 0;
    int blend_frames_ = 0;
    int blend_at_ = 0;
    bool failed_ = false;
};

} // namespace pe::audio
