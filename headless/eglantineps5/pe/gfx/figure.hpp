// EglantinePS5 - A 3D figure as a picture for the 2D draw list, drawn like an ink drawing.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/carried.hpp"
#include "pe/gfx/figure_file.hpp"

#include <GL/glcorearb.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <initializer_list>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace pe::gfx
{

// One figure that stands, breathes, blinks, nods and has a habit of its own now and then (figure_tuning.hpp: sizes and rates). It is drawn into a
// picture of its own, only as large as the figure. Nothing exists until show() asks for it, and everything is given back
// a moment after nobody does, or at release().
class Figure
{
  public:
    struct Shown
    {
        std::uint32_t texture = 0; // 0 while it is read, and when it cannot be shown; straight alpha, top row first
        float aspect = 0.0f;       // width / height
        float tall = 0.0f;         // the picture's height in the figure's metres
        float foot = 0.0f;         // the share of the height under its feet
        float middle = 0.5f;       // where across the picture it stands (the file's own middle, not the picture's)
        float in = 0.0f;           // 0..1 as it appears
        float ground_left = 0.0f, ground_right = 0.0f; // of one that carries: how far it and its heap stand on the floor, in metres from its middle
    };

    Figure() = default;
    Figure(const Figure &) = delete;
    Figure &operator=(const Figure &) = delete;
    ~Figure()
    {
        release();
    }

    // Asked for in every frame that shows it. `per_metre`: output pixels to a metre of the figure; `still`: it does not move.
    // `won`: for one with a table of armfuls beside its file (carry_file.hpp): what it carries. It shows nothing until it
    // carries exactly that; a count below 0 only has it made ready.
    Shown show(const std::string &path, float per_metre, bool still = false, const Won *won = nullptr);
    // Whether it can be shown with so many (as far as is known: true while the file is still read).
    bool can_show(const Won &won) const
    {
        return stage_ != Stage::failed && (carried_ == nullptr || can_carry(carried_->file(), won));
    }
    // The last picture of the one shown before, while this one is still being read and made (texture 0: none, or no longer
    // needed), and whose file it was: a page shows it in the meantime, so that nobody is missing.
    const Shown &before(std::string *path) const
    {
        *path = before_path_;
        return before_;
    }
    // The player did something on the page it stands beside: moved to another item, or (`big`) opened something. Nothing
    // happens for a figure without such moves, or where nothing may move.
    void react(bool big);
    // Once a frame with the GL context current: reads, sets up (a piece a frame) and draws what is due.
    void step(float dt);
    // For the preview's pictures: the habit is due now, not after its wait.
    void habit_soon()
    {
        to_habit_ = 0.0f;
    }
    // And so far into what it does while standing.
    void stand_at(float seconds)
    {
        idle_ = seconds;
    }
    // Where heaps that were laid are kept (carry_store.hpp); empty: nowhere.
    void keep_heaps_in(const std::string &folder)
    {
        heaps_ = folder;
    }
    // Deletes everything of it; the GL context must still be current.
    void release();

    // Whether the menu shows fewer pictures than the display could (it rests): then a picture of the figure is drawn in one go,
    // as there is time for it, and not a part in each.
    void unhurried(bool on)
    {
        unhurried_ = on;
    }
    std::uint32_t texture() const // show()'s
    {
        return done_;
    }
    // Goes up with every new picture in it.
    unsigned pictures() const
    {
        return pictures_;
    }

    // Whether the one in use is one that carries, with something decided for it to carry.
    bool carrying() const
    {
        return carried_ != nullptr && carried_->plan() != nullptr;
    }
    // For the checks: pictures drawn so far, and bytes held on the GPU.
    int drawn() const
    {
        return drawn_;
    }
    // Parts of pictures drawn so far, and with EDEN_FIGURE_TIMES=1 (env.txt) what each step takes on average, in ms.
    int parts() const
    {
        return parts_;
    }
    std::string times() const;
    // Seconds into the habit, and into a nod; below 0: not doing it.
    float habit() const
    {
        return habit_;
    }
    float nod() const
    {
        return nod_;
    }
    // The act or glance it is doing ("" for none), and whether it answers the player.
    const char *act() const;
    bool reacting() const
    {
        return small_ >= 0.0f || big_ >= 0.0f;
    }
    std::size_t bytes() const
    {
        return model_bytes_ + picture_bytes_ + (carried_ != nullptr ? carried_->bytes() : 0);
    }
    bool failed() const
    {
        return stage_ == Stage::failed;
    }

  private:
    enum class Stage : std::uint8_t
    {
        none,
        reading,
        making,
        ready,
        failed,
    };
    enum Program : std::uint8_t
    {
        kFigure,
        kEven,
        kTone,
        kTop,
        kEdge,
        kNear,
        kInk,
        kPrograms,
    };
    struct Read
    {
        FigureFile file;
        std::string error;
        bool ok = false;
        // Its place in the camera's picture over its moves, and how deep it is.
        float left = 0.0f, right = 0.0f, low = 0.0f, high = 0.0f, near = 0.0f, far = 0.0f, feet = 0.0f, middle = 0.0f, ground_left = 0.0f, ground_right = 0.0f;
        std::array<float, 3> centre{};
        // Its moves by what they are for (into file.moves); alive: it has moves laid on the loop.
        bool alive = false;
        const FigureFile::Move *glance = nullptr, *small = nullptr, *big = nullptr, *breathe = nullptr;
        std::vector<const FigureFile::Move *> acts;
        std::unique_ptr<CarryFile> carry; // of one that carries: its window is its state's, not worked out
        std::size_t eye_left = ~std::size_t{0}, eye_right = ~std::size_t{0}; // of file.shapes
    };

    static std::shared_ptr<Read> read(const std::string &path);
    static void read_window(Read &out); // how much of the camera's picture its moves take
    void carry_on();                    // another state or armful: its cloth, its window
    bool make_next(); // false when the console refused something
    int wanted_high() const; // of the picture, in pixels
    bool make_pictures(int high);
    void drop_pictures();
    void keep_before();   // the picture shown now stays as before()
    void drop_before();
    void clear(bool programs); // everything of the one in use; `programs`: the shaders too, which serve every figure
    void play(float dt);
    void play_alive(float dt);
    bool calm() const; // nothing may move, and it has a way to only breathe
    void pose();
    void pose_load(float dt);
    void draw_on(int part); // this part, or from it to the picture's end (unhurried)
    bool draw(int part); // one part of a picture, a frame each; true: it was the last
    void timed(int step, bool asked = false);
    GLint at(Program program, const char *name) const;
    void use(Program program, GLuint framebuffer, std::initializer_list<std::pair<const char *, GLuint>> textures) const;

    Stage stage_ = Stage::none;
    std::string path_, want_path_;
    std::future<std::shared_ptr<Read>> coming_;
    std::shared_ptr<Read> read_;
    std::unique_ptr<Carried> carried_;
    int made_ = 0; // pieces set up
    unsigned pictures_ = 0;
    bool unhurried_ = false;
    bool wanted_ = false, still_ = false;
    float want_per_metre_ = 0.0f;
    Shown before_;
    std::string before_path_;
    float before_age_ = 0.0f;
    float unseen_ = 0.0f, in_ = 0.0f;

    // Playing: seconds into each, and what comes next.
    float idle_ = 0.0f, nod_ = -1.0f, blink_ = -1.0f, habit_ = -1.0f, to_nod_ = 0.0f, to_blink_ = 0.0f, to_habit_ = 0.0f,
          since_ = 0.0f;
    // And of an alive one: the act and the last one, seconds into what it does, and the eyes' jump.
    int act_ = -1, last_act_ = -1;
    float act_t_ = 0.0f, glance_ = -1.0f, small_ = -1.0f, big_ = -1.0f, to_act_ = 0.0f, to_glance_ = 0.0f, since_small_ = 0.0f;
    float eye_from_ = 0.0f, eye_at_ = 0.0f, eye_t_ = 0.0f, to_eye_ = 0.0f;
    bool twice_ = false; // the blink under way is the first of two
    std::minstd_rand chance_{7};
    std::vector<float> matrices_, matrices_drawn_;
    std::vector<float> faces_, faces_drawn_;
    std::vector<std::array<float, 3>> places_;
    std::vector<std::array<std::int8_t, 4>> directions_; // (of one that carries)
    bool cloth_changed_ = false;

    std::array<GLuint, kPrograms> programs_{};
    GLuint array_ = 0, points_ = 0, place_buffer_ = 0, direction_buffer_ = 0, order_ = 0, bones_ = 0;
    GLuint colour_ = 0, tones_ = 0, direction_ = 0;
    // The working pictures (figure.cpp says what each holds when), and the finished one.
    int wide_ = 0, high_ = 0;
    GLuint a_ = 0, b_ = 0, near_ = 0, light_ = 0, light2_ = 0, paint_ = 0, depth_ = 0, done_ = 0;
    std::array<GLuint, 10> frames_{};
    std::size_t model_bytes_ = 0, picture_bytes_ = 0;
    std::string heaps_;
    int drawn_ = 0, part_ = 0, parts_ = 0; // part_: the next of a picture under way, 0: none is
    std::array<float, 9> took_{};
    std::chrono::steady_clock::time_point last_{};
};

} // namespace pe::gfx
