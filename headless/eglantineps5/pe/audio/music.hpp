// EglantinePS5 - The launcher's music: Home's and the menus', each decoded on its own thread.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/audio/mixer.hpp"
#include "pe/audio/stream_ring.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pe::audio
{

// A piece as it plays: 48 kHz stereo frames from its start, then round its loop for ever.
class MusicSource
{
  public:
    virtual ~MusicSource() = default;
    // Up to frames stereo frames into out; fewer (0 at worst) only once failed().
    virtual int read(float *out, int frames) = 0;
    virtual bool failed() const = 0;
    // What it is, for the log: "ATRAC9 6 ch, 237.8 s, loop 5.80-196.19 s".
    virtual std::string describe() const = 0;
};

// Opens an ATRAC9 (.at9: pe/audio/at9.hpp, LibAtrac9) or OGG Vorbis (.ogg: stb_vorbis) file, told
// apart by its first bytes; 48 kHz only. An OGG with a SETLENGTH comment (the app's pieces) is a
// set of one; any other loops by its LOOPSTART and LOOPLENGTH comments, else as a whole (the
// player's own file). nullptr and why if it is neither or cannot be read.
std::unique_ptr<MusicSource> open_music(const std::string &path, std::string *error);

// A set: OGG Vorbis pieces played one after another, round and round. A file's first SETLENGTH
// samples (its comment) are the piece; what follows, its tail, is added on top of the start of
// the next one, which begins exactly SETLENGTH samples after this one did. Where a piece follows
// itself (alone in its set), its SELFTAIL comment says how many samples of the tail are used (0
// none; no comment: all of it). Nothing is clamped here (the mixer limits its output). At most two
// files are open at a time (more only for pieces shorter than a tail), the next one well before it
// is needed. A file that cannot be read is left out, with a line in the log; nullptr only if none
// can.
std::unique_ptr<MusicSource> open_music_set(const std::vector<std::string> &paths, std::string *error);

// One piece decoded on a thread of its own into a ring the mixer reads. The thread opens the file
// (the frame loop never waits for storage), then every 40 ms tops the ring up 1024 frames at a
// time; it runs below the console's default priority, so whatever else runs wins (a starved ring
// plays silence and counts in Mixer::stream_underruns). While the mixer does not read the ring
// (the piece is paused) the thread only wakes and sleeps again.
class MusicPlayer
{
  public:
    enum class State : std::uint8_t
    {
        idle,    // no thread
        opening, // the thread opens the file
        playing,
        failed, // the file could not be opened or stopped decoding: message() says why
    };

    MusicPlayer() = default;
    MusicPlayer(const MusicPlayer &) = delete;
    MusicPlayer &operator=(const MusicPlayer &) = delete;
    ~MusicPlayer()
    {
        stop();
    }

    // Starts the thread on files (one: open_music; several: open_music_set), every sample times
    // gain, into ring (which must outlive it).
    void start(const std::vector<std::string> &files, float gain, StreamRing *ring);
    // Ends the thread: the decoder, its file and its buffers are gone (the ring keeps what it has).
    void stop();
    bool running() const
    {
        return thread_.joinable();
    }
    State state() const
    {
        return state_.load(std::memory_order_acquire);
    }
    // The source's description once playing, the error once failed.
    std::string message() const;
    // Seconds decoded so far.
    double decoded_seconds() const
    {
        return static_cast<double>(decoded_.load(std::memory_order_relaxed)) / kSampleRate;
    }

    // The decoding thread's priority on the console's scale (256 highest .. 767 lowest; 700 is
    // the default there).
    static constexpr int kPriority = 740;

  private:
    void run();

    std::vector<std::string> files_;
    float gain_ = 1.0f;
    StreamRing *ring_ = nullptr;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::string message_;
    std::atomic<State> state_{State::idle};
    std::atomic<std::uint64_t> decoded_{0};
};

// The launcher's music on the mixer's two stream slots, one deck each. The frontend says each
// frame which piece to hear and which other to keep ready; a piece stays on the deck that has it,
// so going from one to the other is a crossfade of kCrossfade, and the one not heard waits, paused
// where it was, to come back (as the PS5's own menus do). In the background both pause. Before a
// game starts fade_out() and then the destructor (after the audio thread stopped) end the threads
// and free the decoders and rings. The game thread calls everything.
class LauncherMusic
{
  public:
    static constexpr std::size_t kDecks = 2;
    static_assert(kDecks <= Mixer::kStreams);
    static constexpr float kCrossfade = 0.7f;
    static constexpr float kFirstFadeIn = 1.2f;
    static constexpr float kBackgroundFade = 0.3f;
    static constexpr float kChangeFade = 0.4f; // a deck's piece changed (Settings > Audio)

    explicit LauncherMusic(Mixer &mixer) : mixer_(mixer)
    {
    }
    LauncherMusic(const LauncherMusic &) = delete;
    LauncherMusic &operator=(const LauncherMusic &) = delete;
    // The audio thread must have stopped (it reads the rings), or the mixer must have let go of them.
    ~LauncherMusic();

    // Once a frame. play: the files of the piece to hear (none: silence; several: a set); keep:
    // of the one to have waiting (none, or play's: nothing). Each with the gain its samples are scaled by. preview: play is being tried out
    // (it comes in with the crossfade, not the slow first fade). background: the app is not the
    // one on screen.
    struct Want
    {
        std::vector<std::string> play, keep;
        float play_gain = 1.0f, keep_gain = 1.0f;
        bool preview = false;
        bool background = false;
    };
    void update(const Want &want, float dt);
    // Everything fades out over seconds, for good: the launcher is closing.
    void fade_out(float seconds);
    // Something is heard or still fading.
    bool audible() const;
    // What happened since the last call, one line each, for the log ("deck 1: ...").
    std::vector<std::string> take_events();
    // Seconds decoded by a deck, every piece it played added up.
    double decoded_seconds(std::size_t deck) const;

  private:
    struct Slot
    {
        // Each piece has a ring of its own (1.4 s, 512 KB), made when it starts and handed to the
        // mixer's slot; the one before is freed once the mixer took the new one.
        std::unique_ptr<StreamRing> ring;
        std::unique_ptr<StreamRing> retired;
        std::uint64_t retired_mark = 0; // Mixer::posted() after the swap
        MusicPlayer player;
        std::vector<std::string> files;      // what player plays (empty: nothing)
        std::vector<std::string> asked;      // what the last update() put on this deck
        MusicPlayer::State reported = MusicPlayer::State::idle;
        float target = 0.0f; // the gain last asked of the mixer
        float settle = 0.0f; // seconds until it is there
        bool heard_once = false;
        double decoded_before = 0.0; // pieces that ended
    };
    void ramp(std::size_t slot, float target, float seconds);

    Mixer &mixer_;
    std::array<Slot, kDecks> slots_;
    bool closing_ = false;
    bool background_ = false;
    std::vector<std::string> events_;
};

} // namespace pe::audio
