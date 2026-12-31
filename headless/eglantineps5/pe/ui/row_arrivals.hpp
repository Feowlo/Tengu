// Tengu - Launcher: how the games of Home's row come. Each rises to its place from the middle of the screen's height, one
// after another; the one on the card comes as a square too and then opens to its banner, which pushes the others along.
// The launcher opens with the last few played. The rest come the same way when their files have been read, and those
// they go in front of make room.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <string>

#include "pe/gfx/draw_list.hpp"

namespace pe::ui
{

class RowArrivals
{
  public:
    // Each frame, with the row's games in order (each has a .file). `still`: nothing may move. `waiting`: the page has not
    // begun to show.
    template <typename Entries> void step(const Entries &entries, float dt, bool still, bool waiting)
    {
        if (still)
            open_ = 1.0f;
        else if (!waiting && !games_.empty())
            open_ = std::min(1.0f, open_ + dt / kOpen);
        std::map<std::string, One> now;
        turn_ = waiting ? turn_ : std::max(0.0f, turn_ - dt);
        for (std::size_t i = 0; i < entries.size(); ++i)
        {
            const float place = static_cast<float>(i);
            const auto was = games_.find(entries[i].file);
            One one{place, 1.0f};
            if (still || was == games_.end())
            {
                // Each has its turn, always as long after the one before, whenever it was found.
                one.age = still ? 1.0f : -turn_ / kSeconds;
                turn_ = still ? 0.0f : turn_ + kApart;
            }
            else
            {
                one = was->second;
                one.age = std::min(1.0f, one.age + (waiting ? 0.0f : dt / kSeconds));
                one.place += (place - one.place) * (1.0f - std::exp(-kFollow * dt));
                if (std::fabs(one.place - place) < 0.002f)
                    one.place = place;
            }
            now.emplace(entries[i].file, one);
        }
        games_ = std::move(now);
    }

    // How far from the card the game at `index` stands; the ones on the card and beside it go by the row alone.
    float at(const std::string &file, int index, float scroll) const
    {
        const float d = static_cast<float>(index) - scroll;
        const auto one = games_.find(file);
        return d < 1.0f || one == games_.end() ? d : std::max(1.0f, one->second.place - scroll);
    }
    // 0 not there yet .. 1 there.
    float in(const std::string &file) const
    {
        const auto one = games_.find(file);
        const float t = one == games_.end() ? 1.0f : std::clamp(one->second.age, 0.0f, 1.0f);
        return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
    }
    gfx::Rect slid(const std::string &file, gfx::Rect r) const
    {
        r.y += (kMiddle - r.y) * (1.0f - in(file));
        return r;
    }
    bool opened() const // the first ones are there
    {
        return open_ >= 1.0f;
    }
    // The card's width on its way from a square to `wide`: it begins once the card is nearly up.
    float opened(float square, float wide) const
    {
        const float t = std::clamp((open_ - kOpenFrom) / (1.0f - kOpenFrom), 0.0f, 1.0f);
        return square + (wide - square) * t * t * (3.0f - 2.0f * t);
    }

  private:
    static constexpr float kSeconds = 0.55f, kApart = 0.07f, kFollow = 12.0f, kMiddle = 540.0f;
    static constexpr float kOpen = 0.95f, kOpenFrom = 0.42f;
    struct One
    {
        float place;
        float age; // below 0: its turn has not come
    };
    std::map<std::string, One> games_;
    float turn_ = 0.0f; // seconds until the next one may start
    float open_ = 0.0f; // of kOpen seconds, since the first games came
};

} // namespace pe::ui
