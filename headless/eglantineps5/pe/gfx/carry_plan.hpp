// EglantinePS5 - Which way she stands with so many trophies, what is in her arms and what lies on the ground.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/carry_heap.hpp"
#include "pe/gfx/carry_store.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <vector>

namespace pe::gfx
{

// What was won, by level: exactly so many trophies are drawn.
struct Won
{
    std::array<int, CarryFile::kLevels> count{};
    bool complete = false; // all there are in the game

    int all() const
    {
        return count[0] + count[1] + count[2] + count[3];
    }
    bool operator==(const Won &) const = default;
};

struct CarryPlan
{
    Won won;
    std::size_t state = 0; // of CarryFile::states
    CarryFile::Held held;  // from the load's middle
    float size = 1.0f;
    Heap heap;
    bool whole = false; // every trophy has its place
    bool kept = false;  // the heap was in the store
};

// Where a piece is, from the middle of the load, in its size.
std::array<float, 16> piece_matrix(const CarryFile::Piece &piece, float size);
// Whether she has a way for so many.
bool can_carry(const CarryFile &carry, const Won &won);
// Takes as long as the heap does (carry_heap.hpp), unless `store` has it; a new one goes there.
CarryPlan plan_carry(const CarryFile &carry, const Won &won, const CarryStore &store, const std::atomic<bool> &stop);

} // namespace pe::gfx
