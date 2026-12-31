// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher on the console: its display, sound and controller, and the frame loop around
// pe::ui::Launcher. Everything here is created when the launcher appears and gone before a game
// starts: the game's own window takes over the screen. The music fades out first, and its threads,
// decoders and buffers go with the rest.
#include "frontend.h"

#include "app_name.h"
#include "assets_dir.h"
#include "audio_out_init.h"
#include "boot_trace.h"
#include "player_screen.h"
#include "player_window.h"
#include "closing.h"
#include "console_moves.h"
#include "diagnostics.h"
#include "eden_services.h"
#include "update_notice.h"
#include "pe/core/frame_pace.hpp"
#include "menu_overlay.h"
#include "menu_pace.h"
#include "menu_power.h"
#include "pe/audio/music.hpp"
#include "pe/audio/sounds.hpp"
#include "pe/audio/wav.hpp"
#include "pe/core/file.hpp"
#include "pe/core/strings.hpp"
#include "pe/gfx/figure_file.hpp"
#include "pe/gfx/figure_trial.hpp"
#include "pe/gfx/gl_batch.hpp"
#include "pe/gfx/kept_screen.hpp"
#include "pe/gfx/system_fonts.hpp"
#include "pe/platform/audio_out.hpp"
#include "pe/platform/display_egl.hpp"
#include "pe/platform/menu_rumble.hpp"
#include "pe/ui/launcher.hpp"
#include "pe/ui/start_animation.hpp"
#include "pe/ui/tokens.hpp"
#include "radio_input.h"
#include "ps5_system_language.hpp"
// The runner's file-driven launcher input and captures (compat-input.txt, ui-capture.txt): in builds for testing
// alone (EDEN_SCRIPTED_INPUT, headless/CMakeLists.txt), never in a published one.
#ifdef MKW_DIAGNOSTIC_INPUT
#define EDEN_LAUNCHER_REMOTE 1
#else
#define EDEN_LAUNCHER_REMOTE 0
#endif
#if defined(EDEN_DEV_ROM_ID) || EDEN_LAUNCHER_REMOTE
#include "crash_trigger.h"
#include "development_input.h"
#include "stop_limit.h"
#include "system_keyboard.h"
#include <atomic>
#include <thread>
#include <cerrno>
#include <fstream>
#include <map>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <pthread.h>
#include <string>
#include <utility>
#include <vector>

extern "C" int sceKernelUsleep(std::uint32_t microseconds);
extern "C" int sceSystemServiceHideSplashScreen(void);
// The app's state as the system sees it (libSceSystemService): whether it is in the background,
// behind the PS5's own screens. The fields the music reads; the rest is room the system fills.
struct SystemServiceStatus {
    std::int32_t event_count;
    bool system_ui_overlaid;
    bool in_background;
    bool cpu_mode7_normal;
    bool live_streaming;
    bool out_of_vr_play_area;
    std::uint8_t reserved[251];
};
extern "C" int sceSystemServiceGetStatus(SystemServiceStatus* status);

namespace {

using Clock = std::chrono::steady_clock;
// The page the last game was started from, and the page the next launcher opens on (frontend.h).
bool launched_from_library = false;
bool open_library_next = false;
std::string ask_version_next; // EglantinePS5AskVersionNext
struct AskMemory {            // EglantinePS5AskMemoryNext, EglantinePS5StartedShortOfMemory
    std::string file;
    long free_mib = 0, wanted_mib = 0;
    bool started = false;
} ask_memory;
bool restart_wanted = false; // EglantinePS5RestartWanted
// The first launcher of the process is the app opening, unless the process was started to carry
// on after a game (headless/fresh_start.h): then it is the launcher coming back from that game.
bool app_opening = true;
// Set once the start animation has played ("Who's playing?" came first), or a game starts
// without the launcher first (EglantinePS5NoStartAnimation).
bool start_animation_off = false;

// Whether the app is opening and its start animation is due (EDEN_START_ANIMATION,
// pe/ui/start_animation.hpp start_allowed).
bool StartAnimationDue(bool opening) {
    return opening && !start_animation_off &&
           pe::ui::start_allowed(std::getenv("EDEN_START_ANIMATION"),
                                 Eden::FileExists(Eden::AppFile("compat-input.txt")) ||
                                     Eden::FileExists(Eden::AppFile("ui-capture.txt")));
}

// The start animation's files (ui/art/logo), read beside the launcher's first steps.
struct StartFiles {
    pe::ui::StartAnimation animation;
    pe::gfx::Image atlas; // empty: a file is missing or bad, and the launcher opens as without it
    pe::audio::DecodedWav sound; // what is heard with it (tools/launcher/make-start-sound.py); empty: nothing
};

StartFiles ReadStartFiles() {
    const std::string table = Eden::AppFile("ui/art/logo/start.txt"), picture = Eden::AppFile("ui/art/logo/start-atlas.png");
    StartFiles files;
    if (std::string wav; pe::read_file(Eden::AppFile("ui/sounds/start_01.wav"), &wav, 4u << 20))
        files.sound = pe::audio::decode_wav(wav);
    std::string text, png;
    if (!pe::read_file(table, &text, 1u << 16) || !files.animation.parse(text) ||
        !pe::read_file(picture, &png, 8u << 20) ||
        !pe::gfx::read_png({reinterpret_cast<const std::uint8_t*>(png.data()), png.size()}, 4096, &files.atlas) ||
        !files.animation.fits(files.atlas.width, files.atlas.height))
        files.atlas = {};
    return files;
}

// The animation as it plays over the launcher's first page; `texture` 0: none.
struct StartScreen {
    pe::ui::StartAnimation animation;
    pe::ui::StartRun run;
    std::vector<pe::ui::StartQuad> quads;
    std::uint32_t texture = 0;
    int width = 0, height = 0;
    // Its sound: kept until the mixer is gone, which may still be playing its end.
    pe::audio::DecodedWav sound;
    pe::audio::Clip clip;
    bool heard = false, cut = false;

    bool showing() const { return texture != 0; }
    void open(pe::gfx::GlBatch& batch, StartFiles files, bool still) {
        if (files.atlas.empty()) return;
        texture = batch.create_texture(files.atlas.width, files.atlas.height, files.atlas.rgba.data());
        width = files.atlas.width;
        height = files.atlas.height;
        animation = std::move(files.animation);
        run = {.length = animation.length, .still = still};
        if (files.sound.ok() && !still) sound = std::move(files.sound);
        std::fprintf(stderr, "EDEN_START open %dx%d still=%d\n", width, height, still);
    }
    // The sound (mixer null: none) begins with the pictures, as far in as they are by then: the first ones may be
    // slow, and a step is never longer than 0.05 s. A press that ends the animation ends it too.
    void step(float dt, bool ready, pe::audio::Mixer* mixer, float gain) {
        run.step(dt, ready);
        if (mixer == nullptr) return;
        const bool skipped = run.leaving && run.time < run.length;
        if (!heard && !skipped && sound.frames != 0 && dt < 0.04f) {
            const std::size_t from = static_cast<std::size_t>(run.time * 48000.0f);
            heard = true;
            if (from >= sound.frames) return;
            clip = {sound.samples.data() + 2 * from, sound.frames - from};
            mixer->set_bus_gain(pe::audio::Bus::sfx, gain);
            mixer->play_clip(&clip, {.bus = pe::audio::Bus::sfx});
        } else if (heard && skipped && !cut) {
            cut = true;
            mixer->set_bus_gain(pe::audio::Bus::sfx, 0.0f);
        }
    }
    void draw(pe::gfx::DrawList& list) {
        pe::ui::draw_start(list, animation, texture, width, height, run.shown_time(), run.opacity(), &quads);
    }
    void close(pe::gfx::GlBatch& batch) {
        if (texture == 0) return;
        std::fprintf(stderr, "EDEN_START close after %.2f s of %.2f (fade %.2f)\n", static_cast<double>(run.time),
                     static_cast<double>(run.length), static_cast<double>(run.fade));
        batch.delete_texture(texture);
        texture = 0;
        animation = {};
        quads = {};
    }
};

// The launcher draws at the size of Settings > Video > Output resolution (settings_store.h,
// kOutputKeys); the console scales it to the TV. *output names the size that opened: 1080p when
// the chosen one did not.
bool OpenDisplay(pe::ps5::Display& display, int* output) {
    if (display.open(Eden::kOutputWidth[*output], Eden::kOutputHeight[*output])) return true;
    if (*output == 0) return false;
    *output = 0;
    return display.open(Eden::kOutputWidth[0], Eden::kOutputHeight[0]);
}

// The controller's keys arrive in the launcher's order.
static_assert(static_cast<int>(pe::ui::Key::cross) == RADIO_INPUT_CROSS &&
              static_cast<int>(pe::ui::Key::options) == RADIO_INPUT_OPTIONS &&
              static_cast<int>(pe::ui::Key::right) == RADIO_INPUT_RIGHT &&
              static_cast<int>(pe::ui::Key::r2) == RADIO_INPUT_R2 &&
              static_cast<int>(pe::ui::Key::touchpad) == RADIO_INPUT_TOUCHPAD);

long long Milliseconds(Clock::duration value) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(value).count();
}

// Menu sound level 0-100 as a gain: quiet steps stay audible, the top is full level.
float MenuGain(int volume) {
    const float level = static_cast<float>(std::clamp(volume, 0, 100)) / 100.0f;
    return level * level;
}

// The music's: louder than the sounds at the same level, so that it isn't lost behind games and the PS5's own; Home's a little less.
float MusicGain(int volume, bool home) {
    return std::min(1.0f, MenuGain(volume) * (home ? 1.35f : 1.6f));
}

// The pieces found when the launcher opened ("" nowhere: FindMusic): the PS5's Settings and setup
// music, the app's tile music and its bundled pieces (by their name in the app,
// tok::MusicPiece::file); and the player's own Home music, looked for when it is chosen or tried.
struct MusicFiles {
    std::string settings, setup, theme, own;
    std::map<std::string_view, std::string> bundled;
};

// What to play (no file: silence; several: one after another) and the gain its samples are scaled by.
struct Piece {
    std::vector<std::string> files;
    float gain = 1.0f;
};

// One file, or silence for "" (not found).
Piece OneFile(const std::string& file, float gain) {
    if (file.empty()) return {};
    return {{file}, gain};
}

// The file of a choice of Settings > Audio; `missing` stands in for a bundled one that is not there.
Piece PieceOf(const pe::ui::tok::MusicPiece& choice, const MusicFiles& found, const Piece& missing) {
    namespace tok = pe::ui::tok;
    switch (choice.from) {
    case tok::MusicFrom::bundled: {
        const auto file = found.bundled.find(choice.file);
        if (file == found.bundled.end() || file->second.empty()) return missing;
        return OneFile(file->second, tok::kBundledMusicGain);
    }
    case tok::MusicFrom::ps5_settings: return OneFile(found.settings, tok::kPs5SettingsMusicGain);
    case tok::MusicFrom::ps5_setup: return OneFile(found.setup, tok::kPs5SetupMusicGain);
    case tok::MusicFrom::own: return OneFile(found.own, 1.0f);
    }
    return {};
}

template <std::size_t N>
const pe::ui::tok::MusicPiece& ChoiceAt(const std::array<pe::ui::tok::MusicPiece, N>& pieces, int index) {
    return pieces[static_cast<std::size_t>(std::clamp(index, 0, static_cast<int>(N) - 1))];
}

// The row `index` of a list by itself (a piece of the app's follows itself). Where a bundled file
// is missing: the tile's music on Home, the PS5's Settings music in the menus.
Piece HomeRow(int index, const MusicFiles& found) {
    return PieceOf(ChoiceAt(pe::ui::tok::kHomeMusic, index), found,
                   OneFile(found.theme, pe::ui::tok::kThemeMusicGain));
}

Piece MenuRow(int index, const MusicFiles& found) {
    return PieceOf(ChoiceAt(pe::ui::tok::kMenuMusic, index), found,
                   OneFile(found.settings, pe::ui::tok::kPs5SettingsMusicGain));
}

// A place's music: the pieces ticked, one after another (those of their files that are there);
// with none ticked the row on alone, or silence.
template <std::size_t N>
Piece Chosen(const std::array<pe::ui::tok::MusicPiece, N>& table, Piece (*row)(int, const MusicFiles&),
             int pieces, int alone, const MusicFiles& found, const Piece& missing) {
    if (pieces == 0) return alone < pe::ui::tok::kMusicPieces ? Piece{} : row(alone, found);
    Piece set{{}, pe::ui::tok::kBundledMusicGain};
    for (int i = 0; i < pe::ui::tok::kMusicPieces; ++i) {
        if (!(pieces & (1 << i))) continue;
        if (const auto file = found.bundled.find(table[i].file); file != found.bundled.end() && !file->second.empty())
            set.files.push_back(file->second);
    }
    return set.files.empty() ? missing : set;
}

// What to hear and what to keep waiting: the page's music and the other place's or, while a list
// of music is open in Settings, the piece highlighted there with the page's own kept for after.
// The same piece for Home and the menus is one, and plays on across the pages.
void MusicWanted(const pe::ui::Launcher& launcher, const MusicFiles& found,
                 pe::audio::LauncherMusic::Want* want) {
    const Piece home = Chosen(pe::ui::tok::kHomeMusic, HomeRow, launcher.home_pieces(), launcher.home_music(),
                              found, OneFile(found.theme, pe::ui::tok::kThemeMusicGain));
    const Piece menu = Chosen(pe::ui::tok::kMenuMusic, MenuRow, launcher.menu_pieces(), launcher.menu_music(),
                              found, OneFile(found.settings, pe::ui::tok::kPs5SettingsMusicGain));
    const bool on_home = launcher.on_home_page();
    Piece play = on_home ? home : menu;
    Piece keep = on_home ? menu : home;
    const pe::ui::MusicPreview preview = launcher.music_preview();
    want->preview = preview.row != pe::ui::MusicRow::none;
    if (want->preview) {
        if (!play.files.empty()) keep = play;
        play = preview.row == pe::ui::MusicRow::home ? HomeRow(preview.choice, found)
                                                     : MenuRow(preview.choice, found);
    }
    want->play = play.files;
    want->play_gain = play.gain;
    want->keep = keep.files;
    want->keep_gain = keep.gain;
}

// A piece: the first of paths that can be read ("" none). The log names the file used, or every
// place it was looked for and why it was not there.
std::string FindMusic(const char* name, const std::vector<std::string>& paths) {
    std::string tried;
    for (const std::string& path : paths) {
        if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
            std::fclose(file);
            std::fprintf(stderr, "EDEN_MUSIC file %s: %s\n", name, path.c_str());
            return path;
        }
        tried += (tried.empty() ? "" : ", ") + path + " (" + std::strerror(errno) + ")";
    }
    std::fprintf(stderr, "EDEN_MUSIC file %s: missing: %s\n", name, tried.c_str());
    return {};
}

// One of the PS5's own pieces: in the first of tok::kPs5MusicFolders that has it.
std::string PS5Music(const char* name) {
    std::vector<std::string> paths;
    for (const char* folder : pe::ui::tok::kPs5MusicFolders) paths.push_back((folder[0] == '/' ? std::string{folder} : Eden::DataDir() + "/" + folder) + "/" + name);
    return FindMusic(name, paths);
}

// The app's own theme: tok::kThemeMusic, else in the app's folder as the launcher finds it.
std::string ThemeMusic() {
    std::vector<std::string> paths{pe::ui::tok::kThemeMusic};
    if (const std::string in_app = Eden::AppFile(pe::ui::tok::kThemeMusicInApp); in_app != paths.front())
        paths.push_back(in_app);
    return FindMusic("snd0.at9", paths);
}

// The player's own Home music: the first of tok::kOwnHomeMusic that is there ("" none).
std::string OwnHomeMusic() {
    for (const char* file : pe::ui::tok::kOwnHomeMusic)
        if (const std::string path = Eden::DataDir() + "/" + file; Eden::FileExists(path)) return path;
    return {};
}

std::string language_tag; // the one in use, once LoadLanguage ran

// The launcher speaks the console's language when the app has a catalog for it
// (ui/lang/<tag>.po, tags as in third_party/ps5_system_language.hpp), and English otherwise.
// language.txt in the app's folder, holding a tag, chooses another one ("en-US": English).
//
// Montserrat has Latin and Cyrillic letters. The other scripts (Japanese, Korean, Chinese, Greek,
// Thai, Arabic: in the launcher's own text, a game's title or a file name) are drawn with the
// console's own fonts, which the font is told of here every time the launcher opens. A catalog
// those fonts cannot draw in full is not used: English is better than missing letters.
void LoadLanguage(pe::gfx::Font& font) {
    static bool loaded = false;
    std::string& tag = language_tag;
    const bool first = !std::exchange(loaded, true);
    int system_language = -1;
    int rc = 0;
    if (first) {
        rc = sceSystemServiceParamGetInt(ps5::i18n::kSystemLanguageParameter, &system_language);
        tag = rc == 0 ? ps5::i18n::language_tag(system_language) : ps5::i18n::kFallbackLanguage;
        std::string chosen;
        if (pe::read_file(Eden::AppFile("language.txt"), &chosen, 64)) {
            while (!chosen.empty() && static_cast<unsigned char>(chosen.back()) <= ' ') chosen.pop_back();
            if (!chosen.empty()) tag = chosen;
        }
    }
    std::string folder = "none";
    std::size_t files = 0;
    for (const std::string& candidate : pe::gfx::system_font_folders()) {
        std::vector<std::string> found = pe::gfx::system_font_files(candidate, tag);
        if (found.empty()) continue;
        folder = candidate;
        files = found.size();
        font.use_system_fonts(std::move(found), tag);
        break;
    }
    if (!first) return;
    std::string catalog = "none";
    std::size_t texts = 0;
    for (const std::string& candidate : pe::catalog_candidates(tag)) {
        std::string po;
        if (!pe::read_file(Eden::AppFile("ui/lang/" + candidate + ".po"), &po, 1u << 20)) continue;
        texts = pe::catalog().load(po);
        catalog = candidate;
        break;
    }
    if (texts != 0 && !pe::catalog().every([&font](std::string_view text) { return font.can_draw(text); })) {
        pe::catalog().clear();
        catalog += " (not used: no font for it)";
        texts = 0;
    }
    std::fprintf(stderr, "EDEN_LANGUAGE system=%d rc=0x%x tag=%s catalog=%s texts=%zu\n", system_language,
                 static_cast<unsigned>(rc), tag.c_str(), catalog.c_str(), texts);
    std::fprintf(stderr, "EDEN_FONTS folder=%s files=%zu read=%s\n", folder.c_str(), files,
                 font.system_fonts_read().c_str());
    // For a report from another console: what is shown depends on both.
    Eden::BootTrace::Line("system language %s (%d, rc %#x), menu texts %s; console fonts: %zu in %s", tag.c_str(),
                          system_language, static_cast<unsigned>(rc), catalog.c_str(), files, folder.c_str());
}

#if defined(EDEN_DEV_ROM_ID) || EDEN_LAUNCHER_REMOTE
// The PS5 keyboard, open for six seconds.
void TestKeyboard() {
    std::atomic<bool> stop{false};
    std::thread closer([&stop] {
        std::this_thread::sleep_for(std::chrono::seconds(6));
        stop = true;
    });
    Eden::TextRequest request;
    request.title = u"" EDEN_APP_NAME;
    request.initial = u"Eden";
    request.max_length = 16;
    const Eden::TextAnswer answer = Eden::AskSystemKeyboard(request, stop);
    closer.join();
    std::fprintf(stderr, "EDEN_DEV_KEYBOARD outcome=%d length=%zu\n",
                 static_cast<int>(answer.outcome), answer.text.size());
}

// The frame as drawn, bottom row first: a 24-bit BMP for the development runner.
int SaveCapture(const std::string& path, int width, int height) {
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    const std::uint32_t row = (static_cast<std::uint32_t>(width) * 3 + 3) & ~3u;
    const std::uint32_t size = 54 + row * static_cast<std::uint32_t>(height);
    unsigned char header[54]{'B', 'M'};
    const auto put = [&](int at, std::uint32_t value) {
        for (int i = 0; i < 4; ++i) header[at + i] = static_cast<unsigned char>(value >> (8 * i));
    };
    put(2, size);
    put(10, 54);
    put(14, 40);
    put(18, static_cast<std::uint32_t>(width));
    put(22, static_cast<std::uint32_t>(height));
    header[26] = 1;
    header[28] = 24;
    put(34, size - 54);
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) return -1;
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
    std::vector<unsigned char> line(row);
    for (int y = 0; ok && y < height; ++y) {
        const unsigned char* in = pixels.data() + static_cast<std::size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            line[static_cast<std::size_t>(x) * 3 + 0] = in[x * 4 + 2];
            line[static_cast<std::size_t>(x) * 3 + 1] = in[x * 4 + 1];
            line[static_cast<std::size_t>(x) * 3 + 2] = in[x * 4 + 0];
        }
        ok = std::fwrite(line.data(), 1, line.size(), file) == line.size();
    }
    return std::fclose(file) == 0 && ok ? 0 : -1;
}
#endif

// Whether the app is in the background, behind the PS5's own screens. Asked twice a second, and at every look meanwhile.
class Background {
public:
    void Ask(Clock::time_point now) {
        if (!background_ && now < next_) return;
        next_ = now + std::chrono::milliseconds(500);
        SystemServiceStatus status{};
        const int rc = sceSystemServiceGetStatus(&status);
        background_ = rc == 0 && status.in_background;
        const int seen = rc == 0 ? status.system_ui_overlaid + 2 * status.in_background : -2;
        if (std::exchange(seen_, seen) == seen) return;
        if (rc == 0)
            std::fprintf(stderr, "EDEN_MENU status: overlaid=%d background=%d\n", status.system_ui_overlaid, status.in_background);
        else
            std::fprintf(stderr, "EDEN_MENU status: sceSystemServiceGetStatus failed (%#x)\n", static_cast<unsigned>(rc));
    }
    bool Now() const { return background_; }

private:
    Clock::time_point next_{};
    bool background_ = false;
    int seen_ = -1;  // the last status logged: overlaid + 2 * background
};

double Seconds(Clock::time_point moment) { return std::chrono::duration<double>(moment.time_since_epoch()).count(); }

// Sleeps until `next`, or until a button is pressed: the controller is asked all along (not while a test's script holds
// the buttons itself: `ask` false).
void RestUntil(double next, bool ask) {
    for (;;) {
        const double left = next - Seconds(Clock::now());
        if (left <= 0.0) return;
        sceKernelUsleep(static_cast<std::uint32_t>(std::min(left, 0.004) * 1e6));
        if (ask) radio_input_poll();
        if (radio_input_waiting()) return;
    }
}

std::string RunApp(const std::string& launch_error, bool first_start, Eden::Multiplayer::RoomClient& rooms) {
    const auto opened = Clock::now();
    // What Settings > Video asks for, and what opened.
    int output = std::clamp(Eden::LoadPreferences().output, 0, static_cast<int>(std::size(Eden::kOutputKeys)) - 1);
    int output_open = output;
    // After a game (closing.h): the closing screen's own thread gives the display back first.
    Eden::ClosingScreen::Stop();
    pe::ps5::Display display;
    if (!OpenDisplay(display, &output_open)) {
        Eden::Report("menu video failure", pe::ps5::egl_error_name(display.last_error()));
        if (const std::string close = Eden::Closing::Finish("launcher failed"); !close.empty())
            Eden::Report("close", close.c_str());
        return {};
    }
    Eden::Closing::Step("launcher display open");
    // The start animation (pe/ui/start_animation.hpp): only when the app opens on the launcher.
    std::future<StartFiles> start_files;
    if (launch_error.empty() && StartAnimationDue(first_start))
        start_files = std::async(std::launch::async, ReadStartFiles);
    // Something on screen at once: after a game the closing screen, which turns on between the
    // steps below until the launcher is ready (closing.h); else the launcher's own dark. Then the
    // first real frame. Each picture comes with the step just done, for the close's line.
    const auto closing_picture = [](const char* step) {
        Eden::Closing::Step(step);
        (void)Eden::ClosingScreen::DrawOnCurrent();
    };
    if (!Eden::ClosingScreen::DrawOnCurrent()) {
        glClearColor(0.024f, 0.035f, 0.039f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        display.swap();
    }
    sceSystemServiceHideSplashScreen();

    std::string selected_game;
    {
        pe::gfx::GlBatch batch;
        pe::gfx::Font font;
        std::string font_data;
        const std::string font_path = Eden::AppFile("ui/fonts/montserrat-medium.pefont");
        const bool shaders = batch.init();
        const bool font_read = shaders && pe::read_file(font_path, &font_data);
        const bool ready = font_read && font.load(font_data);
        if (!ready) {
            const std::string why = !shaders ? std::string{"The launcher's shaders could not be built"} :
                !font_read ? "The launcher's font could not be read: " + font_path + " (" + std::strerror(errno) + ")" :
                "The launcher's font is damaged: " + font_path + " (" + std::to_string(font_data.size()) + " bytes)";
            Eden::Report("menu failure", why.c_str());
            Eden::ClosingScreen::ReleaseOnCurrent();
            if (const std::string close = Eden::Closing::Finish("launcher failed"); !close.empty())
                Eden::Report("close", close.c_str());
            glClearColor(0.7f, 0.08f, 0.16f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            display.swap();
            batch.release();
            display.close();
            return {};
        }
        LoadLanguage(font);
        closing_picture("launcher shaders and font");
        // Its first picture stands while the launcher gets ready; it moves once frames flow.
        StartScreen start;
        if (start_files.valid()) start.open(batch, start_files.get(), Eden::LoadPreferences().reduce_motion);
        if (start.showing()) {
            pe::gfx::DrawList first;
            start.draw(first);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            batch.draw(first, pe::gfx::fit_viewport(display.width(), display.height()), display.width(),
                       display.height());
            display.swap();
        }
        std::uint32_t font_texture = batch.create_font_texture(font);
        const pe::ui::Fonts fonts{&font, font_texture};

        Eden::Report("setup", "Checking supplied keys and firmware");
        EdenServices services(launch_error, rooms);
        closing_picture("launcher services (keys check)");
        pe::ui::Textures textures(batch, services);
        if (!textures.load_art(Eden::AppFile("ui")))
            Eden::Report("menu", "Launcher art is incomplete; check the app's ui/art folder");
        textures.set_output_scale(static_cast<float>(display.width()) / 1920.0f);
        closing_picture("launcher art");

        // Sound: its own thread feeds the console's audio port from the mixer.
        auto mixer = std::make_unique<pe::audio::Mixer>();
        // One bank per sound set (Settings > Audio > Interface sounds): the one in use is read
        // once the launcher has the preferences, another the first time it is chosen. A bank is
        // never emptied while the launcher runs: the mixer may still be playing from it.
        constexpr std::size_t kSets = pe::ui::tok::kSoundSets.size();
        std::array<pe::audio::SoundBank, kSets> sound_banks;
        std::array<bool, kSets> sound_bank_read{};
        std::size_t sound_set = 0;
        int sound_files = 0;
        const auto use_sound_set = [&](std::size_t set) {
            if (!sound_bank_read[set]) {
                std::vector<std::string> sound_errors;
                sound_files = sound_banks[set].load(Eden::AppFile(pe::ui::tok::kSoundSets[set].folder), &sound_errors);
                for (const auto& error : sound_errors) Eden::Report("menu sound", error.c_str());
                sound_bank_read[set] = true;
            }
            sound_set = set;
        };
        // The music (pe/audio/music.hpp) is made before the audio port, so that it goes after it.
        std::unique_ptr<pe::audio::LauncherMusic> music;
        pe::ps5::AudioOut audio;
        const bool audio_ready = Eden::AudioOutReady() && audio.start(*mixer);
        if (!audio_ready) Eden::Report("menu sound", "Audio output is not available; the launcher stays silent");
        const Eden::ConsoleSounds::Reading console_moves(audio_ready);

        const bool input_ready = radio_input_init();
        if (!input_ready) Eden::Report("menu failure", "The controller could not be opened");
        // Is there a newer release? Asked when the app opens; after a game only when the last
        // answer is old. On a thread of its own; the launcher shows the answer when it comes.
        Eden::UpdateNotice::Start(Eden::Settings::LoadAppWide(Eden::SettingsFile()).update_channel, first_start);
        pe::ui::Launcher launcher(services, textures, fonts, first_start);
        if (std::exchange(open_library_next, false)) launcher.open_on_library();
        if (!ask_version_next.empty()) launcher.ask_version(std::exchange(ask_version_next, {}));
        if (!ask_memory.file.empty()) launcher.ask_start_memory(std::exchange(ask_memory.file, {}), ask_memory.free_mib, ask_memory.wanted_mib);
        int menu_volume = launcher.menu_volume();
        mixer->set_bus_gain(pe::audio::Bus::ui, MenuGain(menu_volume));
        use_sound_set(pe::ui::tok::sound_set_index(launcher.interface_sounds()));
        // The music (Settings > Audio): the app's own pieces (ui/music), the PS5's (read from the
        // console's system files, never shipped) or the player's. Each decodes on a thread of its
        // own; a piece that cannot be decoded is just not heard.
        int music_volume = launcher.music_volume();
        bool own_wanted = false;
        pe::audio::LauncherMusic::Want music_want;
        bool music_home_page = launcher.on_home_page();
        MusicFiles found_music;
        if (audio_ready) {
            music = std::make_unique<pe::audio::LauncherMusic>(*mixer);
            found_music.settings = PS5Music(pe::ui::tok::kPs5SettingsMusic);
            found_music.setup = PS5Music(pe::ui::tok::kPs5SetupMusic);
            found_music.theme = ThemeMusic();
            const auto find_bundled = [&found_music](const auto& pieces) {
                for (const pe::ui::tok::MusicPiece& piece : pieces)
                    if (piece.file != nullptr)
                        found_music.bundled[piece.file] = FindMusic(piece.file, {Eden::AppFile(piece.file)});
            };
            find_bundled(pe::ui::tok::kHomeMusic);
            find_bundled(pe::ui::tok::kMenuMusic);
            mixer->set_bus_gain(pe::audio::Bus::music, MusicGain(music_volume, music_home_page));
            std::fprintf(stderr, "EDEN_MUSIC start: menu pieces %d music %d, home pieces %d music %d, volume %d, page=%s\n",
                         launcher.menu_pieces(), launcher.menu_music(), launcher.home_pieces(),
                         launcher.home_music(), music_volume, music_home_page ? "home" : "menu");
        }
        closing_picture("launcher sounds");
        // The cues in the controller too (Settings > Controls > Menu vibration), on the pad that drives
        // the menu. Closed again before that pad is, so before a game opens either (menu_rumble.hpp).
        pe::ps5::MenuRumble rumble;
        const auto rumble_strength = [&launcher] {
            return static_cast<pe::audio::FeelStrength>(std::clamp(launcher.menu_rumble(), 0, 3));
        };
        if (std::int32_t user = -1, pad = -1;
            Eden::AudioOutReady() && input_ready && radio_input_menu_pad(&user, &pad))
            rumble.start(user, pad, rumble_strength());
        // The close ends with the launcher ready: its pictures' context goes, and its line (closing.h).
        Eden::ClosingScreen::ReleaseOnCurrent();
        if (const std::string close = Eden::Closing::Finish("launcher ready"); !close.empty())
            Eden::Report("close", close.c_str());
        std::fprintf(stderr, "EDEN_LAUNCHER display=%dx%d sounds=%d audio=%d ready_ms=%lld\n", display.width(),
                     display.height(), sound_files, audio_ready, Milliseconds(Clock::now() - opened));

        bool running = input_ready;
        // Cues of the page under the start animation, played when it begins to fade.
        std::vector<pe::audio::CueEvent> held_cues;
#if EDEN_LAUNCHER_REMOTE
        const char* const start_switch = std::getenv("EDEN_START_ANIMATION");
        const bool start_forced = start_switch != nullptr && start_switch[0] == '1';
#endif
#if defined(EDEN_DEV_ROM_ID) || EDEN_LAUNCHER_REMOTE
        static Eden::DevelopmentInput development_input;
        unsigned development_poll = 0;
        // A capture waits for the screen to settle after the input that asked for it.
        // The first one, at the launcher's opening: after so many frames as ui-capture.txt says (2 or more).
        int capture_wait = 60;
        if (int frames = 0; std::ifstream(Eden::AppFile("ui-capture.txt")) >> frames && frames > 1)
            capture_wait = std::min(frames, 600);
        std::fprintf(stderr, "EDEN_DEV_LAUNCHER_READY ready=%d\n", running);
#endif
        pe::gfx::DrawList list;
        pe::gfx::Viewport viewport = pe::gfx::fit_viewport(display.width(), display.height());
        auto previous = Clock::now();
        bool first_frame = true;
        pe::FramePace pace;
        Eden::MenuPace page_pace;
        Eden::Sensors::Start();
        Eden::MenuOverlay overlay;
        Eden::MenuPower power;
        Background behind;
        pe::gfx::KeptScreen screen;
        power.Input(Seconds(previous));
        // EDEN_FIGURE_TRIAL=1 (env.txt): can this console's OpenGL draw a 3D figure? (figure_trial.hpp)
        // Once in a start of the app, not again after each game.
        static bool figure_trial_seen = false;
        std::unique_ptr<pe::gfx::FigureTrial> figure_trial;
        if (const char* value = std::getenv("EDEN_FIGURE_TRIAL");
            value != nullptr && (value[0] == '1' || value[0] == '2') && Eden::FilesystemAccess() &&
            !std::exchange(figure_trial_seen, true))
            figure_trial = std::make_unique<pe::gfx::FigureTrial>(Eden::ConfigFile("figure-trial.txt"), value[0] == '2');
        int figure_trial_wait = 120; // the launcher has settled
        while (running && !launcher.done()) {
            const auto frame_start = Clock::now();
            // The display's own steps, not the clock's wobble (frame_pace.hpp); a long frame does not make the animations jump.
            const float passed = std::chrono::duration<float>(frame_start - std::exchange(previous, frame_start)).count();
            const float dt = std::exchange(first_frame, false) ? pe::FramePace::kFrame : pace.step(passed, power.Expected(Seconds(frame_start), static_cast<double>(passed)));
            behind.Ask(frame_start);
            power.Covered(behind.Now());

#if defined(EDEN_DEV_ROM_ID) || EDEN_LAUNCHER_REMOTE
            const auto now = static_cast<std::uint64_t>(Milliseconds(frame_start.time_since_epoch()));
            if ((development_poll += static_cast<unsigned>(power.Apart(Seconds(frame_start)))) >= 10) {
                development_poll = 0;
                std::ifstream command(Eden::AppFile("compat-input.txt"));
                if (development_input.Read(command, now)) {
                    capture_wait = 60;
                    // A test's script that began after the start: the animation makes way.
                    if (start.showing() && !start_forced) start.run.skip();
                    std::fprintf(stderr, "EDEN_DEV_UI_INPUT sequence=%llu buttons=%x\n",
                        static_cast<unsigned long long>(development_input.sequence), development_input.buttons);
                }
                // The runner's quit request: leave the launcher and end the process normally, so a run
                // ends without killing the app (two console losses followed killed runs).
                if (std::remove(Eden::AppFile("quit-app.txt").c_str()) == 0) {
                    std::fprintf(stderr, "EDEN_DEV_QUIT requested=1\n");
                    running = false;
                }
                // The check that the PS5 keyboard opens (system_keyboard.h): asked for from the
                // launcher, left open for a few seconds, closed again.
                if (std::remove(Eden::AppFile("keyboard-test.txt").c_str()) == 0) {
                    std::thread(TestKeyboard).detach();
                }
                // The runner's crash request, to test the crash report in the launcher.
                Eden::Crash::DevelopmentRequest(Eden::AppFile("crash-app.txt"));
                // The check of what a stop that runs into its limit does (stop_limit.h): the app
                // starts again, here from an idle launcher.
                if (std::remove(Eden::AppFile("restart-app.txt").c_str()) == 0) {
                    std::fprintf(stderr, "EDEN_DEV_RESTART requested=1\n");
                    Eden::StopLimit::RestartNow();
                    std::fprintf(stderr, "EDEN_DEV_RESTART refused=1\n");
                }
            }
            if (!development_input.active) radio_input_poll();
            else power.Input(Seconds(frame_start));
            if (const auto sample = development_input.Sample(now)) {
                static_assert(sizeof(*sample) == 120);
                radio_input_development_sample(&*sample);
            }
#else
            radio_input_poll();
#endif
            radio_input_event_t input{};
            while (radio_input_next(&input)) {
                power.Input(Seconds(frame_start));
                // Any button ends the start animation, and does nothing else.
                if (start.showing() && start.run.covering()) {
                    if (input.pressed) start.run.skip();
                    continue;
                }
                if (!input.pressed) {
                    launcher.release(static_cast<pe::ui::Key>(input.key));
                    continue;
                }
                // A slow handler names itself in the log (opening the Library reads every game).
                const auto pressed_at = Clock::now();
                launcher.press(static_cast<pe::ui::Key>(input.key));
                const auto ms = Milliseconds(Clock::now() - pressed_at);
                if (ms >= 50)
                    Eden::Report("slow input", ("key " + std::to_string(static_cast<int>(input.key)) + ": " +
                                                std::to_string(ms) + " ms").c_str());
            }
            launcher.hold_back(start.showing() && start.run.covering());
            textures.figure_unhurried(power.Apart(Seconds(frame_start)) > 1);
            // (A long rest in steps no longer than a menu that lags has.)
            constexpr float kStep = pe::FramePace::kFrame * pe::FramePace::kMost;
            for (float left = dt; left > 0.0f; left -= kStep) launcher.update(std::min(left, kStep));
            if (launcher.output() != output) {
                // Output resolution changed in Settings > Video: the display opens again at the new
                // size, and with it everything that lives in its GL context. The launcher stays as
                // it is, on the row that was changed.
                const auto reopen = Clock::now();
                output = output_open = std::clamp(launcher.output(), 0, static_cast<int>(std::size(Eden::kOutputKeys)) - 1);
                if (figure_trial) figure_trial->release();
                figure_trial.reset();
                start.close(batch);
                textures.release();
                screen.release();
                batch.delete_texture(font_texture);
                font_texture = 0;
                batch.release();
                display.close();
                if (!OpenDisplay(display, &output_open) || !batch.init()) {
                    Eden::Report("menu video failure", pe::ps5::egl_error_name(display.last_error()));
                    break;
                }
                font_texture = batch.create_font_texture(font);
                launcher.set_font_texture(font_texture);
                if (!textures.load_art(Eden::AppFile("ui")))
                    Eden::Report("menu", "Launcher art is incomplete; check the app's ui/art folder");
                textures.set_output_scale(static_cast<float>(display.width()) / 1920.0f);
                viewport = pe::gfx::fit_viewport(display.width(), display.height());
                std::fprintf(stderr, "EDEN_LAUNCHER display=%dx%d reopened_ms=%lld\n", display.width(),
                             display.height(), Milliseconds(Clock::now() - reopen));
            }
            // A set chosen this frame plays this frame's cues: choosing one is its preview.
            if (const std::size_t set = pe::ui::tok::sound_set_index(launcher.interface_sounds()); set != sound_set)
                use_sound_set(set);
            // The rumble follows the same rule, and both start from the same cue.
            rumble.set_strength(rumble_strength());
            std::vector<pe::audio::CueEvent> cues = launcher.take_cues();
            held_cues.insert(held_cues.end(), cues.begin(), cues.end());
            cues.clear();
            if (!start.showing() || !start.run.covering()) cues.swap(held_cues);
            if (start.heard) std::erase_if(cues, [](const auto& cue) { return cue == pe::audio::Cue::welcome; }); // (that was the welcome)
            for (const pe::audio::Cue cue : cues) Eden::ConsoleSounds::Mine().Play(*mixer, cue, sound_banks[sound_set]);
            rumble.play(cues);
            if (launcher.menu_volume() != menu_volume) {
                menu_volume = launcher.menu_volume();
                mixer->set_bus_gain(pe::audio::Bus::ui, MenuGain(menu_volume));
            }
            if (music) {
                if (launcher.music_volume() != music_volume) {
                    music_volume = launcher.music_volume();
                    mixer->set_bus_gain(pe::audio::Bus::music, MusicGain(music_volume, music_home_page));
                }
                // The player's own file is looked for when it is chosen or tried (and when the
                // launcher opens).
                const pe::ui::MusicPreview preview = launcher.music_preview();
                const auto is_own = [](int choice) {
                    return ChoiceAt(pe::ui::tok::kHomeMusic, choice).from == pe::ui::tok::MusicFrom::own;
                };
                const bool own = (launcher.home_pieces() == 0 && is_own(launcher.home_music())) ||
                                 (preview.row == pe::ui::MusicRow::home && is_own(preview.choice));
                if (own && !own_wanted) {
                    found_music.own = OwnHomeMusic();
                    if (found_music.own.empty())
                        std::fprintf(stderr, "EDEN_MUSIC home: no music: neither %s nor %s is there\n",
                                     pe::ui::tok::kOwnHomeMusic[0], pe::ui::tok::kOwnHomeMusic[1]);
                }
                own_wanted = own;
                music_want.background = behind.Now(); // paused
                MusicWanted(launcher, found_music, &music_want);
                if (launcher.on_home_page() != music_home_page) {
                    mixer->set_bus_gain(pe::audio::Bus::music, MusicGain(music_volume, music_home_page = launcher.on_home_page()));
                    std::fprintf(stderr, "EDEN_MUSIC page=%s\n", music_home_page ? "home" : "menu");
                }
                music->update(music_want, dt);
                for (const std::string& event : music->take_events())
                    std::fprintf(stderr, "EDEN_MUSIC %s\n", event.c_str());
            }
            const auto updated = Clock::now();

            list.clear();
            launcher.draw(list);
            if (start.showing()) {
                // Over the page, which is drawn all along and so asks for its pictures.
                power.Input(Seconds(frame_start));
                start.step(dt, !textures.busy(), audio_ready ? mixer.get() : nullptr, MenuGain(menu_volume));
                if (start.run.done()) start.close(batch);
                else start.draw(list);
            }
            // (The performance line is for games: the menu shows none, it only counts for the logs.)
            batch.sync_font_texture(font_texture, font);
            const auto& change = screen.compare(list, batch, viewport, display.width(), display.height());
#if defined(EDEN_DEV_ROM_ID) || EDEN_LAUNCHER_REMOTE
            const bool capturing = capture_wait == 1, player_drives = !development_input.active;
#else
            constexpr bool capturing = false, player_drives = true;
#endif
            const bool shows = power.Shows(Seconds(frame_start), change, capturing);
            if (shows) screen.draw(list, batch, viewport, display.width(), display.height(), power.Parts());
            const auto drawn = Clock::now();
            bool captured = false;
#if defined(EDEN_DEV_ROM_ID) || EDEN_LAUNCHER_REMOTE
            if (capture_wait > 0 && --capture_wait == 0 && std::ifstream(Eden::AppFile("ui-capture.txt")).good()) {
                const int rc = SaveCapture(Eden::LogFile("launcher.bmp"), display.width(), display.height());
                std::fprintf(stderr, "EDEN_DEV_UI_CAPTURE rc=%d\n", rc);
                captured = true; // saving the picture is slow, the frame is not
            }
#endif
            if (shows && !display.swap()) {
                Eden::Report("menu video failure", pe::ps5::egl_error_name(display.last_error()));
                running = false;
            }
            if (figure_trial && running && (figure_trial_wait == 0 || --figure_trial_wait == 0) && figure_trial->step())
                figure_trial.reset();
            {
                // A slow launcher frame names its stage in the log, at most once a second.
                const auto done = Clock::now();
                const std::string page = launcher.showing();
                page_pace.Frame(page, frame_start, updated, drawn, done, textures.figure_state());
                page_pace.Drawn(shows, shows && screen.drew_parts() ? change.share : shows ? 1.0f : 0.0f);
                const auto look = launcher.overlay();
                overlay.Count(shows, Seconds(done), page.c_str(), look.shown && (look.fields & Eden::kHudFieldHeat) != 0);
                static auto last_report = done - std::chrono::seconds(2);
                if (!captured && done - frame_start >= std::chrono::milliseconds(100) &&
                    done - last_report >= std::chrono::seconds(1)) {
                    last_report = done;
                    const std::string detail = "update " + std::to_string(Milliseconds(updated - frame_start)) +
                        " ms, draw " + std::to_string(Milliseconds(drawn - updated)) +
                        " ms, present " + std::to_string(Milliseconds(done - drawn)) + " ms";
                    Eden::Report("slow frame", detail.c_str());
                }
                if (running) RestUntil(power.Next(Seconds(frame_start), Seconds(done), shows), player_drives);
            }
        }

        std::fprintf(stderr, "EDEN_LAUNCHER frames=%ld late=%ld longest_ms=%.0f look=%d\n", pace.frames(), pace.late(),
                     static_cast<double>(pace.worst() * 1000.0f), static_cast<int>(pe::ui::surfaces()));
        selected_game = launcher.selected_game();
        if (!launcher.done()) selected_game.clear();
        launched_from_library = !selected_game.empty() && launcher.launched_from_library();
        ask_memory.started = !selected_game.empty() && launcher.started_short_of_memory();
        restart_wanted = launcher.restart_wanted();
        // Let the last sound end and the music fade out (the screen is already dark), then give
        // everything back: the audio port, then the music's threads, decoders and rings.
        if (music) music->fade_out(0.35f);
        for (int wait = 0; wait < 60 && (rumble.playing() || (audio_ready && (mixer->active_voices() > 0 ||
                                                                             (music && music->audible()))));
             ++wait) {
            sceKernelUsleep(10000);
            if (music) music->update(music_want, 0.01f);
        }
        rumble.stop();
        audio.stop();
        if (music) {
            for (const std::string& event : music->take_events())
                std::fprintf(stderr, "EDEN_MUSIC %s\n", event.c_str());
            std::fprintf(stderr, "EDEN_MUSIC released: deck 1 decoded %.1f s, deck 2 decoded %.1f s, %llu grains missed\n",
                         music->decoded_seconds(0), music->decoded_seconds(1),
                         static_cast<unsigned long long>(mixer->stream_underruns()));
            music.reset();
        }
        if (input_ready) radio_input_shutdown();
        if (figure_trial) figure_trial->release();
        start.close(batch);
        textures.release();
        screen.release();
        batch.delete_texture(font_texture);
        batch.release();
    }
    display.close();
    std::fprintf(stderr, "EDEN_LAUNCHER closed game=%d\n", !selected_game.empty());
    return selected_game;
}

} // namespace

EglantinePS5Player AskEglantinePS5Player(int user, bool can_leave, std::string* key) {
    const Eden::Preferences wanted = Eden::LoadPreferences();
    int output = std::clamp(wanted.output, 0, static_cast<int>(std::size(Eden::kOutputKeys)) - 1);
    const auto failed = [](const char* why) {
        Eden::Report("players", (std::string{"Who is playing could not be asked: "} + why).c_str());
        return EglantinePS5Player::not_asked;
    };
    pe::ps5::Display display;
    if (!OpenDisplay(display, &output)) return failed("no display");
    glClearColor(0.024f, 0.035f, 0.039f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    display.swap();
    sceSystemServiceHideSplashScreen();
    auto result = EglantinePS5Player::not_asked;
    {
        pe::gfx::GlBatch batch;
        pe::gfx::Font font;
        std::string font_data;
        if (!batch.init() || !pe::read_file(Eden::AppFile("ui/fonts/montserrat-medium.pefont"), &font_data) ||
            !font.load(font_data)) {
            batch.release();
            display.close();
            return failed("no font or shaders");
        }
        LoadLanguage(font);
        pe::ui::look() = {wanted.large_text, wanted.high_contrast, wanted.reduce_motion};
        pe::ui::use_surfaces(wanted.surfaces, wanted.darker_colors);
        (void)pe::ui::use_theme(wanted.theme);
        pe::ui::use_accent(wanted.accent);
        const bool input = radio_input_init();

        const pe::gfx::Viewport viewport = pe::gfx::fit_viewport(display.width(), display.height());
        // The app's background, as the launcher shows it behind its pages (textures.cpp), and the pictures.
        std::uint32_t background = 0;
        if (pe::gfx::Image picture; pe::gfx::load_jpeg(Eden::AppFile("ui/art/bg/" + wanted.background + "-card.jpg"), &picture)) {
            const auto soft = pe::gfx::soft_backdrop(picture);
            background = batch.create_texture(soft.width, soft.height, soft.rgba.data());
        }
        const std::uint32_t font_texture = batch.create_font_texture(font);
        std::map<std::string, std::uint32_t> pictures;
        std::uint32_t loads = 0;
        const auto forget = [&] {
            for (const auto& [file, texture] : pictures)
                if (texture != 0) batch.delete_texture(texture);
            pictures.clear();
        };
        Eden::PlayerHost host = Eden::ProfileHost(Eden::AppFile("characters"));
        host.can_show = [] { return true; };
        host.shown = [] { return true; };
        host.show = [](const pe::ui::UserPage&) {}; // (drawn every frame, below)
        Eden::PlayerAsk ask;
        ask.SetHost(std::move(host));
        ask.Serve(true);
        Eden::PlayerAsk::Request request;
        request.must = !can_leave;
        const auto who = Eden::Profiles::Resolve(user);
        if (!who.profiles.empty())
            request.mark = Common::UUID{who.profiles[static_cast<std::size_t>(who.current)].id};
        bool answered = false;
        const bool open = input && ask.Open(std::move(request), [&](std::optional<Common::UUID> id) {
            answered = true;
            result = id ? EglantinePS5Player::chosen : EglantinePS5Player::left;
            for (const auto& profile : Eden::Profiles::Read())
                if (id && profile.id == id->uuid) *key = profile.Key();
        });
        std::fprintf(stderr, "EDEN_PLAYER_CHOICE before the %s open=%d\n", can_leave ? "game" : "launcher", open);
        pe::gfx::DrawList list;
        // At the app's start the animation comes first, over this page, and fades into it.
        StartScreen start;
        pe::audio::Mixer mixer; // (for the animation's sound only; the port closes before both)
        pe::ps5::AudioOut audio;
        pe::ui::StartGate gate;
        if (open && StartAnimationDue(app_opening)) {
            start.open(batch, ReadStartFiles(), wanted.reduce_motion);
            if (start.showing()) start_animation_off = true;  // (once: not again over the launcher)
        }
        const bool audio_ready = start.sound.frames != 0 && Eden::AudioOutReady() && audio.start(mixer);
        auto last = Clock::now();
        while (open && !answered) {
            radio_input_poll();
            radio_input_event_t event{};
            bool pressed = false;
            while (radio_input_next(&event)) pressed |= event.pressed;  // (read as what is down, below)
            static constexpr std::pair<radio_input_key_t, std::uint32_t> kButtons[] = {
                {RADIO_INPUT_CROSS, ps5::pad::kButtonCross}, {RADIO_INPUT_CIRCLE, ps5::pad::kButtonCircle},
                {RADIO_INPUT_TRIANGLE, ps5::pad::kButtonTriangle}, {RADIO_INPUT_UP, ps5::pad::kButtonUp},
                {RADIO_INPUT_DOWN, ps5::pad::kButtonDown}, {RADIO_INPUT_LEFT, ps5::pad::kButtonLeft},
                {RADIO_INPUT_RIGHT, ps5::pad::kButtonRight}};
            std::uint32_t down = 0;
            for (const auto& [name, button] : kButtons)
                if (radio_input_pressed(name)) down |= button;
            const auto now = Clock::now();
            const float step = std::clamp(std::chrono::duration<float>(now - last).count(), 0.001f, 0.05f);
            const bool covering = start.showing() && start.run.covering();
            if (covering && pressed) start.run.skip();
            down = gate.pass(covering, down);
            ask.Step(down, step,
                     wanted.reduce_motion ? 0.0f : pe::ui::motion_spec::style().item_omega);
            last = now;
            if (loads != ask.Page().loads()) forget();
            loads = ask.Page().loads();
            list.clear();
            const pe::gfx::Rect screen{0.0f, 0.0f, 1920.0f, 1080.0f};
            list.rounded_rect(screen, 0.0f, pe::ui::th().base);
            if (background != 0) list.image(background, screen, {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f});
            list.rounded_rect(screen, 0.0f, pe::ui::th().scrim.with_alpha(0.58f));
            pe::ui::UserListPaint paint(list, font, font_texture);
            paint.texture_of = [&](const std::string& file, float) {
                const auto [entry, added] = pictures.try_emplace(file, 0u);
                pe::gfx::Image image;
                if (added && pe::gfx::load_jpeg(file, &image))
                    entry->second = batch.create_texture(image.width, image.height, image.rgba.data());
                return entry->second;
            };
            ask.Page().draw(paint);
            if (start.showing()) {
                start.step(step, true, audio_ready ? &mixer : nullptr, MenuGain(wanted.menu_volume));
                if (start.run.done()) start.close(batch);
                else start.draw(list);
            }
            batch.sync_font_texture(font_texture, font);
            glClearColor(0.024f, 0.035f, 0.039f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            batch.draw(list, viewport, display.width(), display.height());
            if (!display.swap()) break;
        }
        ask.Serve(false);
        start.close(batch);
        if (input) radio_input_shutdown();
        forget();
        if (background != 0) batch.delete_texture(background);
        batch.delete_texture(font_texture);
        batch.release();
    }
    display.close();
    if (result == EglantinePS5Player::chosen && key->empty()) return failed("the profile is not there");
    return result;
}

std::string SelectEglantinePS5Game(Eden::Multiplayer::RoomClient& rooms, const std::string& launch_error) {
    // The first time is the app opening; afterwards the launcher returns from a game.
    launched_from_library = false;
    ask_memory.started = false;
    return RunApp(launch_error, std::exchange(app_opening, false), rooms);
}
std::string EglantinePS5Language() { return language_tag; }
bool EglantinePS5LaunchedFromLibrary() { return launched_from_library; }
void EglantinePS5OpenLibraryNext() { open_library_next = true; }
void EglantinePS5AskVersionNext(const std::string& file) { ask_version_next = file; }
void EglantinePS5AskMemoryNext(const std::string& file, long free_mib, long wanted_mib) { ask_memory = {file, free_mib, wanted_mib}; }
bool EglantinePS5StartedShortOfMemory() { return ask_memory.started; }
bool EglantinePS5RestartWanted() { return restart_wanted; }
bool EglantinePS5LibraryNextPending() { return open_library_next; }
void EglantinePS5ReturnedFromGame() { app_opening = false; }
void EglantinePS5NoStartAnimation() { start_animation_off = true; }
