// EglantinePS5 - Reads what a figure carries: her trophies, how she stands with them, and the armfuls.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The armfuls were poured on a PC (each lay still for two seconds in her arms) and are only looked up here. The file
// lies beside the figure it belongs to (carry.glb, carry.bin); every number in it is checked before it is used.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pe::gfx
{

struct CarryFile
{
    static constexpr std::size_t kLevels = 4; // bronze, silver, gold, platinum
    static constexpr std::size_t kFingers = 30;
    std::uint64_t key = 0; // of its content (carry_store.hpp)

    // A trophy as it stands on the ground, one size; a point's colour is a row of `palette`.
    struct Trophy
    {
        struct Point
        {
            std::array<float, 3> place;
            std::array<std::int8_t, 4> direction;
            std::array<std::uint8_t, 4> what; // colour, part, 1: always in the dark
        };
        std::vector<Point> points;
        std::vector<std::uint16_t> order;
        std::uint32_t parts = 0;
    };
    // What of her is over a piece of the floor, from above: for the trophies that lie there.
    struct Floor
    {
        float x = 0.0f, y = 0.0f, cell = 0.0f; // y: away from the viewer
        int wide = 0, deep = 0;
        std::vector<std::uint8_t> shoe; // how high, in kShoe
        std::vector<std::uint8_t> leg;  // 1: nothing may lie here
        std::vector<std::uint8_t> low;  // the lowest point of her arms, in kLow; 0: nothing
        std::vector<std::uint8_t> high; // and the highest (of one who is buried)
        static constexpr float kShoe = 0.0006f, kLow = 0.006f;
    };
    // A way to stand. The places of her cloth are its own (the move turns them from there).
    struct State
    {
        std::string move; // in the figure's file
        std::array<float, 4> window{}; // left, right, low, high in the camera's picture
        std::array<float, 2> deep{};   // nearest and farthest from the middle
        std::vector<std::array<std::int16_t, 3>> places; // kPlace, for the points of `own`
        std::vector<std::array<std::int8_t, 3>> directions;
        Floor floor;
        enum class Kind : std::uint8_t
        {
            stands,
            kneels,
            buried, // only her arms are there, the right one alone or both
        };
        Kind kind = Kind::stands;
        bool left_arm = true;
        std::array<float, 2> knee{}; // where the one is whose lower leg stays in sight
        std::array<float, 3> load{}; // the middle of what she carries
        std::array<std::array<float, 2>, 2> hands{}; // where they are on the floor (of one who is buried)
        static constexpr float kPlace = 0.0001f;
    };
    struct Piece
    {
        int level = 0;
        std::array<float, 4> turn{};
        std::array<float, 3> place{}; // from the load's middle
    };
    struct Armful
    {
        int state = 0;
        std::array<int, kLevels> count{};
        float size = 1.0f;
        std::size_t at = 0; // of the rest, in `bytes`
        std::size_t pieces = 0, dents = 0;
    };
    // An armful's rest, read when it is wanted.
    struct Held
    {
        std::vector<Piece> pieces;
        std::array<std::array<float, 4>, kFingers> fingers{};
        std::vector<std::pair<std::uint32_t, std::array<float, 3>>> dents; // into the state's places: the cloth gives way
    };
    Held held(const Armful &armful) const;

    std::array<float, 3> middle{};            // what the camera looks at
    // The figure's triangles in this order: her body, her left arm, her right arm, her face; then the same of what lies on
    // them. How many numbers each part has.
    std::array<std::size_t, 8> parts{};
    std::size_t load = 0;                     // the bone that carries
    std::array<std::size_t, kFingers> fingers{}; // and those an armful turns
    std::array<std::array<float, 3>, 51> palette{}; // 17 colours, each in shade, middle and light
    std::array<Trophy, kLevels> trophies;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> own; // first and number of the points with places of their own
    std::size_t own_count = 0;
    std::vector<State> states; // the first: empty hands
    std::vector<Armful> armfuls;
    std::string bytes; // of the armfuls alone
};

// `points`, `order`, `bones`: how many the figure has (order: three to a triangle). False when the file is not one for it, with the reason in *error.
bool read_carry(std::string bytes, std::size_t points, std::size_t order, std::size_t bones, CarryFile *carry, std::string *error);

} // namespace pe::gfx
