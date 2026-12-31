// EglantinePS5 - The start animation: its table, its timing and its pictures on the page.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/start_animation.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

namespace pe::ui
{

namespace
{
constexpr std::size_t kMostText = 64 * 1024, kMostGroups = 32, kMostLayers = 96, kMostKeys = 64;
constexpr float kBig = 1.0e6f;
} // namespace

StartPose start_pose(const std::vector<StartKey> &keys, float time)
{
    if (keys.empty())
        return {};
    if (time <= keys.front().time)
        return keys.front().pose;
    for (std::size_t i = 1; i < keys.size(); ++i)
    {
        const StartKey &a = keys[i - 1], &b = keys[i];
        if (time >= b.time)
            continue;
        const float t = (time - a.time) / (b.time - a.time), e = t * t * (3.0f - 2.0f * t);
        const auto mix = [e](float from, float to) { return from + (to - from) * e; };
        return {mix(a.pose.x, b.pose.x), mix(a.pose.y, b.pose.y), mix(a.pose.sx, b.pose.sx), mix(a.pose.sy, b.pose.sy),
                mix(a.pose.turn, b.pose.turn)};
    }
    return keys.back().pose;
}

bool StartAnimation::parse(std::string_view text)
{
    *this = {};
    if (text.size() > kMostText)
        return false;
    std::vector<std::string> names;
    std::vector<StartKey> *keys = nullptr; // of the group or layer being read
    bool version = false, have_page = false, have_length = false, have_background = false, ended = false;

    const auto read = [&]() -> bool {
        std::size_t at = 0;
        while (at < text.size() && !ended)
        {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            std::string line{text.substr(at, end - at)};
            at = end + 1;
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty() || line.front() == '#')
                continue;
            std::vector<std::string> words;
            for (std::size_t from = line.find_first_not_of(' '); from != std::string::npos;)
            {
                const std::size_t to = std::min(line.find(' ', from), line.size());
                words.push_back(line.substr(from, to - from));
                from = line.find_first_not_of(' ', to);
            }
            if (words.empty())
                continue;
            const std::string &word = words.front();
            float n[16];
            // The words from `first` as `count` numbers, and no more.
            const auto numbers = [&](std::size_t first, std::size_t count) {
                if (words.size() != first + count)
                    return false;
                for (std::size_t i = 0; i < count; ++i)
                {
                    char *stop = nullptr;
                    n[i] = std::strtof(words[first + i].c_str(), &stop);
                    if (*stop != '\0' || !std::isfinite(n[i]) || std::fabs(n[i]) > kBig)
                        return false;
                }
                return true;
            };
            if (!version)
            {
                if (word != "tengu-start" || !numbers(1, 1) || n[0] != 1.0f)
                    return false;
                version = true;
            }
            else if (word == "page")
            {
                if (!numbers(1, 3) || n[0] <= 0.0f || n[0] > 100.0f)
                    return false;
                page = n[0], centre_x = n[1], centre_y = n[2], have_page = true;
            }
            else if (word == "background")
            {
                if (!numbers(1, 3))
                    return false;
                for (int i = 0; i < 3; ++i)
                    background[i] = std::clamp(n[i] / 255.0f, 0.0f, 1.0f);
                have_background = true;
            }
            else if (word == "length")
            {
                if (!numbers(1, 2) || n[0] <= 0.0f || n[0] > 10.0f || n[1] <= 0.0f || n[1] > 60.0f)
                    return false;
                length = n[0], wait_length = n[1], have_length = true;
            }
            else if (word == "group")
            {
                if (words.size() < 2 || !numbers(2, 4) || groups.size() >= kMostGroups)
                    return false;
                names.push_back(words[1]);
                groups.push_back({n[0], n[1], n[2], n[3], 0.0f, 0.0f, {}});
                keys = &groups.back().keys;
            }
            else if (word == "fade")
            {
                if (groups.empty() || !layers.empty() || !numbers(1, 2) || n[1] <= n[0])
                    return false;
                groups.back().fade_from = n[0], groups.back().fade_until = n[1];
            }
            else if (word == "layer")
            {
                if (words.size() < 3 || !numbers(3, 10) || layers.size() >= kMostLayers)
                    return false;
                const auto group = std::find(names.begin(), names.end(), words[2]);
                if (group == names.end())
                    return false;
                for (int i = 0; i < 4; ++i)
                    if (n[i] < 0.0f || n[i] > 8192.0f || n[i] != std::floor(n[i]))
                        return false;
                if (n[2] < 1.0f || n[3] < 1.0f || n[6] <= 0.0f || n[7] <= 0.0f)
                    return false;
                StartLayer layer;
                layer.group = static_cast<int>(group - names.begin());
                layer.atlas_x = static_cast<int>(n[0]), layer.atlas_y = static_cast<int>(n[1]);
                layer.atlas_w = static_cast<int>(n[2]), layer.atlas_h = static_cast<int>(n[3]);
                layer.x = n[4], layer.y = n[5], layer.w = n[6], layer.h = n[7];
                layer.pivot_x = n[8], layer.pivot_y = n[9];
                layers.push_back(std::move(layer));
                keys = &layers.back().keys;
            }
            else if (word == "times")
            {
                if (layers.empty() || !numbers(1, 2) || n[1] <= n[0] || layers.back().times.size() >= 2 * kMostKeys)
                    return false;
                layers.back().times.insert(layers.back().times.end(), {n[0], n[1]});
            }
            else if (word == "key" || word == "wait")
            {
                std::vector<StartKey> *to = word == "key" ? keys : layers.empty() ? nullptr : &layers.back().wait;
                if (to == nullptr || !numbers(1, 6) || to->size() >= kMostKeys ||
                    (!to->empty() && n[0] <= to->back().time))
                    return false;
                to->push_back({n[0], {n[1], n[2], n[3], n[4], n[5]}});
            }
            else if (word == "end")
                ended = true;
            else
                return false;
        }
        return ended && have_page && have_length && have_background && !layers.empty();
    };

    const bool good = read();
    if (!good)
        *this = {};
    return good;
}

bool StartAnimation::fits(int width, int height) const
{
    for (const StartLayer &layer : layers)
        if (layer.atlas_x + layer.atlas_w > width || layer.atlas_y + layer.atlas_h > height)
            return false;
    return !layers.empty();
}

void StartAnimation::quads(float time, std::vector<StartQuad> *out) const
{
    out->clear();
    const float base = std::min(time, length);
    for (const StartLayer &layer : layers)
    {
        const StartGroup &group = groups[static_cast<std::size_t>(layer.group)];
        if (base < group.show || base >= group.hide)
            continue;
        bool shown = layer.times.empty();
        for (std::size_t i = 0; i + 1 < layer.times.size(); i += 2)
            shown = shown || (base >= layer.times[i] && base < layer.times[i + 1]);
        if (!shown)
            continue;
        const float opacity = group.fade_until > group.fade_from ?
            std::clamp((base - group.fade_from) / (group.fade_until - group.fade_from), 0.0f, 1.0f) : 1.0f;
        const StartPose own = time > length && !layer.wait.empty() ?
            start_pose(layer.wait, std::fmod(time - length, wait_length)) : start_pose(layer.keys, base);
        // First the layer itself (its middle and size), then its group.
        float w = layer.w * own.sx, h = layer.h * own.sy;
        float cx = layer.pivot_x + (layer.x + 0.5f * layer.w - layer.pivot_x) * own.sx;
        float cy = layer.pivot_y + (layer.y + 0.5f * layer.h - layer.pivot_y) * own.sy;
        const auto turned = [](float degrees, float px, float py, float &x, float &y) {
            const float a = degrees * 3.14159265f / 180.0f, dx = x - px, dy = y - py;
            x = px + std::cos(a) * dx - std::sin(a) * dy;
            y = py + std::sin(a) * dx + std::cos(a) * dy;
        };
        turned(own.turn, layer.pivot_x, layer.pivot_y, cx, cy);
        cx += own.x, cy += own.y;
        const StartPose moved = start_pose(group.keys, base);
        cx = group.pivot_x + (cx - group.pivot_x) * moved.sx;
        cy = group.pivot_y + (cy - group.pivot_y) * moved.sy;
        turned(moved.turn, group.pivot_x, group.pivot_y, cx, cy);
        cx += moved.x, cy += moved.y;
        w *= moved.sx * page, h *= moved.sy * page;
        if (w < 0.5f || h < 0.5f)
            continue; // an open eye's lid
        out->push_back({&layer,
                        {960.0f + (cx - centre_x) * page - 0.5f * w, 540.0f + (cy - centre_y) * page - 0.5f * h, w, h},
                        (own.turn + moved.turn) * 3.14159265f / 180.0f, opacity});
    }
}

void StartRun::step(float dt, bool ready)
{
    if (!leaving)
    {
        time += dt;
        leaving = (ready && time >= (still ? kStill : length)) || time >= kLongest;
    }
    else
    {
        time += dt;
        fade += dt / kFade;
    }
}

} // namespace pe::ui
