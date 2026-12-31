// EglantinePS5 - The heap of trophies on the ground: each is let down until it touches, where it lies lowest.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// No physics and no chance: the same counts give the same heap. It takes a while (a second for a hundred), so it
// belongs on a thread of its own. Places are in metres on the floor: x to the figure's left, y away from the viewer, z up.

#pragma once

#include "pe/gfx/carry_file.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <vector>

namespace pe::gfx
{

// Where a trophy is: its own axes and its foot, as OpenGL has them (y up), its size in the axes.
struct Placed
{
    int level = 0;
    std::array<float, 16> matrix{};
};

// The order in which so many of each level are let down: in the usual mix they come evenly, gold rather late.
std::vector<int> heap_order(const std::array<int, CarryFile::kLevels> &count);

struct HeapWish
{
    std::array<int, CarryFile::kLevels> count{}; // to lie on the ground
    int room = 0;                                // pieces the heap's outline is made for
    float size = 1.0f;
    std::vector<Placed> held; // what her arms carry stays above it
    bool whole_game = false;  // (of a few large ones: a small heap)
};
struct Heap
{
    std::vector<Placed> pieces;
    float lift = 0.0f; // of one who is buried: how much higher than in the file her arms look out
    std::array<float, 16> inside{}; // what no gap may look through: a dome one wide, deep and high, here
};
// What a trophy takes up of a heap, in cubic metres (its hull, at size 1).
float hull_of(std::size_t level);
// Without pieces when it was stopped, or when not all of them found a place.
Heap lay_heap(const CarryFile &carry, const CarryFile::State &state, const HeapWish &wish, const std::atomic<bool> &stop);

} // namespace pe::gfx
