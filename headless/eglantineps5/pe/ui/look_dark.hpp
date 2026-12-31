// EglantinePS5 - Settings > Appearance > Darker colors: a character's look with a light ground, in its dark version.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/look_style.hpp"

namespace pe::ui
{

// One of the cloths its pages lie on is so light that words on it are dark: such a look has a dark version.
bool light_ground(const LookStyle &look);
// That version, worked out from the look's own colours.
LookStyle darker_look(const LookStyle &look);
// Every colour of `a` on its way to the same one of `b`, `t` 0..1.
LookStyle between_looks(const LookStyle &a, const LookStyle &b, float t);

} // namespace pe::ui
