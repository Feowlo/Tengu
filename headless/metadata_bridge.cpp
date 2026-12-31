#include "app_name.h"
#include "extracted_game.h"
#include "game_name.h"
#include "package_kind.h"
#include "metadata_bridge.h"
#include "assets_dir.h"
#include "content_facts.h"
#include "drive_folders.h"
#include "diagnostics.h"
#include "one_file_size.h"
#include "profiles.h"
#include "ryujinx_saves.h"
#if defined(__PROSPERO__)
#include "native_directory.h"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <tuple>
#include <sys/stat.h>
#include <set>
#include <string>
#include <vector>

// Eden builds stb_image for JPEG only (src/common/stb.h), the format of a game's own icon. A cover
// from a download source (a RomM server's) is a PNG as often: this file has a reader of its own
// for both, private to it (STB_IMAGE_STATIC), beside Eden's.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG 1
#define STBI_ONLY_PNG 1
#define STBI_NO_STDIO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <stb_image.h>

#include "../third_party/libwebp/src/webp/decode.h"
#pragma GCC diagnostic pop

#include "common/fs/path_util.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/nca_metadata.h"
#if __has_include("core/file_sys/nup.h")
#include "core/file_sys/nup.h"
#define EDEN_HAS_NUP_ARCHIVE 1
#else
#include "core/file_sys/nup_container.h"
#endif
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/ns/language.h"
#include "core/hle/service/set/settings_types.h"
#include "core/loader/loader.h"

std::recursive_mutex& Eden::Compat::Opening() {
    static std::recursive_mutex opening;
    return opening;
}

Eden::Package::Kind Eden::Compat::PackageKind(const FileSys::VirtualFile& file) {
    if (!file) return Eden::Package::Kind::none;
    const std::string name = file->GetName();
    if (const auto named = Eden::Package::ByName(name); named != Eden::Package::Kind::none) return named;
    if (Eden::Package::Unopened(Eden::Package::LowerExtension(name))) return Eden::Package::Kind::none;
    std::array<u8, 0x104> head{};
    const std::size_t size = file->ReadBytes(head.data(), head.size(), 0);
    return Eden::Package::ByMagic(head.data(), size);
}

namespace {
using Eden::Compat::Opening;
using Eden::Compat::PackageKind;
// A file in the logs: its kind and size, not its name (diagnostics.h).
std::string LogName(const FileSys::VfsFile& file) {
    return Eden::NamelessFile(file.GetName()) + " of " + std::to_string(file.GetSize()) + " bytes";
}
bool IsXci(const FileSys::VirtualFile& file) { return PackageKind(file) == Eden::Package::Kind::xci; }
} // namespace

namespace {
constexpr std::array<const char*, 18> language_names{
    "AmericanEnglish", "BritishEnglish", "Japanese", "French", "German",
    "LatinAmericanSpanish", "Spanish", "Italian", "Dutch", "CanadianFrench",
    "Portuguese", "Russian", "Korean", "TraditionalChinese", "SimplifiedChinese",
    "BrazilianPortuguese", "Polish", "Thai",
};

FileSys::VirtualDir OpenControlRomFs(const FileSys::VirtualFile& file, bool xci) {
    std::shared_ptr<FileSys::NCA> control;
    if (xci) {
        FileSys::XCI image(file);
        if (image.GetStatus() != Loader::ResultStatus::Success) return {};
        control = image.GetNCAByType(FileSys::NCAContentType::Control);
    } else {
        FileSys::NSP package(file);
        if (package.GetStatus() != Loader::ResultStatus::Success) return {};
        control = package.GetNCA(FileSys::GetBaseTitleID(package.GetProgramTitleID()),
                                 FileSys::ContentRecordType::Control);
    }
    if (!control || control->GetStatus() != Loader::ResultStatus::Success) return {};
    const auto romfs = control->GetRomFS();
    return romfs ? FileSys::ExtractRomFS(romfs) : FileSys::VirtualDir{};
}

#ifndef EDEN_HAS_NUP_ARCHIVE
// The newest update package in a NUP for the game `base_title_id`, or nullptr.
const FileSys::NupContainer::PackageInfo* NupNewestUpdate(const FileSys::NupContainer& container,
                                                          uint64_t base_title_id) {
    const FileSys::NupContainer::PackageInfo* newest = nullptr;
    for (const auto& candidate : container.GetPackages())
        if (candidate.kind == FileSys::NupContainer::PackageKind::Update &&
            FileSys::GetBaseTitleID(candidate.title_id) == FileSys::GetBaseTitleID(base_title_id) &&
            (!newest || candidate.version > newest->version))
            newest = &candidate;
    return newest;
}
#endif

// EglantinePS5: the package a NUP's name, icon and version come from: its base, else (a NUP that
// holds the game as a standalone update only) its newest update
#ifndef EDEN_HAS_NUP_ARCHIVE
std::optional<std::size_t> NupMainPackage(const FileSys::NupContainer& container) {
    if (const auto base = container.FindBasePackage()) return base;
    return container.FindBestUpdatePackage();
}
#endif

// A control.nacp's display version ("3.2.0"; NACP 0x3060, 16 bytes), empty when it has none.
std::string NacpDisplayVersion(const std::vector<u8>& nacp) {
    constexpr std::size_t Offset = 0x3060, Size = 0x10;
    if (nacp.size() < Offset + Size) return {};
    std::string version(reinterpret_cast<const char*>(nacp.data() + Offset), Size);
    version.resize(std::strlen(version.c_str()));
    return Eden::UsableName(version.c_str()) ? version : std::string{};
}

// A NUP container (core/file_sys/nup.h) has no control NCA: its meta block holds the control data
// and the icon. They are given as a control RomFS would hold them (control.nacp,
// icon_AmericanEnglish.dat), and its title record in *title. nullptr when the file is no NUP.
FileSys::VirtualDir OpenNupControl(const FileSys::VirtualFile& file, std::string* title = nullptr) {
#ifndef EDEN_HAS_NUP_ARCHIVE
    // This Eden core reads NUP containers itself (core/file_sys/nup_container.h): the base
    // package's title name and icon (no NACP in the container's meta here).
    if (!FileSys::NupContainer::IsNupFile(file)) return {};
    FileSys::NupContainer container(file);
    const auto base = NupMainPackage(container);
    if (container.GetStatus() != Loader::ResultStatus::Success || !base) return {};
    const auto& package = container.GetPackages()[*base];
    // A NUP packed with an update can keep the name, icon and control data on the update's package
    // only (Some Game v3.2.0.nup: the library showed its file name and no cover). The
    // base package's win where it has them, as before; the update's control data wins (the game
    // runs with it).
    const auto* update = NupNewestUpdate(container, package.title_id);
    const auto& icon = !package.icon.empty() || !update ? package.icon : update->icon;
    const auto& nacp = update && !update->nacp.empty() ? update->nacp : package.nacp;
    // EglantinePS5: a NUP whose packages keep only localized icons (an adventure game's version 1.1.1, a creature game
    // v3.0.0: no cover in the library) gives an English one, else the first it has.
    const std::vector<u8>* localized = nullptr;
    for (const auto* source : {&package, update}) {
        if (!source || !icon.empty() || localized) continue;
        for (const char* wanted : {"AmericanEnglish", "BritishEnglish", ""})
            for (const auto& [language, bytes] : source->localized_icons)
                if (!localized && !bytes.empty() && (!*wanted || language == wanted)) localized = &bytes;
    }
    // EglantinePS5: no control data or icon in the meta blocks (an adventure game's version 1.1.1): a control.nacp and
    // icon_*.dat kept as ordinary files in one of the title's package folders, the newest update's first.
    std::vector<u8> tree_nacp, tree_icon;
    std::string tree_nacp_at, tree_icon_at;
    if (nacp.empty() || (icon.empty() && !localized)) {
        std::vector<std::size_t> order;
        const auto& all = container.GetPackages();
        for (std::size_t i = 0; i < all.size(); ++i)
            if ((all[i].title_id & ~u64{0xFFF}) == (package.title_id & ~u64{0xFFF})) order.push_back(i);
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            const bool ua = all[a].kind == FileSys::NupContainer::PackageKind::Update;
            const bool ub = all[b].kind == FileSys::NupContainer::PackageKind::Update;
            return ua != ub ? ua : all[a].version > all[b].version;
        });
        std::function<void(const FileSys::VirtualDir&, const std::string&, int)> search =
            [&](const FileSys::VirtualDir& dir, const std::string& at, int depth) {
                if (!dir || depth > 5) return;
                for (const auto& f : dir->GetFiles()) {
                    const std::string name = f->GetName();
                    if (nacp.empty() && tree_nacp.empty() && name == "control.nacp" && f->GetSize() >= 0x3000) {
                        tree_nacp = f->ReadAllBytes(); tree_nacp_at = at + name;
                    } else if (icon.empty() && !localized && name.rfind("icon_", 0) == 0 && name.size() > 4 &&
                               name.compare(name.size() - 4, 4, ".dat") == 0 && f->GetSize() > 0 &&
                               (tree_icon.empty() || name == "icon_AmericanEnglish.dat")) {
                        tree_icon = f->ReadAllBytes(); tree_icon_at = at + name;
                    }
                }
                for (const auto& sub : dir->GetSubdirectories()) search(sub, at + sub->GetName() + "/", depth + 1);
            };
        for (const auto index : order) {
            search(container.GetPackageDir(index), "package " + std::to_string(index) + ": ", 0);
            if ((!nacp.empty() || !tree_nacp.empty()) && (!icon.empty() || localized || !tree_icon.empty())) break;
        }
        std::fprintf(stderr, "[Tengu] library: %s: package folders: control.nacp %s, icon %s\n",
                     LogName(*file).c_str(), tree_nacp_at.empty() ? "none" : tree_nacp_at.c_str(),
                     tree_icon_at.empty() ? "none" : tree_icon_at.c_str());
    }
    std::fprintf(stderr, "[Tengu] library: %s: NUP control data %zu bytes, icon %zu bytes, %zu localized icons, "
                 "display version '%s'%s\n", LogName(*file).c_str(), nacp.size(), icon.size(),
                 package.localized_icons.size() + (update ? update->localized_icons.size() : 0),
                 (update && !update->display_version.empty() ? update->display_version : package.display_version).c_str(),
                 update ? " (with an update)" : "");
    std::vector<FileSys::VirtualFile> files;
    if (!icon.empty() || localized)
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(!icon.empty() ? icon : *localized, "icon_AmericanEnglish.dat"));
    else if (!tree_icon.empty())
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(std::move(tree_icon), "icon_AmericanEnglish.dat"));
    if (!nacp.empty())
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(nacp, "control.nacp"));
    else if (!tree_nacp.empty())
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(std::move(tree_nacp), "control.nacp"));
    if (title) *title = !package.title_name.empty() || !update ? package.title_name : update->title_name;
    return std::make_shared<FileSys::VectorVfsDirectory>(std::move(files));
#else
    if (!FileSys::Nup::Archive::HasMagic(file)) return {};
    std::string error;
    const auto archive = FileSys::Nup::Archive::OpenMetadata(file, &error);
    if (!archive) {
        std::fprintf(stderr, "[Tengu] library: %s is not a usable NUP: %s\n", LogName(*file).c_str(),
                     error.c_str());
        return {};
    }
    const auto& package = *archive->MetadataPackage();
    auto meta = archive->Meta(package);
    std::vector<FileSys::VirtualFile> files;
    using Type = FileSys::Nup::MetaType;
    if (auto nacp = meta.find(static_cast<u16>(Type::Nacp)); nacp != meta.end())
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(std::move(nacp->second), "control.nacp"));
    if (auto icon = meta.find(static_cast<u16>(Type::Icon)); icon != meta.end())
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(std::move(icon->second), "icon_AmericanEnglish.dat"));
    if (title) {
        const auto name = meta.find(static_cast<u16>(Type::TitleName));
        *title = name != meta.end() ? std::string(name->second.begin(), name->second.end()) : std::string{};
    }
    return std::make_shared<FileSys::VectorVfsDirectory>(std::move(files));
#endif
}

std::string ReadTitle(const FileSys::VirtualDir& romfs) {
    auto nacp = romfs->GetFile("control.nacp");
    if (!nacp) nacp = romfs->GetFile("Control.nacp");
    if (!nacp || nacp->GetSize() < 0x3000) return {};
    // The first of the game's names (one per language, English first) that is text: a name can be
    // empty or hold something else (game_name.h), and the next language's is then the one to show.
    std::array<char, 0x200> name{};
    for (std::size_t language = 0; language < 16; ++language) {
        if (nacp->Read(reinterpret_cast<unsigned char*>(name.data()), name.size(),
                       language * 0x300) != name.size()) return {};
        name.back() = '\0';
        if (!name.front()) continue;
        if (Eden::UsableName(name.data())) return Eden::PlainName(name.data());
        std::fprintf(stderr, "[Tengu] library: name %zu of a game is not text; trying its next one\n", language);
    }
    return {};
}

// The supported-language flags of a control RomFS's NACP (bit n is NS ApplicationLanguage n); 0
// when they cannot be read.
uint32_t ReadLanguages(const FileSys::VirtualDir& romfs) {
    auto nacp = romfs->GetFile("control.nacp");
    if (!nacp) nacp = romfs->GetFile("Control.nacp");
    FileSys::RawNACP raw{};
    if (!nacp || nacp->ReadObject(&raw) != sizeof(raw)) return 0;
    return static_cast<uint32_t>(raw.supported_languages);
}

// Game file -> its language flags, kept from the Library's metadata pass over the same data.
std::map<std::string, uint32_t>& GameLanguages() {
    static std::map<std::string, uint32_t> languages;
    return languages;
}

FileSys::VirtualFile FindIcon(const FileSys::VirtualDir& romfs) {
    for (const char* language : language_names) {
        if (auto icon = romfs->GetFile(std::string{"icon_"} + language + ".dat")) return icon;
    }
    return {};
}

// A picture's bytes as a 32-bit TGA, made smaller by whole steps (box filter) until it is at most
// `largest` pixels a side. A picture of more than 4096 pixels a side is not read at all (a cover
// from a server could take a lot of memory).
bool WriteTgaBytes(const unsigned char* encoded, std::size_t size, const char* output, int largest) {
    int width = 0;
    int height = 0;
    int channels = 0;
    unsigned char* rgba = stbi_load_from_memory(encoded, static_cast<int>(size), &width, &height, &channels, 4);
    if (!rgba || width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        stbi_image_free(rgba);
        return false;
    }
    int step = 1;
    while (std::max(width, height) / step > largest) ++step;
    const int out_width = std::max(1, width / step);
    const int out_height = std::max(1, height / step);
    std::FILE* file = std::fopen(output, "wb");
    if (!file) {
        stbi_image_free(rgba);
        return false;
    }
    unsigned char header[18]{};
    header[2] = 2;
    header[12] = static_cast<unsigned char>(out_width);
    header[13] = static_cast<unsigned char>(out_width >> 8);
    header[14] = static_cast<unsigned char>(out_height);
    header[15] = static_cast<unsigned char>(out_height >> 8);
    header[16] = 32;
    header[17] = 0x28;
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
    std::vector<unsigned char> row(static_cast<std::size_t>(out_width) * 4);
    for (int y = 0; ok && y < out_height; ++y) {
        for (int x = 0; x < out_width; ++x) {
            unsigned sum[4]{};
            for (int dy = 0; dy < step; ++dy)
                for (int dx = 0; dx < step; ++dx) {
                    const unsigned char* source =
                        rgba + (static_cast<std::size_t>(y * step + dy) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(x * step + dx)) * 4;
                    for (int k = 0; k < 4; ++k) sum[k] += source[k];
                }
            const unsigned count = static_cast<unsigned>(step * step);
            row[4 * x + 0] = static_cast<unsigned char>(sum[2] / count);
            row[4 * x + 1] = static_cast<unsigned char>(sum[1] / count);
            row[4 * x + 2] = static_cast<unsigned char>(sum[0] / count);
            row[4 * x + 3] = static_cast<unsigned char>(sum[3] / count);
        }
        ok = std::fwrite(row.data(), 1, row.size(), file) == row.size();
    }
    ok = std::fclose(file) == 0 && ok;
    stbi_image_free(rgba);
    return ok;
}

bool WriteTga(const FileSys::VirtualFile& icon, const char* output) {
    const auto encoded = icon->ReadAllBytes();
    return WriteTgaBytes(encoded.data(), encoded.size(), output, 4096);
}
}

int eden_write_cover_tga(const unsigned char* encoded, size_t size, const char* cover_tga_path) {
    if (!encoded || !size || size > (64u << 20) || !cover_tga_path) return 0;
    // Written beside, then moved into place: the menu may be drawing the old one.
    const std::string staged = std::string{cover_tga_path} + ".new";
    if (!WriteTgaBytes(encoded, size, staged.c_str(), 512) || std::rename(staged.c_str(), cover_tga_path) != 0) {
        (void)std::remove(staged.c_str());
        return 0;
    }
    return 1;
}

unsigned char* eden_decode_picture(const unsigned char* encoded, size_t size, int max_side, int* width, int* height) {
    if (!encoded || !size || size > (64u << 20) || !width || !height) return nullptr;
    const int most = max_side < 4096 ? max_side : 4096;
    int w = 0, h = 0, channels = 0;
    if (size > 12 && std::memcmp(encoded, "RIFF", 4) == 0 && std::memcmp(encoded + 8, "WEBP", 4) == 0) {
        if (!WebPGetInfo(encoded, size, &w, &h) || w <= 0 || h <= 0 || w > most || h > most) return nullptr;
        // (in memory that eden_free_picture gives back)
        const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
        unsigned char* const picture = static_cast<unsigned char*>(STBI_MALLOC(bytes));
        if (!picture) return nullptr;
        if (!WebPDecodeRGBAInto(encoded, size, picture, bytes, w * 4)) {
            stbi_image_free(picture);
            return nullptr;
        }
        *width = w;
        *height = h;
        return picture;
    }
    // The size first: a larger picture is not decoded at all.
    if (!stbi_info_from_memory(encoded, static_cast<int>(size), &w, &h, &channels) || w <= 0 || h <= 0 ||
        w > most || h > most)
        return nullptr;
    unsigned char* rgba = stbi_load_from_memory(encoded, static_cast<int>(size), &w, &h, &channels, 4);
    if (!rgba) return nullptr;
    *width = w;
    *height = h;
    return rgba;
}

void eden_free_picture(unsigned char* rgba) { stbi_image_free(rgba); }

namespace {
uint64_t ReadGameTitleId(const char* rom_path);

// The title IDs found so far, by path, with the file's size and modification time when it was read:
// the launch asks for the same game's ID a dozen times (settings, video, performance, the language)
// and each ask parsed the whole file again (a NUP: its table of contents read and SHA-256 hashed,
// its metadata block with every icon read), a second or so before the game could start loading.
struct TitleIdMemo {
    std::mutex mutex;
    std::map<std::string, std::tuple<uint64_t, std::int64_t, std::int64_t>> ids;  // path -> id, size, mtime
};
TitleIdMemo& TitleIds() {
    static TitleIdMemo memo;
    return memo;
}
}  // namespace

uint64_t eden_game_title_id(const char* rom_path) {
    if (!rom_path) return 0;
    // (as before every call: callers may count on the keys folder being set)
    Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, Eden::AssetsPath("keys"));
    struct stat info {};
    const bool known_file = ::stat(rom_path, &info) == 0 && S_ISREG(info.st_mode);
    const std::int64_t size = known_file ? static_cast<std::int64_t>(info.st_size) : -1;
    const std::int64_t mtime = known_file ? static_cast<std::int64_t>(info.st_mtime) : -1;
    if (known_file) {
        std::lock_guard lock{TitleIds().mutex};
        if (const auto found = TitleIds().ids.find(rom_path); found != TitleIds().ids.end() &&
            std::get<1>(found->second) == size && std::get<2>(found->second) == mtime)
            return std::get<0>(found->second);
    }
    const uint64_t id = ReadGameTitleId(rom_path);
    if (known_file && id != 0) {
        std::lock_guard lock{TitleIds().mutex};
        TitleIds().ids[rom_path] = {id, size, mtime};
    }
    return id;
}

namespace {
uint64_t ReadGameTitleId(const char* rom_path) {
    const std::lock_guard opening(Opening());
    Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, Eden::AssetsPath("keys"));
    // A game that is a folder (exefs/ and romfs/), given by its exefs/main: the title ID is in main.npdm, in
    // the ACI0 block its header points to ("META", ACI0 offset at 0x70; "ACI0", title ID at 0x10 of it).
    if (const std::string_view named{rom_path}; named.ends_with("/exefs/main")) {
        const std::string npdm = std::string{named.substr(0, named.size() - 4)} + "main.npdm";
        return Eden::ExtractedTitleID(npdm);
    }
    FileSys::RealVfsFilesystem vfs;
    const auto file = vfs.OpenFile(rom_path, FileSys::OpenMode::Read);
    if (!file) return 0;
    std::string path = rom_path;
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto kind = PackageKind(file);
    if (kind == Eden::Package::Kind::xci) {
        FileSys::XCI image(file);
        return image.GetStatus() == Loader::ResultStatus::Success ? image.GetProgramTitleID() : 0;
    }
    if (kind == Eden::Package::Kind::nsp) {
        FileSys::NSP package(file);
        return package.GetStatus() == Loader::ResultStatus::Success ? package.GetProgramTitleID() : 0;
    }
    if (path.ends_with(".nup")) {
#ifdef EDEN_HAS_NUP_ARCHIVE
        const auto archive = FileSys::Nup::Archive::OpenMetadata(file);
        return archive ? archive->ProgramTitleID() : 0;
#else
        FileSys::NupContainer container(file);
        const auto base = NupMainPackage(container);
        return container.GetStatus() == Loader::ResultStatus::Success && base
                   ? container.GetPackages()[*base].title_id
                   : 0;
#endif
    }
    return 0;
}
}  // namespace

int eden_extract_game_metadata(const char* rom_path, const char* keys_dir,
                               const char* cover_tga_path, char* title,
                               size_t title_capacity) {
    if (!rom_path || !keys_dir || !cover_tga_path || !title || title_capacity == 0) return 0;
    title[0] = '\0';
    const std::lock_guard opening(Opening());
    Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
    FileSys::RealVfsFilesystem vfs;
    const auto file = vfs.OpenFile(rom_path, FileSys::OpenMode::Read);
    if (!file) return 0;
    const bool xci = IsXci(file);
    std::string nup_title;
    auto romfs = OpenNupControl(file, &nup_title);
    if (!romfs) romfs = OpenControlRomFs(file, xci);
    if (!romfs) return 0;
    GameLanguages()[rom_path] = ReadLanguages(romfs);

    int result = 0;
    // A NUP's own title record wins over its control data (its SPEC.md §5).
    auto extracted_title =
        Eden::UsableName(nup_title.c_str()) ? Eden::PlainName(nup_title.c_str()) : ReadTitle(romfs);
    // One that is only the initials of the name the file has, or its control data: that name.
    if (!nup_title.empty()) {
        std::string_view stem{rom_path};
        stem.remove_prefix(stem.rfind('/') + 1);
        stem = stem.substr(0, stem.rfind('.'));
        stem = stem.substr(0, stem.find_first_of("[(", 1));
        while (!stem.empty() && (stem.back() == ' ' || stem.back() == '_' || stem.back() == '-')) stem.remove_suffix(1);
        if (const std::string official = ReadTitle(romfs); Eden::Initials(extracted_title, official)) extracted_title = official;
        else if (Eden::Initials(extracted_title, stem)) extracted_title = Eden::PlainName(stem);
    }
    if (!extracted_title.empty()) {
        std::snprintf(title, title_capacity, "%s", extracted_title.c_str());
        result |= EDEN_METADATA_TITLE;
    }
    if (const auto icon = FindIcon(romfs); icon && WriteTga(icon, cover_tga_path))
        result |= EDEN_METADATA_COVER;
    return result;
}

uint32_t eden_game_supported_languages(const char* rom_path, const char* keys_dir) {
    if (!rom_path || !keys_dir) return 0;
    if (const auto known = GameLanguages().find(rom_path); known != GameLanguages().end()) return known->second;
    const std::lock_guard opening(Opening());
    try {
        Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
        FileSys::RealVfsFilesystem vfs;
        const auto file = vfs.OpenFile(rom_path, FileSys::OpenMode::Read);
        if (!file) return 0;
        auto romfs = OpenNupControl(file);
        if (!romfs) romfs = OpenControlRomFs(file, IsXci(file));
        if (!romfs) return 0;
        return GameLanguages()[rom_path] = ReadLanguages(romfs);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] languages: %s\n", error.what());
        return 0;
    }
}

namespace {
struct AddOns {
    std::string update;
    unsigned dlc = 0;
    uint32_t languages = 0;  // the update's own language flags (its control data replaces the game's)
};
// Base title ID -> its update and DLC files, from the last eden_scan_addons.
std::map<uint64_t, AddOns>& ScannedAddOns() {
    static std::map<uint64_t, AddOns> scanned;
    return scanned;
}
}

int eden_game_version(const char* rom_path, const char* keys_dir, char* version, size_t capacity) {
    if (!version || capacity == 0) return 0;
    version[0] = '\0';
    if (!rom_path || !keys_dir) return 0;
    std::string found;
    const std::lock_guard opening(Opening());
    try {
        Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
        FileSys::RealVfsFilesystem vfs;
        const auto file = vfs.OpenFile(rom_path, FileSys::OpenMode::Read);
        if (!file) return 0;
#ifndef EDEN_HAS_NUP_ARCHIVE
        if (FileSys::NupContainer::IsNupFile(file)) {
            // The version it runs as: its newest update's, else its own (the package's display
            // version record, else its control data's).
            FileSys::NupContainer container(file);
            const auto base = NupMainPackage(container);
            if (container.GetStatus() == Loader::ResultStatus::Success && base) {
                const auto& package = container.GetPackages()[*base];
                for (const auto* candidate : {NupNewestUpdate(container, package.title_id), &package}) {
                    if (!candidate) continue;
                    found = Eden::UsableName(candidate->display_version.c_str()) ? candidate->display_version
                                                                                 : NacpDisplayVersion(candidate->nacp);
                    if (!found.empty()) break;
                }
            }
            // EglantinePS5: none in the meta blocks: the control.nacp OpenNupControl finds in a package folder
            if (found.empty())
                if (const auto control = OpenNupControl(file))
                    if (const auto nacp = control->GetFile("control.nacp")) found = NacpDisplayVersion(nacp->ReadAllBytes());
        } else
#endif
        {
            if (const auto romfs = OpenControlRomFs(file, IsXci(file))) {
                auto nacp = romfs->GetFile("control.nacp");
                if (!nacp) nacp = romfs->GetFile("Control.nacp");
                if (nacp) found = NacpDisplayVersion(nacp->ReadAllBytes());
            }
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] version: %s\n", error.what());
        return 0;
    }
    if (found.empty()) {
        // EglantinePS5: no display version in the game's data (a NUP without control data): the
        // file name's ("Some Game v1.1.1.nup" -> "v1.1.1")
        const std::string name = std::filesystem::path(rom_path).filename().string();
        for (std::size_t at = name.find('v'); at != std::string::npos && found.empty(); at = name.find('v', at + 1)) {
            if (at > 0 && name[at - 1] != ' ' && name[at - 1] != '[' && name[at - 1] != '(' && name[at - 1] != '_') continue;
            std::size_t end = at + 1, dots = 0;
            while (end < name.size() && (std::isdigit(static_cast<unsigned char>(name[end])) ||
                                         (name[end] == '.' && end + 1 < name.size() &&
                                          std::isdigit(static_cast<unsigned char>(name[end + 1])) && ++dots)))
                ++end;
            if (end > at + 1 && dots > 0) found = name.substr(at, end - at);
        }
    }
    std::snprintf(version, capacity, "%s", found.c_str());
    return !found.empty();
}

void eden_scan_addons(const char* updates_dir, const char* keys_dir) {
    auto& scanned = ScannedAddOns();
    scanned.clear();
    if (!updates_dir || !keys_dir) return;
    const std::lock_guard opening(Opening());
    try {
        Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
        FileSys::RealVfsFilesystem vfs;
        std::vector<FileSys::VirtualDir> directories;
        for (const std::string& folder : Eden::DriveFolders::All(updates_dir, "updates"))
            if (auto directory = vfs.OpenDirectory(folder, FileSys::OpenMode::Read)) directories.push_back(std::move(directory));
        if (directories.empty()) return;
        const FileSys::ExternalContentProvider provider(std::move(directories));
        for (const auto& entry : provider.ListEntriesFilter(FileSys::TitleType::Update, std::nullopt, std::nullopt)) {
            auto& addons = scanned[FileSys::GetBaseTitleID(entry.title_id)];
            if (!addons.update.empty()) continue;
            // Newest first; the display version comes from the update's own control data.
            if (const auto versions = provider.ListUpdateVersions(entry.title_id); !versions.empty()) {
                addons.update = versions.front().version_string.empty()
                    ? "v" + std::to_string(versions.front().version) : versions.front().version_string;
            } else if (const auto version = provider.GetEntryVersion(entry.title_id)) {
                addons.update = "v" + std::to_string(*version);
            }
            if (const auto control = provider.GetEntry(entry.title_id, FileSys::ContentRecordType::Control);
                control && control->GetStatus() == Loader::ResultStatus::Success)
                if (const auto romfs = control->GetRomFS())
                    if (const auto files = FileSys::ExtractRomFS(romfs)) addons.languages = ReadLanguages(files);
        }
        std::set<uint64_t> dlc;
        for (const auto& entry : provider.ListEntriesFilter(FileSys::TitleType::AOC, std::nullopt, std::nullopt))
            if (dlc.insert(entry.title_id).second) ++scanned[FileSys::GetBaseTitleID(entry.title_id)].dlc;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] updates: %s\n", error.what());
        scanned.clear();
    }
}

namespace {
// Whether an NSP or XCI holds content of the game: its update (base | 0x800) or one of its DLC
// (base + 0x1000 + n) have the game's base title ID.
bool HoldsContentOf(const FileSys::VirtualFile& file, uint64_t base) {
    const std::lock_guard opening(Opening());
    std::shared_ptr<FileSys::NSP> package;
    const auto kind = PackageKind(file);
    if (kind == Eden::Package::Kind::nsp) {
        package = std::make_shared<FileSys::NSP>(file);
    } else if (kind == Eden::Package::Kind::xci) {
        FileSys::XCI image(file);
        if (image.GetStatus() == Loader::ResultStatus::Success) package = image.GetSecurePartitionNSP();
    }
    if (!package || package->GetStatus() != Loader::ResultStatus::Success) return false;
    for (const auto& [title_id, contents] : package->GetNCAs())
        if (FileSys::GetBaseTitleID(title_id) == base) return true;
    return false;
}

int FindAddOnFiles(const FileSys::VirtualDir& directory, uint64_t base, eden_found_file found, void* user, int depth) {
    if (!directory || depth > 8) return 0;
    int count = 0;
    for (const auto& file : directory->GetFiles())
        if (HoldsContentOf(file, base)) {
            found(user, file->GetFullPath().c_str());
            ++count;
        }
    for (const auto& folder : directory->GetSubdirectories()) count += FindAddOnFiles(folder, base, found, user, depth + 1);
    return count;
}
} // namespace

std::vector<std::string> Eden::Compat::ProgramBuildIds(const FileSys::VirtualFile& program_nca) {
    if (!program_nca) return {};
    try {
        // An update's program NCA reads without its base: its code is whole, only its RomFS is a patch.
        const FileSys::NCA nca(program_nca);
        return ExeFsBuildIds(nca.GetExeFS());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] build IDs: %s\n", error.what());
        return {};
    }
}

std::vector<std::string> Eden::Compat::ExeFsBuildIds(const FileSys::VirtualDir& exefs) {
    std::vector<std::string> ids;
    if (!exefs) return ids;
    try {
        for (const auto& file : exefs->GetFiles()) {
            // An NSO's header: "NSO0", and its module (build) ID at 0x40.
            std::array<u8, 0x60> header{};
            if (!file || file->GetName() == "main.npdm" || file->ReadBytes(header.data(), header.size()) != header.size() ||
                std::memcmp(header.data(), "NSO0", 4) != 0)
                continue;
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string id;
            for (std::size_t i = 0x40; i < 0x60; ++i) {
                id.push_back(kHex[header[i] >> 4]);
                id.push_back(kHex[header[i] & 0xF]);
            }
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(std::move(id));
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] build IDs: %s\n", error.what());
        ids.clear();
    }
    return ids;
}

std::vector<Eden::Compat::NupContent> Eden::Compat::NupContents(const FileSys::VirtualFile& file) {
    std::vector<NupContent> found;
#ifndef EDEN_HAS_NUP_ARCHIVE
    using Kind = FileSys::NupContainer::PackageKind;
    if (!file || !FileSys::NupContainer::IsNupFile(file)) return found;
    FileSys::NupContainer container(file);
    const auto base = container.FindBasePackage();
    if (container.GetStatus() != Loader::ResultStatus::Success || !container.HoldsVersions() || !base) return found;
    const auto& packages = container.GetPackages();
    const uint64_t game = packages[*base].title_id;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const auto& package = packages[i];
        const bool update = package.kind == Kind::Update;
        if (i != *base && (!update || FileSys::GetBaseTitleID(package.title_id) != FileSys::GetBaseTitleID(game))) continue;
        NupContent content{update, update ? FileSys::GetUpdateTitleID(game) : game, package.version, {}, container.GetExeFSDir(i)};
        if (update)
            content.label = Eden::UsableName(package.display_version.c_str()) ? package.display_version
                                                                              : NacpDisplayVersion(package.nacp);
        found.push_back(std::move(content));
    }
#endif
    return found;
}

bool Eden::Compat::ReadMeta(const FileSys::VirtualFile& meta_nca, uint32_t* version, uint32_t* required) {
    if (!meta_nca) return false;
    try {
        const FileSys::NCA nca(meta_nca);
        const auto sections = nca.GetSubdirectories();
        if (sections.empty() || !sections[0]) return false;
        for (const auto& file : sections[0]->GetFiles()) {
            if (file->GetExtension() != "cnmt") continue;
            const FileSys::CNMT meta(file);
            if (version) *version = meta.GetTitleVersion();
            if (required) *required = meta.GetRequiredApplicationVersion();
            return true;
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] content meta: %s\n", error.what());
    }
    return false;
}

namespace {
int ListContents(const FileSys::VirtualFile& file, eden_found_content found, void* user) {
    const std::lock_guard opening(Opening());
    // An NSP or XCI, whatever its name (package_kind.h).
    const auto package_kind = PackageKind(file);
    const std::string path = file->GetFullPath();
    if (package_kind == Eden::Package::Kind::nup) {
        // Only one with several updates (NupContents); the add-ons in a .nup are listed nowhere, as ever.
        int count = 0;
        for (const Eden::Compat::NupContent& content : Eden::Compat::NupContents(file)) {
            std::string build_ids;
            for (const std::string& id : Eden::Compat::ExeFsBuildIds(content.exefs)) build_ids += (build_ids.empty() ? "" : " ") + id;
            found(user, path.c_str(), content.update ? EDEN_CONTENT_UPDATE : EDEN_CONTENT_BASE, content.title_id, content.version,
                  content.label.c_str(), build_ids.c_str(), 0);
            ++count;
        }
        return count;
    }
    if (package_kind != Eden::Package::Kind::nsp && package_kind != Eden::Package::Kind::xci) return 0;
    // Each base game, update and DLC once, with what the compatibility rules need (content_compat.h):
    // the code's build IDs, the base game's own version, the version a DLC needs. Its meta and its
    // program come as separate entries; they are handed on together once the file is read.
    struct Content {
        int kind = -1;
        uint64_t title_id = 0;
        uint32_t version = 0;
        std::string version_text;
        std::string build_ids;
        uint32_t required = 0;
    };
    std::map<std::pair<int, uint64_t>, Content> contents;
    std::vector<std::pair<int, uint64_t>> order;
    FileSys::ManualContentProvider provider;
    FileSys::ManualContentProvider::ScanObserver observer;
    observer.entry = [&](FileSys::TitleType type, FileSys::ContentRecordType record, uint64_t title_id, uint32_t version,
                         const std::string& version_text, const FileSys::VirtualFile& entry) {
        int kind = -1;
        if (type == FileSys::TitleType::Application) kind = EDEN_CONTENT_BASE;
        else if (type == FileSys::TitleType::Update) kind = EDEN_CONTENT_UPDATE;
        else if (type == FileSys::TitleType::AOC) kind = EDEN_CONTENT_DLC;
        if (kind < 0) return;
        if (kind != EDEN_CONTENT_DLC && record != FileSys::ContentRecordType::Program &&
            record != FileSys::ContentRecordType::Meta)
            return;
        const auto key = std::make_pair(kind, title_id);
        auto [at, added] = contents.try_emplace(key);
        Content& content = at->second;
        if (added) {
            content.kind = kind;
            content.title_id = title_id;
        }
        if (kind == EDEN_CONTENT_UPDATE && version != 0) {
            content.version = version;
            if (!version_text.empty()) content.version_text = version_text;
        }
        if (record == FileSys::ContentRecordType::Meta) {
            uint32_t meta_version = 0, required = 0;
            if (Eden::Compat::ReadMeta(entry, &meta_version, &required)) {
                if (kind == EDEN_CONTENT_BASE) content.version = meta_version;
                if (kind == EDEN_CONTENT_DLC) content.required = required;
            }
        } else if (record == FileSys::ContentRecordType::Program && content.build_ids.empty()) {
            for (const std::string& id : Eden::Compat::ProgramBuildIds(entry))
                content.build_ids += (content.build_ids.empty() ? "" : " ") + id;
        }
        // Listed where the program (the DLC's data) is: a meta alone is not content.
        if (record != FileSys::ContentRecordType::Meta &&
            std::find(order.begin(), order.end(), key) == order.end())
            order.push_back(key);
    };
    std::vector<FileSys::LockedContent> locked;
    observer.locked = [&locked](const FileSys::LockedContent& item) { FileSys::AddLocked(locked, item); };
    (void)provider.AddEntriesFromContainer(file, false, std::nullopt, &observer);
    int count = 0;
    for (const FileSys::LockedContent& item : locked) {
        found(user, path.c_str(), item.update ? EDEN_CONTENT_LOCKED_UPDATE : EDEN_CONTENT_LOCKED_DLC, item.title_id,
              item.version, "", "", item.has_ticket ? 1u : 0u);
        ++count;
    }
    for (const auto& key : order) {
        const Content& content = contents[key];
        found(user, path.c_str(), content.kind, content.title_id, content.version, content.version_text.c_str(),
              content.build_ids.c_str(), content.required);
        ++count;
    }
    return count;
}
int ListContentsIn(const FileSys::VirtualDir& directory, eden_found_content found, void* user, int depth) {
    if (!directory || depth > 8) return 0;
    int count = 0;
    for (const auto& file : directory->GetFiles()) {
        if (PackageKind(file) == Eden::Package::Kind::nup) continue; // a game's own file, not one beside it
        try {
            count += ListContents(file, found, user);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[Tengu] contents of %s: %s\n", LogName(*file).c_str(), error.what());
        }
    }
    for (const auto& folder : directory->GetSubdirectories()) count += ListContentsIn(folder, found, user, depth + 1);
    return count;
}
} // namespace

int eden_list_contents(const char* path, const char* keys_dir, eden_found_content found, void* user) {
    if (!path || !keys_dir || !found) return 0;
    try {
        Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
        FileSys::RealVfsFilesystem vfs;
        struct stat info {};
        if (stat(path, &info) != 0) return 0;
        if (S_ISDIR(info.st_mode)) return ListContentsIn(vfs.OpenDirectory(path, FileSys::OpenMode::Read), found, user, 0);
        const auto file = vfs.OpenFile(path, FileSys::OpenMode::Read);
        return file ? ListContents(file, found, user) : 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] contents: %s\n", error.what());
        return 0;
    }
}

int eden_game_addon_files(uint64_t title_id, const char* updates_dir, const char* keys_dir, eden_found_file found,
                          void* user) {
    if (!title_id || !updates_dir || !keys_dir || !found) return 0;
    try {
        Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
        FileSys::RealVfsFilesystem vfs;
        int count = 0;
        for (const std::string& folder : Eden::DriveFolders::All(updates_dir, "updates"))
            count += FindAddOnFiles(vfs.OpenDirectory(folder, FileSys::OpenMode::Read), FileSys::GetBaseTitleID(title_id), found, user, 0);
        return count;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] updates: %s\n", error.what());
        return 0;
    }
}

namespace {
// A program or add-on as one .nup file holds it: its code's files and its game files.
void AddFiles(const FileSys::VirtualDir& directory, unsigned package, std::vector<FileSys::VirtualFile>& files,
              std::vector<Eden::OneFile::Item>& items) {
    if (!directory) return;
    for (const auto& file : directory->GetFiles()) {
        items.push_back({file->GetSize(), package});
        files.push_back(file);
    }
    for (const auto& folder : directory->GetSubdirectories()) AddFiles(folder, package, files, items);
}
} // namespace

int eden_measure_one_file(const char* const* paths, size_t count, uint64_t title_id, const char* keys_dir,
                          eden_one_file_step step, void* user, struct eden_one_file* size) {
    if (!paths || !title_id || !keys_dir || !step || !size) return 0;
    *size = {};
    const uint64_t game = FileSys::GetBaseTitleID(title_id);
    struct Part {
        FileSys::TitleType type;
        uint64_t title_id;
        uint32_t version;
        FileSys::VirtualFile file;
    };
    try {
        FileSys::RealVfsFilesystem vfs;
        std::vector<Part> parts;
        for (size_t i = 0; i < count; ++i) {
            if (step(user, 0, 0)) return -1;
            const std::lock_guard opening(Opening());
            Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys_dir);
            const auto file = vfs.OpenFile(paths[i], FileSys::OpenMode::Read);
            const auto kind = PackageKind(file);
            if (!file || (kind != Eden::Package::Kind::nsp && kind != Eden::Package::Kind::xci)) continue;
            std::vector<Part> held;
            bool locked = false, counts = false;
            FileSys::ManualContentProvider provider;
            FileSys::ManualContentProvider::ScanObserver observer;
            observer.locked = [&](const FileSys::LockedContent& item) {
                locked = locked || (item.update && FileSys::GetBaseTitleID(item.title_id) == game);
            };
            observer.entry = [&](FileSys::TitleType type, FileSys::ContentRecordType record, uint64_t id, uint32_t version,
                                 const std::string&, const FileSys::VirtualFile& entry) {
                if (FileSys::GetBaseTitleID(id) != game || !entry) return;
                const bool program = type == FileSys::TitleType::Application || type == FileSys::TitleType::Update;
                if (program ? record != FileSys::ContentRecordType::Program
                            : type != FileSys::TitleType::AOC || record != FileSys::ContentRecordType::Data)
                    return;
                counts = counts || program;
                held.push_back({type, id, version, entry});
            };
            (void)provider.AddEntriesFromContainer(file, false, std::nullopt, &observer);
            if (locked) {
                std::fprintf(stderr, "[Tengu] one file: an update cannot be opened without its ticket\n");
                return 0;
            }
            if (!counts) continue; // add-ons alone stay files of their own
            size->now += file->GetSize();
            parts.insert(parts.end(), std::make_move_iterator(held.begin()), std::make_move_iterator(held.end()));
        }
        // The base first, then the updates from the oldest, then the add-ons that lie with them; each once.
        const auto rank = [](const Part& part) {
            return std::make_tuple(part.type == FileSys::TitleType::Application ? 0 : part.type == FileSys::TitleType::Update ? 1 : 2,
                                   part.version, part.title_id);
        };
        std::stable_sort(parts.begin(), parts.end(), [&](const Part& a, const Part& b) { return rank(a) < rank(b); });
        parts.erase(std::unique(parts.begin(), parts.end(), [&](const Part& a, const Part& b) { return rank(a) == rank(b); }),
                    parts.end());
        std::vector<std::shared_ptr<FileSys::NCA>> open;
        std::map<uint64_t, std::shared_ptr<FileSys::NCA>> bases;
        std::vector<FileSys::VirtualFile> files;
        std::vector<Eden::OneFile::Item> items;
        std::set<uint32_t> versions;
        for (unsigned i = 0; i < parts.size(); ++i) {
            const Part& part = parts[i];
            if (step(user, 0, 0)) return -1;
            const std::lock_guard opening(Opening());
            const bool update = part.type == FileSys::TitleType::Update;
            const auto base = update ? bases.find(part.title_id - 0x800) : bases.end();
            if (update && base == bases.end()) {
                std::fprintf(stderr, "[Tengu] one file: an update without its base game\n");
                return 0;
            }
            auto nca = std::make_shared<FileSys::NCA>(part.file, update ? base->second.get() : nullptr);
            if (nca->GetStatus() != Loader::ResultStatus::Success) {
                std::fprintf(stderr, "[Tengu] one file: part %u cannot be read (%d)\n", i, static_cast<int>(nca->GetStatus()));
                return 0;
            }
            if (update) versions.insert(part.version);
            if (part.type == FileSys::TitleType::Application) bases[part.title_id] = nca;
            if (part.type != FileSys::TitleType::AOC) AddFiles(nca->GetExeFS(), i, files, items);
            if (const auto romfs = nca->GetRomFS()) AddFiles(FileSys::ExtractRomFS(romfs), i, files, items);
            open.push_back(std::move(nca));
        }
        if (bases.empty() || versions.empty()) {
            std::fprintf(stderr, "[Tengu] one file: no %s found\n", bases.empty() ? "base game" : "update");
            return 0;
        }
        bool stopped = false;
        Eden::OneFile::Watcher watch;
        uint64_t read_now = 0, read_all = 0;
        watch.stop = [&] { return stopped = stopped || step(user, read_now, read_all) != 0; };
        watch.progress = [&](uint64_t done, uint64_t total) {
            read_now = done;
            read_all = total;
        };
        const Eden::OneFile::Size found = Eden::OneFile::Measure(
            items, [&](std::size_t i, unsigned char* to, std::size_t bytes, uint64_t offset) {
                return files[i]->Read(to, bytes, static_cast<std::size_t>(offset)) == bytes;
            }, watch);
        if (stopped) return -1;
        if (!found.whole) {
            std::fprintf(stderr, "[Tengu] one file: a file of the game cannot be read\n");
            return 0;
        }
        for (unsigned i = 0; i < found.packages.size(); ++i)
            std::fprintf(stderr, "[Tengu] one file: %s %u: %llu files, %llu bytes, %llu of them new\n",
                         parts[i].type == FileSys::TitleType::Application ? "game" :
                         parts[i].type == FileSys::TitleType::Update ? "update" : "DLC",
                         parts[i].version, static_cast<unsigned long long>(found.packages[i].files),
                         static_cast<unsigned long long>(found.packages[i].bytes),
                         static_cast<unsigned long long>(found.packages[i].added));
        size->shared = found.shared;
        size->packed = found.packed;
        size->updates = static_cast<unsigned>(versions.size());
        std::fprintf(stderr, "[Tengu] one file: %llu bytes now, %llu with equal files once, about %llu compressed too, %u updates, %llu read\n",
                     static_cast<unsigned long long>(size->now), static_cast<unsigned long long>(size->shared),
                     static_cast<unsigned long long>(size->packed), size->updates, static_cast<unsigned long long>(found.read));
        return 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] one file: %s\n", error.what());
        return 0;
    }
}

int eden_game_language(const char* rom_path, const char* keys_dir, uint64_t title_id, int chosen) {
    const auto& codes = Service::Set::available_language_codes;
    if (chosen < 0 || chosen >= static_cast<int>(codes.size())) return chosen;
    uint32_t supported = 0;
    const auto& scanned = ScannedAddOns();
    if (const auto found = scanned.find(FileSys::GetBaseTitleID(title_id));
        title_id && found != scanned.end() && !found->second.update.empty())
        supported = found->second.languages;
    if (!supported) supported = eden_game_supported_languages(rom_path, keys_dir);
    namespace NS = Service::NS;
    const auto application = NS::ConvertToApplicationLanguage(codes[static_cast<std::size_t>(chosen)]);
    const auto* priorities = application ? NS::GetApplicationLanguagePriorityList(*application) : nullptr;
    if (!supported || !priorities) return chosen;
    for (const auto language : *priorities) {
        if ((supported & NS::GetSupportedLanguageFlag(language)) == 0) continue;
        const auto match = NS::ConvertToLanguageCode(language);
        for (std::size_t i = 0; match && i < codes.size(); ++i)
            if (codes[i] == *match) return static_cast<int>(i);
    }
    return chosen;
}

int eden_game_addons(uint64_t title_id, char* update_version, size_t capacity, unsigned* dlc_count) {
    if (update_version && capacity) update_version[0] = '\0';
    if (dlc_count) *dlc_count = 0;
    const auto& scanned = ScannedAddOns();
    const auto found = scanned.find(FileSys::GetBaseTitleID(title_id));
    if (!title_id || found == scanned.end()) return 0;
    if (update_version && capacity) std::snprintf(update_version, capacity, "%s", found->second.update.c_str());
    if (dlc_count) *dlc_count = found->second.dlc;
    return !found->second.update.empty() || found->second.dlc != 0;
}

namespace {
// The save folder name of the profile games use (profiles.h), as Eden's save paths spell it.
// Without a profile file (no game has run yet) the one existing user save folder is used.
std::string EdenUserFolder(const std::filesystem::path& saves, std::string& error) {
    // The chosen profile's (profiles.h): a save goes in and comes out for whoever is playing.
    if (const auto profiles = Eden::Profiles::Read(); !profiles.empty())
        return profiles[static_cast<std::size_t>(Eden::Profiles::CurrentIndex())].Key();
    std::error_code list_error;
    std::vector<std::string> users;
    for (const auto& entry : Eden::RyujinxSaves::ListFolder(saves, list_error)) {
        const std::string name = entry.path().filename().string();
        if (name.size() == 32 && name != std::string(32, '0')) users.push_back(name);
    }
    if (users.size() == 1) return users.front();
    error = "start any game once first, so " EDEN_APP_NAME " creates its user";
    return {};
}
} // namespace

namespace {
struct SaveSource {
    int kind = EDEN_SAVE_NONE;
    std::vector<Eden::RyujinxSaves::Save> saves;
};
// A save folder copied by hand comes before a Ryujinx data folder: it names the game itself.
SaveSource FindSaveSource(uint64_t title_id) {
    std::string error;
    SaveSource source;
    source.saves = Eden::RyujinxSaves::FindFolderSaves(Eden::AssetsPath("save-import"), title_id, error);
    if (!source.saves.empty()) {
        source.kind = EDEN_SAVE_FOLDER;
        return source;
    }
    source.saves = Eden::RyujinxSaves::FindSaves(Eden::AssetsPath("ryujinx"), title_id, error);
    if (!source.saves.empty()) source.kind = EDEN_SAVE_RYUJINX;
    return source;
}
std::string TitleName(uint64_t title_id) {
    char title[17];
    std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(title_id));
    return title;
}
std::string TimeStamp() {
    char stamp[32] = "now";
    const std::time_t now = std::time(nullptr);
    if (const std::tm* local = std::localtime(&now)) std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", local);
    return stamp;
}
void PutPath(char* path, size_t capacity, const std::string& value) {
    if (path && capacity) std::snprintf(path, capacity, "%s", value.c_str());
}
} // namespace

int eden_save_import_source(uint64_t title_id) {
    return title_id ? FindSaveSource(title_id).kind : EDEN_SAVE_NONE;
}

int eden_save_import(uint64_t title_id, char* path, size_t capacity) {
    namespace fs = std::filesystem;
    PutPath(path, capacity, "");
    const SaveSource source = title_id ? FindSaveSource(title_id) : SaveSource{};
    if (source.saves.empty()) return EDEN_SAVE_NOTHING;
    std::string error;
    const fs::path root = fs::path{Eden::UserDir()} / "nand" / "user" / "save" / "0000000000000000";
    const std::string user = EdenUserFolder(root, error);
    if (user.empty()) {
        Eden::Report("save import", error.c_str());
        return EDEN_SAVE_NO_USER;
    }
    const std::string title = TitleName(title_id);
    const fs::path backups = fs::path{Eden::DataDir()} / "backup" / "save-import";
    bool replaced = false;
    if (!Eden::RyujinxSaves::Import(source.saves, root / user / title, root / std::string(32, '0') / title, backups,
                                    title + "-" + TimeStamp(), error, &replaced)) {
        Eden::Report("save import", error.c_str());
        return EDEN_SAVE_FAILED;
    }
    if (replaced) PutPath(path, capacity, backups.string());
    Eden::Report("save import", (title + (source.kind == EDEN_SAVE_FOLDER ? " from save-import" : " from ryujinx")).c_str());
    return EDEN_SAVE_DONE;
}

int eden_save_export(uint64_t title_id, char* path, size_t capacity) {
    namespace fs = std::filesystem;
    PutPath(path, capacity, "");
    if (!title_id) return EDEN_SAVE_NOTHING;
    std::string error;
    const fs::path root = fs::path{Eden::UserDir()} / "nand" / "user" / "save" / "0000000000000000";
    const std::string user = EdenUserFolder(root, error);
    if (user.empty()) return EDEN_SAVE_NOTHING;
    const std::string title = TitleName(title_id);
    const fs::path target = fs::path{Eden::AssetsPath("save-export")} / (title + "-" + TimeStamp());
    if (!Eden::RyujinxSaves::Export(root / user / title, root / std::string(32, '0') / title, target, error)) {
        Eden::Report("save export", error.c_str());
        return error == "no save yet" ? EDEN_SAVE_NOTHING : EDEN_SAVE_FAILED;
    }
    PutPath(path, capacity, target.string());
    Eden::Report("save export", target.string().c_str());
    return EDEN_SAVE_DONE;
}

const char* eden_startup_error() {
    static const std::string error = []() -> std::string {
        try {
            const std::string keys = Eden::AssetsPath("keys");
            const std::string firmware = Eden::AssetsPath("firmware");
            Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys);
            FileSys::RealVfsFilesystem vfs;
            const auto prod = vfs.OpenFile(std::string{keys} + "/prod.keys", FileSys::OpenMode::Read);
            if (!prod || !prod->GetSize())
                return "Missing or empty keys/prod.keys in " + Eden::AssetsDir() + ".";
            auto& manager = Core::Crypto::KeyManager::Instance();
            if (!manager.HasKey(Core::Crypto::S256KeyType::Header))
                return "prod.keys lacks a key that every game needs. Dump your keys again.";
            std::error_code ec;
#if defined(__PROSPERO__)
            const auto entries = Eden::ReadNativeDirectory(firmware, ec);
#else
            std::vector<std::filesystem::directory_entry> entries;
            for (std::filesystem::directory_iterator it{firmware, ec}, end; !ec && it != end; it.increment(ec))
                entries.push_back(*it);
#endif
            if (ec) return "Cannot read firmware/ in " + Eden::AssetsDir() + ". Install extracted firmware NCAs.";
            unsigned count = 0;
            bool version = false;
            for (const auto& entry : entries) {
                if (entry.path().extension() != ".nca") continue;
                ++count;
                const auto file = vfs.OpenFile(entry.path().string(), FileSys::OpenMode::Read);
                if (!file) return "A firmware file cannot be read. Dump your firmware again and copy it over.";
                FileSys::NCA nca(file);
                if (nca.GetStatus() != Loader::ResultStatus::Success)
                    return "Firmware NCA validation failed (code " +
                        std::to_string(static_cast<unsigned>(nca.GetStatus())) +
                        "). Check that firmware and prod.keys are compatible.";
                if (nca.GetTitleId() == 0x0100000000000809ULL && nca.GetRomFS()) {
                    const auto romfs = FileSys::ExtractRomFS(nca.GetRomFS());
                    const auto file = romfs ? romfs->GetFile("file") : FileSys::VirtualFile{};
                    version |= file && file->GetSize() >= 0x100 && file->ReadBytes(0x100).size() == 0x100;
                }
            }
            if (!count) return "No firmware NCAs found in " + Eden::AssetsPath("firmware") + ".";
            if (!version) return "The firmware is incomplete: its version cannot be read. Copy the whole firmware dump.";
            return {};
        } catch (...) {
            return "Your keys or firmware could not be read. Check that both were copied whole.";
        }
    }();
    return error.c_str();
}
