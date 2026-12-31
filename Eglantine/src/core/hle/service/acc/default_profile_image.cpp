// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <utility>

#include "common/fs/file.h"
#include "common/logging.h"
#include "common/stb.h"
#include "core/hle/service/acc/default_profile_image.h"

namespace Service::Account {
namespace {

constexpr int Side = 256;
constexpr std::size_t MaxBytes = 0x20000; // what a game keeps for a profile's picture
constexpr std::string_view DefaultCharacter = "vesper";

std::mutex mutex;
std::filesystem::path character_folder;
CharacterOfProfile character_of_profile;
std::map<std::string, std::vector<u8>, std::less<>> images; // (a map: its entries never move)

/// Whether a JPEG is coded in one pass (baseline or extended): what the console's decoder takes.
bool IsPlainJpeg(const std::vector<u8>& image) {
    if (image.size() < 4 || image[0] != 0xFF || image[1] != 0xD8) {
        return false;
    }
    for (std::size_t at = 2; at + 4 <= image.size() && image[at] == 0xFF;) {
        const u8 marker = image[at + 1];
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            return marker <= 0xC1;
        }
        at += 2 + (std::size_t{image[at + 2]} << 8 | image[at + 3]);
    }
    return false;
}

std::vector<u8> Jpeg(const u8* pixels, int quality) {
    std::vector<u8> image;
    stbi_write_jpg_to_func(
        [](void* context, void* data, int size) {
            const auto* const bytes = static_cast<const u8*>(data);
            auto& out = *static_cast<std::vector<u8>*>(context);
            out.insert(out.end(), bytes, bytes + size);
        },
        &image, Side, Side, 3, pixels, quality);
    return image;
}

std::vector<u8> ReadPortrait(const std::filesystem::path& path) {
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    if (!file.IsOpen() || file.GetSize() == 0 || file.GetSize() > MaxBytes) {
        return {};
    }
    std::vector<u8> image(file.GetSize());
    int width{}, height{}, channels{};
    if (file.Read(image) != image.size() || !IsPlainJpeg(image) ||
        !stbi_info_from_memory(image.data(), static_cast<int>(image.size()), &width, &height, &channels) ||
        width != Side || height != Side) {
        return {};
    }
    return image;
}

/// A head and shoulders in one colour on another.
std::vector<u8> PlainFigure() {
    std::vector<u8> pixels(Side * Side * 3);
    for (int y = 0; y < Side; ++y) {
        for (int x = 0; x < Side; ++x) {
            const int dx = x - Side / 2, head = y - 100, body = y - 256;
            const bool figure = dx * dx + head * head < 46 * 46 || dx * dx * 64 + body * body * 81 < 72 * 72 * 81;
            const u8 colour[3] = {static_cast<u8>(figure ? 214 : 62), static_cast<u8>(figure ? 214 : 66),
                                  static_cast<u8>(figure ? 222 : 80)};
            std::copy_n(colour, 3, &pixels[(y * Side + x) * 3]);
        }
    }
    return Jpeg(pixels.data(), 90);
}

} // namespace

bool FitProfileImage(std::vector<u8>& image) {
    int width{}, height{}, channels{};
    if (image.empty() || image.size() > 64 * 1024 * 1024 ||
        !stbi_info_from_memory(image.data(), static_cast<int>(image.size()), &width, &height, &channels)) {
        return false;
    }
    if (width == Side && height == Side && image.size() <= MaxBytes && IsPlainJpeg(image)) {
        return true;
    }
    u8* const pixels = stbi_load_from_memory(image.data(), static_cast<int>(image.size()), &width, &height, &channels, 3);
    if (pixels == nullptr) {
        return false;
    }
    std::vector<u8> fitted(Side * Side * 3);
    if (width == Side && height == Side) {
        std::copy_n(pixels, fitted.size(), fitted.data());
    } else {
        stbir_resize_uint8_srgb(pixels, width, height, 0, fitted.data(), Side, Side, 0, 3, 0, STBIR_FILTER_BOX);
    }
    stbi_image_free(pixels);
    // (Cutting one that is too large left a broken picture.)
    for (const int quality : {90, 70, 45, 20}) {
        image = Jpeg(fitted.data(), quality);
        if (!image.empty() && image.size() <= MaxBytes) {
            return true;
        }
    }
    return false;
}

const std::vector<u8>& DefaultProfileImage(std::string_view profile) {
    const std::scoped_lock lock{mutex};
    std::string character = character_of_profile && !profile.empty() ? character_of_profile(profile) : std::string{};
    // (a name of a folder and nothing else: it comes from a file a player can edit)
    if (character.empty() || character.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) {
        character = DefaultCharacter;
    }
    if (const auto found = images.find(character); found != images.end()) {
        return found->second;
    }
    auto image = character_folder.empty() ? std::vector<u8>{}
                                          : ReadPortrait(character_folder / character / "profile.jpg");
    if (image.empty()) {
        LOG_WARNING(Service_ACC, "No portrait of {}: profiles without a picture get a plain figure", character);
        image = PlainFigure();
    }
    return images.emplace(std::move(character), std::move(image)).first->second;
}

void SetCharacters(std::filesystem::path folder, CharacterOfProfile character_of) {
    const std::scoped_lock lock{mutex};
    character_folder = std::move(folder);
    character_of_profile = std::move(character_of);
}

} // namespace Service::Account
