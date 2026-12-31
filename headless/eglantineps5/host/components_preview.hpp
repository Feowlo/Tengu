// EglantinePS5 - PC preview of the shared components and the Home concepts (redesign phase 1).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// PE_SHOTS=components: every component in its states, and frames taken while they move.
// PE_SHOTS=home_concepts: static mockups of a new Home page, for approval before it is built.
// PE_SHOTS=motion: the focus motion against the old spring (curves and onion-skin strips).

#pragma once

#include "fake_services.hpp"
#include "pe/gfx/gl_batch.hpp"
#include "pe/ui/widgets.hpp"

#include <string>

namespace pe::host
{

struct PreviewTarget
{
    gfx::GlBatch &batch;
    ui::Fonts fonts;
    ui::Textures &textures;
    FakeServices &services;
    int width;
    int height;
    std::string output;
};

bool components_pictures(PreviewTarget &target);
bool home_concept_pictures(PreviewTarget &target);
bool motion_pictures(PreviewTarget &target);
// PE_SHOTS=glint_tile: the focus glint on a row of tiles, frame by frame.
bool glint_tile_pictures(PreviewTarget &target);

} // namespace pe::host
