// EglantinePS5 - A 3D figure as a picture for the 2D draw list, drawn like an ink drawing.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/figure.hpp"

#include "pe/core/file.hpp"
#include "pe/core/log.hpp"
#include "pe/gfx/figure_pose.hpp"
#include "pe/gfx/figure_shaders.hpp"
#include "pe/gfx/figure_tuning.hpp"
#include "pe/gfx/gl_program.hpp"
#include "pe/gfx/gl_state.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <utility>

namespace pe::gfx
{

namespace
{

using namespace figure_tuning;
using namespace figure_math;

GLuint make_texture(GLint format, int width, int height, GLenum layout, GLenum type, const void *data, GLint filter)
{
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, layout, type, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return texture;
}

GLuint make_picture(const Image &image)
{
    return make_texture(GL_RGBA8, image.width, image.height, GL_RGBA, GL_UNSIGNED_BYTE, image.rgba.data(), GL_LINEAR);
}

float between(std::minstd_rand &chance, float least, float most)
{
    return std::uniform_real_distribution<float>(least, most)(chance);
}

} // namespace

// ---- reading, on a thread of its own ----
std::shared_ptr<Figure::Read> Figure::read(const std::string &path)
{
    auto out = std::make_shared<Read>();
    const auto start = std::chrono::steady_clock::now();
    try
    {
        out->ok = load_figure(path, &out->file, &out->error);
        const FigureFile::Move *idle = out->file.move("idle");
        if (out->ok && idle == nullptr)
        {
            out->ok = false;
            out->error = "it has no way to stand";
        }
        if (!out->ok)
            return out;

        // What its moves are for. Over a loop that shifts its weight, a whole-pose nod or habit would pull it back: a file
        // with moves of differences goes without them.
        for (const FigureFile::Move &move : out->file.moves)
            out->alive = out->alive || move.add;
        if (out->alive)
        {
            std::erase_if(out->file.moves, [](const FigureFile::Move &move) { return move.name == "nod" || move.name == "habit"; });
            for (const FigureFile::Move &move : out->file.moves)
                if (move.add && move.name.starts_with("act_"))
                    out->acts.push_back(&move);
            const auto added = [&](const char *name)
            {
                const FigureFile::Move *move = out->file.move(name);
                return move != nullptr && move->add ? move : nullptr;
            };
            out->glance = added("glance");
            out->small = added("react_move");
            out->big = added("react_done");
        }
        out->breathe = out->file.move("breathe");
        for (std::size_t i = 0; i < out->file.shapes.size(); ++i)
        {
            if (out->file.shapes[i].name == "look_L")
                out->eye_left = i;
            if (out->file.shapes[i].name == "look_R")
                out->eye_right = i;
        }
        idle = out->file.move("idle"); // (the list was changed)

        if (std::string bytes; read_file(path.substr(0, path.rfind('.')) + ".bin", &bytes, kFileMost))
        {
            out->carry = std::make_unique<CarryFile>();
            if (!read_carry(std::move(bytes), out->file.points.size(), out->file.order.size(), out->file.bones.size(), out->carry.get(), &out->error))
            {
                out->ok = false;
                return out;
            }
            out->centre = out->carry->middle;
        }
        else
            read_window(*out);
        if (!out->ok)
            return out;
        sys::log("figure: read in %d ms: %zu points, %zu triangles, %zu bones",
                 static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()),
                 out->file.points.size(), out->file.order.size() / 3, out->file.bones.size());
    }
    catch (const std::exception &e) // no memory: the page goes on without it
    {
        out->ok = false;
        out->error = e.what();
    }
    return out;
}

void Figure::read_window(Read &out)
{
    const FigureFile::Move *const idle = out.file.move("idle");
    // Its picture is only as large as it gets over the moves it plays here, all of them: what a habit spreads or raises
    // beside the figure is inside it too.
    const std::vector<FigureFile::Point> &points = out.file.points;
    std::vector<float> m;
    std::vector<Vec3> posed(points.size());
    // (An alive one's moves are small: every third point is enough, with kRoom round it.)
    const std::size_t every = out.alive ? 3 : 1;
    const auto pose_points = [&](const FigureFile::Move *move, float seconds, float standing)
    {
        Pose pose(out.file);
        pose.add(out.file, *idle, standing, 1.0f);
        if (move != nullptr)
            pose.add(out.file, *move, seconds, 1.0f);
        pose.matrices(out.file, &m);
        for (std::size_t n = 0; n < points.size(); n += every)
        {
            const FigureFile::Point &p = points[n];
            Vec3 at{};
            for (std::size_t j = 0; j < 4; ++j)
            {
                const float share = static_cast<float>(p.shares[j]) / 255.0f;
                if (share <= 0.0f)
                    continue;
                const float *bone = m.data() + static_cast<std::size_t>(p.bones[j]) * 16;
                for (std::size_t k = 0; k < 3; ++k)
                    at[k] += share * (bone[k] * p.place[0] + bone[4 + k] * p.place[1] + bone[8 + k] * p.place[2] + bone[12 + k]);
            }
            posed[n] = at;
        }
    };
    // The camera looks at the middle of it as it stands (not as it rests: a habit's parts may rest beside it).
    pose_points(nullptr, 0.0f, 0.0f);
    Vec3 least{1e9f, 1e9f, 1e9f}, most{-1e9f, -1e9f, -1e9f};
    for (std::size_t n = 0; n < posed.size(); n += every)
        for (std::size_t k = 0; k < 3; ++k)
        {
            const Vec3 &at = posed[n];
            least[k] = std::min(least[k], at[k]);
            most[k] = std::max(most[k], at[k]);
        }
    for (std::size_t k = 0; k < 3; ++k)
        out.centre[k] = (least[k] + most[k]) * 0.5f;
    const Camera view = camera();
    out.left = out.low = out.near = 1e9f;
    out.right = out.high = out.far = -1e9f;
    const auto take = [&]
    {
        for (std::size_t n = 0; n < posed.size(); n += every)
        {
            Vec3 at = posed[n];
            for (std::size_t k = 0; k < 3; ++k)
                at[k] -= out.centre[k];
            const float deep = -dot(view.toward, at), away = std::max(kAway + deep, 0.1f);
            const float x = dot(view.across, at) / away, y = dot(view.up, at) / away;
            out.left = std::min(out.left, x);
            out.right = std::max(out.right, x);
            out.low = std::min(out.low, y);
            out.high = std::max(out.high, y);
            out.near = std::min(out.near, deep);
            out.far = std::max(out.far, deep);
        }
    };
    for (const FigureFile::Move &move : out.file.moves)
    {
        const bool whole = &move == idle || &move == out.breathe || move.name == "nod" || move.name == "habit";
        if (!whole && !move.add)
            continue;
        // A move of differences is looked at on the loop as it begins and with its weight shifted.
        const int looks = std::clamp(static_cast<int>(move.seconds * (move.add ? 4.0f : 8.0f)), 8, 80);
        for (int i = 0; i < looks; ++i)
        {
            const float t = move.seconds * static_cast<float>(i) / static_cast<float>(looks);
            if (!move.add)
            {
                pose_points(&move, t, 0.0f);
                take();
                continue;
            }
            for (const float standing : {0.0f, idle->seconds * 0.45f})
            {
                pose_points(&move, t, standing);
                take();
            }
        }
    }
    const float room = kRoom / kAway;
    out.left -= room;
    out.right += room;
    out.low -= room;
    out.high += room;
    out.near -= kRoom;
    out.far += kRoom;
    const float wide = out.right - out.left, high = out.high - out.low;
    if (!(wide > 0.01f && high > 0.01f && wide < 4.0f && high < 4.0f && wide < high * 3.0f && kAway + out.near > 0.5f))
    {
        out.ok = false;
        out.error = "it has no sensible size";
        return;
    }
    out.feet = room / high;
    // Where the file's own middle (between its feet) is across the picture.
    const Vec3 origin{-out.centre[0], -out.centre[1], -out.centre[2]};
    out.middle = (dot(view.across, origin) / std::max(kAway - dot(view.toward, origin), 0.1f) - out.left) / wide;
}

// ---- when it is there ----
int Figure::wanted_high() const
{
    const float tall = (read_->high - read_->low) * kAway;
    return std::clamp(static_cast<int>(std::lround(want_per_metre_ * tall)), 64, kMostHigh);
}

// The state she stands in now and what she carries: its cloth, and a picture as large as both.
void Figure::carry_on()
{
    const CarryPlan &plan = *carried_->plan();
    const CarryFile::State &state = carried_->state();
    carried_->lay_cloth(places_, directions_);
    cloth_changed_ = true;
    read_->left = state.window[0];
    read_->right = state.window[1];
    read_->low = state.window[2];
    read_->high = state.window[3];
    const float lift = plan.heap.lift;
    if (state.kind == CarryFile::State::Kind::buried) // (her arms go up with the heap; most of them is in it)
    {
        read_->high += lift / kAway;
        read_->low = read_->high - 0.3f / kAway;
    }
    read_->near = state.deep[0];
    read_->far = state.deep[1];
    const Camera view = camera();
    const auto take = [&](const Mat4 &m, int level, float room)
    {
        for (const CarryFile::Trophy::Point &p : carried_->file().trophies[static_cast<std::size_t>(level)].points)
        {
            Vec3 at{};
            for (std::size_t k = 0; k < 3; ++k)
                at[k] = m[k] * p.place[0] + m[4 + k] * p.place[1] + m[8 + k] * p.place[2] + m[12 + k] - read_->centre[k];
            const float deep = -dot(view.toward, at), away = std::max(kAway + deep, 0.1f);
            const float x = dot(view.across, at) / away, y = dot(view.up, at) / away;
            read_->left = std::min(read_->left, x - room / kAway);
            read_->right = std::max(read_->right, x + room / kAway);
            read_->low = std::min(read_->low, y - room / kAway);
            read_->high = std::max(read_->high, y + room / kAway);
            read_->near = std::min(read_->near, deep - room);
            read_->far = std::max(read_->far, deep + room);
        }
    };
    for (const Placed &piece : plan.heap.pieces)
        take(piece.matrix, piece.level, 0.02f);
    // How wide it all stands on the floor.
    const CarryFile::Floor &soil = state.floor;
    read_->ground_left = 1.0f;
    read_->ground_right = -1.0f;
    for (int i = 0; i < soil.wide; i += 2)
        for (int j = 0; j < soil.deep; j += 2)
            if (soil.shoe[static_cast<std::size_t>(i) * static_cast<std::size_t>(soil.deep) + static_cast<std::size_t>(j)] > 0)
            {
                const float across = view.across[0] * (soil.x + static_cast<float>(i) * soil.cell - read_->centre[0]) - view.across[2] * (soil.y + static_cast<float>(j) * soil.cell);
                read_->ground_left = std::min(read_->ground_left, across);
                read_->ground_right = std::max(read_->ground_right, across);
            }
    if (!plan.heap.pieces.empty())
    {
        read_->ground_left = std::min(read_->ground_left, read_->left * kAway + 0.04f);
        read_->ground_right = std::max(read_->ground_right, read_->right * kAway - 0.04f);
    }
    const Mat4 load{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, state.load[0], state.load[1] + lift, state.load[2], 1};
    for (const CarryFile::Piece &piece : plan.held.pieces)
        take(multiply(load.data(), piece_matrix(piece, plan.size).data()), piece.level, 0.07f);
    // Where the floor under her is in it.
    const Vec3 floor{0.0f, -read_->centre[1], -read_->centre[2]};
    const float away = std::max(kAway - dot(view.toward, floor), 0.1f);
    read_->feet = (dot(view.up, floor) / away - read_->low) / (read_->high - read_->low);
    read_->middle = (dot(view.across, floor) / away - read_->left) / (read_->right - read_->left);
    idle_ = in_ = 0.0f;
    drawn_ = part_ = 0;
    took_ = {};
}

Figure::Shown Figure::show(const std::string &path, float per_metre, bool still, const Won *won)
{
    wanted_ = true;
    still_ = still;
    want_per_metre_ = per_metre;
    want_path_ = path;
    if (won != nullptr && carried_ != nullptr && path == path_)
        carried_->want(*won);
    if (stage_ != Stage::ready || path != path_ || drawn_ == 0)
        return {};
    if (carried_ != nullptr && (won == nullptr || carried_->plan() == nullptr || !(carried_->plan()->won == *won)))
        return {};
    return {done_,        static_cast<float>(wide_) / static_cast<float>(high_), (read_->high - read_->low) * kAway,
            read_->feet, read_->middle, still ? 1.0f : in_ / kAppear, read_->ground_left, read_->ground_right};
}

const char *Figure::act() const
{
    if (stage_ != Stage::ready || !read_->alive)
        return "";
    if (act_ >= 0)
        return read_->acts[static_cast<std::size_t>(act_)]->name.c_str();
    return glance_ >= 0.0f ? "glance" : "";
}

bool Figure::calm() const
{
    return still_ && read_->breathe != nullptr;
}

void Figure::react(bool big)
{
    if (stage_ != Stage::ready || !read_->alive || still_)
        return;
    // At once, on top of whatever it does; a small one is one at a time, so that quick scrolling does not make it twitch.
    if (big)
    {
        if (read_->big == nullptr || big_ >= 0.0f)
            return;
        big_ = 0.0f;
    }
    else
    {
        if (read_->small == nullptr || small_ >= 0.0f || big_ >= 0.0f || since_small_ < kSmallApart)
            return;
        small_ = since_small_ = 0.0f;
    }
    to_act_ = std::max(to_act_, kQuietAfter);
    to_glance_ = std::max(to_glance_, kQuietAfter);
    since_ = 1.0f; // drawn in this frame
}

void Figure::step(float dt)
{
    const bool wanted = std::exchange(wanted_, false);
    unseen_ = wanted ? 0.0f : unseen_ + dt;
    // Nobody shows it any more, or another one is wanted: all of it goes. (Not while it is read: that would wait.)
    const bool busy = stage_ == Stage::reading && coming_.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    if (busy)
        return;
    if (wanted && path_ != want_path_)
    {
        const std::string next = want_path_;
        if (stage_ == Stage::ready && drawn_ > 0)
            keep_before();
        clear(false);
        path_ = next;
    }
    else if (!wanted && unseen_ >= kKeep && stage_ != Stage::none && stage_ != Stage::failed)
    {
        const std::string same = path_;
        release();
        path_ = same;
    }
    if (before_.texture != 0 && ((before_age_ += dt) > kBefore || (stage_ == Stage::ready && in_ >= kAppear)))
        drop_before();
    if (!wanted)
        return;
    const auto fail = [this](const std::string &why)
    {
        sys::log("figure: not shown: %s", why.c_str());
        const std::string path = path_;
        release();
        path_ = path; // not tried again while the launcher is open
        stage_ = Stage::failed;
    };
    switch (stage_)
    {
    case Stage::none:
        if (!path_.empty())
        {
            coming_ = std::async(std::launch::async, &Figure::read, path_);
            stage_ = Stage::reading;
        }
        return;
    case Stage::failed:
        return;
    case Stage::reading:
        read_ = coming_.get();
        if (!read_->ok)
            return fail(read_->error);
        made_ = 0;
        stage_ = Stage::making;
        if (read_->carry != nullptr)
            carried_ = std::make_unique<Carried>(std::move(*read_->carry), heaps_);
        return;
    case Stage::making:
    {
        const GlState kept;
        if (!make_next())
            fail("this console's OpenGL refused a part of it");
        return;
    }
    case Stage::ready:
        break;
    }

    if (carried_ != nullptr)
    {
        if (carried_->step())
        {
            carry_on();
            drop_pictures(); // (another size)
        }
        if (carried_->plan() == nullptr)
            return;
    }
    if (wanted_high() != high_)
    {
        const GlState kept;
        if (!make_pictures(wanted_high()))
            return fail("no room for its pictures");
        drawn_ = part_ = 0;
    }
    in_ = std::min(in_ + (drawn_ > 0 ? dt : 0.0f), kAppear);
    since_ += dt;
    play(still_ && !calm() ? 0.0f : dt);
    const bool moving = carried_ != nullptr || nod_ >= 0.0f || blink_ >= 0.0f || habit_ >= 0.0f || act_ >= 0 || glance_ >= 0.0f || reacting();
    // (EDEN_FIGURE_REST_FPS: how often it is drawn while it only breathes.)
    static const float standing = [] {
        const char *const value = std::getenv("EDEN_FIGURE_REST_FPS");
        const int rate = value != nullptr ? std::atoi(value) : 0;
        return rate >= 1 && rate <= 60 ? static_cast<float>(rate) : kStanding;
    }();
    const float rate = moving ? kMoving : standing;
    if (part_ > 0) // (a picture under way first)
    {
        const GlState kept;
        draw_on(part_);
        return;
    }
    // (Half a frame early rather than one late.)
    if (drawn_ > 0 && ((still_ && !calm()) || since_ < 1.0f / rate - 0.008f))
        return;
    const float passed = std::exchange(since_, 0.0f);
    pose();
    if (drawn_ > 0 && matrices_ == matrices_drawn_ && faces_ == faces_drawn_)
        return;
    const GlState kept;
    if (carried_ != nullptr)
        pose_load(still_ ? 0.0f : std::min(passed, 0.1f));
    draw_on(0);
}

void Figure::draw_on(int part)
{
    while (!draw(part))
    {
        part_ = ++part;
        if (!unhurried_)
            return;
    }
    part_ = 0;
}

void Figure::play(float dt)
{
    idle_ += dt;
    const FigureFile::Move *nod = read_->file.move("nod"), *blink = read_->file.move("blink"), *habit = read_->file.move("habit");
    // Its habit, when it has one: never while it nods (it waits for the end of that), and no nod begins during it.
    // (Where nothing may move, `dt` is 0 and the habit never comes.)
    if (still_)
    {
        habit_ = small_ = big_ = glance_ = -1.0f;
        act_ = -1;
    }
    if (read_->alive)
        play_alive(dt);
    else if (still_)
        habit_ = -1.0f;
    else if (habit != nullptr)
    {
        if (habit_ >= 0.0f)
        {
            habit_ += dt;
            if (habit_ >= habit->seconds)
            {
                habit_ = -1.0f;
                to_habit_ = between(chance_, kHabitLeast, kHabitMost);
                to_nod_ = std::max(to_nod_, kNodFirst);
            }
        }
        else if ((to_habit_ -= dt) <= 0.0f && nod_ < 0.0f)
            habit_ = 0.0f;
    }
    if (nod != nullptr && habit_ < 0.0f)
    {
        if (nod_ >= 0.0f)
        {
            nod_ += dt;
            if (nod_ >= nod->seconds * static_cast<float>(kNodTimes))
            {
                nod_ = -1.0f;
                to_nod_ = between(chance_, kNodLeast, kNodMost);
            }
        }
        else if ((to_nod_ -= dt) <= 0.0f)
            nod_ = 0.0f;
    }
    if (blink != nullptr)
    {
        if (blink_ >= 0.0f)
        {
            blink_ += dt;
            if (blink_ >= blink->seconds + 1.0f / kMoving) // (drawn once more with the eyes open)
            {
                if (!read_->alive)
                    to_blink_ = between(chance_, kBlinkLeast, kBlinkMost);
                else if (!twice_ && between(chance_, 0.0f, 1.0f) < kBlinkDouble)
                {
                    to_blink_ = std::max(0.0f, kBlinkAgain - blink_);
                    twice_ = true;
                }
                else
                {
                    to_blink_ = between(chance_, kAliveBlinkLeast, kAliveBlinkMost);
                    twice_ = false;
                }
                blink_ = -1.0f;
            }
        }
        else if ((to_blink_ -= dt) <= 0.0f)
            blink_ = 0.0f;
    }
}

void Figure::play_alive(float dt)
{
    if (still_)
        return;
    since_small_ += dt;
    const auto over = [dt](float *t, const FigureFile::Move *move)
    {
        if (*t >= 0.0f && (*t += dt) >= move->seconds)
            *t = -1.0f;
    };
    over(&small_, read_->small);
    over(&big_, read_->big);
    if (act_ >= 0)
    {
        if ((act_t_ += dt) >= read_->acts[static_cast<std::size_t>(act_)]->seconds)
        {
            act_ = -1;
            to_act_ = between(chance_, kActLeast, kActMost);
            to_glance_ = std::max(to_glance_, kQuietAfter);
        }
    }
    else if (glance_ >= 0.0f)
    {
        over(&glance_, read_->glance);
        if (glance_ < 0.0f)
        {
            to_glance_ = between(chance_, kGlanceLeast, kGlanceMost);
            to_act_ = std::max(to_act_, kQuietAfter);
        }
    }
    else
    {
        to_act_ -= dt;
        to_glance_ -= dt;
        if (to_act_ <= 0.0f && !reacting())
        {
            // By chance, never the last one again; tapping only while its weight is on the other leg.
            const float into = std::fmod(idle_, read_->file.move("idle")->seconds);
            std::vector<int> may;
            for (int i = 0; i < static_cast<int>(read_->acts.size()); ++i)
                if (i != last_act_ && (read_->acts[static_cast<std::size_t>(i)]->name != "act_tap" || (into >= kTapFirst && into <= kTapLast)))
                    may.push_back(i);
            if (!may.empty())
            {
                act_ = last_act_ = may[std::uniform_int_distribution<std::size_t>(0, may.size() - 1)(chance_)];
                act_t_ = 0.0f;
            }
        }
        else if (read_->glance != nullptr && to_glance_ <= 0.0f && !reacting())
            glance_ = 0.0f;
    }
    // The eyes' small jumps.
    eye_t_ += dt;
    if ((to_eye_ -= dt) <= 0.0f)
    {
        constexpr float kWhere[] = {0.0f, 0.0f, 0.12f, -0.14f, 0.2f, -0.22f, -0.1f}; // of look_L; below 0: of look_R
        eye_from_ = eye_at_;
        eye_at_ = kWhere[std::uniform_int_distribution<std::size_t>(0, std::size(kWhere) - 1)(chance_)];
        eye_t_ = 0.0f;
        to_eye_ = between(chance_, kEyeLeast, kEyeMost);
    }
}

void Figure::pose()
{
    const FigureFile &file = read_->file;
    Pose pose(file);
    const FigureFile::Move *stand = file.move(carried_ != nullptr ? carried_->state().move : calm() ? "breathe" : "idle");
    pose.add(file, stand != nullptr ? *stand : *file.move("idle"), idle_, 1.0f);
    if (carried_ != nullptr && !carried_->plan()->held.pieces.empty()) // the fingers lie as they closed round this armful
        for (std::size_t i = 0; i < CarryFile::kFingers; ++i)
        {
            std::array<float, 4> &turn = pose.turns[carried_->file().fingers[i]];
            turn = Pose::composed(turn, carried_->plan()->held.fingers[i]);
        }
    if (carried_ != nullptr)
        pose.places[0][1] += carried_->plan()->heap.lift; // (the one all others hang on)
    if (const FigureFile::Move *nod = file.move("nod"); nod != nullptr && nod_ >= 0.0f)
    {
        const float whole = nod->seconds * static_cast<float>(kNodTimes);
        const float t = std::clamp(std::min(nod_, whole - nod_) / std::min(kBlend, whole * 0.5f), 0.0f, 1.0f);
        pose.add(file, *nod, nod_, t * t * (3.0f - 2.0f * t));
    }
    if (const FigureFile::Move *habit = file.move("habit"); habit != nullptr && habit_ >= 0.0f)
    {
        const float t = std::clamp(std::min(habit_, habit->seconds - habit_) / std::min(kBlend, habit->seconds * 0.5f), 0.0f, 1.0f);
        pose.add(file, *habit, habit_, t * t * (3.0f - 2.0f * t));
    }
    if (const FigureFile::Move *blink = file.move("blink"); blink != nullptr && blink_ >= 0.0f)
        pose.add(file, *blink, blink_, 1.0f);
    if (read_->alive && !still_)
    {
        // Laid on the loop, one over the other. A move that turns the eyes itself has them to itself; so do the reactions.
        bool eyes = !reacting();
        const auto lay = [&](const FigureFile::Move *move, float seconds)
        {
            const std::vector<float> before = pose.faces;
            pose.add(file, *move, seconds, 1.0f);
            for (const std::size_t i : {read_->eye_left, read_->eye_right})
                eyes = eyes && (i >= before.size() || pose.faces[i] <= before[i]);
        };
        const FigureFile::Move *doing = act_ >= 0 ? read_->acts[static_cast<std::size_t>(act_)] : glance_ >= 0.0f ? read_->glance : nullptr;
        if (doing != nullptr)
        {
            lay(doing, act_ >= 0 ? act_t_ : glance_);
            // (All through such a move, not only while its eyes are turned.)
            for (const FigureFile::Track &track : doing->tracks)
                if (track.path == FigureFile::Path::shapes)
                    for (std::size_t n = 0; n < track.values.size(); n += file.shapes.size())
                        for (const std::size_t i : {read_->eye_left, read_->eye_right})
                            eyes = eyes && (i >= file.shapes.size() || track.values[n + i] <= 0.01f);
        }
        if (small_ >= 0.0f)
            lay(read_->small, small_);
        if (big_ >= 0.0f)
            lay(read_->big, big_);
        const float look = eye_from_ + (eye_at_ - eye_from_) * std::min(1.0f, eye_t_ / kEyeTakes);
        const std::size_t side = look > 0.0f ? read_->eye_left : read_->eye_right;
        if (eyes && side < pose.faces.size())
            pose.faces[side] = std::max(pose.faces[side], std::fabs(look));
    }
    pose.matrices(file, &matrices_);
    faces_ = pose.faces;
}

// The trophies in her arms go with the bone that carries.
void Figure::pose_load(float dt)
{
    const std::size_t bone = carried_->file().load;
    Mat4 load{};
    std::copy_n(matrices_.begin() + static_cast<std::ptrdiff_t>(bone * 16), 16, load.begin());
    // How its way changes about now, out of three places on it.
    constexpr float kApart = 0.08f;
    const auto place = [&](float seconds)
    {
        Vec3 at = read_->file.bones[bone].at;
        const FigureFile::Move *move = read_->file.move(carried_->state().move);
        if (move == nullptr)
            return at;
        for (const FigureFile::Track &track : move->tracks)
            if (track.path == FigureFile::Path::shift && track.bone == bone)
            {
                const std::vector<float> &times = move->times[track.times];
                const float t = std::fmod(std::max(seconds, 0.0f), move->seconds);
                const std::size_t after = std::clamp<std::size_t>(static_cast<std::size_t>(std::upper_bound(times.begin(), times.end(), t) - times.begin()), 1,
                                                                  times.size() - 1);
                const float share = std::clamp((t - times[after - 1]) / (times[after] - times[after - 1]), 0.0f, 1.0f);
                for (std::size_t k = 0; k < 3; ++k)
                    at[k] = track.values[(after - 1) * 3 + k] * (1.0f - share) + track.values[after * 3 + k] * share;
            }
        return at;
    };
    const Vec3 a = place(idle_ - kApart), b = place(idle_), c = place(idle_ + kApart);
    Vec3 push{};
    for (std::size_t k = 0; k < 3; ++k)
        push[k] = idle_ > kApart ? (a[k] - 2.0f * b[k] + c[k]) / (kApart * kApart) : 0.0f;
    carried_->move(load, push, dt);
}

// ---- its things on the GPU ----
bool Figure::make_next()
{
    FigureFile &file = read_->file;
    while (glGetError() != GL_NO_ERROR)
    {
    }
    while (made_ < kPrograms && programs_[static_cast<std::size_t>(made_)] != 0) // (kept from the figure before)
        ++made_;
    const int piece = made_++;
    if (piece < kPrograms)
    {
        using namespace figure_shaders;
        const std::string bones = kBones, pack = kPack, near = pack + "uniform float u_reach;\n" + kLine;
        const std::pair<const char *, std::pair<std::string, std::string>> sources[kPrograms] = {
            {"figure", {bones + kFigureVertex, pack + kFigureFragment}},
            {"figure even", {kWholeVertex, pack + kEvenFragment}},
            {"figure tone", {kWholeVertex, pack + kToneFragment}},
            {"figure top", {bones + kTopVertex, kTopFragment}},
            {"figure edge", {kWholeVertex, pack + kEdgeFragment}},
            {"figure near", {kWholeVertex, near + kNearFragment}},
            {"figure ink", {kWholeVertex, near + kInkFragment}},
        };
        const auto &[label, source] = sources[piece];
        programs_[static_cast<std::size_t>(piece)] = build_program(label, source.first.c_str(), source.second.c_str());
        return programs_[static_cast<std::size_t>(piece)] != 0;
    }
    if (piece >= kPrograms + 4 && carried_ != nullptr && !carried_->made())
        return carried_->make_next();
    // Each picture's copy in memory goes as soon as the GPU has it.
    const auto picture = [this](Image &image, GLuint *texture)
    {
        *texture = make_picture(image);
        model_bytes_ += image.rgba.size();
        image = Image{};
    };
    switch (piece - kPrograms)
    {
    case 0:
        picture(file.colour, &colour_);
        break;
    case 1:
        picture(file.tones, &tones_);
        break;
    case 2:
        picture(file.direction, &direction_);
        break;
    case 3:
    {
        using Point = FigureFile::Point;
        places_.reserve(file.points.size());
        for (const Point &p : file.points)
            places_.push_back(p.place);
        if (carried_ != nullptr)
            for (const Point &p : file.points)
                directions_.push_back(p.direction);
        glGenVertexArrays(1, &array_);
        glBindVertexArray(array_);
        glGenBuffers(1, &points_);
        glBindBuffer(GL_ARRAY_BUFFER, points_);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(file.points.size() * sizeof(Point)), file.points.data(), GL_STATIC_DRAW);
        const auto offset = [](std::size_t bytes) { return reinterpret_cast<const void *>(bytes); };
        const GLsizei step = sizeof(Point);
        glVertexAttribPointer(1, 3, GL_BYTE, GL_TRUE, step, offset(offsetof(Point, direction)));
        glVertexAttribPointer(2, 2, GL_UNSIGNED_SHORT, GL_TRUE, step, offset(offsetof(Point, colour)));
        glVertexAttribPointer(3, 2, GL_UNSIGNED_SHORT, GL_TRUE, step, offset(offsetof(Point, light)));
        glVertexAttribIPointer(4, 4, GL_UNSIGNED_BYTE, step, offset(offsetof(Point, bones)));
        glVertexAttribPointer(5, 4, GL_UNSIGNED_BYTE, GL_TRUE, step, offset(offsetof(Point, shares)));
        glVertexAttribPointer(6, 4, GL_UNSIGNED_BYTE, GL_TRUE, step, offset(offsetof(Point, toon)));
        glVertexAttribIPointer(7, 1, GL_UNSIGNED_INT, step, offset(offsetof(Point, piece)));
        // The places are apart: a face's change writes them again.
        glGenBuffers(1, &place_buffer_);
        glBindBuffer(GL_ARRAY_BUFFER, place_buffer_);
        const std::size_t places = places_.size() * sizeof(places_[0]);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(places), places_.data(), GL_DYNAMIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, offset(0));
        if (carried_ != nullptr) // its directions too: each state has its own for the cloth
        {
            glGenBuffers(1, &direction_buffer_);
            glBindBuffer(GL_ARRAY_BUFFER, direction_buffer_);
            glVertexAttribPointer(1, 3, GL_BYTE, GL_TRUE, sizeof(directions_[0]), offset(0));
            model_bytes_ += directions_.size() * sizeof(directions_[0]);
        }
        for (GLuint i = 0; i < 8; ++i)
            glEnableVertexAttribArray(i);
        glGenBuffers(1, &order_);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, order_);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(file.order.size() * 4), file.order.data(), GL_STATIC_DRAW);
        glBindVertexArray(0);
        model_bytes_ += file.points.size() * sizeof(Point) + places + file.order.size() * 4;
        faces_drawn_.assign(file.shapes.size(), 0.0f);
        file.points = {};
        break;
    }
    default:
        if (carried_ == nullptr && !make_pictures(wanted_high()))
            return false;
        idle_ = in_ = since_ = 0.0f;
        nod_ = blink_ = habit_ = -1.0f;
        to_nod_ = kNodFirst;
        to_habit_ = kHabitFirst;
        act_ = last_act_ = -1;
        glance_ = small_ = big_ = -1.0f;
        to_act_ = kActFirst;
        to_glance_ = kGlanceFirst;
        since_small_ = kSmallApart;
        eye_from_ = eye_at_ = eye_t_ = 0.0f;
        to_eye_ = between(chance_, kEyeLeast, kEyeMost);
        twice_ = false;
        to_blink_ = between(chance_, kBlinkLeast, kBlinkMost);
        drawn_ = 0;
        stage_ = Stage::ready;
        sys::log("figure: %dx%d, model %.1f MB, pictures %.1f MB", wide_, high_, static_cast<double>(model_bytes_) / 1048576.0,
                 static_cast<double>(picture_bytes_) / 1048576.0);
    }
    return glGetError() == GL_NO_ERROR;
}

bool Figure::make_pictures(int high)
{
    drop_pictures();
    const float shape = (read_->right - read_->left) / (read_->high - read_->low);
    high_ = high;
    wide_ = std::max(16, static_cast<int>(std::lround(static_cast<float>(high) * shape)));
    const int w = wide_ * kScale, h = high_ * kScale;
    const auto picture = [&](GLint format, GLenum layout, GLenum type, std::size_t bytes)
    {
        picture_bytes_ += static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * bytes;
        return make_texture(format, w, h, layout, type, nullptr, GL_NEAREST);
    };
    // a_: where the colours are, later the lines' places; near_: the lines' places.
    a_ = picture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    b_ = picture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    near_ = picture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    light_ = picture(GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2);
    light2_ = picture(GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2);
    paint_ = picture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    done_ = make_texture(GL_RGBA8, wide_, high_, GL_RGBA, GL_UNSIGNED_BYTE, nullptr, GL_LINEAR);
    glGenRenderbuffers(1, &depth_);
    glBindRenderbuffer(GL_RENDERBUFFER, depth_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, w, h);
    picture_bytes_ += (static_cast<std::size_t>(w) * static_cast<std::size_t>(h) + static_cast<std::size_t>(wide_) * static_cast<std::size_t>(high_)) * 4;

    glGenFramebuffers(static_cast<GLsizei>(frames_.size()), frames_.data());
    bool ok = true;
    const auto frame = [&](std::size_t index, std::initializer_list<GLuint> pictures, bool deep)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, frames_[index]);
        std::array<GLenum, 3> targets{};
        GLsizei count = 0;
        for (const GLuint texture : pictures)
        {
            targets[static_cast<std::size_t>(count)] = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(count);
            glFramebufferTexture2D(GL_FRAMEBUFFER, targets[static_cast<std::size_t>(count)], GL_TEXTURE_2D, texture, 0);
            ++count;
        }
        glDrawBuffers(count, targets.data());
        if (deep)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth_);
        ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    };
    frame(0, {a_, b_, light2_}, true);
    frame(1, {light_}, false);
    frame(2, {light2_}, false);
    frame(3, {paint_}, true);
    frame(4, {near_}, false);
    frame(5, {a_, light_}, false);
    frame(6, {near_, light2_}, false);
    frame(7, {done_}, false);
    frame(8, {a_}, false); // (these two only to be cleared)
    frame(9, {b_}, false);
    return ok && glGetError() == GL_NO_ERROR;
}

void Figure::drop_pictures()
{
    if (frames_[0] != 0)
        glDeleteFramebuffers(static_cast<GLsizei>(frames_.size()), frames_.data());
    frames_ = {};
    for (GLuint *texture : {&a_, &b_, &near_, &light_, &light2_, &paint_, &done_})
    {
        if (*texture != 0)
            glDeleteTextures(1, texture);
        *texture = 0;
    }
    if (depth_ != 0)
        glDeleteRenderbuffers(1, &depth_);
    depth_ = 0;
    picture_bytes_ = 0;
    wide_ = high_ = 0;
}

void Figure::keep_before()
{
    drop_before();
    before_ = {std::exchange(done_, 0), static_cast<float>(wide_) / static_cast<float>(high_), (read_->high - read_->low) * kAway, read_->feet, read_->middle, 1.0f};
    before_path_ = path_;
    before_age_ = 0.0f;
}

void Figure::drop_before()
{
    if (before_.texture != 0)
        glDeleteTextures(1, &before_.texture);
    before_ = {};
    before_path_.clear();
}

void Figure::release()
{
    clear(true);
    drop_before();
}

void Figure::clear(bool programs)
{
    if (coming_.valid())
        coming_.wait();
    coming_ = {};
    if (carried_ != nullptr)
        carried_->release();
    carried_.reset();
    drop_pictures();
    for (GLuint &program : programs_)
    {
        if (!programs)
            break;
        if (program != 0)
            glDeleteProgram(program);
        program = 0;
    }
    if (array_ != 0)
        glDeleteVertexArrays(1, &array_);
    array_ = 0;
    for (GLuint *buffer : {&points_, &place_buffer_, &direction_buffer_, &order_})
    {
        if (*buffer != 0)
            glDeleteBuffers(1, buffer);
        *buffer = 0;
    }
    for (GLuint *texture : {&bones_, &colour_, &tones_, &direction_})
    {
        if (*texture != 0)
            glDeleteTextures(1, texture);
        *texture = 0;
    }
    read_.reset();
    matrices_ = matrices_drawn_ = faces_ = faces_drawn_ = {};
    places_ = {};
    directions_ = {};
    cloth_changed_ = false;
    path_.clear();
    stage_ = Stage::none;
    model_bytes_ = 0;
    drawn_ = made_ = part_ = 0;
    took_ = {};
    nod_ = habit_ = glance_ = small_ = big_ = -1.0f;
    act_ = last_act_ = -1;
    wanted_ = false;
    unseen_ = 0.0f;
}

// ---- drawing ----
GLint Figure::at(Program program, const char *name) const
{
    return glGetUniformLocation(programs_[program], name);
}

void Figure::use(Program program, GLuint framebuffer, std::initializer_list<std::pair<const char *, GLuint>> textures) const
{
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glUseProgram(programs_[program]);
    GLint unit = 0;
    for (const auto &[name, texture] : textures)
    {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, texture);
        glUniform1i(at(program, name), unit++);
    }
    glActiveTexture(GL_TEXTURE0);
}

// A step of a picture ended (EDEN_FIGURE_TIMES=1): the GPU is waited for, so the steps' times can be told apart.
// (`asked`: not waited for, what giving the order alone takes.)
void Figure::timed(int step, bool asked)
{
    static const char *const value = std::getenv("EDEN_FIGURE_TIMES");
    if (value == nullptr || value[0] != '1')
        return;
    if (!asked)
        glFinish();
    const auto now = std::chrono::steady_clock::now();
    if (step >= 0)
        took_[static_cast<std::size_t>(step)] += std::chrono::duration<float, std::milli>(now - last_).count();
    last_ = now;
}

std::string Figure::times() const
{
    static constexpr const char *kNames[] = {"model", "even", "tone", "edge", "near", "ink", "paints cleared", "depth cleared", "model asked"};
    std::string out;
    for (std::size_t i = 0; i < took_.size() && took_[0] > 0.0f; ++i)
        out += std::string(kNames[i]) + " " + std::to_string(took_[i] / static_cast<float>(std::max(1, drawn_))) + "  ";
    return out;
}

bool Figure::draw(int part)
{
    static const int parts = [] {
        const char *const value = std::getenv("EDEN_FIGURE_PARTS");
        return value != nullptr && value[0] >= '1' && value[0] <= '3' ? value[0] - '0' : kParts;
    }();
    // Its steps: 0 the model, 1 the light, the tones and what lies over them, 2 the lines.
    const auto now = [part](int step) { return parts == 3 ? step == part : parts == 2 ? (step > 0) == (part > 0) : true; };
    ++parts_;
    const FigureFile &file = read_->file;
    // A changed face writes the places again: into new storage, as the GPU may still read the old.
    if (now(0) && (faces_ != faces_drawn_ || cloth_changed_))
    {
        std::vector<Vec3> places = places_;
        for (std::size_t s = 0; s < file.shapes.size(); ++s)
            if (faces_[s] != 0.0f)
                for (std::size_t i = 0; i < file.shapes[s].points.size(); ++i)
                    for (std::size_t k = 0; k < 3; ++k)
                        places[file.shapes[s].points[i]][k] += file.shapes[s].by[i][k] * faces_[s];
        glBindBuffer(GL_ARRAY_BUFFER, place_buffer_);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(places.size() * sizeof(places[0])), places.data(), GL_DYNAMIC_DRAW);
        if (cloth_changed_)
        {
            glBindBuffer(GL_ARRAY_BUFFER, direction_buffer_);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(directions_.size() * sizeof(directions_[0])), directions_.data(), GL_DYNAMIC_DRAW);
        }
        cloth_changed_ = false;
    }
    if (now(0))
    {
        if (bones_ != 0)
            glDeleteTextures(1, &bones_);
        bones_ = make_texture(GL_RGBA32F, static_cast<int>(matrices_.size() / 4), 1, GL_RGBA, GL_FLOAT, matrices_.data(), GL_NEAREST);
        matrices_drawn_ = matrices_;
        faces_drawn_ = faces_;
    }

    // The camera, and of its picture only the figure's part.
    const Camera view = camera();
    Vec3 eye{};
    for (std::size_t k = 0; k < 3; ++k)
        eye[k] = read_->centre[k] + view.toward[k] * kAway;
    const Mat4 look{view.across[0], view.up[0], view.toward[0], 0, view.across[1], view.up[1], view.toward[1], 0,
                    view.across[2], view.up[2], view.toward[2], 0, -dot(view.across, eye), -dot(view.up, eye), -dot(view.toward, eye), 1};
    const float wide = read_->right - read_->left, high = read_->high - read_->low;
    const float first = kAway + read_->near, last = kAway + read_->far;
    const Mat4 lens{2 / wide, 0, 0, 0, 0, 2 / high, 0, 0,
                    (read_->right + read_->left) / wide, (read_->high + read_->low) / high, -(last + first) / (last - first), -1,
                    0, 0, -2 * last * first / (last - first), 0};
    const Mat4 all = multiply(lens.data(), look.data());
    const float unit = file.unit, px = static_cast<float>(high_ * kScale) / (high * kAway / unit); // points to the look's unit
    const float deep_first = read_->near / unit, deep = (read_->far - read_->near) / unit;
    const float reach = std::min(static_cast<float>(kReachMost), std::ceil(kReach * kWeight * px) + 1.0f);

    const GLint shade_wide = std::min(kShadeMost, wide_ * kScale), shade_high = std::min(kShadeMost, high_ * kScale);
    const float length = std::sqrt(std::max(dot(file.sun, file.sun), 1.0e-6f));
    const Vec3 sun{file.sun[0] / length, file.sun[1] / length, file.sun[2] / length};
    const auto figure = [&](GLuint program) // what the figure's fragment shader wants, whatever it draws
    {
        const auto of = [program](const char *name) { return glGetUniformLocation(program, name); };
        glUniform3f(of("u_sun"), sun[0], sun[1], sun[2]);
        glUniform2f(of("u_deep"), read_->near, read_->far - read_->near);
        glUniform1i(of("u_direction"), 1);
        glUniform1i(of("u_shade"), 2);
        glUniform1f(of("u_shaded"), carried_ != nullptr ? 1.0f : 0.0f);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, direction_);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, carried_ != nullptr ? paint_ : direction_);
        glActiveTexture(GL_TEXTURE0);
        if (carried_ != nullptr)
        {
            glUniform2i(of("u_shade_size"), shade_wide, shade_high);
            glUniformMatrix4fv(of("u_shade_view"), 1, GL_FALSE, carried_->shade_view().data());
        }
    };
    const auto model = [&](Program program, std::size_t from, std::size_t to)
    {
        glUniformMatrix4fv(at(program, "u_view"), 1, GL_FALSE, all.data());
        glUniform4f(at(program, "u_way"), view.toward[0], view.toward[1], view.toward[2], dot(view.toward, read_->centre));
        glBindVertexArray(array_);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(to - from), GL_UNSIGNED_INT, reinterpret_cast<const void *>(from * 4));
    };
    const auto whole = [&] { glDrawArrays(GL_TRIANGLES, 0, 3); };
    const std::array<float, 4> nothing{};
    const float farthest = 1.0f;

    const auto shown = [&](Program program, bool top)
    {
        if (carried_ == nullptr)
            return top ? model(program, file.top_first, file.order.size()) : model(program, 0, file.top_first);
        for (const auto &[from, to] : carried_->parts(top))
            model(program, from, to);
    };

    // (Every part begins with these: a frame of the menu lies between them.)
    glViewport(0, 0, wide_ * kScale, high_ * kScale);
    glDepthFunc(GL_LEQUAL);
    glBindVertexArray(array_);
    timed(-1);
    if (now(0))
    {
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        if (carried_ != nullptr)
        {
            carried_->draw_shade(sun, array_, bones_, frames_[3], shade_wide, shade_high); // (the paint comes only later)
            glViewport(0, 0, wide_ * kScale, high_ * kScale);
        }
        // (One at a time: the PS5's OpenGL clears on the GPU only where a framebuffer has one picture. The three together took
        // it 25 of the 28 ms a picture needed.)
        for (const std::size_t one : {8, 9, 2})
        {
            glBindFramebuffer(GL_FRAMEBUFFER, frames_[one]);
            glClearBufferfv(GL_COLOR, 0, nothing.data());
        }
        use(kFigure, frames_[0], {{"u_bones", bones_}});
        timed(6);
        glClearBufferfv(GL_DEPTH, 0, &farthest);
        timed(7);
        figure(programs_[kFigure]);
        shown(kFigure, false);
        timed(8, true);
        if (carried_ != nullptr)
        {
            const GLuint program = carried_->program();
            glUseProgram(program);
            figure(program);
            glUniformMatrix4fv(glGetUniformLocation(program, "u_view"), 1, GL_FALSE, all.data());
            glUniform4f(glGetUniformLocation(program, "u_way"), view.toward[0], view.toward[1], view.toward[2], dot(view.toward, read_->centre));
            carried_->draw_pieces();
        }
        glDisable(GL_DEPTH_TEST);
        timed(0);
    }
    if (now(1))
    {
        for (int pass = 0; pass < 2; ++pass)
        {
            use(kEven, frames_[pass == 0 ? 1 : 2], {{"u_a", a_}, {"u_b", b_}, {"u_light", pass == 0 ? light2_ : light_}});
            glUniform2i(at(kEven, "u_step"), pass == 0 ? 1 : 0, pass == 0 ? 0 : 1);
            glUniform1f(at(kEven, "u_soft"), kTogether * px);
            glUniform1f(at(kEven, "u_near"), 0.02f / deep);
            whole();
        }
        timed(1);

        use(kTone, frames_[3], {{"u_a", a_}, {"u_b", b_}, {"u_light", light2_}, {"u_colour", colour_}, {"u_tones", tones_}});
        if (carried_ != nullptr)
            glUniform3fv(at(kTone, "u_palette"), static_cast<GLsizei>(carried_->file().palette.size()), carried_->file().palette[0].data());
        glClearBufferfv(GL_COLOR, 0, nothing.data());
        whole();
        if (file.top_first < file.order.size())
        {
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            use(kTop, frames_[3], {{"u_bones", bones_}, {"u_colour", colour_}});
            shown(kTop, true);
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
        }
        timed(2);
    }
    if (!now(2))
        return false;

    use(kEdge, frames_[4], {{"u_b", b_}});
    glUniform2f(at(kEdge, "u_deep"), deep_first, deep);
    glUniform1f(at(kEdge, "u_px"), px);
    glUniform1f(at(kEdge, "u_weight"), kWeight);
    glUniform1f(at(kEdge, "u_reach"), reach);
    glUniform2f(at(kEdge, "u_loose"), carried_ != nullptr ? 300.0f : -1.0f, carried_ != nullptr ? 302.0f : -1.0f);
    whole();
    timed(3);
    // (The nearest thin line goes where the light was.)
    for (const bool down : {false, true})
    {
        use(kNear, frames_[down ? 6 : 5], {{"u_line", down ? a_ : near_}, {"u_thin", down ? light_ : paint_}});
        glUniform2i(at(kNear, "u_step"), down ? 0 : 1, down ? 1 : 0);
        glUniform1i(at(kNear, "u_far"), static_cast<GLint>(reach));
        glUniform1f(at(kNear, "u_reach"), reach);
        whole();
    }

    timed(4);
    glViewport(0, 0, wide_, high_);
    use(kInk, frames_[7], {{"u_paint", paint_}, {"u_line", near_}, {"u_b", b_}, {"u_thin", light2_}});
    glUniform3f(at(kInk, "u_ink"), file.ink[0], file.ink[1], file.ink[2]);
    glUniform3f(at(kInk, "u_hair_ink"), file.hair_ink[0], file.hair_ink[1], file.hair_ink[2]);
    glUniform2f(at(kInk, "u_deep"), deep_first, deep);
    glUniform1f(at(kInk, "u_px"), px);
    glUniform1f(at(kInk, "u_reach"), reach);
    whole();
    timed(5);
    ++drawn_;
    ++pictures_;
    return true;
}

} // namespace pe::gfx
