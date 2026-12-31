// EglantinePS5 - The launcher's music: Home's and the menus', each decoded on its own thread.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/audio/music.hpp"

#include "pe/audio/at9.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <strings.h>
#include <utility>

#define STB_VORBIS_HEADER_ONLY
#define STB_VORBIS_NO_PUSHDATA_API
#include "stb_vorbis/stb_vorbis.c"

namespace pe::audio
{

namespace
{

constexpr int kChunk = 1024; // frames decoded at a time
constexpr auto kWake = std::chrono::milliseconds(40);
// A piece fades in once this much of it is decoded (170 ms): no silence counted as missed.
constexpr std::size_t kReady = 8192;

std::string seconds_text(double seconds, int decimals = 1)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.*f", decimals, seconds);
    return text;
}

// ---- ATRAC9 ----

class At9Source final : public MusicSource
{
  public:
    bool open(const std::string &path, std::string *error)
    {
        return stream_.open(path, error);
    }
    int read(float *out, int frames) override
    {
        return stream_.read(out, frames);
    }
    bool failed() const override
    {
        return stream_.failed();
    }
    std::string describe() const override
    {
        return "ATRAC9 " + std::to_string(stream_.channels()) + " ch, " + seconds_text(stream_.length() / 48000.0) +
               " s, loop " + seconds_text(stream_.loop_start() / 48000.0, 2) + "-" +
               seconds_text(stream_.loop_end() / 48000.0, 2) + " s";
    }

  private:
    At9Stream stream_;
};

// ---- OGG Vorbis ----

// A Vorbis comment's number ("LOOPSTART=123456"), or -1.
long long comment_number(const stb_vorbis_comment &comment, const char *key)
{
    const std::size_t length = std::strlen(key);
    for (int i = 0; i < comment.comment_list_length; ++i)
    {
        const char *entry = comment.comment_list[i];
        if (entry != nullptr && strncasecmp(entry, key, length) == 0 && entry[length] == '=')
            return std::strtoll(entry + length + 1, nullptr, 10);
    }
    return -1;
}

// One open Vorbis file, 48 kHz, mono or stereo, read as stereo frames. stb_vorbis reads it a few
// kilobytes at a time: what is in memory is its state (~200 KB).
class Vorbis
{
  public:
    Vorbis() = default;
    Vorbis(const Vorbis &) = delete;
    Vorbis &operator=(const Vorbis &) = delete;
    ~Vorbis()
    {
        if (vorbis_ != nullptr)
            stb_vorbis_close(vorbis_);
    }
    bool open(const std::string &path, std::string *error)
    {
        int code = 0;
        vorbis_ = stb_vorbis_open_filename(path.c_str(), &code, nullptr);
        if (vorbis_ == nullptr)
        {
            *error = path + ": cannot be read as OGG Vorbis (stb_vorbis error " + std::to_string(code) + ")";
            return false;
        }
        const stb_vorbis_info info = stb_vorbis_get_info(vorbis_);
        length_ = stb_vorbis_stream_length_in_samples(vorbis_);
        if (info.sample_rate != static_cast<unsigned>(kSampleRate) || info.channels < 1 || info.channels > 2 ||
            length_ <= 0)
        {
            *error = path + ": " + std::to_string(info.sample_rate) + " Hz, " + std::to_string(info.channels) +
                     " channels (48 kHz mono or stereo wanted)";
            return false;
        }
        channels_ = info.channels;
        return true;
    }
    // A number among its comments, or -1.
    long long comment(const char *key) const
    {
        return comment_number(stb_vorbis_get_comment(vorbis_), key);
    }
    // Up to frames (at most kChunk) stereo frames into out; 0 at the file's end.
    int read(float *out, int frames)
    {
        if (channels_ != 1)
            return stb_vorbis_get_samples_float_interleaved(vorbis_, 2, out, frames * 2);
        float mono[kChunk];
        const int got = stb_vorbis_get_samples_float_interleaved(vorbis_, 1, mono, std::min(frames, kChunk));
        for (int i = 0; i < got; ++i)
            out[i * 2] = out[i * 2 + 1] = mono[i];
        return got;
    }
    bool seek(long long sample)
    {
        return (sample == 0 ? stb_vorbis_seek_start(vorbis_)
                            : stb_vorbis_seek(vorbis_, static_cast<unsigned>(sample))) != 0;
    }
    long long length() const
    {
        return length_;
    }
    int channels() const
    {
        return channels_;
    }

  private:
    stb_vorbis *vorbis_ = nullptr;
    int channels_ = 0;
    long long length_ = 0;
};

// From the start, then round LOOPSTART (in samples) .. LOOPSTART + LOOPLENGTH (else the end).
class OggSource final : public MusicSource
{
  public:
    bool open(const std::string &path, std::string *error)
    {
        if (!vorbis_.open(path, error))
            return false;
        const long long start = vorbis_.comment("LOOPSTART");
        const long long span = vorbis_.comment("LOOPLENGTH");
        loop_start_ = start > 0 && start < vorbis_.length() ? start : 0;
        loop_end_ = span > 0 ? std::min(vorbis_.length(), loop_start_ + span) : vorbis_.length();
        set_part_ = vorbis_.comment("SETLENGTH") > 0;
        return true;
    }
    bool set_part() const
    {
        return set_part_;
    }
    int read(float *out, int frames) override
    {
        int made = 0;
        int empty = 0; // back at the loop's start twice without a sample in between: damaged
        while (made < frames && !failed_)
        {
            const int want = static_cast<int>(
                std::min<long long>({static_cast<long long>(frames - made), loop_end_ - position_, kChunk}));
            const int got = want > 0 ? vorbis_.read(out + made * 2, want) : 0;
            made += got;
            position_ += got;
            if (got > 0 && position_ < loop_end_)
            {
                empty = 0;
                continue;
            }
            // The loop's end (or the file's, if it is shorter than it says): back to its start.
            empty = got > 0 ? 0 : empty + 1;
            if (!vorbis_.seek(loop_start_) || empty >= 2)
                failed_ = true;
            position_ = loop_start_;
        }
        return made;
    }
    bool failed() const override
    {
        return failed_;
    }
    std::string describe() const override
    {
        return "OGG Vorbis " + std::to_string(vorbis_.channels()) + " ch, " +
               seconds_text(vorbis_.length() / 48000.0) + " s, loop " + seconds_text(loop_start_ / 48000.0, 2) + "-" +
               seconds_text(loop_end_ / 48000.0, 2) + " s";
    }

  private:
    Vorbis vorbis_;
    long long position_ = 0;
    long long loop_start_ = 0;
    long long loop_end_ = 0;
    bool set_part_ = false;
    bool failed_ = false;
};

// ---- a set (open_music_set) ----

class SetSource final : public MusicSource
{
  public:
    bool open(const std::vector<std::string> &paths, std::string *error)
    {
        paths_ = paths;
        dead_.assign(paths_.size(), false);
        current_ = open_after(paths_.size() - 1);
        if (current_ == nullptr)
            *error = error_.empty() ? std::string{"a set of no files"} : error_;
        return current_ != nullptr;
    }
    int read(float *out, int frames) override
    {
        float over[kChunk * 2];
        int made = 0;
        while (made < frames && !failed_)
        {
            if (current_ == nullptr)
            {
                current_ = next_ != nullptr ? std::move(next_) : open_after(last_);
                if (current_ == nullptr)
                {
                    failed_ = true;
                    break;
                }
            }
            // The next file is opened as soon as the last tail is over: long before its turn.
            else if (tails_.empty() && next_ == nullptr)
                next_ = open_after(current_->index);
            const int want = static_cast<int>(std::min<long long>(
                {static_cast<long long>(frames - made), current_->length - current_->position, kChunk}));
            float *to = out + made * 2;
            int got = 0;
            for (int more = 1; got < want && more > 0; got += more)
                more = current_->vorbis.read(to + got * 2, want - got);
            current_->position += got;
            for (std::size_t t = 0; t < tails_.size();)
            {
                const int ask = static_cast<int>(std::min<long long>(got, tails_[t]->tail_end - tails_[t]->position));
                int tail = 0;
                for (int more = 1; tail < ask && more > 0; tail += more)
                    more = tails_[t]->vorbis.read(over + tail * 2, ask - tail);
                tails_[t]->position += tail;
                for (int i = 0; i < tail * 2; ++i)
                    to[i] += over[i];
                if (tail < got || tails_[t]->position >= tails_[t]->tail_end)
                    tails_.erase(tails_.begin() + static_cast<std::ptrdiff_t>(t));
                else
                    ++t;
            }
            for (int i = 0; i < got * 2; ++i)
                if (std::fabs(to[i]) > 1.0f && !std::exchange(over_full_scale_, true))
                    std::fprintf(stderr, "EDEN_MUSIC set: the sum passes full scale (the mixer limits it)\n");
            made += got;
            last_ = current_->index;
            if (got < want)
            {
                // Shorter than it says (damaged): left out from here on, the next one starts.
                drop(current_->index, paths_[current_->index] + ": ends before its SETLENGTH");
                if (next_ != nullptr && dead_[next_->index])
                    next_.reset();
                current_.reset();
            }
            else if (current_->position >= current_->length)
            {
                // Who follows says how much of the tail is used (opened here if it was not yet).
                if (next_ == nullptr)
                    next_ = open_after(current_->index);
                if (next_ != nullptr && next_->index == current_->index && current_->self_tail >= 0)
                    current_->tail_end = std::min(current_->tail_end, current_->length + current_->self_tail);
                // (Tails pile up only when pieces are shorter than them.)
                if (current_->position < current_->tail_end && tails_.size() < kTails)
                    tails_.push_back(std::move(current_));
                current_.reset();
            }
        }
        return made;
    }
    bool failed() const override
    {
        return failed_;
    }
    std::string describe() const override
    {
        return "OGG Vorbis set of " + std::to_string(paths_.size()) + " files";
    }

  private:
    static constexpr std::size_t kTails = 4;
    struct Part
    {
        Vorbis vorbis;
        std::size_t index = 0;
        long long length = 0;     // SETLENGTH
        long long position = 0;   // samples read of the file
        long long tail_end = 0;   // where its tail stops: the file's end, or as SELFTAIL says
        long long self_tail = -1; // SELFTAIL (-1: none given)
    };
    void drop(std::size_t index, const std::string &why)
    {
        dead_[index] = true;
        error_ = why;
        std::fprintf(stderr, "EDEN_MUSIC set: left out: %s\n", why.c_str());
    }
    // The first file after `index`, round the set, that opens (that one again if it is the only
    // one); nullptr if none does.
    std::unique_ptr<Part> open_after(std::size_t index)
    {
        for (std::size_t step = 1; step <= paths_.size(); ++step)
        {
            const std::size_t at = (index + step) % paths_.size();
            if (dead_[at])
                continue;
            auto part = std::make_unique<Part>();
            std::string why;
            if (part->vorbis.open(paths_[at], &why))
            {
                part->index = at;
                part->length = part->vorbis.comment("SETLENGTH");
                if (part->length > 0 && part->length <= part->vorbis.length())
                {
                    part->tail_end = part->vorbis.length();
                    part->self_tail = part->vorbis.comment("SELFTAIL");
                    return part;
                }
                why = paths_[at] + ": no SETLENGTH within its length";
            }
            drop(at, why);
        }
        return nullptr;
    }

    std::vector<std::string> paths_;
    std::vector<bool> dead_;
    std::unique_ptr<Part> current_, next_;
    std::vector<std::unique_ptr<Part>> tails_;
    std::size_t last_ = 0; // the part played last
    std::string error_;
    bool over_full_scale_ = false;
    bool failed_ = false;
};

const char *deck_name(std::size_t deck)
{
    return deck == 0 ? "deck 1" : "deck 2";
}

std::string names(const std::vector<std::string> &files)
{
    std::string text;
    for (const std::string &file : files)
        text += (text.empty() ? "" : " + ") + file;
    return text;
}

} // namespace

std::unique_ptr<MusicSource> open_music(const std::string &path, std::string *error)
{
    char magic[4]{};
    if (std::FILE *file = std::fopen(path.c_str(), "rb"))
    {
        const std::size_t got = std::fread(magic, 1, sizeof(magic), file);
        std::fclose(file);
        if (got != sizeof(magic))
        {
            *error = path + ": too short to be music";
            return nullptr;
        }
    }
    else
    {
        *error = path + ": cannot be opened (" + std::strerror(errno) + ")";
        return nullptr;
    }
    if (std::memcmp(magic, "RIFF", 4) == 0)
    {
        auto source = std::make_unique<At9Source>();
        if (source->open(path, error))
            return source;
    }
    else if (std::memcmp(magic, "OggS", 4) == 0)
    {
        auto source = std::make_unique<OggSource>();
        if (source->open(path, error))
            return source->set_part() ? open_music_set({path}, error) : std::move(source);
    }
    else
        *error = path + ": neither ATRAC9 (.at9) nor OGG Vorbis (.ogg)";
    return nullptr;
}

std::unique_ptr<MusicSource> open_music_set(const std::vector<std::string> &paths, std::string *error)
{
    auto source = std::make_unique<SetSource>();
    if (paths.empty())
    {
        *error = "a set of no files";
        return nullptr;
    }
    if (source->open(paths, error))
        return source;
    return nullptr;
}

// ---------------------------------------------------------------- MusicPlayer

void MusicPlayer::start(const std::vector<std::string> &files, float gain, StreamRing *ring)
{
    stop();
    files_ = files;
    gain_ = gain;
    ring_ = ring;
    stop_ = false;
    message_.clear();
    decoded_.store(0, std::memory_order_relaxed);
    state_.store(State::opening, std::memory_order_release);
    thread_ = std::thread(&MusicPlayer::run, this);
}

std::string MusicPlayer::message() const
{
    std::lock_guard lock(mutex_);
    return message_;
}

void MusicPlayer::run()
{
#if defined(PS5_NATIVE)
    // Below everything else the console runs.
    int policy = 0;
    sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0)
    {
        param.sched_priority = kPriority;
        pthread_setschedparam(pthread_self(), policy, &param);
    }
#endif
    const auto began = std::chrono::steady_clock::now();
    std::string error;
    std::unique_ptr<MusicSource> source =
        files_.size() == 1 ? open_music(files_.front(), &error) : open_music_set(files_, &error);
    {
        std::lock_guard lock(mutex_);
        if (source == nullptr)
            message_ = error;
        else
            message_ = source->describe() + ", opened in " +
                       std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - began)
                                          .count()) +
                       " ms";
    }
    if (source == nullptr)
    {
        state_.store(State::failed, std::memory_order_release);
        return;
    }
    state_.store(State::playing, std::memory_order_release);
    float chunk[kChunk * 2];
    std::unique_lock lock(mutex_);
    while (!stop_)
    {
        lock.unlock();
        bool ok = true;
        while (ok && ring_->space() >= static_cast<std::size_t>(kChunk))
        {
            const int made = source->read(chunk, kChunk);
            if (gain_ != 1.0f)
                for (int i = 0; i < made * 2; ++i)
                    chunk[i] *= gain_;
            ring_->write(chunk, static_cast<std::size_t>(made));
            decoded_.fetch_add(static_cast<std::uint64_t>(made), std::memory_order_relaxed);
            ok = made == kChunk && !source->failed();
        }
        lock.lock();
        if (!ok)
        {
            message_ = names(files_) + ": stopped decoding (damaged?) after " +
                       seconds_text(static_cast<double>(decoded_.load()) / kSampleRate) + " s";
            state_.store(State::failed, std::memory_order_release);
            break;
        }
        wake_.wait_for(lock, kWake, [this] { return stop_; });
    }
    lock.unlock();
    source.reset(); // the file closes on this thread, as it opened
}

void MusicPlayer::stop()
{
    if (thread_.joinable())
    {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    ring_ = nullptr;
    state_.store(State::idle, std::memory_order_release);
}

// ---------------------------------------------------------------- LauncherMusic

LauncherMusic::~LauncherMusic()
{
    for (Slot &slot : slots_)
        slot.player.stop();
}

void LauncherMusic::ramp(std::size_t slot, float target, float seconds)
{
    if (!mixer_.set_stream_gain(slot, target, seconds))
        return; // the mixer's queue is full: asked again next frame
    slots_[slot].target = target;
    slots_[slot].settle = seconds + 0.03f; // and a grain or two for the mixer to get there
}

void LauncherMusic::update(const Want &want, float dt)
{
    if (want.background != background_)
    {
        background_ = want.background;
        events_.emplace_back(background_ ? "paused: the app went to the background" : "resumed: the app is in front");
    }
    // Which deck gets what: a piece stays where it already is, so that it goes on without a
    // restart; a new one to hear takes the deck not heard.
    static_assert(kDecks == 2);
    const auto deck_of = [this](const std::vector<std::string> &files) -> int {
        if (files.empty())
            return -1;
        for (std::size_t i = 0; i < kDecks; ++i)
            if (slots_[i].asked == files)
                return static_cast<int>(i);
        for (std::size_t i = 0; i < kDecks; ++i)
            if (slots_[i].files == files)
                return static_cast<int>(i);
        return -1;
    };
    static const std::vector<std::string> none;
    const std::vector<std::string> &keep = want.keep == want.play ? none : want.keep;
    int heard_deck = deck_of(want.play);
    if (heard_deck < 0)
    {
        const int kept = deck_of(keep);
        heard_deck = kept >= 0 ? 1 - kept : slots_[0].target > 0.0f ? 1 : 0;
    }
    std::array<const std::vector<std::string> *, kDecks> wanted{};
    std::array<float, kDecks> gains{};
    wanted[heard_deck] = &want.play;
    gains[heard_deck] = want.play_gain;
    wanted[1 - heard_deck] = &keep;
    gains[1 - heard_deck] = want.keep_gain;
    for (std::size_t i = 0; i < slots_.size(); ++i)
        slots_[i].asked = *wanted[i];

    for (std::size_t i = 0; i < slots_.size(); ++i)
    {
        Slot &s = slots_[i];
        s.settle = std::max(0.0f, s.settle - dt);
        if (s.retired != nullptr && mixer_.applied(s.retired_mark))
            s.retired.reset();
        if (const MusicPlayer::State state = s.player.state(); state != s.reported)
        {
            s.reported = state;
            if (state == MusicPlayer::State::playing)
                events_.push_back(std::string{deck_name(i)} + ": " + names(s.files) + ": " + s.player.message());
            else if (state == MusicPlayer::State::failed)
                events_.push_back(std::string{deck_name(i)} + ": no music: " + s.player.message());
        }

        // Another piece (or none): what plays fades out and ends, then the next one starts.
        const std::vector<std::string> &files = closing_ ? none : *wanted[i];
        if (s.files != files)
        {
            if (s.player.running())
            {
                if (s.target > 0.0f && !closing_)
                    ramp(i, 0.0f, kChangeFade);
                // (Ending a thread that is still opening its file would wait for the storage.)
                if (s.settle > 0.0f || (!closing_ && s.player.state() == MusicPlayer::State::opening))
                    continue;
                s.decoded_before += s.player.decoded_seconds();
                events_.push_back(std::string{deck_name(i)} + ": " + names(s.files) + " ended, " +
                                  seconds_text(s.player.decoded_seconds()) + " s decoded");
                s.player.stop();
            }
            s.files.clear();
            s.reported = MusicPlayer::State::idle;
            s.heard_once = false;
            if (files.empty() || s.retired != nullptr)
                continue; // nothing to play, or the last swap not taken yet: next frame
            // A ring of its own: what the last piece left in its ring is not heard.
            auto fresh = std::make_unique<StreamRing>();
            if (!mixer_.swap_stream(i, fresh.get()))
                continue; // the mixer's queue is full: next frame
            s.retired = std::move(s.ring);
            s.ring = std::move(fresh);
            s.retired_mark = mixer_.posted();
            s.player.start(files, gains[i], s.ring.get());
            s.files = files;
        }

        // The deck with the piece to hear is heard once it has something to play; the other waits.
        const bool ready = s.player.state() == MusicPlayer::State::playing &&
                           (s.heard_once || s.ring->available() >= std::min(kReady, s.ring->capacity()));
        const bool heard = !closing_ && !background_ && !want.play.empty() && s.files == want.play && ready;
        const float target = heard ? 1.0f : 0.0f;
        if (target != s.target && !closing_)
        {
            const float seconds = background_                                ? kBackgroundFade
                                  : heard && !s.heard_once && !want.preview ? kFirstFadeIn
                                                                            : kCrossfade;
            ramp(i, target, seconds);
            s.heard_once = s.heard_once || heard;
        }
    }
}

void LauncherMusic::fade_out(float seconds)
{
    closing_ = true;
    for (std::size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i].target > 0.0f || slots_[i].settle > 0.0f)
            ramp(i, 0.0f, seconds);
}

bool LauncherMusic::audible() const
{
    for (const Slot &slot : slots_)
        if (slot.target > 0.0f || slot.settle > 0.0f)
            return true;
    return false;
}

std::vector<std::string> LauncherMusic::take_events()
{
    return std::exchange(events_, {});
}

double LauncherMusic::decoded_seconds(std::size_t deck) const
{
    const Slot &slot = slots_[deck];
    return slot.decoded_before + (slot.player.running() ? slot.player.decoded_seconds() : 0.0);
}

} // namespace pe::audio
