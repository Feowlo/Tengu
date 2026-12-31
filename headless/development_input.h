// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <istream>
#include <optional>
#include <string>
#include "ps5_pad.hpp"

namespace Eden {
// Development-only file commands: "id mask duration [lx ly rx ry]" (sticks 0-255, 128 is
// centre; absent means centred). A pulse expires even if its sender disappears. Bits 24-25 of
// the mask are the player (0-3; EglantinePS5, for split-screen tests with EDEN_DEV_PLAYERS).
//
// After the sticks (which are then needed) a command may carry a gesture, in either order:
//   motion N  t gx gy gz ax ay az   (N times)
//   mouse HANDS N  t surface dx dy  (N times)
// motion: what the DualSense's sensors would read at t ms, in its own axes (x to the right, y up out
// of its face, z towards the player): rad/s, and G with gravity in it (lying flat: 0 1 0). In between
// it is interpolated. The last line's acceleration stays after the command, with no turning: the pose
// the controller is left in. mouse: the second-generation small controller's sensors (hid_core/resources/mouse/jcms_input.h;
// HANDS 1 left, 2 right, 3 both): from t on, whether it lies on a surface, and how far it moves until
// the next line's t, in the sensor's counts. The last line's "surface" stays after the command.
// A gesture that starts in another pose than the controller was left in (flat, or on its edge as a mouse) is
// preceded by a turn from one to the other (EnterFrom), 200 ms on top of the duration.
// The t rise, the last one is at most the duration. A gesture that breaks these rules refuses the command.
//
// A command fires once in the process: the launcher and every game session read the same file
// with a reader of their own, and a file a run left behind once ended every game its owner
// started (it held the "end game" shortcut). IgnoreExisting, called when the process starts,
// counts what is already in the file as taken.
struct DevelopmentInput {
    static inline std::atomic<std::uint64_t> taken{0};
    static void IgnoreExisting(std::istream& input) {
        std::uint64_t id{};
        if (input >> id && id > taken.load(std::memory_order_relaxed)) taken.store(id, std::memory_order_relaxed);
    }

    std::uint64_t sequence{}, until{};
    std::uint32_t buttons{};
    std::uint32_t player{};
    ps5::pad::Stick left{128, 128}, right{128, 128};
    bool active{};
    struct MotionKey {
        std::uint64_t at;
        ps5::pad::Vector3 gyro, accel;
    };
    struct MouseKey {
        std::uint64_t at;
        bool surface;
        int dx, dy;
    };
    static constexpr std::size_t kMaxKeys = 64;
    std::array<MotionKey, kMaxKeys> motion{};
    std::array<MouseKey, kMaxKeys> mouse{};
    std::size_t motion_keys{}, mouse_keys{};
    std::uint32_t mouse_hands{};
    std::uint64_t start{};
    ps5::pad::Vector3 pose{0.0f, 1.0f, 0.0f}; // which way is up for the controller before the command
    std::uint64_t lead{};                     // ms of the turn from there to the gesture's first pose
    int mouse_x{}, mouse_y{}; // how much of the movement was given out

    bool Read(std::istream& input, std::uint64_t now) {
        std::uint64_t id{}, mask{}, duration{};
        if (!(input >> id >> mask >> duration) || id <= taken.load(std::memory_order_relaxed) ||
            (mask & ~std::uint64_t(0x310FFFF)) ||
            duration == 0 || duration > 3000) return false;
        unsigned lx = 128, ly = 128, rx = 128, ry = 128;
        if (!(input >> lx >> ly >> rx >> ry)) {
            lx = ly = rx = ry = 128;
        } else if (lx > 255 || ly > 255 || rx > 255 || ry > 255) {
            return false;
        } else if (!ReadGesture(input, duration)) {
            return false;
        }
        taken.store(id, std::memory_order_relaxed);
        sequence = id;
        buttons = static_cast<std::uint32_t>(mask & 0x10FFFF);
        player = static_cast<std::uint32_t>(mask >> 24) & 3u;
        left = {static_cast<std::uint8_t>(lx), static_cast<std::uint8_t>(ly)};
        right = {static_cast<std::uint8_t>(rx), static_cast<std::uint8_t>(ry)};
        start = now;
        until = now + duration;
        active = true;
        return true;
    }
    // Which way is up for the controller after this command.
    ps5::pad::Vector3 EndPose() const { return motion_keys != 0 ? motion[motion_keys - 1].accel : pose; }
    // The command starts from the pose the one before left. The emulated sensor works out its direction
    // mostly from the turning: a pose that changed without any was followed over several seconds, and
    // the skater of a sports game leaned to one side meanwhile (run 387t).
    void EnterFrom(const ps5::pad::Vector3& up) {
        pose = up;
        if (motion_keys == 0 || Angle(pose, motion[0].accel) < 0.35f) return;
        lead = 200;
        start += lead;
        until += lead;
    }
    std::optional<ps5::pad::Data> Sample(std::uint64_t now) {
        if (!active) return {};
        auto sample = ps5::pad::neutral_data();
        sample.connected = 1;
        if (now < until) {
            sample.buttons = buttons;
            sample.left_stick = left;
            sample.right_stick = right;
            if (motion_keys != 0) SetMotion(sample, now);
        } else {
            if (motion_keys != 0) SetMotion(sample, now);
            active = false; // One final neutral sample releases the pulse.
        }
        return sample;
    }
    struct MouseStep {
        std::uint32_t hands;
        bool surface;
        int dx, dy;
    };
    // The mouse sensors' movement since the last call. Call it before Sample, which ends the command.
    std::optional<MouseStep> TakeMouse(std::uint64_t now) {
        if (!active || mouse_keys == 0 || now < start + mouse[0].at) return {};
        const std::uint64_t t = now - start;
        std::size_t at = 0;
        double x = 0, y = 0;
        for (std::size_t i = 0; i < mouse_keys && mouse[i].at <= t; ++i) {
            at = i;
            const std::uint64_t end = i + 1 < mouse_keys ? mouse[i + 1].at : until - start;
            const double part = t >= end ? 1.0 : static_cast<double>(t - mouse[i].at) / static_cast<double>(end - mouse[i].at);
            x += mouse[i].dx * part;
            y += mouse[i].dy * part;
        }
        const int whole_x = static_cast<int>(std::lround(x)), whole_y = static_cast<int>(std::lround(y));
        const MouseStep step{mouse_hands, mouse[at].surface, whole_x - mouse_x, whole_y - mouse_y};
        mouse_x = whole_x;
        mouse_y = whole_y;
        return step;
    }

private:
    static ps5::pad::Vector3 Unit(const ps5::pad::Vector3& v) {
        const float length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return length > 0.0f ? ps5::pad::Vector3{v.x / length, v.y / length, v.z / length} : ps5::pad::Vector3{0.0f, 1.0f, 0.0f};
    }
    static float Angle(const ps5::pad::Vector3& from, const ps5::pad::Vector3& to) {
        const auto a = Unit(from), b = Unit(to);
        return std::acos(std::clamp(a.x * b.x + a.y * b.y + a.z * b.z, -1.0f, 1.0f));
    }
    // "Up" moves over the controller from the old pose to the new one; the controller turns the other way.
    void SetLead(ps5::pad::Data& sample, std::uint64_t now) const {
        const auto a = Unit(pose), b = Unit(motion[0].accel);
        const float angle = Angle(pose, motion[0].accel), part = 1.0f - static_cast<float>(start - now) / static_cast<float>(lead);
        const float at = angle * part * part * (3.0f - 2.0f * part);
        const float speed = angle * 6.0f * part * (1.0f - part) * 1000.0f / static_cast<float>(lead);
        const float ka = std::sin(angle - at) / std::sin(angle), kb = std::sin(at) / std::sin(angle), k = -speed / std::sin(angle);
        sample.acceleration = {a.x * ka + b.x * kb, a.y * ka + b.y * kb, a.z * ka + b.z * kb};
        sample.angular_velocity = {(a.y * b.z - a.z * b.y) * k, (a.z * b.x - a.x * b.z) * k, (a.x * b.y - a.y * b.x) * k};
    }
    bool ReadGesture(std::istream& input, std::uint64_t duration) {
        for (std::string word; input >> word;) {
            std::size_t count{};
            if (word == "motion" && motion_keys == 0) {
                if (!(input >> count) || count == 0 || count > kMaxKeys) return false;
                for (std::size_t i = 0; i < count; ++i) {
                    auto& key = motion[i];
                    if (!(input >> key.at >> key.gyro.x >> key.gyro.y >> key.gyro.z >> key.accel.x >> key.accel.y >> key.accel.z) ||
                        key.at > duration || (i != 0 && key.at <= motion[i - 1].at)) return false;
                    // A DualSense measures up to 2000 degrees a second; 16 G is more than any swing.
                    for (const float turn : {key.gyro.x, key.gyro.y, key.gyro.z}) if (!(std::abs(turn) <= 35.0f)) return false;
                    for (const float g : {key.accel.x, key.accel.y, key.accel.z}) if (!(std::abs(g) <= 16.0f)) return false;
                }
                motion_keys = count;
            } else if (word == "mouse" && mouse_keys == 0) {
                if (!(input >> mouse_hands >> count) || mouse_hands == 0 || mouse_hands > 3 || count == 0 || count > kMaxKeys) return false;
                for (std::size_t i = 0; i < count; ++i) {
                    auto& key = mouse[i];
                    if (!(input >> key.at >> key.surface >> key.dx >> key.dy) || key.at > duration ||
                        (i != 0 && key.at <= mouse[i - 1].at) || std::abs(key.dx) > 20000 || std::abs(key.dy) > 20000) return false;
                }
                mouse_keys = count;
            } else {
                break; // (what follows the numbers was never read)
            }
        }
        return true;
    }
    void SetMotion(ps5::pad::Data& sample, std::uint64_t now) const {
        sample.timestamp_us = now * 1000;
        if (now < start) return SetLead(sample, now);
        const auto& last = motion[motion_keys - 1];
        const std::uint64_t t = now - start;
        if (now >= until) {
            sample.acceleration = last.accel; // still, in the pose it ended in
            return;
        }
        std::size_t next = 0;
        while (next < motion_keys && motion[next].at <= t) ++next;
        if (next == 0 || next == motion_keys) {
            const auto& key = next == 0 ? motion[0] : last;
            sample.angular_velocity = key.gyro;
            sample.acceleration = key.accel;
            return;
        }
        const auto &from = motion[next - 1], &to = motion[next];
        const float part = static_cast<float>(t - from.at) / static_cast<float>(to.at - from.at);
        const auto mix = [part](const ps5::pad::Vector3& a, const ps5::pad::Vector3& b) {
            return ps5::pad::Vector3{a.x + (b.x - a.x) * part, a.y + (b.y - a.y) * part, a.z + (b.z - a.z) * part};
        };
        sample.angular_velocity = mix(from.gyro, to.gyro);
        sample.acceleration = mix(from.accel, to.accel);
    }
};
}
