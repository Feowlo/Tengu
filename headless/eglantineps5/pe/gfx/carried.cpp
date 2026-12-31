// EglantinePS5 - What a figure carries, on the GPU: her trophies, how the load gives, and the light's view of both.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/carried.hpp"

#include "pe/core/log.hpp"
#include "pe/gfx/carried_shaders.hpp"
#include "pe/gfx/figure_shaders.hpp"
#include "pe/gfx/gl_program.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <utility>

namespace pe::gfx
{

using figure_math::Mat4;
using figure_math::Vec3;

namespace
{

// A dome one wide, deep and high, all of it in the dark: what lies behind the gaps of a heap.
CarryFile::Trophy dome()
{
    constexpr int kRound = 48, kUp = 14;
    constexpr float kTurn = 2.0f * 3.14159265f;
    CarryFile::Trophy out;
    out.parts = 1;
    for (int i = 0; i < kUp; ++i)
        for (int j = 0; j < kRound; ++j)
        {
            const float a = kTurn * 0.25f * static_cast<float>(i) / static_cast<float>(kUp - 1), b = kTurn * static_cast<float>(j) / static_cast<float>(kRound);
            out.points.push_back({{std::cos(b) * std::cos(a), std::sin(a), std::sin(b) * std::cos(a)}, {0, 127, 0, 0}, {12, 0, 1, 0}});
            if (i + 1 < kUp)
                for (const int k : {i * kRound + j, i * kRound + (j + 1) % kRound, (i + 1) * kRound + (j + 1) % kRound, i * kRound + j,
                                    (i + 1) * kRound + (j + 1) % kRound, (i + 1) * kRound + j})
                    out.order.push_back(static_cast<std::uint16_t>(k));
        }
    return out;
}

} // namespace

Carried::~Carried()
{
    stop_ = true;
    if (coming_.valid())
        coming_.wait();
}

// ---- what was won ----
void Carried::want(const Won &won)
{
    asked_ = asked_ || !(won == wanted_);
    wanted_ = won;
}

void Carried::use(std::shared_ptr<const CarryPlan> plan)
{
    plan_ = std::move(plan);
    gives_.clear();
    float least = 1.0e9f, most = -1.0e9f;
    for (const CarryFile::Piece &piece : plan_->held.pieces)
    {
        least = std::min(least, piece.place[1]);
        most = std::max(most, piece.place[1]);
    }
    for (std::size_t i = 0; i < plan_->held.pieces.size(); ++i)
    {
        // The upper ones give, the lowest not at all; no two at the same speed.
        Give give;
        give.share = std::pow(std::clamp((plan_->held.pieces[i].place[1] - least) / std::max(most - least, 0.05f), 0.0f, 1.0f), 1.4f);
        give.quick = 17.0f + 8.0f * std::fmod(static_cast<float>(i) * 0.618f, 1.0f);
        gives_.push_back(give);
    }
}

bool Carried::step()
{
    if (coming_.valid())
    {
        if (coming_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            stop_ = stop_ || asked_; // (what it works on is not wanted any more)
            return false;
        }
        auto plan = std::make_shared<const CarryPlan>(coming_.get());
        const bool cut = stop_.exchange(false); // (a heap half laid is nothing)
        if (plan->whole)
        {
            kept_.push_back(plan);
            if (kept_.size() > kKept)
                kept_.pop_front();
        }
        if (plan->won == wanted_ && !(cut && !plan->whole))
        {
            asked_ = false;
            if (!plan->whole)
            {
                sys::log("figure: no way to carry %d+%d+%d+%d", wanted_.count[0], wanted_.count[1], wanted_.count[2], wanted_.count[3]);
                return false;
            }
            use(std::move(plan));
            return true;
        }
    }
    if (!asked_)
        return false;
    if (plan_ != nullptr && plan_->won == wanted_)
    {
        asked_ = false;
        return false;
    }
    for (const auto &plan : kept_)
        if (plan->won == wanted_)
        {
            asked_ = false;
            use(plan);
            return true;
        }
    if (!can_carry(file_, wanted_))
    {
        asked_ = false;
        return false;
    }
    try
    {
        coming_ = std::async(std::launch::async,
                             [this, won = wanted_]
                             {
                                 const auto start = std::chrono::steady_clock::now();
                                 CarryPlan plan = plan_carry(file_, won, store_, stop_);
                                 if (!plan.heap.pieces.empty())
                                     sys::log("figure: %zu trophies on the ground, %s in %d ms", plan.heap.pieces.size(), plan.kept ? "read" : "laid",
                                              static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
                                 return plan;
                             });
        asked_ = false;
    }
    catch (const std::exception &) // no thread to be had: asked again in the next frame
    {
    }
    return false;
}

void Carried::lay_cloth(std::vector<Vec3> &places, std::vector<std::array<std::int8_t, 4>> &directions) const
{
    const CarryFile::State &now = state();
    std::vector<Vec3> own(now.places.size());
    for (std::size_t i = 0; i < own.size(); ++i)
        for (std::size_t k = 0; k < 3; ++k)
            own[i][k] = static_cast<float>(now.places[i][k]) * CarryFile::State::kPlace;
    if (plan_ != nullptr)
        for (const auto &[point, by] : plan_->held.dents)
            for (std::size_t k = 0; k < 3; ++k)
                own[point][k] += by[k];
    std::size_t from = 0;
    for (const auto &[first, count] : file_.own)
        for (std::size_t i = 0; i < count; ++i, ++from)
        {
            places[first + i] = own[from];
            for (std::size_t k = 0; k < 3; ++k)
                directions[first + i][k] = now.directions[from][k];
        }
}

// ---- where everything is ----
void Carried::move(const Mat4 &load, const Vec3 &push, float dt)
{
    if (plan_ == nullptr)
        return;
    std::array<std::vector<Instance>, kMeshes> all;
    std::uint32_t parts = 0;
    const auto put = [&](int level, const Mat4 &m)
    {
        Instance out{};
        for (std::size_t row = 0; row < 3; ++row)
            for (std::size_t column = 0; column < 4; ++column)
                out.rows[row * 4 + column] = m[column * 4 + row];
        // (Numbers of parts only tell neighbours apart: they start again before the pictures' 13 bits end.)
        out.first = static_cast<float>(1000 + parts % 7000);
        parts += level < static_cast<int>(CarryFile::kLevels) ? file_.trophies[static_cast<std::size_t>(level)].parts : 1;
        all[static_cast<std::size_t>(level)].push_back(out);
    };
    for (std::size_t i = 0; i < plan_->held.pieces.size(); ++i)
    {
        // A hop when a push ends, a lean against the movement (figure_math's y is up; z is toward the viewer).
        constexpr float kDegree = 3.14159265f / 180.0f;
        const CarryFile::Piece &piece = plan_->held.pieces[i];
        Give &give = gives_[i];
        const Vec3 to{std::clamp(-push[1] - 1.2f, 0.0f, 6.0f) * 0.0016f * give.share, -push[0] * 0.9f * give.share, push[2] * 0.9f * give.share};
        for (int part = 0; part < 4 && dt > 0.0f; ++part)
            for (std::size_t k = 0; k < 3; ++k)
            {
                give.speed[k] += dt / 4.0f * (give.quick * give.quick * (to[k] - give.at[k]) - 2.0f * 0.42f * give.quick * give.speed[k]);
                give.at[k] += dt / 4.0f * give.speed[k];
            }
        const float up = std::clamp(give.at[0], -0.0004f, 0.008f), a = -std::clamp(give.at[1], -2.2f, 2.2f) * kDegree,
                    b = -std::clamp(give.at[2], -2.2f, 2.2f) * kDegree;
        // Turned about its own foot: about x by b, then about z by a.
        const Mat4 turn{std::cos(a),                std::sin(a),                 0,           0,
                        -std::sin(a) * std::cos(b), std::cos(a) * std::cos(b),   std::sin(b), 0,
                        std::sin(a) * std::sin(b),  -std::cos(a) * std::sin(b),  std::cos(b), 0,
                        piece.place[0],             piece.place[1] + up,         piece.place[2], 1};
        CarryFile::Piece upright = piece;
        upright.place = {};
        put(piece.level, figure_math::multiply(load.data(), figure_math::multiply(turn.data(), piece_matrix(upright, plan_->size).data()).data()));
    }
    for (const Placed &piece : plan_->heap.pieces)
        put(piece.level, piece.matrix);
    if (state().kind == CarryFile::State::Kind::buried)
        put(static_cast<int>(CarryFile::kLevels), plan_->heap.inside);
    std::vector<Instance> one;
    for (std::size_t level = 0; level < all.size(); ++level)
    {
        from_[level] = one.size();
        one.insert(one.end(), all[level].begin(), all[level].end());
    }
    from_[all.size()] = one.size();
    if (one.empty())
        return;
    glBindBuffer(GL_ARRAY_BUFFER, instances_);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(one.size() * sizeof(Instance)), one.data(), GL_STREAM_DRAW);
}

// ---- its things on the GPU ----
bool Carried::make_next()
{
    using namespace carried_shaders;
    const int thing = next_++;
    if (thing < kPrograms)
    {
        const std::string piece = kPiece, bones = figure_shaders::kBones, pack = figure_shaders::kPack;
        const std::pair<const char *, std::pair<std::string, std::string>> sources[kPrograms] = {
            {"trophies", {piece + kPieceVertex, pack + figure_shaders::kFigureFragment}},
            {"trophies' shade", {piece + kPieceShadeVertex, pack + kShadeFragment}},
            {"figure's shade", {bones + kFigureShadeVertex, pack + kShadeFragment}},
        };
        const auto &[label, source] = sources[thing];
        programs_[static_cast<std::size_t>(thing)] = build_program(label, source.first.c_str(), source.second.c_str());
        return programs_[static_cast<std::size_t>(thing)] != 0;
    }
    if (thing == kPrograms)
    {
        glGenBuffers(1, &instances_);
        for (std::size_t level = 0; level < arrays_.size(); ++level)
        {
            using Point = CarryFile::Trophy::Point;
            const CarryFile::Trophy inside = level == CarryFile::kLevels ? dome() : CarryFile::Trophy{};
            const CarryFile::Trophy &trophy = level == CarryFile::kLevels ? inside : file_.trophies[level];
            lengths_[level] = trophy.order.size();
            glGenVertexArrays(1, &arrays_[level]);
            glBindVertexArray(arrays_[level]);
            glGenBuffers(1, &points_[level]);
            glBindBuffer(GL_ARRAY_BUFFER, points_[level]);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(trophy.points.size() * sizeof(Point)), trophy.points.data(), GL_STATIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Point), reinterpret_cast<const void *>(offsetof(Point, place)));
            glVertexAttribPointer(1, 3, GL_BYTE, GL_TRUE, sizeof(Point), reinterpret_cast<const void *>(offsetof(Point, direction)));
            glVertexAttribIPointer(2, 4, GL_UNSIGNED_BYTE, sizeof(Point), reinterpret_cast<const void *>(offsetof(Point, what)));
            for (GLuint i = 0; i < 7; ++i)
                glEnableVertexAttribArray(i);
            for (GLuint i = 3; i < 7; ++i)
                glVertexAttribDivisor(i, 1);
            glGenBuffers(1, &orders_[level]);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, orders_[level]);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(trophy.order.size() * 2), trophy.order.data(), GL_STATIC_DRAW);
            glBindVertexArray(0);
            bytes_ += trophy.points.size() * sizeof(Point) + trophy.order.size() * 2;
        }
        return glGetError() == GL_NO_ERROR;
    }
    return true;
}

void Carried::release()
{
    for (GLuint &program : programs_)
    {
        if (program != 0)
            glDeleteProgram(program);
        program = 0;
    }
    for (std::size_t level = 0; level < arrays_.size(); ++level)
    {
        if (arrays_[level] != 0)
            glDeleteVertexArrays(1, &arrays_[level]);
        for (GLuint *buffer : {&points_[level], &orders_[level]})
            if (*buffer != 0)
                glDeleteBuffers(1, buffer);
    }
    arrays_ = points_ = orders_ = {};
    if (instances_ != 0)
        glDeleteBuffers(1, &instances_);
    instances_ = 0;
    next_ = 0;
    bytes_ = 0;
}

// ---- drawing ----
void Carried::draw_pieces() const
{
    for (std::size_t level = 0; level < arrays_.size(); ++level)
    {
        const std::size_t count = from_[level + 1] - from_[level];
        if (count == 0)
            continue;
        glBindVertexArray(arrays_[level]);
        glBindBuffer(GL_ARRAY_BUFFER, instances_);
        for (GLuint i = 0; i < 4; ++i)
            glVertexAttribPointer(3 + i, i < 3 ? 4 : 1, GL_FLOAT, GL_FALSE, sizeof(Instance),
                                  reinterpret_cast<const void *>(from_[level] * sizeof(Instance) + i * 16));
        glDrawElementsInstanced(GL_TRIANGLES, static_cast<GLsizei>(lengths_[level]), GL_UNSIGNED_SHORT, nullptr,
                                static_cast<GLsizei>(count));
    }
}

std::vector<std::pair<std::size_t, std::size_t>> Carried::parts(bool top) const
{
    const std::array<std::size_t, 8> &part = file_.parts;
    std::size_t first = top ? part[0] + part[1] + part[2] + part[3] : 0;
    const std::size_t from = top ? 4 : 0;
    if (state().kind != CarryFile::State::Kind::buried)
        return {{first, first + part[from] + part[from + 1] + part[from + 2] + part[from + 3]}};
    first += part[from];
    const std::size_t right = first + part[from + 1];
    return {{state().left_arm ? first : right, right + part[from + 2]}};
}

void Carried::draw_shade(const Vec3 &sun, GLuint array, GLuint bones, GLuint frame, GLsizei wide, GLsizei high)
{
    // Straight along the light, over all she and a heap can take up: 2.7 m a side about a point 0.9 m up, 6 m deep.
    constexpr float kHalf = 1.35f, kDeep = 3.0f;
    const float flat = std::max(std::hypot(sun[0], sun[2]), 1.0e-4f);
    const Vec3 x{sun[2] / flat, 0.0f, -sun[0] / flat};
    const Vec3 y{sun[1] * x[2] - sun[2] * x[1], sun[2] * x[0] - sun[0] * x[2], sun[0] * x[1] - sun[1] * x[0]};
    const Vec3 middle{0.0f, 0.9f, 0.0f};
    shade_view_ = {x[0] / kHalf, y[0] / kHalf, -sun[0] / kDeep, 0, x[1] / kHalf, y[1] / kHalf, -sun[1] / kDeep, 0, x[2] / kHalf, y[2] / kHalf, -sun[2] / kDeep, 0,
                   -figure_math::dot(x, middle) / kHalf, -figure_math::dot(y, middle) / kHalf, figure_math::dot(sun, middle) / kDeep, 1};
    const float farthest = 1.0f;
    const std::array<float, 4> nothing{1.0f, 1.0f, 1.0f, 1.0f};
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glViewport(0, 0, wide, high);
    glClearBufferfv(GL_COLOR, 0, nothing.data());
    glClearBufferfv(GL_DEPTH, 0, &farthest);
    glUseProgram(programs_[kFigureShade]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, bones);
    glUniform1i(glGetUniformLocation(programs_[kFigureShade], "u_bones"), 0);
    glUniformMatrix4fv(glGetUniformLocation(programs_[kFigureShade], "u_view"), 1, GL_FALSE, shade_view_.data());
    glBindVertexArray(array);
    for (const auto &[from, to] : parts(false))
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(to - from), GL_UNSIGNED_INT, reinterpret_cast<const void *>(from * 4));
    glUseProgram(programs_[kPieceShade]);
    glUniformMatrix4fv(glGetUniformLocation(programs_[kPieceShade], "u_view"), 1, GL_FALSE, shade_view_.data());
    draw_pieces();
}

} // namespace pe::gfx
