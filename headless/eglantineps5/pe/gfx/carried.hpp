// EglantinePS5 - What a figure carries, on the GPU: her trophies, how the load gives, and the light's view of both.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A part of Figure (figure.hpp) for the one whose file has a table of armfuls beside it. A change of what was won is
// worked out on a thread of its own (the heap takes a while); the last few are kept, so that going back is at once.

#pragma once

#include "pe/gfx/carry_plan.hpp"
#include "pe/gfx/figure_file.hpp"
#include "pe/gfx/figure_math.hpp"

#include <GL/glcorearb.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <deque>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pe::gfx
{

class Carried
{
  public:
    // `heaps`: the folder where heaps are kept (carry_store.hpp).
    Carried(CarryFile file, const std::string &heaps) : file_(std::move(file)), store_(heaps, file_.key) {}
    Carried(const Carried &) = delete;
    Carried &operator=(const Carried &) = delete;
    ~Carried(); // (its GPU things go in release(), while the GL context is there)

    // One thing a call; false when the console refuses it. `made()`: there is nothing left to do.
    bool make_next();
    bool made() const
    {
        return next_ >= kThings;
    }
    void release();
    std::size_t bytes() const
    {
        return bytes_;
    }

    void want(const Won &won);
    // Once a frame. True when she has changed: another way to stand, other trophies.
    bool step();
    // What is shown; nullptr before the first is ready.
    const CarryPlan *plan() const
    {
        return plan_.get();
    }
    const CarryFile &file() const
    {
        return file_;
    }
    const CarryFile::State &state() const
    {
        return file_.states[plan_ != nullptr ? plan_->state : 0];
    }

    // The points' own places and directions in this state, with the cloth pressed in under the load.
    void lay_cloth(std::vector<figure_math::Vec3> &places, std::vector<std::array<std::int8_t, 4>> &directions) const;
    // Where everything is in this picture. `load`: the carrying bone; `push`: how fast its way changes, m/s2 (x, y, z).
    void move(const figure_math::Mat4 &load, const figure_math::Vec3 &push, float dt);

    // Which of the figure's numbers are drawn (first and past the last): all of it, or of one who is buried only her arms.
    // `top`: of what lies on it.
    std::vector<std::pair<std::size_t, std::size_t>> parts(bool top) const;
    // The light's view of the figure (of `array` what parts() says) and of the trophies: how far each point is from it,
    // into a corner of `frame`, `wide` x `high` (RGBA8, with a depth).
    void draw_shade(const figure_math::Vec3 &sun, GLuint array, GLuint bones, GLuint frame, GLsizei wide, GLsizei high);
    const figure_math::Mat4 &shade_view() const
    {
        return shade_view_;
    }
    // The program that draws the trophies into the figure's pictures (its uniforms are the figure's), and they themselves.
    GLuint program() const
    {
        return programs_[kPieces];
    }
    void draw_pieces() const;

  private:
    enum Program : std::uint8_t
    {
        kPieces,
        kPieceShade,
        kFigureShade,
        kPrograms,
    };
    static constexpr int kThings = kPrograms + 1; // and the trophies
    static constexpr std::size_t kMeshes = CarryFile::kLevels + 1; // the trophies', and the dome inside a heap
    static constexpr std::size_t kKept = 4; // plans
    struct Instance
    {
        std::array<float, 12> rows;
        float first, none[3];
    };
    // A piece in her arms gives a little by itself: up and to two sides.
    struct Give
    {
        std::array<float, 3> at{}, speed{};
        float share = 0.0f, quick = 20.0f;
    };

    void use(std::shared_ptr<const CarryPlan> plan);

    CarryFile file_;
    CarryStore store_;
    Won wanted_{{-1, 0, 0, 0}, false}; // (nothing asked for yet)
    std::shared_ptr<const CarryPlan> plan_;
    std::deque<std::shared_ptr<const CarryPlan>> kept_;
    std::future<CarryPlan> coming_;
    std::atomic<bool> stop_{false};
    bool asked_ = false;
    std::vector<Give> gives_;

    int next_ = 0;
    std::array<GLuint, kPrograms> programs_{};
    std::array<GLuint, kMeshes> arrays_{}, points_{}, orders_{};
    std::array<std::size_t, kMeshes> lengths_{};
    GLuint instances_ = 0;
    std::array<std::size_t, kMeshes + 1> from_{}; // each mesh's instances
    figure_math::Mat4 shade_view_{};
    std::size_t bytes_ = 0;
};

} // namespace pe::gfx
