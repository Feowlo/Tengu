// SPDX-License-Identifier: GPL-3.0-or-later
#include "achievement_popup.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <system_error>
#include <thread>
#include <vector>

#include "achievements/achievements.h"
#include "audio_out_init.h"
#include "common/thread.h"
#include "diagnostics.h"
#include "native_audio.hpp"
#include "pe/audio/wav.hpp"
#include "pe/core/file.hpp"
#include "pe/core/strings.hpp"
#include "pe/gfx/figure_file.hpp"
#include "pe/gfx/font.hpp"
#include "pe/ui/achievement_card.hpp"
#include "pe/ui/achievement_view.hpp"
#include "pe/ui/theme.hpp"
#include "popup_slot.h"

namespace Eden::Popup {
namespace {

PopupSlot slot;
// The card in the slot: written only while the slot is free, read only while it is not. Kept for the whole run, as
// the drawing thread may still be copying it when a session ends.
pe::ui::CardImage card;
std::atomic<std::uint32_t> serial{0};
// What the drawing side reports; the pop-up's thread prints it (the drawing threads print nothing).
std::atomic<std::uint32_t> shown{0};    // the last card put on a picture: its sound may play
std::atomic<std::uint32_t> refused{0};  // the last card a picture had no room for
std::atomic<std::uint32_t> pictures{0}; // pictures the window pass has asked for since Start
std::atomic<std::uint32_t> shown_frame{0}, picture_width{0}, picture_height{0};
std::atomic<Wait> held{Wait::none};     // why the last picture could not have it
std::atomic<bool> calm{false};

std::thread worker;
std::atomic<bool> stopping{false};

// A plain sleep, so that the thread needs nobody to wake it and no condition variable's timeout.
bool Stopping(std::chrono::milliseconds wait) {
    if (!stopping.load(std::memory_order_acquire) && wait.count() > 0) std::this_thread::sleep_for(wait);
    return stopping.load(std::memory_order_acquire);
}

// The launcher's text in its language, or in English where the baked font cannot draw it.
std::string Say(const pe::gfx::Font& font, const char* english) {
    const std::string_view translated = pe::tr(english);
    return std::string{font.can_draw(translated) ? translated : std::string_view{english}};
}

pe::ui::CardText Words(const pe::gfx::Font& font, const Achievements::Event& event) {
    pe::ui::CardText text;
    if (event.kind == Achievements::Event::Kind::found) {
        text.head = font.drawable(event.game);
        text.tier = 2;
        text.name = event.count == 1 ? Say(font, TR("1 achievement was already earned")) :
                                       pe::fill(Say(font, TR("{0} achievements were already earned")),
                                                {std::to_string(event.count)});
        return text;
    }
    text.head = Say(font, TR("Achievement earned"));
    text.name = font.drawable(event.item.name);
    text.tier = pe::ui::achievement_view::tier_of(event.item.tier);
    if (!event.item.confirmed)
        text.note = Say(font, TR("Not confirmed yet"));
    else if (event.item.after_cheats)
        text.note = Say(font, TR("with cheats"));
    return text;
}

// The sound on a port of its own, opened for it and closed after: a game has only so many. No port: no sound.
// Returns why it was not played, or null.
const char* Play(const std::vector<std::int16_t>& samples) {
    using namespace ps5::native_audio;
    if (!AudioOutReady()) return "the audio output is not ready";
    const int handle = sceAudioOutOpen(0xff, 0, 0, kAudioOutGrain, kAudioOutRate, kAudioOutStereoS16);
    if (handle < 0) return "no audio port could be opened";
    AudioPortOpened(AudioPortKind::Main);
    alignas(32) std::array<std::int16_t, kAudioOutGrain * 2> block{};
    const char* failed = nullptr;
    for (std::size_t at = 0; at < samples.size(); at += block.size()) {
        if (Stopping(std::chrono::milliseconds{0})) break;
        block.fill(0);
        std::copy_n(samples.begin() + static_cast<std::ptrdiff_t>(at), std::min(block.size(), samples.size() - at),
                    block.begin());
        if (sceAudioOutOutput(handle, block.data()) < 0) {
            failed = "the audio port refused it";
            break;
        }
    }
    (void)sceAudioOutOutput(handle, nullptr);
    sceAudioOutClose(handle);
    AudioPortClosed(AudioPortKind::Main);
    return failed;
}

// Why a published card is not on the screen yet.
const char* Holding(std::uint32_t number, std::uint32_t pictures_at_publish) {
    if (refused.load(std::memory_order_acquire) == number) return "the card does not fit the picture";
    if (pictures.load(std::memory_order_acquire) == pictures_at_publish) return "no picture is being drawn";
    switch (held.load(std::memory_order_relaxed)) {
    case Wait::loading: return "the loading screen is up";
    case Wait::controllers: return "the controllers' screen, the users' page or the notice who is playing is up";
    case Wait::none: break;
    }
    return "the window pass has not put it on a picture";
}

// The log has one line for each thing that happens to a pop-up (EDEN_POPUP): taken, waiting and why, shown, its sound.
void Run(Options options) {
    Common::SetCurrentThreadName("AchievementPopup");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    std::fprintf(stderr, "EDEN_POPUP ready output=%d\n", options.output_height);
    // The font and the sound are read at the first event: most sessions have none.
    pe::gfx::Font font;
    std::vector<std::int16_t> sound;
    bool loaded = false, usable = false;
    pe::gfx::Image trophies;
    std::uint32_t pending = 0; // the card that is not on the screen yet
    std::uint32_t pictures_at_publish = 0;
    std::chrono::steady_clock::time_point published;
    const char* said = nullptr;
    while (!Stopping(std::chrono::milliseconds{pending ? 15 : 100})) {
        if (pending && shown.load(std::memory_order_acquire) == pending) {
            std::fprintf(stderr, "EDEN_POPUP shown n=%u frame=%u picture=%ux%u\n", pending,
                         shown_frame.load(std::memory_order_relaxed), picture_width.load(std::memory_order_relaxed),
                         picture_height.load(std::memory_order_relaxed));
            if (options.feel) options.feel();
            const char* why = !sound.empty() ? Play(sound) :
                              options.sound.empty() || options.gain <= 0 ? "off in the settings" :
                                                                           "its file could not be read";
            std::fprintf(stderr, "EDEN_POPUP sound n=%u %s%s\n", pending, why ? "not played: " : "played",
                         why ? why : "");
            pending = 0;
        } else if (pending && slot.Free()) {
            std::fprintf(stderr, "EDEN_POPUP gone n=%u never on the screen: %s\n", pending,
                         Holding(pending, pictures_at_publish));
            pending = 0;
        } else if (pending && std::chrono::steady_clock::now() - published >= std::chrono::seconds{1}) {
            const char* why = Holding(pending, pictures_at_publish);
            if (why != said)
                std::fprintf(stderr, "EDEN_POPUP waiting n=%u why=%s\n", pending, why);
            said = why;
        }
        Achievements::Event event;
        if (!slot.Free() || !Achievements::TakeEvent(event)) continue;
        const std::uint32_t number = serial.load(std::memory_order_relaxed) + 1;
        std::fprintf(stderr, "EDEN_POPUP taken n=%u name=\"%s\" found=%d\n", number, event.item.name.c_str(),
                     event.kind == Achievements::Event::Kind::found ? event.count : 0);
        if (!loaded) {
            loaded = true;
            std::string data;
            usable = pe::read_file(options.font, &data) && font.load(data);
            if (!usable) Report("achievements", "The pop-up's font could not be read");
            std::string drawn; // (without them: the medals)
            if (!options.trophies.empty() && pe::read_file(options.trophies, &drawn, 1u << 20))
                (void)pe::gfx::read_png({reinterpret_cast<const std::uint8_t*>(drawn.data()), drawn.size()}, 1024, &trophies);
            std::string file;
            if (!options.sound.empty() && options.gain > 0 && pe::read_file(options.sound, &file, 4u << 20)) {
                const auto wav = pe::audio::decode_wav(file);
                if (wav.ok())
                    for (const float sample : wav.samples)
                        sound.push_back(static_cast<std::int16_t>(
                            std::lround(std::clamp(sample * options.gain, -1.0f, 1.0f) * 32767.0f)));
            }
        }
        if (!usable) {
            std::fprintf(stderr, "EDEN_POPUP dropped n=%u: no font\n", number);
            continue;
        }
        card = pe::ui::draw_achievement_card(font, Words(font, event),
                                             static_cast<float>(options.output_height) / 1080.0f, trophies);
        serial.store(number, std::memory_order_release);
        pending = number;
        said = nullptr;
        pictures_at_publish = pictures.load(std::memory_order_acquire);
        published = std::chrono::steady_clock::now();
        slot.Publish();
        std::fprintf(stderr, "EDEN_POPUP card n=%u size=%ux%u\n", number, card.width, card.height);
    }
    if (pending && shown.load(std::memory_order_acquire) != pending)
        std::fprintf(stderr, "EDEN_POPUP gone n=%u never on the screen, the game ended: %s\n", pending,
                     Holding(pending, pictures_at_publish));
}

} // namespace

void Start(Options options) {
    Stop();
    Achievements::Event old;
    while (Achievements::TakeEvent(old)) {
    }
    // The card is drawn as the menu looks. (The menu is gone while a game runs.)
    pe::ui::look() = {options.large_text, options.high_contrast, options.reduce_motion};
    pe::ui::use_surfaces(options.surfaces, options.darker_colors);
    (void)pe::ui::use_theme(options.theme);
    pe::ui::use_accent(options.accent);
    calm = options.reduce_motion;
    pictures = 0;
    stopping = false;
    try {
        worker = std::thread(Run, std::move(options));
    } catch (const std::system_error&) {
        Report("achievements", "No thread for the pop-up");
    }
}

void Stop() {
    if (!worker.joinable()) return;
    stopping = true;
    worker.join();
    slot.Withdraw();
}

PopupPicture Next(double now, Wait blocked) {
    // One thread calls this: no read-modify-write needed.
    pictures.store(pictures.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    held.store(blocked, std::memory_order_relaxed);
    const float in = slot.Step(now, blocked != Wait::none);
    if (in < 0) return {};
    const std::uint32_t number = serial.load(std::memory_order_acquire);
    return {card.pixels.data(), card.width, card.height, number, calm.load(std::memory_order_relaxed) ? 1.0f : in};
}

void OnScreen(std::uint32_t number, bool drawn, std::uint32_t width, std::uint32_t height) {
    if (!drawn) {
        refused.store(number, std::memory_order_release);
        return;
    }
    if (shown.load(std::memory_order_relaxed) == number) return;
    shown_frame.store(pictures.load(std::memory_order_relaxed), std::memory_order_relaxed);
    picture_width.store(width, std::memory_order_relaxed);
    picture_height.store(height, std::memory_order_relaxed);
    shown.store(number, std::memory_order_release);
}

} // namespace Eden::Popup
