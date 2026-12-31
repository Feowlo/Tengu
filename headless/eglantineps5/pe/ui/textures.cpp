// EglantinePS5 - The launcher's textures: its own art and lazily loaded covers.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../../app_name.h"
#include "pe/ui/textures.hpp"

#include "pe/core/file.hpp"
#include "pe/core/log.hpp"

#include "pe/core/tween.hpp"

#include "pe/gfx/figure_file.hpp"
#include "pe/gfx/paint.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace pe::ui
{

namespace
{

constexpr float kBackdropFade = 0.35f; // a new app background over the old one
constexpr std::size_t kMaxCovers = 160;
// The focused game's background and card, the ones before them (fading out) and two more: up to
// 3840x2160 each.
constexpr std::size_t kMaxBackgrounds = 8; // Home: two pictures behind, the card and the one either side

} // namespace

Textures::~Textures()
{
    release();
}

std::uint32_t Textures::create(const gfx::Image &image)
{
    return image.empty() ? 0 : batch_.create_texture(image.width, image.height, image.rgba.data());
}

bool Textures::load_art(const std::string &directory)
{
    const auto load = [&](const char *name, std::uint32_t *texture)
    {
        gfx::Image image;
        if (!gfx::load_tga(directory + "/" + name, &image))
        {
            sys::log("art %s could not be read", name);
            return false;
        }
        *texture = create(image);
        return *texture != 0;
    };
    art_ = directory + "/art/bg/";
    const bool brand = load(EDEN_APP_LOGO, &brand_);
    // Only the home screen's controller display needs this one.
    (void)load("art/controller.tga", &controller_);
    return brand;
}

void Textures::drop(std::uint32_t &texture)
{
    batch_.delete_texture(texture);
    texture = 0;
}

void Textures::read_scene(const std::string &id)
{
    // 2560 x 1440 as it is stored: read, and made smaller, beside the frames.
    scene_id_ = id;
    scene_coming_ = std::async(std::launch::async, [path = art_ + id + ".jpg"] {
        gfx::Image whole;
        if (!gfx::load_jpeg(path, &whole))
            return gfx::Image{};
        return gfx::fill_resize(whole, 1280, 720);
    });
}

void Textures::set_app_background(const std::string &id)
{
    // (A character's look has a ground of its own: of the painting only the blurred one stays, for high contrast.)
    const Surfaces look_now = surfaces() == Surfaces::shaped ? Surfaces::classic : surfaces();
    if (art_.empty() || (id == backdrop_id_ && look_now == made_for_))
        return;
    const bool same = id == backdrop_id_; // only the look changed: the picture behind stays
    if (look_now != made_for_)
    {
        // Home's wide pictures and the covers lend their colours to a look: read again for it.
        for (auto &[key, entry] : backgrounds_)
            if (entry.wants_soft && entry.loaded)
                entry.loaded = false, entry.age = 1.0f;
        if (look_now == Surfaces::ribbon)
            for (auto &[key, entry] : covers_)
                if (entry.loaded && !entry.coloured)
                {
                    entry.loaded = false;
                    queue_.push_back(key);
                }
    }
    made_for_ = look_now;
    backdrop_id_ = id;
    gfx::Image picture;
    if (!gfx::load_jpeg(art_ + id + "-card.jpg", &picture))
    {
        sys::log("background %s could not be read", id.c_str());
        return; // the one shown stays
    }
    drop(coats_before_);
    if (same)
        drop(coats_);
    else
        coats_before_ = std::exchange(coats_, 0);
    if (look_now != Surfaces::classic)
    {
        const gfx::paint::Coats coats =
            gfx::paint::coats(picture, look_now == Surfaces::strokes ? gfx::paint::Rule::led : gfx::paint::Rule::local);
        if (look_now != Surfaces::ink)
            coats_ = create(coats.picture);
        use_leading(coats.leading, coats.details);
    }
    if (!same || look_now == Surfaces::classic || (scene_ == 0 && scene_small_ == 0))
    {
        drop(scene_before_);
        scene_before_ = std::exchange(scene_, 0);
        if (scene_before_ == 0)
            scene_before_ = std::exchange(scene_small_, 0);
        drop(scene_small_);
        scene_sharp_ = 0.0f;
        if (look_now != Surfaces::classic)
        {
            scene_small_ = create(picture);
            if (!scene_coming_.valid())
                read_scene(id); // (else the next one is asked for once that has come: pump)
        }
        else
            drop(scene_before_);
    }
    if (same)
        return;
    batch_.delete_texture(backdrop_before_);
    backdrop_before_ = backdrop_;
    backdrop_ = create(gfx::soft_backdrop(picture));
    backdrop_fade_ = backdrop_before_ == 0 ? 1.0f : 0.0f;
}

std::uint32_t Textures::trophies(const std::string &path)
{
    if (path == trophies_of_)
        return trophies_;
    trophies_of_ = path;
    drop(trophies_);
    std::string bytes;
    gfx::Image picture;
    if (!path.empty() && read_file(path, &bytes, 1u << 20) &&
        gfx::read_png({reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()}, 1024, &picture))
        trophies_ = create(picture);
    return trophies_;
}

const Textures::Still &Textures::still(int which, const std::string &path)
{
    Still &it = stills_[which];
    if (path == stills_of_[which])
        return it;
    stills_of_[which] = path;
    drop(it.texture);
    it = Still{};
    std::string bytes;
    gfx::Image picture;
    if (!path.empty() && read_file(path, &bytes, 4u << 20) &&
        gfx::read_png({reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()}, 2048, &picture))
        it = {create(picture), static_cast<float>(picture.width), static_cast<float>(picture.height)};
    return it;
}

std::uint32_t Textures::background_card(const std::string &id)
{
    const auto found = cards_.find(id);
    if (found != cards_.end())
        return found->second;
    gfx::Image picture;
    const std::uint32_t texture = gfx::load_jpeg(art_ + id + "-card.jpg", &picture) ? create(picture) : 0;
    cards_.emplace(id, texture);
    return texture;
}

void Textures::release()
{
    figure_.release();
    if (scene_coming_.valid())
        scene_coming_.wait();
    scene_coming_ = {};
    for (std::uint32_t *texture : {&backdrop_, &backdrop_before_, &brand_, &trophies_, &stills_[0].texture, &stills_[1].texture, &stills_[2].texture, &controller_, &scene_, &scene_small_, &scene_before_,
                                   &coats_, &coats_before_})
        drop(*texture);
    trophies_of_.clear();
    stills_of_[0].clear();
    stills_of_[1].clear();
    stills_of_[2].clear();
    made_for_ = Surfaces::classic;
    for (const auto &[id, texture] : cards_)
        batch_.delete_texture(texture);
    cards_.clear();
    backdrop_id_.clear();
    art_.clear();
    for (std::uint32_t &texture : samples_)
    {
        if (texture != 0)
            batch_.delete_texture(texture);
        texture = 0;
    }
    for (auto &[key, entry] : covers_)
        batch_.delete_texture(entry.texture);
    covers_.clear();
    for (auto &[key, entry] : backgrounds_)
    {
        batch_.delete_texture(entry.texture);
        batch_.delete_texture(entry.soft);
        batch_.delete_texture(entry.blur);
    }
    backgrounds_.clear();
    queue_.clear();
}

namespace
{
// A landscape of a sky, a sun and two rows of hills, in the palette of `index`.
gfx::Image landscape(int index, bool soft)
{
    struct Palette
    {
        std::uint32_t high, low, sun, far, near;
        float sun_x, sun_y;
    };
    static constexpr Palette kPalettes[Textures::kSamples] = {
        {0x27406e, 0xe39a6b, 0xffe3b0, 0x7a5a78, 0x2c2a47, 0.72f, 0.42f},
        {0x0e4a58, 0x7fc8b4, 0xf4fbe2, 0x2f7f78, 0x0f3f44, 0.30f, 0.30f},
        {0x3a1f5c, 0xc86a9e, 0xffd9ec, 0x6d3c80, 0x2a1840, 0.60f, 0.35f},
        {0x7a2b1c, 0xf0b45a, 0xfff2c4, 0xa84e2a, 0x4a1d14, 0.40f, 0.38f},
        {0x1c2f5e, 0x86b2e8, 0xffffff, 0x4b74ad, 0x1f3560, 0.66f, 0.26f},
        {0x20402a, 0xbccf74, 0xfdf6c8, 0x4d7a42, 0x1c3a26, 0.35f, 0.34f},
    };
    const Palette &p = kPalettes[static_cast<std::size_t>(index)];
    using C = gfx::Color;
    gfx::Image out;
    out.width = 480;
    out.height = 270;
    out.rgba.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4);
    const float w = static_cast<float>(out.width), h = static_cast<float>(out.height);
    const float shift = static_cast<float>(index) * 1.7f;
    // How far a shape covers a pixel `inside` px within its edge (soft: over a third of the picture).
    const float blur = soft ? 90.0f : 1.0f;
    const auto cover = [blur](float inside) { return tween::clamp01(inside / blur + 0.5f); };
    std::size_t at = 0;
    for (int y = 0; y < out.height; ++y)
        for (int x = 0; x < out.width; ++x)
        {
            const float u = static_cast<float>(x) / w, v = static_cast<float>(y) / h;
            C ink = gfx::mix(C::rgb(p.high), C::rgb(p.low), tween::clamp01(v * 1.35f));
            const float away = std::hypot(static_cast<float>(x) - p.sun_x * w, static_cast<float>(y) - p.sun_y * h);
            ink = gfx::mix(ink, C::rgb(p.sun), 0.35f * std::exp(-away / 70.0f));
            if (!soft)
                ink = gfx::mix(ink, C::rgb(p.sun), cover(30.0f - away));
            const float far = 0.60f + 0.07f * std::sin(u * 7.0f + shift) + 0.03f * std::sin(u * 17.0f + shift * 2.0f);
            const float near = 0.78f + 0.08f * std::sin(u * 4.6f + 2.0f + shift) + 0.02f * std::sin(u * 21.0f + shift);
            ink = gfx::mix(ink, C::rgb(p.far), cover((v - far) * h));
            ink = gfx::mix(ink, C::rgb(p.near), cover((v - near) * h));
            for (const float channel : {ink.r, ink.g, ink.b})
                out.rgba[at++] = static_cast<std::uint8_t>(tween::clamp01(channel) * 255.0f + 0.5f);
            out.rgba[at++] = 255;
        }
    return out;
}
} // namespace

std::uint32_t Textures::sample(int index, bool soft)
{
    index = std::clamp(index, 0, kSamples - 1);
    std::uint32_t &texture = samples_[static_cast<std::size_t>(index + (soft ? kSamples : 0))];
    if (texture == 0)
        texture = create(landscape(index, soft));
    return texture;
}

Cover Textures::cover(const std::string &path, float size)
{
    if (path.empty())
        return {0, 0.0f, true};
    // Covers are 256 pixels a side: draw a small one from a halved copy, which
    // a single-level texture cannot do for itself.
    const float pixels = size * output_scale_;
    const int level = pixels > 128.0f ? 0 : pixels > 64.0f ? 1 : 2;
    const std::string key = path + '#' + static_cast<char>('0' + level);
    auto it = covers_.find(key);
    if (it == covers_.end())
    {
        Entry entry;
        entry.path = path;
        entry.level = level;
        it = covers_.emplace(key, std::move(entry)).first;
        queue_.push_back(key);
    }
    it->second.used = frame_;
    return {it->second.texture, it->second.age, it->second.loaded && it->second.texture == 0, 0.0f, 0, it->second.colour};
}

Cover Textures::background(const std::string &path, bool soft)
{
    if (path.empty())
        return {0, 0.0f, true};
    auto it = backgrounds_.find(path);
    if (it == backgrounds_.end())
    {
        Entry entry;
        entry.path = path;
        entry.wants_soft = soft;
        it = backgrounds_.emplace(path, std::move(entry)).first;
    }
    it->second.used = frame_;
    if (soft && !it->second.wants_soft)
    {
        // First asked for without one: read again for it, the picture staying meanwhile.
        it->second.wants_soft = true;
        forget(path);
    }
    return {it->second.texture, it->second.age, it->second.loaded && it->second.texture == 0, it->second.aspect,
            it->second.soft};
}

Cover Textures::melting(const std::string &path)
{
    Cover out = background(path);
    if (const auto it = backgrounds_.find(path); it != backgrounds_.end())
    {
        if (!it->second.wants_blur)
        {
            it->second.wants_blur = true;
            if (it->second.loaded)
                forget(path);
        }
        out.blur = it->second.blur;
    }
    return out;
}

Cover Textures::spread(const std::string &cover)
{
    if (cover.empty())
        return {0, 0.0f, true};
    const std::string key = "spread:" + cover;
    auto it = backgrounds_.find(key);
    if (it == backgrounds_.end())
    {
        Entry entry;
        entry.path = cover;
        entry.spread = entry.wants_soft = true;
        it = backgrounds_.emplace(key, std::move(entry)).first;
    }
    it->second.used = frame_;
    Cover out{it->second.texture, it->second.age, it->second.loaded && it->second.texture == 0, it->second.aspect, it->second.soft};
    out.blur = it->second.blur;
    out.tones = it->second.tones;
    return out;
}

void Textures::forget(const std::string &path)
{
    if (const auto it = backgrounds_.find(path); it != backgrounds_.end())
    {
        // Loaded again in place (pump): the old picture shows until the new one is read.
        it->second.loaded = false;
        it->second.age = 1.0f;
    }
}

bool Textures::busy() const
{
    return !queue_.empty() ||
           std::any_of(backgrounds_.begin(), backgrounds_.end(), [](const auto &entry) { return !entry.second.loaded; });
}

void Textures::pump(float dt, int budget)
{
    ++frame_;
    figure_.step(dt);
    if (figure_pictures_ != figure_.pictures()) // (in the same texture)
    {
        figure_pictures_ = figure_.pictures();
        batch_.touch(figure_.texture());
    }
    // Backgrounds: one a frame (a large picture), the least recently drawn dropped past the limit.
    for (auto &[key, entry] : backgrounds_)
        if (entry.loaded)
            entry.age += dt;
    for (auto &[key, entry] : backgrounds_)
        if (!entry.loaded)
        {
            entry.loaded = true;
            gfx::Image image;
            if (services_.load_image(entry.path, &image))
            {
                // Read again after forget(): the picture it had goes.
                if (entry.texture != 0)
                    batch_.delete_texture(entry.texture);
                if (entry.spread)
                {
                    const gfx::paint::Spread made = gfx::paint::spread(image);
                    entry.tones = {made.deep, made.second, made.bright};
                    entry.texture = create(made.wide);
                    batch_.delete_texture(entry.blur);
                    entry.blur = create(gfx::blur_pair(made.wide));
                }
                else
                {
                    entry.texture = create(image);
                    batch_.delete_texture(entry.blur);
                    entry.blur = entry.wants_blur ? create(gfx::blur_pair(image)) : 0;
                }
                batch_.delete_texture(entry.soft);
                entry.soft = 0;
                if (entry.wants_soft && (surfaces() == Surfaces::strokes || surfaces() == Surfaces::ribbon))
                    entry.soft = create(gfx::paint::coats(image, surfaces() == Surfaces::strokes ? gfx::paint::Rule::led :
                                                                                                 gfx::paint::Rule::local).picture);
                entry.aspect = static_cast<float>(image.width) / static_cast<float>(std::max(1, image.height));
            }
            break;
        }
    while (backgrounds_.size() > kMaxBackgrounds)
    {
        auto oldest = backgrounds_.end();
        for (auto it = backgrounds_.begin(); it != backgrounds_.end(); ++it)
            if (it->second.used + 1 < frame_ && (oldest == backgrounds_.end() || it->second.used < oldest->second.used))
                oldest = it;
        if (oldest == backgrounds_.end())
            break; // all drawn this frame
        batch_.delete_texture(oldest->second.texture);
        batch_.delete_texture(oldest->second.soft);
        batch_.delete_texture(oldest->second.blur);
        backgrounds_.erase(oldest);
    }
    backdrop_fade_ = std::min(1.0f, backdrop_fade_ + dt / kBackdropFade);
    if (backdrop_fade_ >= 1.0f && backdrop_before_ != 0)
    {
        batch_.delete_texture(backdrop_before_);
        backdrop_before_ = 0;
        drop(coats_before_);
        drop(scene_before_);
    }
    if (scene_coming_.valid() && scene_coming_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        const gfx::Image sharp = scene_coming_.get();
        const bool wanted = made_for_ != Surfaces::classic; // the look was not left meanwhile
        if (wanted && scene_id_ != backdrop_id_)
            read_scene(backdrop_id_); // another painting was chosen meanwhile
        else if (wanted && !sharp.empty())
        {
            drop(scene_);
            scene_ = create(sharp);
            scene_sharp_ = 0.0f;
        }
    }
    if (scene_ != 0 && scene_sharp_ < 1.0f)
    {
        scene_sharp_ = std::min(1.0f, scene_sharp_ + dt / 0.3f);
        if (scene_sharp_ >= 1.0f)
            drop(scene_small_);
    }
    for (auto &[key, entry] : covers_)
        if (entry.loaded)
            entry.age += dt;
    while (budget > 0 && !queue_.empty())
    {
        const std::string key = queue_.front();
        queue_.erase(queue_.begin());
        const auto it = covers_.find(key);
        if (it == covers_.end() || it->second.loaded)
            continue;
        Entry &entry = it->second;
        entry.loaded = true;
        gfx::Image image;
        if (!services_.load_image(entry.path, &image))
            continue; // stays without a texture: the placeholder is drawn
        for (int level = 0; level < entry.level && image.width > 64; ++level)
            image = gfx::halve(image);
        batch_.delete_texture(entry.texture); // (read again for its colour)
        entry.texture = create(image);
        if (made_for_ == Surfaces::ribbon)
        {
            entry.colour = gfx::paint::cover_accent(image);
            entry.coloured = true;
        }
        --budget;
    }
    if (covers_.size() > kMaxCovers)
    {
        // Drop the covers not drawn for the longest time.
        std::vector<std::pair<std::uint64_t, std::string>> order;
        for (const auto &[key, entry] : covers_)
            if (entry.loaded && entry.used + 2 < frame_)
                order.emplace_back(entry.used, key);
        std::sort(order.begin(), order.end());
        for (std::size_t index = 0; index < order.size() && covers_.size() > kMaxCovers * 3 / 4;
             ++index)
        {
            batch_.delete_texture(covers_[order[index].second].texture);
            covers_.erase(order[index].second);
        }
    }
}

} // namespace pe::ui
