// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numbers>
#include <utility>
#include "hid_core/resources/mouse/jcms_input.h"
#include "ps5_pad.hpp"

namespace Eden {
// A DualSense in place of a second-generation small controller used as a mouse (a sports game's Skateboarding).
//
// What the player does: the thumb on the touchpad is the hand on the table. A swipe towards the player
// kicks, tilting the whole controller steers, a flick up and off the touchpad jumps, R2 (ZR) brakes.
// Lifting the thumb to start the next swipe does nothing: the hand is then taken to rest on the table.
//
// What the game gets: the two sensors it asked for (jcms.h) lie on a surface and move with the thumb, and
// the motion of a small controller standing on its inner edge, turned by the DualSense's sideways lean. The
// lean alone: a DualSense is held with its front up or down as one likes, and the small controller would not lie
// on the table then. A jump is a movement of its own: off the surface, its front thrown up, and back.
//
// When: only once a game has opened the sensors, and only from the first deliberate touch on, not a click. The
// lean must go on without the thumb, so the edge pose stays: while the game says it plays
// Skateboarding, else until the touchpad was left alone for a while (a tutorial, before the game has said what
// it plays). While the game says it plays another sport, never. Until then, and in every other
// game, motion is not touched. Between the two poses the controller is turned over in a quarter of a
// second with the matching angular velocity: a game follows that, and not a pose that jumps.
class JoyConMouse {
public:
    // EDEN_PAD_MOUSE=0 switches it off; else e.g. EDEN_PAD_MOUSE=scale=3,flick=200
    struct Numbers {
        bool on = true;
        float scale = 2.0f;    // sensor counts for one step of the touchpad (1920 x 1080); below 0: the other way
        float tilt = 1.0f;     // degrees of the small controller's lean for one of the DualSense's
        float dead = 3.0f;     // degrees of lean that still count as straight
        float flick = 150.0f;  // touchpad steps upwards in the last 120 ms before the thumb leaves: a jump
        float hold = 250.0f;   // ms the thumb must rest before the pose changes, where the sport is not known
        float idle = 20.0f;    // seconds without a touch until the pose changes back, where the sport is not known
        int hand = 0;          // 1 left, 2 right; 0: by the trigger pressed first (L2 left, R2 right), right until then
    };
    static Numbers Parse(const char* text) {
        Numbers n;
        if (text == nullptr) return n;
        if (std::strcmp(text, "0") == 0) n.on = false;
        const std::pair<const char*, float*> names[] = {{"scale=", &n.scale}, {"tilt=", &n.tilt}, {"dead=", &n.dead},
                                                        {"flick=", &n.flick}, {"hold=", &n.hold}, {"idle=", &n.idle}};
        for (const char* at = text; at != nullptr; at = std::strchr(at, ',')) {
            if (*at == ',') ++at;
            for (const auto& [name, value] : names) {
                if (std::strncmp(at, name, std::strlen(name)) != 0) continue;
                const float read = std::strtof(at + std::strlen(name), nullptr);
                if (std::isfinite(read)) *value = read;
            }
            if (std::strncmp(at, "hand=", 5) == 0) n.hand = at[5] == 'l' ? 1 : at[5] == 'r' ? 2 : 0;
        }
        return n;
    }

    // One sample of the DualSense. gyro (rad/s) and accel (G) are its own, in its axes; changed only while
    // the small controller's pose applies.
    void Step(std::size_t player, const ps5::pad::Data& raw, std::uint64_t delta_us, ps5::pad::Vector3& gyro, ps5::pad::Vector3& accel) {
        static const Numbers shared = Parse(std::getenv("EDEN_PAD_MOUSE"));
        Step(player, raw, delta_us, gyro, accel, shared);
    }
    void Step(std::size_t player, const ps5::pad::Data& raw, std::uint64_t delta_us, ps5::pad::Vector3& gyro, ps5::pad::Vector3& accel,
              const Numbers& n) {
        using Service::HID::JcmsInput;
        const int sport = JcmsInput::sport.load(std::memory_order_relaxed);
        const bool usable = n.on && JcmsInput::in_use.load(std::memory_order_relaxed) && sport != JcmsInput::OtherSport;
        if (!usable && blend == 0.0f) {
            if (known) *this = {};
            return;
        }
        const float dt = std::clamp(static_cast<float>(delta_us) * 1e-6f, 0.0005f, 0.1f);
        Lean(gyro, accel, dt);
        const bool in_pose = wanted && blend == 1.0f;
        const auto [dx, dy] = Finger(raw, dt, n, sport, usable, in_pose);
        if (!wanted && blend == 0.0f) return;

        if (wanted) Hand(raw, n);
        side += std::clamp((left ? -kQuarter : kQuarter) - side, -4.0f * kQuarter * dt / kTurnS, 4.0f * kQuarter * dt / kTurnS);
        blend = std::clamp(blend + (wanted ? dt : -dt) / kTurnS, 0.0f, 1.0f);
        const float part = blend * blend * (3.0f - 2.0f * blend);

        // The jump: up, held, down.
        float raised = 0.0f, raised_speed = 0.0f, raised_push = 0.0f;
        if (jump >= 0.0f) {
            jump += dt;
            const bool rising = jump < kUpS;
            const float length = rising ? kUpS : kDownS;
            const float t = rising ? jump / kUpS : std::clamp((jump - kUpS - kHoldS) / kDownS, 0.0f, 1.0f);
            const float way = rising ? kJump : -kJump;
            raised = (rising ? 0.0f : kJump) + way * t * t * t * (10.0f - 15.0f * t + 6.0f * t * t);
            raised_speed = way * 30.0f * t * t * (1.0f - t) * (1.0f - t) / length;
            raised_push = way * 60.0f * t * (1.0f - t) * (1.0f - 2.0f * t) / (length * length);
            if (jump >= kUpS + kHoldS + kDownS) jump = -1.0f;
        }
        const bool surface = wanted && blend == 1.0f && jump < 0.0f;

        // The sensors. (Whole counts; what is left over waits for the next sample.)
        const float x = surface ? dx * n.scale + rest_x : 0.0f, y = surface ? dy * n.scale + rest_y : 0.0f;
        const int whole_x = static_cast<int>(x), whole_y = static_cast<int>(y);
        rest_x = x - static_cast<float>(whole_x);
        rest_y = y - static_cast<float>(whole_y);
        if (surface || on_surface) JcmsInput::Move(player, 3, surface, whole_x, whole_y); // both hands: the game reads the one it plays with
        on_surface = surface;

        // The pose, from the DualSense's to the small controller's: first turned up about X by pitch, then about Z by roll.
        const float degrees = kQuarter / 90.0f;
        const float leaned = std::clamp(std::copysign(std::max(0.0f, std::abs(lean) - n.dead * degrees), lean) * n.tilt, -60.0f * degrees, 60.0f * degrees);
        const float pitch = (1.0f - part) * up + raised;
        const float roll = (1.0f - part) * lean + part * (leaned + side);
        const float pitch_speed = posed ? (pitch - last_pitch) / dt : 0.0f, roll_speed = posed ? (roll - last_roll) / dt : 0.0f;
        last_pitch = pitch;
        last_roll = roll;
        posed = blend > 0.0f;

        // The slide pushes the small controller as the hand would (kMetre: 1200 counts are 16 cm).
        const float before = slide;
        slide += (dy * std::abs(n.scale) * kMetre / dt - slide) * std::min(1.0f, dt / 0.03f);
        const float push = surface ? std::clamp((slide - before) / dt / kG, -3.0f, 3.0f) : 0.0f;

        const float c = std::cos(roll), s = std::sin(roll);
        const float fy = std::cos(pitch) + raised_push * kArm / kG;
        const float fz = -std::sin(pitch) + raised_speed * raised_speed * kArm / kG + push;
        accel = {s * fy, c * fy, fz};
        gyro = {c * pitch_speed, -s * pitch_speed, roll_speed};
    }
    // The controller went away, or the app's own screen is open: nothing is held or moved.
    void Away(std::size_t player) {
        if (on_surface) Service::HID::JcmsInput::Move(player, 3, false, 0, 0);
        *this = {};
    }

private:
    static constexpr float kQuarter = std::numbers::pi_v<float> / 2.0f;
    static constexpr float kG = 9.81f;
    static constexpr float kTurnS = 0.25f;                          // from one pose to the other
    static constexpr float kUpS = 0.16f, kHoldS = 0.12f, kDownS = 0.28f; // a jump
    static constexpr float kJump = kQuarter / 2.0f, kArm = 0.18f;   // 45 degrees, about the wrist
    static constexpr float kMetre = 0.16f / 1200.0f;

    // How the DualSense is held: its lean to a side (left is positive) and its front up, from both sensors.
    void Lean(const ps5::pad::Vector3& w, const ps5::pad::Vector3& a, float dt) {
        const float length = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
        lean += (w.z * std::cos(up) + w.y * std::sin(up)) * dt; // about the direction that is level and points at the player
        up += w.x * dt;
        if (length > 0.8f && length < 1.2f) {
            const float to_lean = std::asin(std::clamp(a.x / length, -1.0f, 1.0f)), to_up = std::atan2(-a.z, a.y);
            const float part = known ? std::min(1.0f, dt / 0.25f) : 1.0f;
            lean += (to_lean - lean) * part;
            up += std::remainder(to_up - up, 4.0f * kQuarter) * part;
            known = true;
        }
    }
    void Hand(const ps5::pad::Data& raw, const Numbers& n) {
        if (n.hand != 0) {
            left = n.hand == 1;
        } else if (!hand_known) {
            const bool l = raw.triggers.l2 > 127, r = raw.triggers.r2 > 127;
            if (l == r) return;
            left = l;
            hand_known = true;
        }
    }
    std::pair<float, float> Finger(const ps5::pad::Data& raw, float dt, const Numbers& n, int sport, bool usable, bool in_pose) {
        using Service::HID::JcmsInput;
        const bool mine = sport == JcmsInput::MouseSport;
        const bool click = (raw.buttons & ps5::pad::kButtonTouchPad) != 0;
        std::pair<float, float> moved{};
        if (!usable) {
            wanted = finger = false;
        } else if (raw.touch.count > 0) {
            const auto& at = raw.touch.points[0];
            const float x = at.x, y = at.y;
            if (!finger || at.id != id) {
                finger = true;
                clicked = false;
                id = at.id;
                down_s = 0.0f;
                trail_size = 0;
            } else {
                moved = {x - last_x, y - last_y};
            }
            last_x = x;
            last_y = y;
            down_s += dt;
            clicked |= click;
            if (clicked) moved = {}; // (the click is a button of the game's)
            for (std::size_t i = 0; i < trail_size; ++i) trail[i].age += dt;
            if (trail_size == trail.size()) std::rotate(trail.begin(), trail.begin() + 1, trail.end());
            else ++trail_size;
            trail[trail_size - 1] = {0.0f, x, y};
            idle_s = 0.0f;
            if (!wanted && !clicked && (mine || down_s * 1000.0f >= n.hold)) {
                wanted = true;
                if (notes < 8) {
                    ++notes;
                    std::fprintf(stderr, "EDEN_PAD_MOUSE the DualSense is a small controller on a table now (sport %s)\n", mine ? "Skateboard" : "not said yet");
                }
            }
        } else {
            if (finger && !clicked && in_pose && jump < 0.0f) {
                for (std::size_t i = 0; i < trail_size; ++i) {
                    if (trail[i].age > 0.12f) continue;
                    const float raised = trail[i].y - last_y;
                    if (raised >= n.flick && raised > 1.5f * std::abs(trail[i].x - last_x)) jump = 0.0f;
                    break;
                }
            }
            finger = false;
            idle_s += dt;
            if (wanted && !mine && idle_s > n.idle) {
                wanted = hand_known = false;
                if (notes < 8) {
                    ++notes;
                    std::fprintf(stderr, "EDEN_PAD_MOUSE the DualSense is held as usual again\n");
                }
            }
        }
        return moved;
    }

    struct Point {
        float age, x, y;
    };
    static inline unsigned notes = 0;
    std::array<Point, 64> trail{};
    std::size_t trail_size = 0;
    float last_x = 0, last_y = 0, down_s = 0, idle_s = 0;
    int id = -1;
    bool finger = false, clicked = false, wanted = false;
    bool left = false, hand_known = false, known = false, posed = false, on_surface = false;
    float lean = 0, up = 0, side = kQuarter, blend = 0, jump = -1, slide = 0;
    float last_pitch = 0, last_roll = 0, rest_x = 0, rest_y = 0;
};
}
