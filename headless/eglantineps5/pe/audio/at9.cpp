// EglantinePS5 - ATRAC9 (.at9) files streamed and decoded on the CPU, for the launcher's music.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/audio/at9.hpp"

#include "pe/audio/mixer.hpp"

#include "libatrac9/libatrac9.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <mutex>

namespace pe::audio
{

namespace
{

// LibAtrac9 fills tables shared by every decoder each time one starts: two decoders on two
// threads (Home's and the menus') must not start while the other decodes.
std::mutex &decoder_lock()
{
    static std::mutex lock;
    return lock;
}

std::uint32_t u32(const unsigned char *p)
{
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

std::uint16_t u16(const unsigned char *p)
{
    return static_cast<std::uint16_t>(p[0] | p[1] << 8);
}

// KSDATAFORMAT_SUBTYPE_ATRAC9: 47E142D2-36BA-4D8D-88FC-61654F8C836C, as stored.
constexpr unsigned char kAtrac9Guid[16] = {0xd2, 0x42, 0xe1, 0x47, 0xba, 0x36, 0x8d, 0x4d,
                                           0x88, 0xfc, 0x61, 0x65, 0x4f, 0x8c, 0x83, 0x6c};
constexpr float kMinus3Db = 0.70710678f;

} // namespace

At9Stream::~At9Stream()
{
    if (decoder_ != nullptr)
        Atrac9ReleaseHandle(decoder_);
    if (file_ != nullptr)
        std::fclose(file_);
}

bool At9Stream::open(const std::string &path, std::string *error)
{
    const auto fail = [&](const std::string &why) {
        if (error != nullptr)
            *error = path + ": " + why;
        return false;
    };
    file_ = std::fopen(path.c_str(), "rb");
    if (file_ == nullptr)
        return fail(std::string{"cannot be opened ("} + std::strerror(errno) + ")");
    unsigned char header[12];
    if (std::fread(header, 1, sizeof(header), file_) != sizeof(header) || std::memcmp(header, "RIFF", 4) != 0 ||
        std::memcmp(header + 8, "WAVE", 4) != 0)
        return fail("not a RIFF WAVE file");

    // The chunks before "data" are small: each is read whole (at most 4 KB of them).
    unsigned char config[4]{};
    bool have_format = false;
    long long sample_count = -1;
    long long loop_start = 0, loop_end = 0;
    bool loop_in_decoded = false;
    int block_align = 0;
    for (;;)
    {
        unsigned char chunk[8];
        if (std::fread(chunk, 1, sizeof(chunk), file_) != sizeof(chunk))
            return fail("no \"data\" chunk");
        const std::uint32_t size = u32(chunk + 4);
        if (std::memcmp(chunk, "data", 4) == 0)
        {
            data_offset_ = std::ftell(file_);
            data_size_ = size;
            break;
        }
        if (size > 4096)
        {
            if (std::fseek(file_, static_cast<long>(size + (size & 1)), SEEK_CUR) != 0)
                return fail("damaged (a chunk runs past the end)");
            continue;
        }
        unsigned char body[4096 + 1];
        if (std::fread(body, 1, size + (size & 1), file_) < size)
            return fail("damaged (a chunk runs past the end)");
        if (std::memcmp(chunk, "fmt ", 4) == 0)
        {
            // WAVEFORMATEXTENSIBLE: tag 0xFFFE, then (after the 22 bytes of the extension's
            // samples, mask and GUID) the ATRAC9 version and its configuration.
            if (size < 52 || u16(body) != 0xfffe || std::memcmp(body + 24, kAtrac9Guid, 16) != 0)
                return fail("not ATRAC9");
            if (u32(body + 4) != static_cast<std::uint32_t>(kSampleRate))
                return fail(std::to_string(u32(body + 4)) + " Hz (48 kHz wanted)");
            block_align = u16(body + 12);
            std::memcpy(config, body + 44, sizeof(config));
            have_format = true;
        }
        else if (std::memcmp(chunk, "fact", 4) == 0 && size >= 4)
        {
            sample_count = u32(body);
            // The encoder's delay: the last word of an ATRAC9 fact (vgmstream reads it there too).
            delay_ = size >= 12 ? u32(body + 8) : 0;
        }
        else if (std::memcmp(chunk, "smpl", 4) == 0 && size >= 36 + 24 && u32(body + 28) >= 1)
        {
            // The first loop: its first sample and its last (included), counted with the
            // encoder's delay (as vgmstream reads them; the app's own snd0.at9 loops whole as
            // 256 .. 256 + length - 1). The delay comes from "fact", before or after: taken off below.
            loop_start = u32(body + 36 + 8);
            loop_end = static_cast<long long>(u32(body + 36 + 12)) + 1;
            loop_in_decoded = true;
        }
    }
    if (!have_format)
        return fail("no \"fmt \" chunk before its data");

    decoder_ = Atrac9GetHandle();
    if (decoder_ == nullptr)
        return fail("out of memory for its decoder");
    Atrac9CodecInfo info{};
    {
        std::lock_guard lock(decoder_lock());
        if (const int rc = Atrac9InitDecoder(decoder_, config); rc != 0)
            return fail("its ATRAC9 configuration is not one LibAtrac9 knows (error " + std::to_string(rc) + ")");
        Atrac9GetCodecInfo(decoder_, &info);
    }
    if (info.samplingRate != kSampleRate || info.channels < 1 || info.channels > 8 || info.superframeSize <= 0 ||
        (block_align != 0 && block_align != info.superframeSize))
        return fail("an ATRAC9 layout this player does not play (" + std::to_string(info.samplingRate) + " Hz, " +
                    std::to_string(info.channels) + " channels)");
    channels_ = info.channels;
    superframe_bytes_ = info.superframeSize;
    frame_samples_ = info.frameSamples;
    superframe_samples_ = info.frameSamples * info.framesInSuperframe;
    superframes_ = data_size_ / superframe_bytes_;
    const long long decoded = superframes_ * superframe_samples_ - delay_;
    length_ = sample_count > 0 ? std::min(sample_count, decoded) : decoded;
    if (length_ <= 0)
        return fail("holds no sound");
    if (loop_in_decoded)
    {
        loop_start = std::max(0LL, loop_start - delay_);
        loop_end = std::max(0LL, loop_end - delay_);
    }
    // Without a loop of its own the whole file loops.
    loop_start_ = loop_end > loop_start && loop_start < length_ ? loop_start : 0;
    loop_end_ = loop_end > loop_start && loop_start < length_ ? std::min(loop_end, length_) : length_;
    // The bit reader may look a few bytes past a frame's end.
    superframe_.assign(static_cast<std::size_t>(superframe_bytes_) + 16, 0);
    pcm_.assign(static_cast<std::size_t>(superframe_samples_) * static_cast<std::size_t>(channels_), 0);
    // A loop that ends where the file does has nothing after it to blend into its start: its
    // first few milliseconds are read now and blended into its last ones instead.
    if (loop_end_ >= length_ && loop_end_ - loop_start_ > 4 * kSeamBlend)
    {
        if (!seek(loop_start_))
            return fail("cannot be read");
        head_frames_ = pull(head_, kSeamBlend, loop_end_);
        if (failed_)
            return fail("cannot be decoded");
    }
    return seek(0) || fail("cannot be read");
}

bool At9Stream::seek(long long sample)
{
    // A superframe starts afresh but for the transform's overlap with the frame before: the one
    // before the wanted sample's is decoded too, and thrown away.
    const long long decoded = sample + delay_;
    const long long superframe = std::max(0LL, decoded / superframe_samples_ - (decoded >= superframe_samples_ ? 1 : 0));
    if (std::fseek(file_, data_offset_ + static_cast<long>(superframe * superframe_bytes_), SEEK_SET) != 0)
        return false;
    next_superframe_ = superframe;
    discard_ = decoded - superframe * superframe_samples_;
    position_ = sample;
    pcm_frames_ = pcm_at_ = 0;
    return true;
}

bool At9Stream::decode_superframe()
{
    pcm_frames_ = pcm_at_ = 0;
    if (next_superframe_ >= superframes_)
        return false;
    if (std::fread(superframe_.data(), 1, static_cast<std::size_t>(superframe_bytes_), file_) !=
        static_cast<std::size_t>(superframe_bytes_))
    {
        failed_ = true;
        return false;
    }
    ++next_superframe_;
    std::lock_guard lock(decoder_lock());
    int offset = 0;
    for (int made = 0; made < superframe_samples_; made += frame_samples_)
    {
        int used = 0;
        if (Atrac9Decode(decoder_, superframe_.data() + offset, pcm_.data() + made * channels_, &used) != 0 ||
            used <= 0 || offset + used > superframe_bytes_)
        {
            failed_ = true;
            return false;
        }
        offset += used;
    }
    pcm_frames_ = superframe_samples_;
    return true;
}

int At9Stream::pull(float *out, int frames, long long end)
{
    int made = 0;
    while (made < frames && position_ < end)
    {
        if (pcm_at_ >= pcm_frames_ && !decode_superframe())
            break;
        const long long skip = std::min<long long>(discard_, pcm_frames_ - pcm_at_);
        pcm_at_ += static_cast<int>(skip);
        discard_ -= skip;
        const int count = static_cast<int>(std::min<long long>(
            {static_cast<long long>(frames - made), static_cast<long long>(pcm_frames_ - pcm_at_), end - position_}));
        if (count <= 0)
            continue;
        const short *in = pcm_.data() + static_cast<std::size_t>(pcm_at_) * static_cast<std::size_t>(channels_);
        float *to = out + static_cast<std::size_t>(made) * 2;
        constexpr float kScale = 1.0f / 32768.0f;
        for (int i = 0; i < count; ++i, in += channels_, to += 2)
        {
            float left = 0.0f, right = 0.0f;
            switch (channels_)
            {
            case 1:
                left = right = in[0];
                break;
            case 4: // front pair, rear pair
                left = in[0] + in[2] * kMinus3Db;
                right = in[1] + in[3] * kMinus3Db;
                break;
            case 6: // FL FR C LFE SL SR
            case 8: // ... BL BR
            {
                const float centre = in[2] * kMinus3Db;
                left = in[0] + centre + in[4] * kMinus3Db;
                right = in[1] + centre + in[5] * kMinus3Db;
                if (channels_ == 8)
                {
                    left += in[6] * kMinus3Db;
                    right += in[7] * kMinus3Db;
                }
                break;
            }
            default: // 2 (stereo or two mono)
                left = in[0];
                right = in[1];
                break;
            }
            to[0] = left * kScale;
            to[1] = right * kScale;
        }
        pcm_at_ += count;
        position_ += count;
        made += count;
    }
    return made;
}

int At9Stream::read(float *out, int frames)
{
    int made = 0;
    int empty = 0; // back at the loop's start twice without a sample in between: the file is damaged
    while (made < frames && !failed_)
    {
        const long long end = loop_end_ > 0 ? loop_end_ : length_;
        if (position_ >= end)
        {
            if (loop_end_ <= 0 || ++empty > 1)
                break;
            // The seam: what the file plays after the loop's end (its continuation) fades out over
            // the loop's first few milliseconds, which fade in. Where the loop is clean that changes
            // nothing; where its two ends do not quite meet it is no click.
            if (head_frames_ > 0)
            {
                // Its start already faded in over the loop's last milliseconds: on after it.
                if (!seek(loop_start_ + head_frames_))
                    break;
                continue;
            }
            blend_frames_ = pull(tail_, kSeamBlend, length_);
            blend_at_ = 0;
            if (failed_ || !seek(loop_start_))
                break;
            continue;
        }
        const long long from = position_;
        const int count = pull(out + static_cast<std::size_t>(made) * 2, frames - made, end);
        if (count == 0)
        {
            // The data ended before the samples it counts did (a short file): as at its end.
            if (failed_)
                break;
            position_ = end;
            continue;
        }
        empty = 0;
        float *to = out + static_cast<std::size_t>(made) * 2;
        // The loop's last milliseconds fade into its first ones (head_), where nothing follows it.
        for (long long at = std::max(from, end - head_frames_); head_frames_ > 0 && at < from + count; ++at)
        {
            const int k = static_cast<int>(at - (end - head_frames_));
            const float s = std::sin((static_cast<float>(k) + 0.5f) / static_cast<float>(head_frames_) * 1.5707963f);
            const float in = s * s;
            float *sample = to + (at - from) * 2;
            sample[0] = sample[0] * (1.0f - in) + head_[k * 2] * in;
            sample[1] = sample[1] * (1.0f - in) + head_[k * 2 + 1] * in;
        }
        for (int i = 0; i < count && blend_at_ < blend_frames_; ++i, ++blend_at_)
        {
            const float s = std::sin((static_cast<float>(blend_at_) + 0.5f) / static_cast<float>(kSeamBlend) * 1.5707963f);
            const float in = s * s;
            to[i * 2] = to[i * 2] * in + tail_[static_cast<std::size_t>(blend_at_) * 2] * (1.0f - in);
            to[i * 2 + 1] = to[i * 2 + 1] * in + tail_[static_cast<std::size_t>(blend_at_) * 2 + 1] * (1.0f - in);
        }
        made += count;
    }
    return made;
}

} // namespace pe::audio
