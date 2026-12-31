// EglantinePS5 - A self-test of the OpenGL features a 3D figure needs.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Off unless EDEN_FIGURE_TRIAL=1 is in the environment (env.txt). It then runs once, a small step
// after each launcher frame, draws only into its own pictures and writes to the log what works.
//
// The PS5's OpenGL ends the app when the GPU does not finish a job (it waits up to 30 seconds
// first), and nothing in the app can prevent that. So a note with the step's name is written
// before each step and taken away at the end: a trial that ended the app names the step at the
// next start and does not run again until the switch is set to 2.

#pragma once

#include <GL/glcorearb.h>

#include <memory>
#include <string>

namespace pe::gfx
{

class FigureTrial
{
  public:
    // note: the file for the step's name; the trial does not run where it cannot be written.
    explicit FigureTrial(std::string note, bool again = false);
    FigureTrial(const FigureTrial &) = delete;
    FigureTrial &operator=(const FigureTrial &) = delete;
    ~FigureTrial();

    // The next step. Call it after a frame was shown; true once there is nothing left to do.
    bool step();
    // Gives everything back; the OpenGL context must still be there. The trial is over then.
    void release();
    // Of the finished checks.
    int failed() const;
    int passed() const;

  private:
    struct Work;
    std::unique_ptr<Work> work_;
};

} // namespace pe::gfx
