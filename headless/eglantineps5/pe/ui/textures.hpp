// EglantinePS5 - The launcher's textures: its own art and lazily loaded covers.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/figure.hpp"
#include "pe/gfx/gl_batch.hpp"
#include "pe/gfx/paint.hpp"
#include "pe/ui/services.hpp"
#include "pe/ui/theme.hpp"

#include <array>
#include <cstdint>
#include <future>
#include <string>
#include <unordered_map>
#include <vector>

namespace pe::ui
{

// A cover as far as it is known.
struct Cover
{
    std::uint32_t texture = 0; // 0 while it is queued, and when there is none
    float age = 0.0f;          // seconds since it loaded, for the fade-in
    bool missing = false;      // the game has no cover, or its file cannot be read
    float aspect = 0.0f;       // width / height once loaded (wide art: a card keeps its own shape)
    std::uint32_t soft = 0;    // background() with `soft`: its colours as paint (gfx/paint.hpp Coats)
    Color colour{0.0f, 0.0f, 0.0f, 0.0f}; // cover(): the game's own, with One stroke (alpha 0: none)
    std::uint32_t blur = 0; // melting(), spread(): its two blurred copies (gfx/image.hpp blur_pair)
    std::array<Color, 3> tones{}; // spread(): gfx/paint.hpp Spread's deep, second and bright
};

// Owns every GL texture of the launcher. Covers load a few per frame, at the
// size they are shown, and the least recently drawn ones are dropped.
class Textures
{
  public:
    Textures(gfx::GlBatch &batch, Services &services) : batch_(batch), services_(services) {}
    Textures(const Textures &) = delete;
    Textures &operator=(const Textures &) = delete;
    ~Textures();

    // The app icon, the controller, and where the app's backgrounds are.
    bool load_art(const std::string &directory);
    // Deletes every texture; the GL context must still be current.
    void release();

    // The app's background (tok::kBackgrounds), blurred and darkened for the pages. Only the one
    // chosen is kept, and while it fades in, the one before it. Cheap when it is already that one.
    void set_app_background(const std::string &id);
    std::uint32_t backdrop() const
    {
        return backdrop_;
    }
    std::uint32_t backdrop_before() const
    {
        return backdrop_before_;
    }
    float backdrop_fade() const // 0 the one before, 1 the chosen one
    {
        return backdrop_fade_;
    }
    // The painting as it is, for the painted looks: at first a small copy, then a sharp one read on
    // a thread of its own. `sharp` 0..1: how far that has come in over the small one.
    std::uint32_t scene() const
    {
        return scene_;
    }
    std::uint32_t scene_small() const
    {
        return scene_small_;
    }
    std::uint32_t scene_before() const
    {
        return scene_before_;
    }
    float scene_sharp() const
    {
        return scene_sharp_;
    }
    // Its colours as paint (gfx/paint.hpp Coats::picture), and those of the one before it.
    std::uint32_t coats() const
    {
        return coats_;
    }
    std::uint32_t coats_before() const
    {
        return coats_before_;
    }
    const std::string &app_background() const
    {
        return backdrop_id_;
    }
    // A background's thumbnail, loaded the first time it is asked for.
    std::uint32_t background_card(const std::string &id);
    std::uint32_t brand() const
    {
        return brand_;
    }
    // A controller in white on transparent (0 when the picture is missing).
    std::uint32_t controller() const
    {
        return controller_;
    }

    // A character's trophies' icons (achievement_icons.hpp), read when the file is another one; 0 for none.
    std::uint32_t trophies(const std::string &path);
    // A character's own pictures, read when the file is another one (an empty path: let go): 0 its still, 1 what stands with it, 2 one to choose.
    struct Still
    {
        std::uint32_t texture = 0;
        float width = 0.0f, height = 0.0f; // px
    };
    const Still &still(int which, const std::string &path);
    // The cover drawn `size` virtual pixels wide. Queues it on first use.
    Cover cover(const std::string &path, float size);
    // A game's wide art (Game::background and Game::card): a screen-sized picture, so only the
    // last few drawn are kept (kMaxBackgrounds), apart from the covers. Queued on first use like
    // a cover, and loaded one a frame.
    // `soft`: with a copy for paint over it (Home's wide picture).
    Cover background(const std::string &path, bool soft = false);
    // The same with its blurred copies, for paint that is made of it (gfx/draw_list.hpp PictureLook).
    Cover melting(const std::string &path);
    // A wide backdrop painted from the square cover of a game that has no other art (gfx/paint.hpp Spread), as
    // background() keeps them; `soft`: the cover's colours as paint.
    Cover spread(const std::string &cover);
    // A wide art's file changed (Game settings > Art put another picture at the same path): its
    // texture is dropped and read again when next drawn.
    void forget(const std::string &path);
    // Drawn landscapes that stand for games' art in the small previews (preview.hpp), kSamples of
    // them, made the first time they are asked for; `soft`: with nothing sharp in it, as Home's
    // backdrop is without background art.
    static constexpr int kSamples = 6;
    std::uint32_t sample(int index, bool soft = false);
    // A character's figure (gfx/figure.hpp), shown `per_metre` virtual pixels to its metre. Nothing of it exists until it is asked for;
    // pump() reads and draws it, and gives it back when it is not shown any more.
    // `won`: for one that carries (gfx/figure.hpp).
    gfx::Figure::Shown figure(const std::string &path, float per_metre, bool still, const gfx::Won *won = nullptr)
    {
        return figure_.show(path, per_metre * output_scale_, still, won);
    }
    void figure_heaps_in(const std::string &folder) // where it may keep them
    {
        figure_.keep_heaps_in(folder);
    }
    void figure_react(bool big) // the player moved to another item, or opened something
    {
        figure_.react(big);
    }
    void figure_habit_soon() // for the preview's pictures
    {
        figure_.habit_soon();
    }
    void figure_stand_at(float seconds) // likewise
    {
        figure_.stand_at(seconds);
    }
    void figure_unhurried(bool on)
    {
        figure_.unhurried(on);
    }
    const gfx::Figure &figure_state() const // for the checks
    {
        return figure_;
    }
    // Whether a picture asked for is still to be read: the first page is not whole yet.
    bool busy() const;
    // Loads up to `budget` queued covers and ages the loaded ones.
    void pump(float dt, int budget = 2);
    // Output pixels per virtual pixel: picks how much detail a cover needs.
    void set_output_scale(float scale)
    {
        output_scale_ = scale;
    }
    float output_scale() const
    {
        return output_scale_;
    }

  private:
    struct Entry
    {
        std::uint32_t texture = 0;
        std::uint32_t soft = 0;
        bool wants_soft = false;
        std::uint32_t blur = 0;
        bool wants_blur = false;
        bool spread = false;
        std::array<Color, 3> tones{};
        float age = 0.0f;
        bool loaded = false; // false: queued
        std::uint64_t used = 0;
        std::string path;
        int level = 0;
        float aspect = 0.0f;
        Color colour{0.0f, 0.0f, 0.0f, 0.0f};
        bool coloured = false; // `colour` was looked for
    };

    std::uint32_t create(const gfx::Image &image);
    void drop(std::uint32_t &texture);
    void read_scene(const std::string &id);

    gfx::GlBatch &batch_;
    Services &services_;
    std::uint32_t backdrop_ = 0;
    std::uint32_t backdrop_before_ = 0;
    float backdrop_fade_ = 1.0f;
    std::string backdrop_id_;
    std::uint32_t scene_ = 0, scene_small_ = 0, scene_before_ = 0;
    float scene_sharp_ = 0.0f;
    std::future<gfx::Image> scene_coming_;
    std::string scene_id_; // the painting scene_coming_ is of
    std::uint32_t coats_ = 0, coats_before_ = 0;
    Surfaces made_for_ = Surfaces::classic; // the look the pictures above are for
    std::string art_;
    std::unordered_map<std::string, std::uint32_t> cards_;
    std::uint32_t brand_ = 0;
    std::uint32_t trophies_ = 0;
    std::string trophies_of_;
    Still stills_[3];
    std::string stills_of_[3];
    std::uint32_t controller_ = 0;
    std::array<std::uint32_t, 2 * kSamples> samples_{};
    std::unordered_map<std::string, Entry> covers_;
    std::unordered_map<std::string, Entry> backgrounds_;
    std::vector<std::string> queue_;
    gfx::Figure figure_;
    unsigned figure_pictures_ = 0;
    std::uint64_t frame_ = 0;
    float output_scale_ = 1.0f;
};

} // namespace pe::ui
