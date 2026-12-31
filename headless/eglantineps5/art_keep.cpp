// SPDX-License-Identifier: GPL-3.0-or-later
#include "art_keep.h"

#include <algorithm>
#include <cstdio>

#include "behind_home.h"
#include "metadata_bridge.h"
#include "settings_store.h"
#include "storage_paths.h"

namespace Eden::ArtKeep {

namespace Art = BackgroundArt;

int OutputWidth() {
    static constexpr int kWidths[] = {1920, 2560, 3840};
    return kWidths[std::clamp(Eden::LoadPreferences().output, 0, 2)];
}

bool Decode(const std::string& encoded, pe::gfx::Image* picture, int max_side) {
    int width = 0, height = 0;
    unsigned char* rgba = eden_decode_picture(reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size(),
                                              max_side, &width, &height);
    if (!rgba) return false;
    picture->width = width;
    picture->height = height;
    picture->rgba.assign(rgba, rgba + static_cast<std::size_t>(width) * height * 4);
    eden_free_picture(rgba);
    return true;
}

bool Keep(const pe::gfx::Image& picture, const std::string& path, Art::Kind kind, bool own) {
    int kept_width = 0, kept_height = 0;
    if (kind == Art::kCard) {
        int width = picture.width, height = picture.height;
        if (own) {
            if (width * 10 < height * 16) height = std::max(1, width * 10 / 16); // too tall: its middle
            else if (width * 10 > height * 24) width = height * 24 / 10;           // too wide: its middle
        }
        Art::KeptCardSize(width, height, OutputWidth(), &kept_width, &kept_height);
    } else if (kind == Art::kSquare)
        kept_width = kept_height = Art::kSquareSide;
    else
        Art::KeptSize(picture.width, picture.height, OutputWidth(), &kept_width, &kept_height);
    if (kind == Art::kBackground) {
        // For the PS5's home screen a hero is kept once more, whole; without that copy it gets a part of the other.
        const std::string whole = Art::WholePath(path);
        if (BehindHome::Hero(picture)) {
            pe::gfx::Image cut = BehindHome::Whole(picture);
            if (cut.height > Art::kWholeHeight) cut = pe::gfx::fill_resize(cut, Art::kWholeHeight * 16 / 9, Art::kWholeHeight);
            if (!pe::gfx::save_tga(whole, cut)) (void)std::remove(whole.c_str());
        } else (void)std::remove(whole.c_str());
    }
    return pe::gfx::save_tga(path, kind == Art::kBackground ? BehindHome::Make(picture, kept_width, kept_height, OutputWidth())
                                                            : pe::gfx::fill_resize(picture, kept_width, kept_height));
}

void Ask(std::uint64_t title_id, Art::Kind kind, Art::ArtPick& pick, const std::vector<std::pair<std::string, pe::gfx::Image>>& pictures) {
    constexpr int kWide = 640, kHigh = 360;
    const std::string covers = Eden::CoversDir();
    Art::ForgetAsked(covers, title_id, kind, pick);
    for (const auto& [url, picture] : pictures) {
        const std::string at = Art::AskPath(covers, title_id, kind, pick.tied.size());
        if (!pe::gfx::save_tga(at, kind == Art::kBackground ? BehindHome::Make(picture, kWide, kHigh, kWide)
                                                            : pe::gfx::fill_resize(picture, kWide, kHigh)))
            break;
        pick.tied.push_back(url);
    }
    if (pick.tied.size() < 2) Art::ForgetAsked(covers, title_id, kind, pick);
    else std::fprintf(stderr, "[Tengu] background art: %016llX %s: %zu pictures tie, the player is asked\n",
                      static_cast<unsigned long long>(title_id), Art::kKindNames[kind], pick.tied.size());
}

} // namespace Eden::ArtKeep
