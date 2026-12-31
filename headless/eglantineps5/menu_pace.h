// EglantinePS5 - Where the menu's frames come late: for each page how many, and what took the time.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// logs/menu-pace.txt, one line a page, written anew when a page is left. (The menu's stderr is not kept.)
#pragma once

#include "../storage_paths.h"
#include "pe/gfx/figure.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <utility>

namespace Eden {

class MenuPace {
public:
    ~MenuPace() { Write(); }
    // One frame, in ms: the whole of it, and its update, its drawing (with the character) and the wait for the display.
    // `figure`: the character was drawn in it.
    void Add(const std::string& page, float whole, float update, float draw, float present, bool figure) {
        if (page != page_) {
            if (since_ >= 60) Write();
            page_ = page;
            since_ = 0;
        }
        if (++since_ < 30) return; // (what a page loads as it opens is not how it runs)
        Page& to = pages_[page];
        const bool late = whole > 20.0f; // (the rest between two looks is not in it)
        ++to.frames;
        to.late += late;
        to.figure += figure;
        to.late_figure += late && (figure || figure_before_);
        to.update += update, to.draw += draw, to.present += present;
        if (figure) to.whole_figure += whole;
        to.worst = std::max(to.worst, whole);
        to.worst_update = std::max(to.worst_update, update);
        to.worst_draw = std::max(to.worst_draw, draw);
        figure_before_ = figure;
    }
    // The same, from the moments of the frame (std::chrono::steady_clock) and how often the character was drawn so far.
    template <class Moment>
    void Frame(const std::string& page, Moment start, Moment updated, Moment drawn, Moment done, const pe::gfx::Figure& figure) {
        const auto ms = [](auto time) { return std::chrono::duration<float, std::milli>(time).count(); };
        Add(page, ms(done - start), ms(updated - start), ms(drawn - updated), ms(done - drawn), std::exchange(figures_, figure.parts()) != figure.parts());
        times_ = &figure;
    }
    // Whether that frame was put on the display (else the page looked as before: menu_power.h), and how much of the screen
    // was drawn for it.
    void Drawn(bool shown, float share) {
        if (since_ < 30) return;
        Page& to = pages_[page_];
        to.shown += shown;
        to.parts += shown && share < 1.0f;
        to.share += share;
    }
    void Write() const {
        std::FILE* file = std::fopen(LogFile("menu-pace.txt").c_str(), "w");
        if (file == nullptr) return;
        std::fputs("page frames late figure late_with_figure mean_ms:with_figure update draw present worst_ms:frame update draw redrawn skipped in_parts mean_screen_%\n", file);
        for (const auto& [name, p] : pages_) {
            const float n = static_cast<float>(std::max(1L, p.frames));
            std::fprintf(file, "%s %ld %ld %ld %ld %.2f %.2f %.2f %.2f %.1f %.1f %.1f %ld %ld %ld %.1f\n", name.c_str(), p.frames, p.late, p.figure, p.late_figure,
                         static_cast<double>(p.whole_figure / static_cast<float>(std::max(1L, p.figure))),
                         static_cast<double>(p.update / n), static_cast<double>(p.draw / n), static_cast<double>(p.present / n),
                         static_cast<double>(p.worst), static_cast<double>(p.worst_update), static_cast<double>(p.worst_draw),
                         p.shown, p.frames - p.shown, p.parts, static_cast<double>(100.0f * p.share / static_cast<float>(std::max(1L, p.shown))));
        }
        if (times_ != nullptr) std::fprintf(file, "%s\n", times_->times().c_str());
        std::fclose(file);
    }

private:
    struct Page {
        long frames = 0, late = 0, figure = 0, late_figure = 0, shown = 0, parts = 0;
        float share = 0.0f;
        float whole_figure = 0.0f, update = 0.0f, draw = 0.0f, present = 0.0f, worst = 0.0f, worst_update = 0.0f, worst_draw = 0.0f;
    };
    std::map<std::string, Page> pages_;
    std::string page_;
    int since_ = 0, figures_ = 0;
    const pe::gfx::Figure* times_ = nullptr;
    bool figure_before_ = false;
};

} // namespace Eden
