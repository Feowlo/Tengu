// SPDX-License-Identifier: GPL-3.0-or-later
#include "player_screen.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "diagnostics.h"
#include "display_refresh.h"
#include "pe/core/file.hpp"
#include "pe/gfx/image.hpp"
#include "pe/gfx/system_fonts.hpp"
#include "pe/ui/theme.hpp"
#include "pe/ui/prepare_page.hpp"
#include "player_window.h"

namespace Eden::PlayerScreen {
namespace {
using Clock = std::chrono::steady_clock;

Options options;
std::unique_ptr<pe::gfx::Font> font;                 // while the page is open
pe::ui::UserPictures decoded;                                      // likewise
// Two pictures: the drawing thread copies the newer one out (taken) before the older one is drawn over (Shown). Freed
// by that thread once the page is closed (Notice), as only it knows that it reads neither.
std::mutex pictures;                                  // for the vectors themselves, not their pixels
std::array<pe::ui::CardImage, 2> cards;
std::atomic<bool> kept{false};                        // there are some
std::uint32_t number = 0;                             // of the newest, Show's side
std::atomic<std::uint32_t> serial{0}, taken{0};       // 0: closed
Clock::time_point shown_at{};

// The notice. Greet writes it before `greeting` says so; from then on it is the drawing thread's.
enum class Greeting : int { none, ready, up, after };
std::atomic<Greeting> greeting{Greeting::none};
pe::ui::CardImage notice;
std::uint32_t notice_number = 0;
double notice_at = 0;
constexpr double kNoticeSeconds = 3.0, kFade = 0.25, kAfter = 0.6;

double Now() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

std::unique_ptr<pe::gfx::Font> LoadFont() {
    auto loaded = std::make_unique<pe::gfx::Font>();
    std::string data;
    if (!pe::read_file(options.font, &data) || !loaded->load(data)) {
        Report("players", "The font of the users' page could not be read");
        return nullptr;
    }
    for (const std::string& folder : pe::gfx::system_font_folders()) {
        auto files = pe::gfx::system_font_files(folder, options.language);
        if (files.empty()) continue;
        loaded->use_system_fonts(std::move(files), options.language);
        break;
    }
    return loaded;
}

// As the menu looks. (The menu is gone while a game runs.)
void Look() {
    pe::ui::look() = {options.large_text, options.high_contrast, options.reduce_motion};
    pe::ui::use_surfaces(options.surfaces, options.darker_colors);
    (void)pe::ui::use_theme(options.theme);
    pe::ui::use_accent(options.accent);
}
} // namespace

void Setup(Options value) { options = std::move(value); }

void Greet(const std::string& name, const std::string& picture) {
    greeting.store(Greeting::none, std::memory_order_release); // (no picture is drawn before a session's first)
    const auto with = LoadFont();
    if (!with) return;
    Look();
    pe::gfx::Image image;
    (void)pe::gfx::load_jpeg(picture, &image);
    notice = pe::ui::draw_user_notice(*with, name, image, static_cast<float>(Display::output_height.load()) / 1080.0f);
    ++notice_number;
    greeting.store(Greeting::ready, std::memory_order_release);
}

void Dismiss() { greeting.store(Greeting::none, std::memory_order_release); } // (its few pixels stay until the next one)

bool CanShow() {
    if (!PadScreen::drawable.load()) return false;
    font = LoadFont();
    return font != nullptr;
}

namespace {
void Put(pe::ui::CardImage drawn) {
    ++number;
    const std::lock_guard lock(pictures);
    cards[number & 1] = std::move(drawn);
    kept = true;
    shown_at = Clock::now();
    serial.store(kSerial | number, std::memory_order_release);
}
} // namespace

void Show(const pe::ui::UserPage& page) {
    if (!font) return;
    Look();
    Put(pe::ui::draw_user_picture(page, *font, decoded));
}

void ShowPreparing(int thousandths, int seconds) {
    if (!font) return;
    Look();
    Put(pe::ui::draw_prepare_picture(*font, thousandths, seconds));
}

bool Shown() {
    const std::uint32_t now = serial.load(std::memory_order_relaxed);
    if (now == 0 || taken.load(std::memory_order_acquire) == now) return true;
    return Clock::now() - shown_at > std::chrono::milliseconds{250}; // no pictures are drawn: nobody reads it
}

void Hide() {
    serial.store(0, std::memory_order_release);
    font.reset();
    decoded = {};
}

PopupPicture Page() {
    const std::uint32_t now = serial.load(std::memory_order_acquire);
    if (now == 0) return {};
    const std::lock_guard lock(pictures);
    const auto& card = cards[now & 1];
    return {card.pixels.data(), card.width, card.height, now, 1.0f, PopupPlace::page};
}

PopupPicture Notice(bool loading, bool& busy) {
    if (kept.load(std::memory_order_relaxed) && serial.load(std::memory_order_acquire) == 0) {
        const std::lock_guard lock(pictures);
        if (serial.load(std::memory_order_acquire) == 0) {
            cards = {};
            kept = false;
        }
    }
    const Greeting state = greeting.load(std::memory_order_acquire);
    if (state == Greeting::none) return {};
    busy = true;
    if (loading) return {};
    const double now = Now();
    if (state == Greeting::ready) {
        notice_at = now;
        greeting.store(Greeting::up, std::memory_order_relaxed);
        // A picture that stands still is drawn again meanwhile, or the notice would stay on it.
        PadScreen::repaint_until_ms.store(PadScreen::NowMs() + static_cast<std::int64_t>((kNoticeSeconds + 0.5) * 1000),
                                          std::memory_order_relaxed);
    }
    const double age = now - notice_at;
    if (age >= kNoticeSeconds + kAfter) {
        // (The frames in flight are done with the window pass's copy: another picture may come.)
        notice = {};
        greeting.store(Greeting::none, std::memory_order_relaxed);
        busy = false;
        return {};
    }
    if (age >= kNoticeSeconds) return {};
    const double alpha = options.reduce_motion ? 1.0 : std::clamp(std::min(age, kNoticeSeconds - age) / kFade, 0.0, 1.0);
    return {notice.pixels.data(), notice.width, notice.height, kNotice | notice_number, 1.0f, PopupPlace::top_left, static_cast<float>(alpha)};
}

void OnScreen(std::uint32_t which, bool drawn) {
    if (which & kSerial) taken.store(which, std::memory_order_release);
    else if (!drawn) greeting.store(Greeting::none, std::memory_order_relaxed); // no room for it
}

void Attach(PlayerHost& host) {
    host.can_show = CanShow;
    host.show = Show;
    host.shown = Shown;
    host.hide = Hide;
}
} // namespace Eden::PlayerScreen
