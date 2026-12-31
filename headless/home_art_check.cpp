// The home screen's pictures (home_art.h, bc7.h) on the PC: the DDS header as the package's
// pic0.dds has it, the encoder against the painting, and the console's copies in a folder of the
// PC's. Run from anywhere: home_art_check <repository> [work folder]
// (needs stb_image: -I Eglantine/externals/stb).
// The way through the helper (home_art_helper.h, page_helper/page_helper.c) is checked as well by
// tools/check-page-helper.sh: home_art_check <repository> <work folder> <helper>, both built with
// PAGE_ART_STAGING, PAGE_ART_USER and PAGE_ART_TILES in that work folder.
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG 1
#include <stb_image.h>

#include "eglantineps5/pe/audio/console_sounds.hpp"
#include "home_art.h"

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace Eden;

namespace {

bool Jpeg(const std::string& path, HomeArt::Picture* out) {
    int channels = 0;
    std::uint8_t* pixels = stbi_load(path.c_str(), &out->width, &out->height, &channels, 4);
    if (!pixels) return false;
    out->rgba.assign(pixels, pixels + static_cast<std::size_t>(out->width) * out->height * 4);
    stbi_image_free(pixels);
    return true;
}

// Mode 6 blocks back to RGBA, to measure what the encoder lost.
std::vector<std::uint8_t> Decoded(const std::vector<std::uint8_t>& dds, std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(width) * height * 4);
    const std::uint8_t* block = dds.data() + Bc7::kHeaderSize;
    for (std::uint32_t y = 0; y < height; y += 4)
        for (std::uint32_t x = 0; x < width; x += 4, block += 16) {
            int at = 0;
            const auto get = [&](int bits) {
                int value = 0;
                for (int b = 0; b < bits; ++b, ++at) value |= ((block[at / 8] >> (at % 8)) & 1) << b;
                return value;
            };
            assert(get(7) == 1 << 6);
            int v[2][4];
            for (int c = 0; c < 4; ++c) {
                v[0][c] = get(7);
                v[1][c] = get(7);
            }
            const int p0 = get(1), p1 = get(1);
            for (int c = 0; c < 4; ++c) {
                v[0][c] = v[0][c] * 2 + p0;
                v[1][c] = v[1][c] * 2 + p1;
            }
            for (int n = 0; n < 16; ++n) {
                const int w = Bc7::kWeights[get(n == 0 ? 3 : 4)];
                std::uint8_t* to = out.data() + (static_cast<std::size_t>(y + n / 4) * width + x + n % 4) * 4;
                for (int c = 0; c < 4; ++c) to[c] = static_cast<std::uint8_t>(((64 - w) * v[0][c] + w * v[1][c] + 32) >> 6);
            }
        }
    return out;
}

void Put(const std::string& path, const std::string& data) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    assert(file && std::fwrite(data.data(), 1, data.size(), file) == data.size());
    std::fclose(file);
}

std::string Text(const std::string& path) {
    std::vector<std::uint8_t> bytes;
    return HomeArt::Read(path, &bytes) ? std::string(bytes.begin(), bytes.end()) : std::string{};
}

bool ReadExactly(int fd, std::string* to, std::size_t size) {
    while (to->size() < size) {
        char buffer[4096];
        const ssize_t got = read(fd, buffer, std::min(sizeof(buffer), size - to->size()));
        if (got <= 0) return false;
        to->append(buffer, static_cast<std::size_t>(got));
    }
    return true;
}

// The console's loader, as page_helper_check.cpp has it: one ELF up to the end of its section
// table, then the program gets the connection as its standard input, output and errors.
void Loader(int listener, const std::string program, std::atomic<int>* started) {
    for (;;) {
        const int fd = accept(listener, nullptr, nullptr);
        if (fd < 0) return;
        std::string elf;
        std::uint64_t sections = 0;
        std::uint16_t count = 0;
        if (ReadExactly(fd, &elf, 64)) {
            std::memcpy(&sections, elf.data() + 40, 8);
            std::memcpy(&count, elf.data() + 60, 2);
            if (ReadExactly(fd, &elf, sections + count * 64u)) {
                const pid_t child = fork();
                if (child == 0) {
                    for (int to = 0; to < 3; ++to) dup2(fd, to);
                    for (int other = 3; other < 256; ++other) close(other);
                    execl(program.c_str(), program.c_str(), nullptr);
                    _exit(127);
                }
                ++*started;
                int status = 0;
                assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
            }
        }
        close(fd);
    }
}

// The app does not see /user: the helper copies what the app staged.
void ThroughHelper(const std::string& repository, const std::string& work, const std::string& program) {
    const std::string app = work + "/app", user = PAGE_ART_USER, staging = PAGE_ART_STAGING;
    const std::string meta = user + "/appmeta/PPSA73648", beside = user + "/app/PPSA73648", sys = beside + "/sce_sys";
    assert(staging.starts_with(work + "/") && user.starts_with(work + "/"));
    for (const std::string& folder : {app, app + "/sce_sys", app + "/ui", app + "/ui/art", app + "/ui/art/bg", user,
                                      user + "/appmeta", user + "/app"})
        assert(mkdir(folder.c_str(), 0777) == 0);
    for (const char* name : {"icon0.png", "pic0.dds", "pic1.dds", "snd0.at9"}) Put(app + "/sce_sys/" + name, std::string("package ") + name);
    Put(app + "/eboot.bin", "the program");
    for (const char* name : {"low-tide-island.jpg", "low-tide-island-icon.png"})
        Put(app + "/ui/art/bg/" + name, Text(repository + "/headless/eglantineps5/ui/art/bg/" + name));

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(at);
    assert(bind(listener, reinterpret_cast<sockaddr*>(&at), size) == 0 && listen(listener, 4) == 0);
    assert(getsockname(listener, reinterpret_cast<sockaddr*>(&at), &size) == 0);
    const int port = ntohs(at.sin_port);
    std::atomic<int> started{0};
    std::thread loader(Loader, listener, program, &started);

    bool closing = false;
    int asked = 0, to_port = port;
    HomeArt::Helper helper;
    helper.stopping = [&] { return closing; };
    helper.ask = [&](const std::string& folder) {
        ++asked;
        return HomeArt::AskHelper(program, to_port, folder, helper.stopping);
    };
    // The app's view of /user: nothing there.
    const HomeArt::Paths paths{app, work + "/not-seen", "PPSA73648", work + "/stamp", staging};
    std::vector<std::string> lines;
    const HomeArt::Log log = [&](const std::string& line) {
        std::printf("  %s\n", line.c_str());
        lines.push_back(line);
    };
    const auto sync = [&](const char* picture, const char* look = "") {
        lines.clear();
        return HomeArt::Sync(paths, picture, look, Jpeg, log, [] {}, helper);
    };
    const auto said = [&](const std::string& part) {
        for (const std::string& line : lines)
            if (line.find(part) != std::string::npos) return true;
        return false;
    };
    const auto staged = [&] {
        for (const char* name : {"icon0.png", "pic0.dds", "pic1.dds", "snd0.at9"})
            if (!HomeArt::Mark(staging + "/" + name).empty()) return true;
        return false;
    };

    // None of the title's folders: nothing is made there, and nothing remembered.
    assert(!sync(HomeArt::kDefaultPicture) && said("found no folder") && started == 1);
    assert(!HomeArt::IsFolder(meta) && !HomeArt::IsFolder(beside) && HomeArt::Mark(paths.stamp).empty() && !staged());

    for (const std::string& folder : {meta, beside, sys}) assert(mkdir(folder.c_str(), 0777) == 0);
    Put(meta + "/param.json", "registered");
    Put(sys + "/param.json", "registered");
    assert(sync(HomeArt::kDefaultPicture) && started == 2 && said("done: "));
    for (const std::string& folder : {meta, sys})
        for (const char* name : {"icon0.png", "pic0.dds", "pic1.dds", "snd0.at9"}) {
            assert(Text(folder + "/" + name) == std::string("package ") + name);
            assert(HomeArt::Mark(folder + "/" + name + ".new").empty());
        }
    assert(Text(meta + "/param.json") == "registered" && Text(sys + "/param.json") == "registered");
    assert(HomeArt::Mark(beside + "/icon0.png").empty() && !staged());
    // The stamp has each copy's size and time.
    assert(Text(paths.stamp).find("\nhelper\n") != std::string::npos);
    assert(Text(paths.stamp).find(meta + "/pic0.dds " + HomeArt::Mark(meta + "/pic0.dds") + "\n") != std::string::npos);
    // Nothing changed: no helper is started.
    assert(sync(HomeArt::kDefaultPicture) && said("nothing to do") && started == 2 && asked == 2);
    // The app was updated.
    Put(app + "/eboot.bin", "a newer program");
    assert(sync(HomeArt::kDefaultPicture) && started == 3);
    // Another picture; the icon beside sce_sys is there now, and a link is replaced, not followed.
    Put(beside + "/icon0.png", "old");
    Put(work + "/elsewhere", "untouched");
    assert(unlink((meta + "/pic1.dds").c_str()) == 0 && symlink((work + "/elsewhere").c_str(), (meta + "/pic1.dds").c_str()) == 0);
    assert(symlink((work + "/elsewhere").c_str(), (meta + "/pic0.dds.new").c_str()) == 0);
    assert(sync("low-tide-island") && started == 4);
    assert(Text(work + "/elsewhere") == "untouched");
    assert(Text(beside + "/icon0.png") == Text(app + "/ui/art/bg/low-tide-island-icon.png"));
    for (const std::string& path : {meta + "/pic0.dds", meta + "/pic1.dds", sys + "/pic1.dds"})
        assert(Text(path).size() == Bc7::kHeaderSize + 3840u * 2160u);
    assert(sync("low-tide-island") && started == 4);
    // A copy that cannot be made: told, and not remembered.
    assert(chmod(meta.c_str(), 0555) == 0);
    if (geteuid() != 0) assert(!sync(HomeArt::kDefaultPicture) && said("could not write") == false && said("not written by the helper") &&
                               HomeArt::Mark(paths.stamp).empty());
    assert(chmod(meta.c_str(), 0777) == 0);

    // ---- what the helper refuses ----
    const auto nothing = [] { return false; };
    Put(staging + "/pic0.dds", "staged");
    Put(staging + "/param.json", "not one of the four");
    const std::string before = Text(meta + "/pic0.dds");
    for (const std::string& folder : {work + "/app/sce_sys", staging + "/", staging + "/../app/sce_sys", std::string{}}) {
        const auto answer = HomeArt::AskHelper(program, port, folder, nothing);
        assert(answer.status == HomeArt::Answer::Status::failed && answer.copies.empty());
    }
    assert(Text(meta + "/pic0.dds") == before);
    // A link among the staged files is not followed.
    assert(symlink((work + "/elsewhere").c_str(), (staging + "/icon0.png").c_str()) == 0);
    auto answer = HomeArt::AskHelper(program, port, staging, nothing);
    assert(answer.status == HomeArt::Answer::Status::done && answer.copies.size() == 5);
    for (const auto& copy : answer.copies) assert((copy.error != 0) == copy.path.ends_with("icon0.png"));
    assert(Text(meta + "/icon0.png") != "untouched" && Text(meta + "/pic0.dds") == "staged");
    assert(Text(meta + "/param.json") == "registered");
    // Nor a staging folder that is one.
    assert(std::rename(staging.c_str(), (staging + "-real").c_str()) == 0);
    assert(symlink((staging + "-real").c_str(), staging.c_str()) == 0);
    answer = HomeArt::AskHelper(program, port, staging, nothing);
    assert(answer.status == HomeArt::Answer::Status::failed && answer.copies.empty());
    assert(unlink(staging.c_str()) == 0);

    // ---- a game's tile ----
    const std::string tiles = PAGE_ART_TILES, tile = tiles + "/PPSA96123 - A Game";
    assert(tiles.starts_with(work + "/"));
    for (const std::string& folder : {tiles, tile, tile + "/sce_sys", tile + "/deeper", tiles + "/PPSA73648 - Other", user + "/appmeta/PPSA96123",
                                      user + "/app/PPSA96123", user + "/app/PPSA96123/sce_sys", user + "/appmeta/PPSA96124"})
        assert(mkdir(folder.c_str(), 0777) == 0);
    for (const char* name : {"icon0.png", "pic0.dds", "pic1.dds", "param.json"}) Put(tile + "/sce_sys/" + name, std::string("tile ") + name);
    const std::string apps = Text(meta + "/pic0.dds");
    // A folder without a tile's mark, the app's own, and anything that is not right in the tiles' folder: refused.
    for (const std::string& folder : {tile, tiles + "/PPSA73648 - Other", tiles + "/../tiles/PPSA96123 - A Game", tile + "/deeper", tiles,
                                      tiles + "/PPSA98000 - A", user + "/app/PPSA96123"})
        assert(HomeArt::AskHelper(program, port, folder, nothing).status == HomeArt::Answer::Status::failed);
    Put(tile + "/forward.txt", "rom=/a");
    answer = HomeArt::AskHelper(program, port, tile, nothing);
    assert(answer.status == HomeArt::Answer::Status::done && answer.copies.size() == 4);
    for (const std::string& folder : {user + "/appmeta/PPSA96123", user + "/app/PPSA96123/sce_sys"}) {
        assert(Text(folder + "/icon0.png") == "tile icon0.png" && Text(folder + "/pic0.dds") == "tile pic0.dds");
        assert(HomeArt::Mark(folder + "/pic1.dds").empty() && HomeArt::Mark(folder + "/param.json").empty());
    }
    // Nobody else's copies, the app's among them, and none for a tile the console has not registered.
    assert(Text(meta + "/pic0.dds") == apps && HomeArt::Mark(user + "/appmeta/PPSA96124/pic0.dds").empty());
    assert(std::rename(tile.c_str(), (tiles + "/PPSA96125").c_str()) == 0);
    answer = HomeArt::AskHelper(program, port, tiles + "/PPSA96125", nothing);
    assert(answer.status == HomeArt::Answer::Status::done && answer.copies.empty() && !HomeArt::IsFolder(user + "/appmeta/PPSA96125"));

    // ---- the console's interface sounds: read, and only the end of a long file ----
    {
        const std::string file = PAGE_SOUNDS_FILE;
        std::string data;
        assert(HomeArt::ReadSounds(program, port, data, nothing).status == HomeArt::Answer::Status::failed && data.empty()); // (not there)
        const auto record = [](const std::string& name, int channels, const std::string& blocks) {
            std::string head(48, '\0');
            head.replace(0, 4, "VAGp");
            const auto big = [&](std::size_t at, std::uint32_t value) { for (int i = 0; i < 4; ++i) head[at + i] = static_cast<char>(value >> (24 - 8 * i)); };
            big(4, 0x20001), big(12, static_cast<std::uint32_t>(blocks.size())), big(16, 48000);
            head[30] = static_cast<char>(channels);
            head.replace(32, name.size(), name);
            return head + blocks;
        };
        // One block a channel (shift 0, no weights: a code is worth 4096), then the end's.
        std::string left(16, '\x11'), right(16, '\x22'), last(16, '\x77');
        left[0] = left[1] = right[0] = right[1] = last[0] = 0, last[1] = 7;
        const std::string sound = record("psfx_focus_move", 2, left + right + last + last), one = record("psfx_cannot_move", 1, right + last);
        std::string whole(PAGE_SOUNDS_MAX, 'x');
        whole += record("psfx_focus_move_", 1, left + last) + sound + one + "tail";
        Put(file, whole);
        assert(HomeArt::ReadSounds(program, port, data, nothing).status == HomeArt::Answer::Status::done);
        assert(data == whole.substr(whole.size() - PAGE_SOUNDS_MAX));
        const std::vector<float> move = pe::audio::console_sound(data, "psfx_focus_move"), end = pe::audio::console_sound(data, "psfx_cannot_move");
        assert(move.size() == 56 && move[0] == 0.125f && move[1] == 0.25f && move[55] == 0.25f && end.size() == 56 && end[0] == 0.25f && end[1] == 0.25f);
        assert(pe::audio::console_sound(data, "psfx_none").empty() && pe::audio::console_sound({}, "psfx_focus_move").empty());
        // Cut off anywhere: nothing, or what is whole.
        for (std::size_t size = 0; size < sound.size(); ++size) assert(pe::audio::console_sound(std::string_view{sound}.substr(0, size), "psfx_focus_move").empty());
    }

    // The launcher closing: nothing is started.
    closing = true;
    int count = started;
    assert(!sync(HomeArt::kDefaultPicture) && said("stopped") && started == count);
    closing = false;

    // No loader: one line, and not tried again this start.
    assert(shutdown(listener, SHUT_RDWR) == 0);
    loader.join();
    close(listener);
    asked = 0;
    assert(!sync(HomeArt::kDefaultPicture) && said("no ELF loader") && helper.unreachable && asked == 1 && !staged());
    assert(!sync(HomeArt::kDefaultPicture) && said("earlier") && asked == 1);
}

} // namespace

int main(int argc, char** argv) {
    assert(argc >= 2);
    const std::string repository = argv[1];
    char made[] = "/tmp/home-art-XXXXXX";
    const std::string work = argc > 2 ? argv[2] : mkdtemp(made);

    // ---- the header, byte for byte ----
    std::vector<std::uint8_t> existing;
    assert(HomeArt::Read(repository + "/sce_sys/pic0.dds", &existing));
    std::uint8_t header[Bc7::kHeaderSize];
    Bc7::Header(HomeArt::kPictureWidth, HomeArt::kPictureHeight, header);
    assert(std::memcmp(header, existing.data(), sizeof(header)) == 0);

    // ---- the encoder against the painting ----
    const std::string bg = repository + "/headless/eglantineps5/ui/art/bg/";
    HomeArt::Picture painting;
    assert(Jpeg(bg + "low-tide-island.jpg", &painting));
    const std::vector<std::uint8_t> scaled = HomeArt::Scaled(painting, 0.0f);
    const auto dds = Bc7::Dds(scaled.data(), HomeArt::kPictureWidth, HomeArt::kPictureHeight, [] {});
    assert(dds.size() == existing.size());
    const auto back = Decoded(dds, HomeArt::kPictureWidth, HomeArt::kPictureHeight);
    double error = 0;
    for (std::size_t i = 0; i < back.size(); ++i) {
        if (i % 4 == 3) {
            assert(back[i] == 255);
            continue;
        }
        const double off = static_cast<double>(back[i]) - scaled[i];
        error += off * off;
    }
    const double psnr = 10.0 * std::log10(255.0 * 255.0 / (error / (back.size() / 4 * 3)));
    std::printf("BC7 PSNR %.1f dB\n", psnr);
    assert(psnr > 34.0);

    if (argc > 3) {
        ThroughHelper(repository, work, argv[3]);
        std::puts("home art: the helper's checks passed");
        return 0;
    }

    // ---- the console's copies ----
    const std::string app = work + "/app", user = work + "/user";
    for (const std::string& folder : {app, app + "/sce_sys", app + "/ui", app + "/ui/art", app + "/ui/art/bg", user,
                                      user + "/appmeta", user + "/appmeta/PPSA73648", user + "/app",
                                      user + "/app/PPSA73648"})
        assert(mkdir(folder.c_str(), 0777) == 0);
    for (const char* name : {"icon0.png", "pic0.dds", "pic1.dds", "snd0.at9"}) Put(app + "/sce_sys/" + name, std::string("package ") + name);
    Put(app + "/sce_sys/param.json", "{}");
    std::vector<std::uint8_t> bytes;
    for (const char* name : {"low-tide-island.jpg", "low-tide-island-icon.png"}) {
        assert(HomeArt::Read(bg + name, &bytes));
        Put(app + "/ui/art/bg/" + name, std::string(bytes.begin(), bytes.end()));
    }
    const HomeArt::Paths paths{app, user, "PPSA73648", work + "/stamp"};
    int writes = 0;
    const HomeArt::Log log = [&](const std::string& line) {
        std::printf("  %s\n", line.c_str());
        writes += line.rfind("written: " + user, 0) == 0;
    };
    HomeArt::Helper none;
    const auto sync = [&](const char* picture, const char* look = "") { return HomeArt::Sync(paths, picture, look, Jpeg, log, [] {}, none); };
    const std::string meta = user + "/appmeta/PPSA73648/";

    // Only appmeta is there with a folder for it: the package's files, and nothing else.
    assert(sync(HomeArt::kDefaultPicture) && writes == 4);
    assert(HomeArt::Read(meta + "pic0.dds", &bytes) && std::string(bytes.begin(), bytes.end()) == "package pic0.dds");
    assert(HomeArt::Mark(meta + "param.json").empty());
    assert(!HomeArt::IsFolder(user + "/app/PPSA73648/sce_sys") && HomeArt::Mark(user + "/app/PPSA73648/icon0.png").empty());
    // Nothing changed: nothing is written.
    writes = 0;
    assert(sync(HomeArt::kDefaultPicture) && writes == 0);
    // Someone else put a file there: it is put right.
    Put(meta + "pic0.dds", "an old picture");
    assert(sync(HomeArt::kDefaultPicture) && writes == 4);
    // Another picture, and a second folder that has appeared since.
    assert(mkdir((user + "/app/PPSA73648/sce_sys").c_str(), 0777) == 0);
    Put(user + "/app/PPSA73648/icon0.png", "old");
    writes = 0;
    assert(sync("low-tide-island") && writes == 9);
    for (const std::string& path : {meta + "pic0.dds", meta + "pic1.dds", user + "/app/PPSA73648/sce_sys/pic1.dds"})
        assert(HomeArt::Read(path, &bytes) && bytes.size() == existing.size() &&
               std::memcmp(bytes.data(), existing.data(), Bc7::kHeaderSize) == 0);
    writes = 0;
    assert(sync("low-tide-island") && writes == 0);
    // The look changes nothing while the app has no squares of its logo.
    assert(sync("low-tide-island", "ink") && writes == 0);
    // With them the square follows the look, whatever the background; a look without one has the classic one. The big
    // pictures stay the background's.
    HomeArt::Read(meta + "pic0.dds", &bytes);
    const std::vector<std::uint8_t> shown = bytes;
    assert(mkdir((app + "/ui/art/logo").c_str(), 0777) == 0);
    for (const char* look : {"classic", "ink"}) Put(app + "/" EDEN_APP_LOGO_SQUARE + look + ".png", std::string("square ") + look);
    assert(sync("low-tide-island", "ink") && writes == 9 && Text(meta + "icon0.png") == "square ink");
    assert(HomeArt::Read(meta + "pic0.dds", &bytes) && bytes == shown);
    writes = 0;
    assert(sync("low-tide-island", "ink") && writes == 0);
    assert(sync("low-tide-island") && writes == 9 && Text(meta + "icon0.png") == "square classic");
    assert(sync("low-tide-island", "no-such-look") && Text(user + "/app/PPSA73648/icon0.png") == "square classic");
    assert(sync("low-tide-island", "../../x") && Text(meta + "icon0.png") == "square classic");
    assert(sync(HomeArt::kDefaultPicture, "ink") && Text(meta + "icon0.png") == "square ink" && Text(meta + "pic0.dds") == "package pic0.dds");
    // (An app without squares of its logo: the package's icon.)
    assert(std::rename((app + "/ui/art/logo").c_str(), (work + "/logo-away").c_str()) == 0);
    assert(sync(HomeArt::kDefaultPicture) && Text(meta + "icon0.png") == "package icon0.png" && Text(meta + "pic1.dds") == "package pic1.dds");
    assert(std::rename((work + "/logo-away").c_str(), (app + "/ui/art/logo").c_str()) == 0);
    assert(sync(HomeArt::kDefaultPicture, "ink"));
    writes = 0;
    // A picture the app has not: the copies stay.
    assert(!sync("no-such") && writes == 0);
    // A write that is refused is told and survived.
    assert(::chmod((user + "/appmeta/PPSA73648").c_str(), 0555) == 0);
    if (geteuid() != 0) assert(!sync(HomeArt::kDefaultPicture) && writes == 5);
    assert(::chmod((user + "/appmeta/PPSA73648").c_str(), 0777) == 0);
    if (argc <= 2) (void)std::system(("rm -rf '" + work + "'").c_str());
    std::puts("home art: all checks passed");
    return 0;
}
