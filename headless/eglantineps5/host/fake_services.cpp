// EglantinePS5 - Sample data for the launcher preview on a PC (no console, no game files).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "fake_services.hpp"

#include "../../content_compat.h"

#include "pe/core/strings.hpp"

#include <fstream>
#include <map>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace pe::host
{

namespace
{

struct Sample
{
    const char *name;
    const char *format;
    const char *size;
    const char *update;   // its version, or "" without one
    int dlc;
    const char *language; // the language the game will use
    const char *missing;  // the chosen language when the game lacks it, else ""
    std::uint32_t sky;  // cover colours
    std::uint32_t land;
    std::uint32_t mark;
    bool mods = false; // has the sample mods (FakeServices::mods)
};

// Invented titles: nothing here names a real game.
constexpr Sample kSamples[] = {
    {"Starfall Odyssey", "NSP", "6.4 GB", "1.2.0", 2, "English (US)", "", 0x1b2a6b, 0x40b3c8, 0xffd166},
    {"Moss & Lantern", "XCI", "2.1 GB", "", 0, "English (US)", "", 0x16402f, 0x7bc86c, 0xf4e285},
    {"Kart Carnival Deluxe", "NSP", "7.8 GB", "3.0.1", 48, "English (US)", "", 0xb3261e, 0xffb238, 0xffffff},
    {"Tiny Harbor", "NSP", "512.0 MB", "", 0, "English (US)", "", 0x256d8f, 0x9bd8e6, 0xfff3d6},
    {"Echoes of the Valley", "XCI", "14.2 GB", "1.1.0", 0, "Spanish",
     "Portuguese (Brazil)", 0x3b1f5e, 0xc77dff, 0xffe0f5, true},
    {"Pocket Rally Turbo", "NSP", "1.9 GB", "", 0, "English (US)", "", 0x202020, 0xe85d04, 0xf8f9fa},
    {"Cloudline", "NSP", "3.3 GB", "", 1, "English (US)", "", 0x5fa8d3, 0xcae9ff, 0x1b4965},
    {"Ember Knights II", "XCI", "9.6 GB", "2.4.0", 5, "English (US)", "", 0x3d0c02, 0xd62828, 0xfcbf49},
    {"Paper Garden", "NSP", "840.5 MB", "", 0, "English (US)", "", 0xf1e3c6, 0x90be6d, 0x386641},
    {"Neon Drifters", "NSP", "5.2 GB", "1.0.3", 0, "English (US)", "", 0x10002b, 0x7b2cbf, 0x5ef2ff},
    {"Caf\xC3\xA9 Nocturne", "NSP", "2.7 GB", "", 0, "French", "", 0x2b1d0e, 0xa9713c, 0xf6e7cb},
    {"Sky Shepherds", "XCI", "4.4 GB", "", 3, "English (US)", "", 0x457b9d, 0xa8dadc, 0xf1faee, true},
};

void put_pixel(std::vector<std::uint8_t> &pixels, int size, int x, int y, float r, float g, float b)
{
    std::uint8_t *out = pixels.data() + (static_cast<std::size_t>(y) * size + x) * 4;
    out[0] = static_cast<std::uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
    out[1] = static_cast<std::uint8_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
    out[2] = static_cast<std::uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
    out[3] = 255;
}

// A simple poster: sky gradient, a sun or moon, two ranges of hills.
bool write_cover(const std::string &path, const Sample &sample, int index)
{
    if (const char *folder = std::getenv("PE_SAMPLE_BACKGROUNDS"); folder != nullptr && *folder != 0)
    {
        gfx::Image own;
        if (gfx::load_tga(std::string(folder) + "/cover-" + std::to_string(index) + ".tga", &own))
            return gfx::save_tga(path, own);
    }
    constexpr int kSize = 256;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSize) * kSize * 4);
    const auto channel = [](std::uint32_t color, int shift)
    { return static_cast<float>((color >> shift) & 0xff) / 255.0f; };
    const float sky[3] = {channel(sample.sky, 16), channel(sample.sky, 8), channel(sample.sky, 0)};
    const float land[3] = {channel(sample.land, 16), channel(sample.land, 8), channel(sample.land, 0)};
    const float mark[3] = {channel(sample.mark, 16), channel(sample.mark, 8), channel(sample.mark, 0)};
    const float sun_x = 60.0f + static_cast<float>((index * 53) % 140);
    const float sun_y = 70.0f + static_cast<float>((index * 31) % 50);
    const float sun_r = 26.0f + static_cast<float>((index * 7) % 14);
    for (int y = 0; y < kSize; ++y)
    {
        for (int x = 0; x < kSize; ++x)
        {
            const float v = static_cast<float>(y) / (kSize - 1);
            float color[3];
            for (int k = 0; k < 3; ++k)
                color[k] = sky[k] * (1.0f - v * 0.55f) + land[k] * v * 0.35f;
            const float distance = std::hypot(static_cast<float>(x) - sun_x, static_cast<float>(y) - sun_y);
            const float disc = std::clamp(sun_r - distance + 0.5f, 0.0f, 1.0f);
            const float halo = std::exp(-distance / (sun_r * 1.6f)) * 0.35f;
            for (int k = 0; k < 3; ++k)
                color[k] = color[k] * (1.0f - disc) + mark[k] * disc + mark[k] * halo;
            const float fx = static_cast<float>(x);
            const float far_hill = 168.0f + 18.0f * std::sin(fx * 0.031f + index) +
                                   9.0f * std::sin(fx * 0.083f + index * 2.0f);
            const float near_hill = 204.0f + 22.0f * std::sin(fx * 0.024f + index * 1.7f + 2.0f) +
                                    7.0f * std::sin(fx * 0.11f + index);
            if (static_cast<float>(y) > far_hill)
                for (int k = 0; k < 3; ++k)
                    color[k] = land[k] * 0.72f + sky[k] * 0.18f;
            if (static_cast<float>(y) > near_hill)
                for (int k = 0; k < 3; ++k)
                    color[k] = land[k] * 0.38f + sky[k] * 0.10f;
            put_pixel(pixels, kSize, x, y, color[0], color[1], color[2]);
        }
    }
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr)
        return false;
    const unsigned char header[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                      kSize & 0xff, kSize >> 8, kSize & 0xff, kSize >> 8, 32, 0x28};
    const bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header) &&
                    std::fwrite(pixels.data(), 1, pixels.size(), file) == pixels.size();
    std::fclose(file);
    return ok;
}

// Wide art for a sample (background_art.h): a sky with light coming through, a large sun or moon,
// three ranges of mountains and a lone figure on the nearest one. The background is 16:9 and has
// no text; the card (`card`) is key art in a banner's shape (2:1 or 16:9, as a store's are) with
// the game's emblem at its top left, where logos sit. Invented, made here: no picture of a real
// game is part of the preview. PE_SAMPLE_BACKGROUNDS names a folder of bg-<index>.tga and
// card-<index>.tga to use instead (local pictures, never part of the repository).
bool write_background(const std::string &path, const Sample &sample, int index, bool card = false)
{
    if (const char *folder = std::getenv("PE_SAMPLE_BACKGROUNDS"); folder != nullptr && *folder != 0)
    {
        gfx::Image own;
        if (gfx::load_tga(std::string(folder) + (card ? "/card-" : "/bg-") + std::to_string(index) + ".tga", &own))
            return gfx::save_tga(path, own);
    }
    const int kWidth = 1600, kHeight = card && index % 2 == 0 ? 800 : 900;
    gfx::Image image;
    image.width = kWidth;
    image.height = kHeight;
    image.rgba.resize(static_cast<std::size_t>(kWidth) * kHeight * 4);
    const auto channel = [](std::uint32_t color, int shift)
    { return static_cast<float>((color >> shift) & 0xff) / 255.0f; };
    const float sky[3] = {channel(sample.sky, 16), channel(sample.sky, 8), channel(sample.sky, 0)};
    const float land[3] = {channel(sample.land, 16), channel(sample.land, 8), channel(sample.land, 0)};
    const float mark[3] = {channel(sample.mark, 16), channel(sample.mark, 8), channel(sample.mark, 0)};
    // The sun sits right of the middle: Home's text is on the left.
    const float sun_x = 980.0f + static_cast<float>((index * 97) % 360);
    const float sun_y = 250.0f + static_cast<float>((index * 41) % 120);
    const float sun_r = 120.0f + static_cast<float>((index * 13) % 60);
    const float figure_x = sun_x - 40.0f;
    const float f = static_cast<float>(index);
    for (int y = 0; y < kHeight; ++y)
    {
        for (int x = 0; x < kWidth; ++x)
        {
            const float fx = static_cast<float>(x), fy = static_cast<float>(y);
            const float v = fy / (kHeight - 1);
            float color[3];
            for (int k = 0; k < 3; ++k)
                color[k] = sky[k] * (1.1f - v * 0.6f) + mark[k] * v * 0.25f;
            const float distance = std::hypot(fx - sun_x, fy - sun_y);
            const float disc = std::clamp(sun_r - distance + 0.5f, 0.0f, 1.0f);
            const float halo = std::exp(-distance / (sun_r * 2.2f)) * 0.55f;
            // Rays from the sun.
            const float angle = std::atan2(fy - sun_y, fx - sun_x);
            const float rays = std::max(0.0f, std::sin(angle * 14.0f + f)) * std::exp(-distance / 900.0f) * 0.18f;
            for (int k = 0; k < 3; ++k)
                color[k] = color[k] * (1.0f - disc) + mark[k] * (disc + halo + rays);
            // Clouds: soft bands.
            const float cloud = std::max(0.0f, std::sin(fx * 0.004f + f) * std::sin(fy * 0.02f + f * 0.5f)) *
                                std::clamp(1.0f - v * 2.2f, 0.0f, 1.0f) * 0.12f;
            for (int k = 0; k < 3; ++k)
                color[k] += cloud;
            const float ranges[3] = {
                520.0f + 70.0f * std::sin(fx * 0.0042f + f) + 30.0f * std::sin(fx * 0.013f + f * 2.0f),
                640.0f + 60.0f * std::sin(fx * 0.0031f + f * 1.7f + 2.0f) + 18.0f * std::sin(fx * 0.021f + f),
                760.0f + 50.0f * std::sin(fx * 0.0025f + f * 0.6f + 4.0f) + 12.0f * std::sin(fx * 0.017f + f)};
            const float shade[3] = {0.78f, 0.52f, 0.28f};
            for (int r = 0; r < 3; ++r)
                if (fy > ranges[r])
                {
                    // Lit along its ridge, darker below; the farthest takes on the sky.
                    const float ridge = std::exp(-(fy - ranges[r]) / 24.0f) * 0.25f;
                    for (int k = 0; k < 3; ++k)
                        color[k] = land[k] * shade[r] + sky[k] * (0.3f - 0.1f * r) + mark[k] * ridge;
                }
            // A figure standing on the nearest range, against the light.
            const float ground = 760.0f + 50.0f * std::sin(figure_x * 0.0025f + f * 0.6f + 4.0f) +
                                 12.0f * std::sin(figure_x * 0.017f + f);
            const bool head = std::hypot(fx - figure_x, fy - (ground - 118.0f)) < 14.0f;
            const bool body = std::fabs(fx - figure_x) < 16.0f - (fy - (ground - 100.0f)) * 0.04f &&
                              fy > ground - 104.0f && fy < ground + 2.0f;
            if (head || body)
                for (int k = 0; k < 3; ++k)
                    color[k] = land[k] * 0.12f;
            // A little grain, as printed art has.
            std::uint32_t hash = static_cast<std::uint32_t>(x) * 73856093u ^ static_cast<std::uint32_t>(y) * 19349663u;
            hash = (hash ^ (hash >> 13)) * 1274126177u;
            const float grain = (static_cast<float>((hash >> 8) & 0xff) / 255.0f - 0.5f) * 0.02f;
            // The card's emblem: a plate with the accent's bars, where a logo would be.
            if (card && fx > 90.0f && fx < 690.0f && fy > 70.0f && fy < 290.0f)
            {
                const float rx = std::max({0.0f, 110.0f - fx, fx - 670.0f}), ry = std::max({0.0f, 90.0f - fy, fy - 270.0f});
                if (std::hypot(rx, ry) < 20.0f)
                {
                    const bool bar = (static_cast<int>(fy - 120.0f) % 50 < 26 && fy > 120.0f && fy < 250.0f &&
                                      fx > 150.0f && fx < 630.0f - static_cast<float>((static_cast<int>(fy) / 50) % 3) * 70.0f);
                    for (int k = 0; k < 3; ++k)
                        color[k] = bar ? 1.0f : land[k] * 0.25f + mark[k] * 0.1f;
                }
            }
            std::uint8_t *out = image.rgba.data() + (static_cast<std::size_t>(y) * kWidth + x) * 4;
            for (int k = 0; k < 3; ++k)
                out[k] = static_cast<std::uint8_t>(std::clamp(color[k] + grain, 0.0f, 1.0f) * 255.0f + 0.5f);
            out[3] = 255;
        }
    }
    return gfx::save_tga(path, image);
}

// Invented games on the sample download sources.
constexpr Sample kServerSamples[] = {
    {"Lighthouse Keeper", "NSP", "3.2 GB", "", 0, "English (US)", "", 0x0b1d3a, 0x2a6f97, 0xffe66d},
    {"Rune Gardens", "XCI", "11.6 GB", "", 0, "English (US)", "", 0x1f3d1a, 0x9bc53d, 0xe55934},
    {"Orbit Postman", "NSP", "780.4 MB", "", 0, "English (US)", "", 0x14051f, 0x6a4c93, 0x8ac926},
};
constexpr std::uint64_t kServerSizes[] = {3435973837ull, 12455405158ull, 818311987ull};
// What of them is in .remote-downloads/ already (in percent), from a download stopped before:
// Orbit Postman's goes on, read from the drive first for the check of its contents.
constexpr std::uint64_t kServerHad[] = {0, 0, 40};
// Which sources have them: Rune Gardens is on both.
const std::vector<std::string> kServerSources[] = {{"Home"}, {"Home", "Office"}, {"Office"}};

// The same labels as the console's settings (headless/settings_store.h), translated like them.
constexpr const char *kResolutionLabels[] = {"0.5x (faster, softer)", "0.75x (faster)",
                                             "1x (native)", "1.25x (a little sharper)", "1.5x (sharper)",
                                             "2x (sharpest)", "3x (slower)", "4x (slowest)"};
const std::vector<std::string> kResolutionKeys = {"0.5x", "0.75x", "1x", "1.25x", "1.5x", "2x", "3x", "4x"};
constexpr const char *kFilterLabels[] = {"Bilinear", "AMD FSR", "Bicubic", "Nearest"};
constexpr const char *kLanguageLabels[] = {
    "English (US)", "English (UK)", "French", "French (Canada)", "German", "Italian", "Spanish",
    "Spanish (Latin America)", "Portuguese", "Portuguese (Brazil)", "Dutch", "Russian", "Polish",
    "Japanese", "Korean", "Chinese (Simplified)", "Chinese (Traditional)", "Thai"};

template <std::size_t N> std::vector<std::string> translated(const char *const (&labels)[N])
{
    std::vector<std::string> out;
    for (const char *label : labels)
        out.emplace_back(tr(label));
    return out;
}
constexpr int kLanguageRegions[] = {1, 2, 2, 1, 2, 2, 2, 1, 2, 1, 2, 2, 2, 0, 5, 4, 6, 1};

} // namespace

// A version's save is not as far as the usual one, and has two that the usual one has not.
ui::Achievements FakeServices::achievements(std::uint64_t title_id)
{
    ui::Achievements out = made_achievements(title_id);
    for (const ui::AchievementSave &save : achievement_games())
        if (save.title_id == (title_id & ~0xFFFull))
            out.saves.push_back(save);
    const std::size_t each = out.items.size();
    for (std::size_t s = 1; s < out.saves.size(); ++s)
        for (std::size_t i = 0; i < each; ++i)
        {
            ui::Achievement a = out.items[i];
            a.save = static_cast<int>(s);
            const bool own = i == 2 || i == 9;
            a.earned = !a.aside && (own || (a.earned && i % (3 * s) == 1));
            a.time = a.earned ? kNow - static_cast<std::int64_t>(i + 40 * s) * 90000 : 0;
            a.existing = false, a.after_cheats = false;
            a.value = a.earned ? a.target : a.value / 2;
            out.items.push_back(std::move(a));
        }
    return out;
}

ui::Achievements FakeServices::made_achievements(std::uint64_t title_id)
{
    struct Made
    {
        const char *name, *description;
    };
    static constexpr Made kMade[] = {
        {"First Light", "Finish the first chapter."},
        {"Pathfinder", "Open every region of the map."},
        {"Collector of Small Things", "Find 100 star fragments across the valley and its caves."},
        {"Night Walker", "Cross the marsh after dark without a lantern."},
        {"The Last Door", "Learn what waits behind the sealed door under the observatory."},
        {"Old Friends", "Visit every villager again after the festival."},
        {"Untouched", "Win a boss fight without taking damage."},
        {"Deep Pockets", "Hold 10000 coins at once."},
    };
    static constexpr const char *kTiers[] = {"bronze", "bronze", "silver", "bronze", "gold", "silver", "gold", "bronze"};
    const int index = static_cast<int>((title_id - 0x0100A00000001000ull) / 0x10000);
    ui::Achievements out;
    if (!won.empty())
    {
        const std::vector<ui::AchievementSave> games = achievement_games();
        const auto at = std::find_if(games.begin(), games.end(), [&](const auto &save) { return save.title_id == (title_id & ~0xFFFull); });
        if (at == games.end())
            return out;
        const Won &counts = won[static_cast<std::size_t>(at - games.begin())];
        std::array<int, 4> given{};
        // The platinums first, then the others in turns, the won ones before the rest.
        static constexpr const char *kOrder[] = {"bronze", "silver", "bronze", "gold"};
        static constexpr std::size_t kTier[] = {0, 1, 0, 2};
        for (int i = 0; i < 4000 && given != counts.all; ++i)
        {
            const std::size_t tier = i < counts.all[3] ? 3 : kTier[i % 4];
            if (given[tier] >= counts.all[tier])
                continue;
            const int n = static_cast<int>(out.items.size());
            ui::Achievement a;
            a.name = n < 8 ? kMade[n].name : std::string{kMade[n % 8].name} + " " + std::to_string(n / 8 + 1);
            a.description = kMade[n % 8].description;
            a.tier = i < counts.all[3] ? "platinum" : kOrder[i % 4];
            a.confirmed = true;
            a.earned = given[tier]++ < counts.won[tier];
            a.time = a.earned ? kNow - static_cast<std::int64_t>(n) * 90000 : 0;
            out.items.push_back(std::move(a));
        }
        return out;
    }
    if (index < 0 || index > 11 || index == 3)
        return out;
    out.name = index == 0 ? "Starfall Odyssey" : "";
    const int total = index == 0 ? 38 : 14 + (index * 7) % 41;
    const int earned = index == 0 ? 12 : (index * 5) % 13;
    int given = 0;
    for (int i = 0; i < total; ++i)
    {
        ui::Achievement a;
        const Made &made = kMade[i % 8];
        a.name = i < 8 ? made.name : std::string{made.name} + " " + std::to_string(i / 8 + 1);
        a.description = made.description;
        a.tier = i == 0 ? "platinum" : kTiers[i % 8];
        a.confirmed = i < total - total / 4;
        a.earned = i > 0 && i % 3 == 1 && given < earned;
        if (a.earned)
        {
            a.time = kNow - static_cast<std::int64_t>(i) * 90000;
            a.existing = i == 7;
            a.after_cheats = i == 4;
            ++given;
        }
        a.hidden = i == 4 || i == 5 || i == 20;
        if (i == 2 || i == 7 || i == 10)
        {
            a.target = i == 7 ? 10000 : 100;
            a.value = a.earned ? a.target : i == 2 ? 37 : i == 7 ? 8200 : 5;
        }
        a.id = std::to_string(title_id) + "-" + std::to_string(i);
        a.while_playing = i % 4 == 3 || i == 0 || !a.confirmed;
        a.aside = !a.earned && (aside_.count(a.id) != 0 || i == 9 || i == 11);
        if (i == 6)
            a.unavailable = "not available on this game version";
        out.items.push_back(std::move(a));
    }
    return out;
}

std::vector<ui::AchievementSave> FakeServices::achievement_games()
{
    std::vector<ui::AchievementSave> titles;
    if (version_saves)
        for (ui::Game &game : games_)
            if (game.name == "Kart Carnival Deluxe")
                game.name = "Kart Carnival 8 Deluxe";
    for (const int index : {0, 4, 2, 7, 6, 11, 1, 5, 9, 10})
    {
        const std::uint64_t title = 0x0100A00000001000ull + static_cast<std::uint64_t>(index) * 0x10000;
        // The third game: four versions of the player's in three saves. The first: two updates, no names given.
        const std::vector<const char *> names = !version_saves ? std::vector<const char *>{""} :
                                                index == 2     ? std::vector<const char *>{"KC8D v4 no mods", "KC8D v4 mod C", "KC8D v3 mod Y"} :
                                                index == 0     ? std::vector<const char *>{"v4.0.1", "v3.0.3"} :
                                                                 std::vector<const char *>{""};
        for (std::size_t s = 0; s < names.size(); ++s)
            titles.push_back({title, s == 0 ? std::string{} : ".version-" + std::to_string(s + 1), names[s]});
    }
    if (!won.empty())
        titles.resize(std::min(titles.size(), won.size()));
    return titles;
}

FakeServices::FakeServices(const std::string &covers_directory)
{
    // The pictures are of a launcher set up before: the setup guide (setup.cpp) has nothing new to
    // show unless a preview clears this (PE_SHOTS=setup).
    for (const char *id : ui::kSetupSteps)
        preferences_.introduced.emplace_back(id);
    int index = 0;
    for (const Sample &sample : kSamples)
    {
        char id[32];
        std::snprintf(id, sizeof(id), "0100%04X0000%04X", 0xA000 + index, 0x1000 * (index % 8));
        ui::Game game;
        game.name = sample.name;
        game.format = sample.format;
        game.size = sample.size;
        game.file = std::string(sample.name) + " [" + id + "]." +
                    (std::string(sample.format) == "NSP" ? "nsp" : "xci");
        game.title_id = 0x0100A00000001000ull + static_cast<std::uint64_t>(index) * 0x10000;
        game.version = sample.update[0] != 0 ? sample.update : "1.0.0";
        if (sample.update[0] != 0)
        {
            game.addons = fill(tr("Update {0}"), {sample.update});
            game.addons_short = std::string("v") + sample.update;
        }
        if (sample.dlc > 0)
        {
            const std::string dlc = fill(tr("{0} DLC"), {std::to_string(sample.dlc)});
            game.addons += (game.addons.empty() ? "" : ", ") + dlc;
            game.addons_short += (game.addons_short.empty() ? "" : ", ") + dlc;
        }
        if (sample.mods)
            modded_.push_back(game.title_id);
        game.language = tr(sample.language);
        if (sample.missing[0] != 0)
            game.language_note = fill(tr("{0} not available"), {tr(sample.missing)});
        // One game has no cover art, to show the placeholder.
        if (index != 8)
        {
            game.cover = covers_directory + "/cover-" + std::to_string(index) + ".tga";
            if (!write_cover(game.cover, sample, index))
                game.cover.clear();
        }
        // Wide art for most: a card and a background. Moss & Lantern (1) and Echoes of the
        // Valley (4) have none and show the blurred cover; Paper Garden (8) has no cover either.
        if (index != 1 && index != 4 && index != 8)
        {
            const std::string card = covers_directory + "/card-" + std::to_string(index) + ".tga";
            if (write_background(card, sample, index, true))
                game.card = card;
        }
        if (index == 1 || index == 4)
        {
            gfx::Image cover;
            const std::string blur = covers_directory + "/blur-" + std::to_string(index) + ".tga";
            if (!game.cover.empty() && gfx::load_tga(game.cover, &cover) &&
                gfx::save_tga(blur, gfx::blurred_backdrop(cover)))
                game.background = blur;
        }
        else if (index != 8)
        {
            const std::string wide = covers_directory + "/background-" + std::to_string(index) + ".tga";
            if (write_background(wide, sample, index))
                game.background = wide;
        }
        // PE_LOOKS=no-art: a game without any picture, and one whose pictures cannot be read.
        const char *const looks = std::getenv("PE_LOOKS");
        const bool without = looks != nullptr && std::string_view{looks} == "no-art";
        if (without && game.name == "Kart Carnival Deluxe")
            game.cover = game.card = game.background = {};
        if (without && game.name == "Starfall Odyssey")
            game.cover = game.card = game.background = covers_directory + "/not-there.tga";
        games_.push_back(game);
        ++index;
    }
    for (const Sample &sample : kServerSamples)
    {
        ui::Game game;
        game.name = sample.name;
        game.format = sample.format;
        game.size = sample.size;
        game.file = std::string(sample.name) + "." + (std::string(sample.format) == "NSP" ? "nsp" : "xci");
        game.sources = kServerSources[remote_.size() % 3];
        game.key = "name:" + game.file;
        game.remote = true;
        game.cover = covers_directory + "/server-" + std::to_string(remote_.size()) + ".tga";
        if (!write_cover(game.cover, sample, index++))
            game.cover.clear();
        remote_.push_back(game);
    }
    std::sort(games_.begin(), games_.end(),
              [](const ui::Game &a, const ui::Game &b) { return a.name < b.name; });
}

// PE_SAMPLE_BACKGROUNDS' names.txt ("Kart Carnival Deluxe=..." a line): what a sample is called on the pictures.
std::string FakeServices::shown_name(const std::string &name)
{
    static const std::map<std::string, std::string> own = [] {
        std::map<std::string, std::string> read;
        const char *folder = std::getenv("PE_SAMPLE_BACKGROUNDS");
        std::ifstream in(folder != nullptr ? std::string(folder) + "/names.txt" : std::string{});
        for (std::string line; std::getline(in, line);)
            if (const std::size_t at = line.find('='); at != std::string::npos)
                read[line.substr(0, at)] = line.substr(at + 1);
        return read;
    }();
    const auto it = own.find(name);
    return it != own.end() ? it->second : name;
}

ui::Home FakeServices::home()
{
    ui::Home home;
    home.setup_ready = setup_ready;
    home.keys_ready = setup_ready && keys_ready;
    if (no_games)
        return home;
    if (!setup_ready)
        home.status = fill(tr(EDEN_APP_NAME " could not get access to the console's storage, so it cannot read your settings, saves and games. Nothing was changed. Close " EDEN_APP_NAME " and open it again. (Code {0})"),
                           {"-1"});
    else if (!keys_ready && !has_history)
        home.status = tr("Keys and firmware were not found. Unencrypted games start without them; for "
                         ".nsp and .xci games, choose the folder with your keys in Settings, Game files.");
    else if (!crash_report.empty())
    {
        home.status = tr(EDEN_APP_NAME " closed unexpectedly. A crash report was saved with its logs.");
        home.launch_failed = true;
    }
    else if (!launch_error.empty())
    {
        home.status = fill(tr("The game could not start. {0}"), {launch_error});
        home.launch_failed = true;
    }
    if (has_history && setup_ready)
    {
        const auto find = [&](const char *name) -> const ui::Game &
        {
            for (const ui::Game &game : games_)
                if (game.name == name)
                    return game;
            return games_.front();
        };
        // As the console does: a game taken away is not offered, the next recent one is.
        std::vector<const char *> recent{"Echoes of the Valley", "Kart Carnival Deluxe", "Starfall Odyssey", "Caf\xC3\xA9 Nocturne"};
        if (std::getenv("PE_SAMPLE_BACKGROUNDS") != nullptr) // (with pictures: those that have some)
            recent = {"Kart Carnival Deluxe", "Starfall Odyssey", "Tiny Harbor", "Caf\xC3\xA9 Nocturne", "Neon Drifters", "Ember Knights II", "Cloudline", "Pocket Rally Turbo"};
        const char *first = recent[0];
        for (const char *name : recent)
            if (game_exists(find(name).file))
            {
                first = name;
                break;
            }
        const ui::Game &last = find(first);
        home.last_file = last.file;
        home.last_exists = true;
        home.last_title = shown_name(last.name);
        home.last_caption = last.language_note;
        home.last_caption_warning = true;
        home.last_cover = last.cover;
        home.last_title_id = last.title_id;
        home.last_addons = last.addons;
        home.last_language = last.language;
        for (const char *name : recent)
        {
            const ui::Game &game = find(name);
            if (game_exists(game.file))
                home.recents.push_back({game.file, shown_name(game.name), game.cover});
        }
    }
    home.system_status = fill(tr("{0} games installed"), {std::to_string(games_.size())}) + "  /  " +
                         (!setup_ready ? tr("No storage access") :
                          keys_ready  ? tr("Firmware ready") : tr("Unencrypted games only"));
    return home;
}

bool FakeServices::docked(std::uint64_t title_id)
{
    return std::find(handheld_.begin(), handheld_.end(), title_id) == handheld_.end();
}

bool FakeServices::set_docked(std::uint64_t title_id, bool docked)
{
    handheld_.erase(std::remove(handheld_.begin(), handheld_.end(), title_id), handheld_.end());
    if (!docked)
        handheld_.push_back(title_id);
    return true;
}

const std::vector<std::string> &FakeServices::resolution_labels()
{
    static const std::vector<std::string> labels = translated(kResolutionLabels);
    return labels;
}
const std::vector<std::string> &FakeServices::resolution_keys()
{
    return kResolutionKeys;
}
// headless/video_presets.h's table, as indices of the lists above.
const std::vector<ui::VideoPreset> &FakeServices::video_presets()
{
    static const std::vector<ui::VideoPreset> presets = {
        {TR("Low"), 2, 0, 0, 0}, {TR("Balanced"), 4, 1, 1, 2}, {TR("High"), 5, 1, 2, 3}, {TR("Ultra"), 6, 2, 2, 4}};
    return presets;
}
// The first game has a measurement of its last session (High), the second one of this port's tests (Low).
ui::VideoRecommendation FakeServices::video_recommendation(std::uint64_t title_id)
{
    if (title_id == 0x0100A00000001000ull)
        return {2, ui::VideoRecommendation::Source::measured, true};
    if (title_id == 0x0100A00000011000ull)
        return {0, ui::VideoRecommendation::Source::tested};
    return {};
}
const std::vector<std::string> &FakeServices::filter_labels()
{
    static const std::vector<std::string> labels = translated(kFilterLabels);
    return labels;
}
const std::vector<std::string> &FakeServices::language_labels()
{
    static const std::vector<std::string> labels = translated(kLanguageLabels);
    return labels;
}

std::string FakeServices::language_region(int language)
{
    static constexpr const char *kRegions[] = {"Japan", "USA", "Europe", "Australia",
                                               "China", "Korea", "Taiwan"};
    return language >= 0 && language < 18 ? tr(kRegions[kLanguageRegions[language]]) : "";
}

std::string FakeServices::setup_details()
{
    return keys_ready ?
               tr("Your keys and firmware work.") :
               fill(tr("Missing or empty keys/prod.keys in {0}."), {"/data/Tengu"}) + " " +
                   tr("Unencrypted games (.nup files, extracted game folders) start without keys and firmware.");
}

bool FakeServices::folders(const std::string &directory, std::vector<std::string> *names)
{
    names->clear();
    if (directory == "/mnt/ext1/eden")
        *names = {"firmware", "keys", "roms", "updates"};
    else if (directory == "/mnt/ext1")
        *names = {"backups", "eden", "media", "music", "photos", "retro", "saves", "videos"};
    else if (directory == "/mnt")
        *names = {"ext0", "ext1", "usb0"};
    else if (directory == "/")
        *names = {"data", "mnt", "user"};
    else if (directory == "/data")
        *names = {"homebrew", "eglantineps5"};
    else if (directory == "/data/Tengu")
        *names = {"config", "covers", "logs"};
    return true;
}

namespace
{
constexpr std::uint32_t kUpdateNew = (3u << 26) | (1u << 20);  // 3.1.0
constexpr std::uint32_t kUpdateOld = (2u << 26) | (2u << 20);  // 2.2.0, inside the second file
constexpr std::uint32_t kUpdateGone = (1u << 26) | (5u << 16); // 1.0.5, no longer installed
const char *kSecondFile = "Sky Shepherds v2.2.0.xci";
} // namespace

// The compatibility rules of headless/content_compat.h, on made-up contents: 60 FPS patches 3.1.0's
// code, Starter pack's cheats are for 2.2.0's, Sharper textures names no build (its version is set
// with Works with), and Storm Isles needs update 3.0.0.
namespace
{
const char *kBuild310 = "A1B2C3D4E5F60718293A4B5C6D7E8F90";
const char *kBuild220 = "0F1E2D3C4B5A69788796A5B4C3D2E1F0";
const char *kBuildBase = "11223344556677889900AABBCCDDEEFF";
const char *kBuildSdk = "5D105D105D105D10"; // shared by every build: it tells nothing
} // namespace

static Eden::Compat::Facts sample_facts(std::uint64_t title_id, const std::map<std::string, ui::WorksWith> &works_with)
{
    namespace C = Eden::Compat;
    C::Facts facts;
    const std::string sdk = C::BuildId(kBuildSdk);
    facts.builds = {{(3u << 26) | (1u << 20), (3u << 26) | (1u << 20), "3.1.0", {C::BuildId(kBuild310), sdk}},
                    {(2u << 26) | (2u << 20), (2u << 26) | (2u << 20), "2.2.0", {C::BuildId(kBuild220), sdk}},
                    {0, 0, "", {C::BuildId(kBuildBase), sdk}}};
    facts.dlc = {{title_id + 0x1001, 3u << 26}, {title_id + 0x1002, 0}, {title_id + 0x1003, 0}};
    C::ModFacts fps;
    fps.name = "60 FPS";
    fps.ids = {C::BuildId(kBuild310)};
    C::ModFacts textures;
    textures.name = "Sharper textures";
    C::ModFacts starter;
    starter.name = "Starter pack";
    starter.cheat_ids = {C::BuildId(kBuild220).substr(0, 16)};
    facts.mods = {fps, textures, starter};
    for (C::ModFacts &mod : facts.mods)
        if (const auto said = works_with.find(mod.name); said != works_with.end())
        {
            mod.stated.any = said->second.any;
            mod.stated.updates = said->second.updates;
        }
    return facts;
}

static std::string sample_note(const Eden::Compat::Facts &facts, const Eden::Compat::ModFacts &mod,
                               const Eden::Compat::ModFit &fit)
{
    const auto shown = [&](const std::vector<std::uint32_t> &updates) {
        return Eden::Compat::UpdatesText(facts, updates, tr("No update"), ", ");
    };
    if (fit.detected)
        return fit.fits.empty() ? std::string{tr("Made for a version that is not installed")} : fill(tr("Made for {0}"), {shown(fit.fits)});
    if (mod.stated.any)
        return tr("Works with any version");
    if (mod.stated.Set())
        return fit.fits.empty() ? std::string{tr("Works with a version that is not installed")} : fill(tr("Works with {0}"), {shown(fit.fits)});
    return tr("Version not set");
}

static Eden::Compat::Choice sample_choice(const Eden::Compat::Facts &facts, const std::vector<std::string> &mods_off,
                                          bool mods_on, const ui::GameVersion *version, std::uint32_t update, bool versions)
{
    Eden::Compat::Choice choice;
    choice.update = version != nullptr ? version->update : update;
    choice.own_mods = version != nullptr && version->own_mods;
    if (choice.own_mods)
        choice.mods = version->mods;
    if (version != nullptr)
        choice.dlc_off = version->dlc_off;
    choice.versions = versions;
    choice.game_mods = Eden::Compat::GameModsOn(facts.mods, mods_off, mods_on);
    return choice;
}

ui::VersionCheck FakeServices::check_version(const std::string &file, const ui::GameVersion &version)
{
    namespace C = Eden::Compat;
    ui::VersionCheck check;
    const ui::GameVersions game = game_versions(file);
    if (game.title_id == 0)
        return check;
    const C::Facts facts = sample_facts(game.title_id, works_with_);
    const C::Choice choice = sample_choice(facts, mods_off_, mods_enabled_, &version, 0, true);
    const C::Plan plan = C::Resolve(facts, choice);
    for (const std::string &name : game.mods)
    {
        ui::ItemCheck item;
        const C::Use use = C::ModUse(plan, name);
        item.used = use == C::Use::used;
        item.left_out = use == C::Use::left_out;
        item.blocking = use == C::Use::blocking;
        if (!choice.own_mods)
        {
            check.mods_used += item.used ? 1 : 0;
            check.mods_left_out += item.left_out ? 1 : 0;
        }
        if (const C::ModFacts *mod = facts.FindMod(name))
        {
            const C::ModFit fit = C::FitOf(facts, *mod, version.update);
            item.fit = fit.fit == C::Fit::yes ? ui::Fit::yes : fit.fit == C::Fit::no ? ui::Fit::no : ui::Fit::unknown;
            item.detected = fit.detected;
            item.note = sample_note(facts, *mod, fit);
            for (const C::Item &left : plan.left)
                if (left.dlc == 0 && left.mod == name && left.why == C::Why::version_not_set)
                    item.note = tr("Version not set, so the game's versions don't use it");
        }
        check.mods.push_back(item);
    }
    for (const ui::VersionDlc &dlc : game.dlc)
    {
        ui::ItemCheck item;
        const C::Use use = C::DlcUse(plan, dlc.title_id);
        item.used = use == C::Use::used;
        item.left_out = use == C::Use::left_out;
        if (const C::Dlc *known = facts.FindDlc(dlc.title_id); known && !C::DlcFits(facts, *known, version.update))
        {
            item.fit = ui::Fit::no;
            item.note = fill(tr("Needs update {0} or newer"), {C::VersionLabel(known->required)});
        }
        check.dlc.push_back(item);
    }
    for (const C::Item &item : C::Conflicts(facts, choice, version.update))
    {
        std::string name = item.mod;
        if (item.dlc != 0)
        {
            check.conflict_dlc.push_back(item.dlc);
            for (const ui::VersionDlc &dlc : game.dlc)
                if (dlc.title_id == item.dlc)
                    name = dlc.label;
        }
        else
        {
            check.conflict_mods.push_back(item.mod);
        }
        check.conflicts += (check.conflicts.empty() ? "" : ", ") + name;
    }
    if (!plan.blocking.empty())
        if (const C::ModFacts *mod = facts.FindMod(plan.blocking.front().mod))
            check.problem = fill(tr("{0}: {1}"), {mod->name, sample_note(facts, *mod, C::FitOf(facts, *mod, version.update))});
    return check;
}

ui::GameVersions FakeServices::game_versions(const std::string &file)
{
    ui::GameVersions result;
    const ui::Game *game = nullptr;
    for (const ui::Game &candidate : games_)
        if (candidate.name == std::string("Sky Shepherds"))
            game = &candidate;
    if (!has_versions || game == nullptr || (file != game->file && file != kSecondFile))
        return result;
    if (versions_.empty() && versions_next_ == 1)
    {
        // As the services make them for a game with several updates: one per update, the newest
        // with the usual save data and the game's mods.
        ui::GameVersion newest;
        newest.id = "u1";
        newest.update = kUpdateNew;
        newest.update_label = "3.1.0";
        newest.save = "main";
        ui::GameVersion older;
        older.id = "u2";
        older.update = kUpdateOld;
        older.update_label = "2.2.0";
        older.own_mods = true;
        older.mods = {"Starter pack"};
        older.dlc_off = {game->title_id + 0x1001}; // Storm Isles needs 3.0.0
        older.save = "u2";
        ui::GameVersion gone;
        gone.id = "u3";
        gone.update = kUpdateGone;
        gone.update_label = "1.0.5";
        gone.own_mods = true;
        gone.save = "u3";
        gone.named = true;
        gone.name = "Speedrun 1.0.5";
        versions_ = {newest, older, gone};
        versions_last_ = "u2";
        versions_next_ = 2;
    }
    result.title_id = game->title_id;
    result.last = versions_last_;
    result.files = {game->file, kSecondFile};
    result.updates = {{kUpdateNew, "3.1.0", ""}, {kUpdateOld, "2.2.0", kSecondFile}};
    result.dlc = {{game->title_id + 0x1001, "Sky Shepherds - Storm Isles"},
                  {game->title_id + 0x1002, "Sky Shepherds - Night Flock"},
                  {game->title_id + 0x1003, "Sky Shepherds - Costume Pack"}};
    for (const ui::Mod &mod : mods(game->title_id))
        result.mods.push_back(mod.name);
    for (ui::GameVersion version : versions_)
    {
        if (!version.named)
        {
            version.name = version.update ? "v" + version.update_label : std::string{tr("No update")};
            if (version.own_mods && !version.mods.empty())
            {
                version.name += " · ";
                for (std::size_t i = 0; i < version.mods.size(); ++i)
                    version.name += (i ? ", " : "") + version.mods[i];
            }
        }
        if (version.update != 0 && std::none_of(result.updates.begin(), result.updates.end(),
                                                [&](const ui::VersionUpdate &update) { return update.version == version.update; }))
            version.problem = fill(tr("Update {0} not found"), {version.update_label});
        result.list.push_back(std::move(version));
    }
    // What each uses by the rules of headless/content_compat.h, and what keeps one from starting.
    const Eden::Compat::Facts facts = sample_facts(result.title_id, works_with_);
    for (ui::GameVersion &version : result.list)
    {
        const Eden::Compat::Plan plan =
            Eden::Compat::Resolve(facts, sample_choice(facts, mods_off_, mods_enabled_, &version, 0, true));
        version.mods_used = static_cast<int>(plan.mods.size());
        version.dlc_used = static_cast<int>(plan.dlc.size());
        if (version.problem.empty() && !plan.blocking.empty())
            if (const Eden::Compat::ModFacts *mod = facts.FindMod(plan.blocking.front().mod))
                version.problem = fill(tr("{0}: {1}"), {mod->name, sample_note(facts, *mod, Eden::Compat::FitOf(facts, *mod, version.update))});
    }
    return result;
}

bool FakeServices::set_game_versions(const std::string &, const std::vector<ui::GameVersion> &list)
{
    versions_.clear();
    for (ui::GameVersion version : list)
    {
        if (version.id.empty())
            version.id = std::to_string(versions_next_++);
        if (version.save.empty())
            version.save = version.id;
        if (!version.named)
            version.name.clear();
        version.problem.clear();
        versions_.push_back(std::move(version));
    }
    return true;
}

bool FakeServices::choose_version(const std::string &, const std::string &id)
{
    versions_last_ = id;
    return true;
}

std::string FakeServices::picture(int which) const
{
    return games_.empty() ? std::string{} : games_[static_cast<std::size_t>(which) % games_.size()].cover;
}

ui::BrowseList FakeServices::browse_list()
{
    ui::BrowseList list;
    static constexpr const char *kNames[] = {"Bright Meadows Retexture", "Harder Trials",     "Old Capital Music",
                                             "Glider Colors",            "Clear Water",       "No Rain",
                                             "Lantern Fix",              "Winter in the Vale", "Night Market",
                                             "Old Fonts",                "Paper Map",         "Quiet Steps"};
    std::uint64_t id = 1;
    for (const char *name : kNames)
    {
        ui::BrowseMod mod{id, name, id % 2 != 0 ? "Marlow" : "tinkerer9", id % 3 != 0 ? "1.2" : "", id == 3, false};
        mod.likes = 1400 / id;
        mod.downloads = id % 5 == 0 ? -1 : static_cast<std::int64_t>(36000 / id);
        mod.fits = id % 4 == 1;
        mod.update = id == 3;
        mod.link_only = id == 6;
        mod.site = id == 2 || id == 5 ? "Nexus Mods" : "";
        list.mods.push_back(mod);
        ++id;
    }
    list.categories = {{1, 3007, "Skins"}, {2, 1010, "Courses"}, {3, 246, "UI"}, {4, 103, "Code Patches"},
                       {5, 64, "Modpacks"}, {6, 56, "Other/Misc"}};
    list.more = true;
    return list;
}

ui::BrowsePage FakeServices::browse_page()
{
    ui::BrowsePage page;
    if (browse_mod_ == 0)
        return page;
    page.id = browse_mod_;
    page.name = "Bright Meadows Retexture";
    page.author = "Marlow";
    page.version = "1.2";
    page.downloads = 18432;
    page.pictures = 3;
    page.text = "Repaints the meadows, the paths and the village roofs with warmer colors.\n"
                "- New grass and flower textures\n- Softer water at the ford\n- Works with the other packs\n"
                "Nothing else of the game changes. Thanks to everyone who sent screenshots.";
    ui::BrowseFile full{11, 96ull << 20, 15210, "bright-meadows.zip", ""};
    full.version = "1.2";
    full.date = "2026-03-14";
    full.says = "3.1.0";
    full.fits = true;
    ui::BrowseFile small{12, 41ull << 20, 2040, "bright-meadows-small.rar", ""};
    small.date = "2026-03-14";
    ui::BrowseFile old{13, 90ull << 20, 4100, "bright-meadows-1.1.zip", ""};
    old.version = "1.1";
    old.date = "2025-11-02";
    old.says = "2.2.0";
    old.older = true;
    page.files = {full, small, old};
    page.sources = {{"https://github.com/someone/pack/releases/download/v2/pack.zip", "github.com", "pack.zip", 0},
                    {"https://www.mediafire.com/file/abc/pack", "mediafire.com", "Mirror", 3},
                    {"https://discord.gg/sample", "discord.gg", "Discord", 5}};
    if (browse_mod_ == 2)
    {
        page.name = "Harder Trials";
        page.author = "tinkerer9";
        page.site = "Nexus Mods";
        page.sources.clear();
    }
    return page;
}

std::vector<ui::Mod> FakeServices::mods(std::uint64_t title_id)
{
    if (!has_mods || (!mods_everywhere && std::find(modded_.begin(), modded_.end(), title_id) == modded_.end()))
        return {};
    std::vector<ui::Mod> mods = {
        {"60 FPS", tr("Patch"), true, {}},
        {"Sharper textures", tr("Files"), true, {}},
        {"Starter pack", std::string(tr("Files")) + ", " + tr("Cheats"), true, {}},
    };
    mods[1].site = 4; // installed from GameBanana, with something newer there
    mods[1].newer = true;
    for (ui::Mod &mod : mods)
        mod.enabled = std::find(mods_off_.begin(), mods_off_.end(), mod.name) == mods_off_.end();
    for (const char *cheat : {"60 FPS", "30 FPS", "Infinite health", "All items", "Moon jump"})
        mods.back().cheats.push_back(
            {cheat, std::find(cheats_on_.begin(), cheats_on_.end(), cheat) != cheats_on_.end()});
    // A game with versions: how each goes with the update its versions following the game's Mods
    // settings start with (headless/content_compat.h), as the services say it.
    const ui::Game *versioned = nullptr;
    for (const ui::Game &game : games_)
        if (has_versions && game.title_id == title_id && game.name == std::string("Sky Shepherds"))
            versioned = &game;
    // (game_versions lists the mods' names with this function: not from inside it.)
    if (versioned == nullptr || reading_mods_)
        return mods;
    reading_mods_ = true;
    const ui::GameVersions game = game_versions(versioned->file);
    reading_mods_ = false;
    const ui::GameVersion *follows = nullptr;
    for (const ui::GameVersion &version : game.list)
        if (!version.own_mods && (follows == nullptr || version.id == game.last))
            follows = &version;
    const Eden::Compat::Facts facts = sample_facts(title_id, works_with_);
    const Eden::Compat::Choice choice = sample_choice(facts, mods_off_, mods_enabled_, follows,
                                                      game.updates.empty() ? 0 : game.updates.front().version,
                                                      !game.list.empty());
    const Eden::Compat::Plan plan = Eden::Compat::Resolve(facts, choice);
    for (ui::Mod &mod : mods)
    {
        const Eden::Compat::ModFacts *known = facts.FindMod(mod.name);
        if (known == nullptr)
            continue;
        const Eden::Compat::ModFit fit = Eden::Compat::FitOf(facts, *known, choice.update);
        mod.fit = fit.fit == Eden::Compat::Fit::yes ? ui::Fit::yes : fit.fit == Eden::Compat::Fit::no ? ui::Fit::no : ui::Fit::unknown;
        mod.detected = fit.detected;
        mod.works_with.any = known->stated.any;
        mod.works_with.updates = known->stated.updates;
        mod.note = sample_note(facts, *known, fit);
        for (const Eden::Compat::Item &left : plan.left)
            if (left.mod == mod.name)
            {
                mod.left_out = true;
                if (left.why == Eden::Compat::Why::version_not_set)
                    mod.note = tr("Version not set, so the game's versions don't use it");
            }
    }
    return mods;
}

bool FakeServices::set_cheat_enabled(std::uint64_t, const std::string &, const std::string &cheat,
                                     bool enabled)
{
    const auto drop = [this](const std::string &name)
    { cheats_on_.erase(std::remove(cheats_on_.begin(), cheats_on_.end(), name), cheats_on_.end()); };
    drop(cheat);
    if (!enabled)
        return true;
    if (cheat == "60 FPS" || cheat == "30 FPS")
    {
        drop("60 FPS");
        drop("30 FPS");
    }
    cheats_on_.push_back(cheat);
    return true;
}

bool FakeServices::set_mod_enabled(std::uint64_t, const std::string &name, bool enabled)
{
    mods_off_.erase(std::remove(mods_off_.begin(), mods_off_.end(), name), mods_off_.end());
    if (!enabled)
        mods_off_.push_back(name);
    return true;
}

ui::FolderInfo FakeServices::folder_info(const std::string &directory)
{
    ui::FolderInfo info;
    if (directory == "/mnt/ext1/eden")
    {
        info.keys = true;
        info.firmware = 236;
        info.games = static_cast<int>(games_.size());
    }
    return info;
}

bool FakeServices::delete_game(const ui::Game &game, std::string *message)
{
    const auto local = std::find_if(games_.begin(), games_.end(),
                                    [&](const ui::Game &g) { return g.file == game.file && !g.sources.empty(); });
    if (local == games_.end())
        return false;
    // On its sources only again.
    ui::Game remote = *local;
    remote.remote = true;
    remote.title_id = 0;
    remote_.push_back(remote);
    games_.erase(local);
    ++generation_;
    *message = fill(tr("Deleted {1} files ({0}). Save data and settings are kept."), {game.size, "2"});
    return true;
}

} // namespace pe::host

namespace pe::host
{

ui::Sources FakeServices::sources()
{
    ui::Sources sources;
    sources.setup_file = "/data/Tengu/config/remote/sources.json";
    sources.generation = generation_;
    if (!has_server)
        return sources;
    sources.configured = true;
    sources.list.push_back({"Home", "http://192.168.1.20:3000", false, true, "", 12});
    sources.list.push_back({"Office", "https://games.example.org", false, !server_fails,
                            server_fails ? "The server did not answer" : "", server_fails ? 0 : 5});
    return sources;
}

bool FakeServices::download(const ui::Game &game, int source, bool first)
{
    const auto found = std::find_if(remote_.begin(), remote_.end(), [&](const ui::Game &g) { return g.key == game.key; });
    if (found == remote_.end() || source < 0 || source >= static_cast<int>(found->sources.size()))
        return false;
    for (ui::Download &download : queue_)
        if (download.key == game.key)
        {
            if (download.state == ui::DownloadState::failed)
            {
                download.state = ui::DownloadState::queued;
                download.error.clear();
                download_fails = false;
            }
            return true;
        }
    ui::Download download;
    download.key = found->key;
    download.file = found->file;
    download.name = found->name;
    download.source = found->sources[static_cast<std::size_t>(source)];
    download.cover = found->cover;
    for (std::size_t i = 0; i < std::size(kServerSamples); ++i)
        if (found->name == kServerSamples[i].name)
        {
            download.total = kServerSizes[i];
            download.done = kServerSizes[i] * kServerHad[i] / 100;
        }
    if (first)
    {
        // After the one downloading.
        auto at = queue_.begin();
        while (at != queue_.end() &&
               (at->state == ui::DownloadState::downloading || at->state == ui::DownloadState::verifying))
            ++at;
        queue_.insert(at, download);
    }
    else
    {
        queue_.push_back(download);
    }
    return true;
}

bool FakeServices::cancel_download(const std::string &key)
{
    const auto at = std::find_if(queue_.begin(), queue_.end(), [&](const ui::Download &d) { return d.key == key; });
    if (at == queue_.end())
        return false;
    going_on_.erase(std::remove_if(going_on_.begin(), going_on_.end(), [&](const auto &g) { return g.first == key; }),
                    going_on_.end());
    queue_.erase(at);
    return true;
}

std::vector<ui::Download> FakeServices::downloads()
{
    // One step of the first game that can move: 2.5% of it.
    for (ui::Download &download : queue_)
    {
        if (download.state == ui::DownloadState::failed)
            continue;
        // One that goes on: what it had is read first, for the check of its contents, a step of 10%
        // a look, up to where it was (verifying), then it downloads from there.
        auto going_on = std::find_if(going_on_.begin(), going_on_.end(), [&](const auto &g) { return g.first == download.key; });
        if (download.state == ui::DownloadState::queued && download.done > 0 && going_on == going_on_.end())
        {
            going_on_.emplace_back(download.key, download.done);
            download.state = ui::DownloadState::verifying;
            download.done = 0;
            download.rate = 0;
            break;
        }
        if (download.state == ui::DownloadState::verifying)
        {
            download.done = std::min(going_on->second, download.done + download.total / 10);
            if (download.done >= going_on->second)
                download.state = ui::DownloadState::downloading;
            break;
        }
        download.state = ui::DownloadState::downloading;
        download.done = std::min(download.total, download.done + download.total / 40);
        download.rate = 48ull << 20;
        if (download_fails && download.done * 10 >= download.total * 3)
        {
            download.state = ui::DownloadState::failed;
            download.error = "The connection timed out";
        }
        else if (download.done >= download.total)
        {
            // On the console now: it joins the library.
            const auto game = std::find_if(remote_.begin(), remote_.end(),
                                           [&](const ui::Game &g) { return g.file == download.file; });
            if (game != remote_.end())
            {
                ui::Game local = *game;
                local.remote = false;
                local.title_id = 0x0100B00000001000ull + static_cast<std::uint64_t>(game - remote_.begin()) * 0x10000;
                local.language = tr("English (US)");
                games_.push_back(local);
                remote_.erase(game);
            }
            const std::string file = download.file;
            queue_.erase(std::find_if(queue_.begin(), queue_.end(), [&](const ui::Download &d) { return d.file == file; }));
            ++generation_;
        }
        break;
    }
    return queue_;
}

// ---- save sync ----

void FakeServices::start_save_sync(const std::string &file, bool before)
{
    sync_ = {};
    sync_.stage = ui::SaveSyncStage::working;
    sync_.before = before;
    sync_.profile = "Player 1";
    for (const ui::Game &game : games_)
        if (game.file == file)
            sync_.game = game.name;
    sync_looks_ = 0;
}

ui::SaveSync FakeServices::save_sync()
{
    // A few looks while it works, then what came of it.
    if (sync_.stage == ui::SaveSyncStage::working && ++sync_looks_ >= 8)
    {
        if (save_sync_too_old)
        {
            sync_.stage = ui::SaveSyncStage::failed;
            sync_.error = "RomM 4.9.2 is older than the save sync takes: it needs RomM 5.0.0 or newer";
            sync_.too_old = true;
            sync_.server_version = "4.9.2";
            sync_.needed_version = "5.0.0";
        }
        else if (save_sync_fails)
        {
            sync_.stage = ui::SaveSyncStage::failed;
            sync_.error = "The server did not answer";
        }
        else if (save_sync_conflict)
        {
            sync_.stage = ui::SaveSyncStage::conflict;
            sync_.console_time = 1791457200; // 2026-10-08, 11:00 UTC
            sync_.server_time = 1791468000;  // and 14:00
            sync_.server_device = "Pixel 8";
            save_sync_conflict = false;
        }
        else
        {
            sync_.stage = ui::SaveSyncStage::done;
            sync_.outcome = sync_.before ? ui::SaveSyncOutcome::same : ui::SaveSyncOutcome::uploaded;
        }
    }
    return sync_;
}

void FakeServices::choose_save_data(ui::SaveChoice choice)
{
    if (sync_.stage != ui::SaveSyncStage::conflict)
        return;
    sync_.stage = ui::SaveSyncStage::working;
    sync_looks_ = 0;
    sync_.outcome = choice == ui::SaveChoice::console ? ui::SaveSyncOutcome::uploaded :
                    choice == ui::SaveChoice::server  ? ui::SaveSyncOutcome::downloaded :
                                                        ui::SaveSyncOutcome::kept;
}

void FakeServices::played(const std::string &name)
{
    sync_ = {};
    sync_.stage = ui::SaveSyncStage::working;
    sync_.before = false;
    sync_.game = name;
    sync_.profile = "Player 1";
    sync_looks_ = 0;
}

// ---- Settings > Save sync ----

ui::SaveSyncSetup FakeServices::save_sync_setup()
{
    ui::SaveSyncSetup setup;
    setup.file = "/data/Tengu/config/remote/save-sync.json";
    const char *names[] = {"Player 1", "Kids"};
    for (int i = 0; i < 2; ++i)
    {
        ui::SaveSyncProfile profile;
        profile.name = names[i];
        profile.current = i == 0;
        profile.linked = !linked_[static_cast<std::size_t>(i)].empty();
        profile.server = linked_[static_cast<std::size_t>(i)];
        setup.profiles.push_back(profile);
    }
    return setup;
}

bool FakeServices::start_pairing(int profile, int server)
{
    pair_ = {};
    pair_.stage = ui::PairingStage::asking;
    pair_.profile = profile == 0 ? "Player 1" : "Kids";
    pair_.server = pair_servers()[static_cast<std::size_t>(server)].name;
    pair_profile_ = profile;
    pair_looks_ = 0;
    return true;
}

ui::PairingStatus FakeServices::pairing()
{
    ++pair_looks_;
    if (pair_.stage == ui::PairingStage::asking && pair_looks_ > 2)
    {
        pair_.stage = ui::PairingStage::waiting;
        pair_.code = "K7QM2XWP";
        pair_.address = "http://192.168.1.20:3000/pair/device?user_code=K7QM2XWP";
        pair_.seconds_left = 598;
    }
    else if (pair_.stage == ui::PairingStage::waiting && pair_looks_ > 40)
    {
        pair_.stage = ui::PairingStage::done;
        pair_.user = "alex";
        linked_[static_cast<std::size_t>(pair_profile_)] = "alex @ http://192.168.1.20:3000";
    }
    return pair_;
}

bool FakeServices::unlink_profile(int profile)
{
    linked_[static_cast<std::size_t>(profile)].clear();
    return true;
}

} // namespace pe::host
