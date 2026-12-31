// SPDX-License-Identifier: GPL-3.0-or-later
// Which picture goes behind Home (art_agree.h), on a PC, with painted scenes in the place of the sites' pictures.
#undef NDEBUG
#include "art_agree.h"

#include <cassert>
#include <cstdio>
#include <random>
#include <string>

using namespace Eden;
using ArtAgree::From;
using ArtAgree::Look;

namespace {
struct Picture {
    int width, height;
    std::vector<unsigned char> rgba;
};
template <class Colour>
Picture Paint(int width, int height, Colour colour) {
    Picture out{width, height, {}};
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const std::array<int, 3> c = colour(x, y);
            for (const int value : c) out.rgba.push_back(static_cast<unsigned char>(std::clamp(value, 0, 255)));
            out.rgba.push_back(255);
        }
    return out;
}
// Patches of a drawing in shades of one colour; `cut`: the hero of it, its middle.
using Tint = std::array<int, 3>;
constexpr Tint kRed{255, 140, 110}, kBlue{110, 140, 255}, kGreen{120, 255, 130};
Picture Scene(int seed, Tint tint, bool cut = false) {
    std::mt19937 random(static_cast<unsigned>(seed));
    std::vector<int> shades;
    for (int i = 0; i < 16 * 9; ++i) shades.push_back(20 + static_cast<int>(random() % 236));
    return Paint(640, cut ? 206 : 360, [&](int x, int y) {
        const int light = shades[static_cast<std::size_t>((y + (cut ? 77 : 0)) / 40 * 16 + x / 40)];
        return std::array<int, 3>{tint[0] * light / 255, tint[1] * light / 255, tint[2] * light / 255};
    });
}
Look See(const Picture& p, From from, int marks = 0, Tint icon = kRed) {
    const Picture face = Scene(99, icon);
    const ArtRank::Shares tones = ArtRank::Colours(ArtRank::Resize(face.rgba.data(), face.width, face.height, 64, 64));
    return ArtAgree::LookAt(tones, from, marks, p.rgba.data(), p.width, p.height);
}

void Looks() {
    const Look banner = See(Scene(1, kRed), From::banner), hero = See(Scene(1, kRed, true), From::grid_hero);
    assert(banner.known && banner.strips.size() == 5 && hero.strips.size() == 1);
    assert(ArtAgree::Alike(banner, hero) > 0.9f && ArtAgree::Alike(hero, banner) == ArtAgree::Alike(banner, hero));
    assert(ArtAgree::Alike(banner, See(Scene(2, kRed), From::banner)) < 0.55f);
    assert(banner.colours > 0.8f && See(Scene(1, kBlue), From::banner).colours < 0.3f);
    assert(banner.detail > 0.12f && banner.white == 0.0f);
    const Look paper = See(Paint(640, 360, [](int, int) { return std::array<int, 3>{250, 250, 250}; }), From::banner);
    assert(paper.white == 1.0f && paper.flat == 1.0f && paper.detail == 0.0f);
    assert(!ArtAgree::LookAt({}, From::hero, 0, nullptr, 640, 360).known && !See(Paint(8, 8, [](int, int) { return std::array<int, 3>{}; }), From::hero).known);
}

void Choices() {
    // The scene that both sites have, though another has the icon's colours too; taken from the banner.
    const std::vector<Look> looks{See(Scene(2, kRed, true), From::grid_hero, 15), See(Scene(1, kRed, true), From::grid_hero, 15), See(Scene(1, kRed, true), From::hero),
                                  See(Scene(1, kRed), From::banner),            See(Scene(3, kBlue), From::banner, 1),          See(Scene(1, kRed, true), From::grid_hero, 12)};
    ArtAgree::Choice choice = ArtAgree::Choose(looks);
    assert(choice.sure && choice.scenes.front() == 3 && choice.order.size() == looks.size());
    // One that cannot be loaded or shown is company, no choice; one without a small copy is neither.
    std::vector<Look> fewer = looks;
    fewer[3].usable = false;
    fewer[4] = {};
    choice = ArtAgree::Choose(fewer);
    assert(choice.scenes.front() != 3 && ArtAgree::Alike(looks[3], looks[static_cast<std::size_t>(choice.scenes.front())]) > 0.9f && choice.order.size() == 4);

    // Three scenes and nobody's company: asked, each once, at most three; a scene that is there twice is offered once.
    std::vector<Look> apart{See(Scene(1, kRed), From::banner), See(Scene(2, kGreen), From::banner), See(Scene(3, kBlue), From::banner), See(Scene(3, kBlue, true), From::hero)};
    choice = ArtAgree::Choose(apart);
    assert(!choice.sure && choice.scenes.size() == 3);
    for (std::size_t i = 0; i < 3; ++i)
        for (std::size_t k = 0; k < i; ++k)
            assert(ArtAgree::Alike(apart[static_cast<std::size_t>(choice.scenes[i])], apart[static_cast<std::size_t>(choice.scenes[k])]) < 0.55f);
    apart.push_back(See(Scene(4, {255, 240, 110}), From::banner));
    assert(ArtAgree::Choose(apart).scenes.size() == 3);

    // One site alone: the same rule. Another language or a style that does not fit (a score far below) comes last.
    const std::vector<Look> grid{See(Scene(1, kRed, true), From::grid_hero, -30), See(Scene(1, kRed, true), From::grid_hero, 12), See(Scene(1, kRed, true), From::grid_hero, 15)};
    choice = ArtAgree::Choose(grid);
    assert(choice.order == (std::vector<int>{2, 1, 0}) && choice.scenes == (std::vector<int>{2}));
    const std::vector<Look> iidb{See(Paint(640, 360, [](int, int) { return std::array<int, 3>{200, 40, 30}; }), From::banner, 5), See(Scene(1, kRed), From::banner), See(Scene(1, kRed, true), From::hero)};
    choice = ArtAgree::Choose(iidb);
    assert(choice.scenes.front() == 1 && choice.order.back() == 0); // (a red sheet)

    // Of almost the same picture the clearly sharper copy, a banner before a hero; not one a little larger, not another picture.
    assert(ArtAgree::Across(1280, 720, 3840) == 1280 && ArtAgree::Across(1920, 620, 3840) == 1102 && ArtAgree::Across(3840, 2160, 1920) == 1920);
    std::vector<Look> sizes{See(Scene(1, kRed), From::banner, 3), See(Scene(1, kRed), From::banner), See(Scene(1, kRed, true), From::hero), See(Scene(2, kRed), From::banner)};
    const auto shown = [&](int a, int b, int c, int d) {
        sizes[0].wide = a, sizes[1].wide = b, sizes[2].wide = c, sizes[3].wide = d;
        return ArtAgree::Choose(sizes).scenes.front();
    };
    assert(shown(1280, 3840, 3000, 3840) == 1 && shown(1280, 1280, 2204, 3840) == 2 && shown(1920, 2204, 2204, 3840) == 0);
    assert(shown(1920, 1920, 1102, 3840) == 0 && shown(0, 3840, 3840, 3840) == 0);

    assert(ArtAgree::Choose({}).scenes.empty() && ArtAgree::Choose({Look{}, Look{}}).order.empty());
    choice = ArtAgree::Choose({See(Scene(1, kRed), From::banner)});
    assert(choice.scenes.size() == 1 && choice.worth.front() < 0.95f && !choice.sure);
}
} // namespace

int main() {
    Looks();
    Choices();
    std::puts("art agree: ok");
    return 0;
}
