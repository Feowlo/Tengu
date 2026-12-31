// The PS5 home screen's pictures follow Settings > Appearance: the big ones the App background, one for
// the console, as somebody chose it last; the square one the Look when the app has squares of its logo.
//
// The console shows copies of its own of an app's sce_sys (/user/appmeta/<title> and
// /user/app/<title>), made when the app was first registered; installing over FTP does not touch
// them. Sync() makes them match the chosen picture: icon0.png, pic0.dds, pic1.dds and snd0.at9,
// never param.json, only into folders that are there, each written beside itself and renamed.
// The icon is the logo's square for the look in use (EDEN_APP_LOGO_SQUARE, app_name.h). Without
// squares, and for the DDS files always: for the first background (the tree house) they are the
// package's own files; for another, the icon is ui/art/bg/<id>-icon.png and the DDS files are made
// here from ui/art/bg/<id>.jpg.
//
// On the console the app's sandbox does not show /user: the pictures are then made in the staging
// folder under its data folder, and the page helper, which runs outside it, copies them
// (home_art_helper.h, page_helper/page_helper.c). Where the folders are seen, they are written here.
//
// A stamp file remembers what was written (the choice and the sources' sizes and times; and each
// copy's size and time): while it holds, nothing is read or written and no helper is started. The
// helper's copies cannot be seen from here: for those, the choice and the sources decide.
//
// Every run says how it ended in one "home art" line. When the home screen shows a new picture is
// the console's matter.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "app_name.h"
#include "bc7.h"
#include "home_art_helper.h"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace Eden::HomeArt {

inline constexpr const char* kDefaultPicture = "tree-house"; // the package's sce_sys is made of it
inline constexpr std::uint32_t kPictureWidth = 3840, kPictureHeight = 2160;

struct Paths {
    std::string app;   // the app's folder (sce_sys and ui under it)
    std::string user;  // "/user"
    std::string title; // the app's title ID
    std::string stamp; // where what was written is remembered
    std::string staging = PAGE_ART_STAGING; // where the helper takes the pictures from
};

// The way to the folders the app does not see.
struct Helper {
    std::function<Answer(const std::string& staging)> ask; // AskHelper; none: there is no helper
    std::function<bool()> stopping;                        // the launcher is closing
    bool unreachable = false;                              // it did not answer: not asked again this start
};

struct Picture {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
};
using Decode = std::function<bool(const std::string& jpeg, Picture*)>;
using Log = std::function<void(const std::string&)>;

inline bool IsFolder(const std::string& path) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

// "size time" of a file; "" when it is not there.
inline std::string Mark(const std::string& path) {
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return {};
    return std::to_string(static_cast<long long>(info.st_size)) + " " +
           std::to_string(static_cast<long long>(info.st_mtime));
}

inline bool Read(const std::string& path, std::vector<std::uint8_t>* data) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    data->clear();
    std::uint8_t chunk[65536];
    for (std::size_t got; (got = std::fread(chunk, 1, sizeof(chunk), file)) > 0 && data->size() < (32u << 20);)
        data->insert(data->end(), chunk, chunk + got);
    const bool ok = !std::ferror(file);
    std::fclose(file);
    return ok && !data->empty();
}

// Beside the file first, then renamed over it: the console never sees half a picture.
inline bool Write(const std::string& path, const std::vector<std::uint8_t>& data, const Log& log, bool tell = true) {
    const std::string staged = path + ".new";
    errno = 0;
    std::FILE* file = std::fopen(staged.c_str(), "wb");
    bool ok = file != nullptr;
    if (file) {
        ok = std::fwrite(data.data(), 1, data.size(), file) == data.size();
        ok = std::fclose(file) == 0 && ok;
    }
    ok = ok && std::rename(staged.c_str(), path.c_str()) == 0;
    if (!ok) {
        const int error = errno;
        (void)std::remove(staged.c_str());
        log("not written: " + path + " (errno " + std::to_string(error) + ": " + std::strerror(error) + ")");
        return false;
    }
    if (tell) log("written: " + path + " (" + std::to_string(data.size()) + " bytes)");
    return true;
}

// The picture at the home screen's size; `shade` darkens its left, where the console's own text
// stands (as tools/launcher/art_source.py darken_left).
inline std::vector<std::uint8_t> Scaled(const Picture& source, float shade) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(kPictureWidth) * kPictureHeight * 4, 255);
    const float graphite[3] = {14, 16, 19};
    for (std::uint32_t y = 0; y < kPictureHeight; ++y) {
        const float sy = std::clamp((y + 0.5f) * source.height / kPictureHeight - 0.5f, 0.0f, source.height - 1.0f);
        const int y0 = static_cast<int>(sy), y1 = std::min(y0 + 1, source.height - 1);
        const float ty = sy - y0;
        for (std::uint32_t x = 0; x < kPictureWidth; ++x) {
            const float sx = std::clamp((x + 0.5f) * source.width / kPictureWidth - 0.5f, 0.0f, source.width - 1.0f);
            const int x0 = static_cast<int>(sx), x1 = std::min(x0 + 1, source.width - 1);
            const float tx = sx - x0;
            const float ramp =
                shade > 0 ? shade * std::pow(std::max(0.0f, 1.0f - (static_cast<float>(x) / kPictureWidth) / 0.62f), 1.4f)
                          : 0.0f;
            const auto at = [&](int px, int py) {
                return source.rgba.data() + (static_cast<std::size_t>(py) * source.width + px) * 4;
            };
            std::uint8_t* to = out.data() + (static_cast<std::size_t>(y) * kPictureWidth + x) * 4;
            for (int c = 0; c < 3; ++c) {
                const float top = at(x0, y0)[c] + (at(x1, y0)[c] - at(x0, y0)[c]) * tx;
                const float bottom = at(x0, y1)[c] + (at(x1, y1)[c] - at(x0, y1)[c]) * tx;
                const float value = top + (bottom - top) * ty;
                to[c] = static_cast<std::uint8_t>(value * (1.0f - ramp) + graphite[c] * ramp + 0.5f);
            }
        }
    }
    return out;
}

// Says what the helper answered. True when every one of `made` reached a folder and no copy
// failed; `record` gets each copy's size and time.
inline bool Told(const Paths& paths, const Answer& answer, const std::vector<std::string>& made, const Log& log,
                 std::string* record) {
    bool all = true;
    for (const Copy& copy : answer.copies) {
        if (copy.error == 0) {
            log("written by the helper: " + copy.path + " (" + std::to_string(copy.size) + " bytes)");
            *record += copy.path + " " + std::to_string(copy.size) + " " + std::to_string(copy.mtime) + "\n";
        } else {
            log("not written by the helper: " + copy.path + " (errno " + std::to_string(copy.error) + ": " +
                std::strerror(copy.error) + ")");
            all = false;
        }
    }
    if (answer.status != Answer::Status::done) {
        log(answer.why + ": tried again at the next start");
        return false;
    }
    if (answer.copies.empty()) {
        log("the helper found no folder of " + paths.title + " to write: tried again at the next start");
        return false;
    }
    for (const std::string& name : made) {
        const bool there = std::any_of(answer.copies.begin(), answer.copies.end(), [&](const Copy& copy) {
            return copy.error == 0 && copy.path.ends_with("/" + name);
        });
        all = all && there;
    }
    return all;
}

// The logo's square for a look (/launcher/surfaces: "" is classic); a look without one has the classic one, as the
// launcher shows a look it does not know. "": the app has no squares.
inline std::string Square(const std::string& app, const std::string& look) {
    const std::string start = app + "/" EDEN_APP_LOGO_SQUARE;
    if (!look.empty() && look.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos)
        if (const std::string own = start + look + ".png"; !Mark(own).empty()) return own;
    const std::string classic = start + "classic.png";
    return Mark(classic).empty() ? std::string{} : classic;
}

// Makes the console's copies match `picture` and the `look`. `gentle` is called now and then while pictures are
// encoded. True when there was nothing to do or everything wanted was written.
template <class Gentle>
bool Sync(const Paths& paths, const std::string& picture, const std::string& look, const Decode& decode, const Log& log,
          Gentle gentle, Helper& helper) {
    static constexpr const char* kNames[] = {"icon0.png", "snd0.at9", "pic0.dds", "pic1.dds"};
    struct Target {
        std::string name, path;
    };
    std::vector<Target> targets;
    const std::string app = paths.user + "/app/" + paths.title;
    for (const std::string& folder : {paths.user + "/appmeta/" + paths.title, app + "/sce_sys"})
        if (IsFolder(folder))
            for (const char* name : kNames) targets.push_back({name, folder + "/" + name});
    // (The console's copy of the icon beside sce_sys, where it has one.)
    if (!Mark(app + "/icon0.png").empty()) targets.push_back({"icon0.png", app + "/icon0.png"});

    const bool own = picture == kDefaultPicture;
    const std::string sys = paths.app + "/sce_sys/", bg = paths.app + "/ui/art/bg/" + picture;
    const std::string square = Square(paths.app, look);
    const std::string icon = !square.empty() ? square : own ? sys + "icon0.png" : bg + "-icon.png";
    const std::string jpeg = own ? sys + "pic0.dds" : bg + ".jpg";
    if (Mark(icon).empty() || Mark(jpeg).empty()) {
        log("no pictures of " + picture + " in the app: the console's copies stay as they are");
        return false;
    }
    // (The app's own program is among them: after an update it all runs again.)
    std::string key = "3 " + picture + " " + icon.substr(icon.rfind('/') + 1);
    for (const std::string& source : {icon, jpeg, own ? sys + "pic1.dds" : std::string{}, sys + "snd0.at9",
                                      paths.app + "/eboot.bin"})
        key += " " + Mark(source);
    key += "\n";
    std::vector<std::uint8_t> old;
    if (Read(paths.stamp, &old)) {
        const std::string stamp(old.begin(), old.end());
        std::string direct = key + "direct\n";
        for (const Target& target : targets) direct += target.path + " " + Mark(target.path) + "\n";
        if (stamp == direct || stamp.starts_with(key + "helper\n")) {
            log("nothing to do: " + picture + " is there");
            return true;
        }
    }
    if (targets.empty() && (!helper.ask || helper.unreachable)) {
        log(helper.ask ? "the helper did not answer earlier: tried again at the next start"
                       : "the console's folders are not seen and there is no helper");
        return false;
    }

    // The launcher closing ends the making of the pictures: it is done at the next start.
    struct Stopped {};
    const auto go_on = [&] {
        if (helper.stopping && helper.stopping()) throw Stopped{};
    };
    bool all = true;
    try {
        std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
        for (const char* name : kNames) {
            go_on();
            std::vector<std::uint8_t> data;
            const std::string file{name};
            if (file == "icon0.png")
                Read(icon, &data);
            else if (file == "snd0.at9" || own)
                Read(sys + file, &data);
            else {
                Picture source;
                if (decode(jpeg, &source) && source.width > 0 && source.height > 0) {
                    go_on();
                    const std::vector<std::uint8_t> scaled = Scaled(source, file == "pic0.dds" ? 0.45f : 0.0f);
                    source = {};
                    data = Bc7::Dds(scaled.data(), kPictureWidth, kPictureHeight, [&] {
                        go_on();
                        gentle();
                    });
                }
            }
            if (data.empty()) {
                log("could not be made: " + file + " of " + picture);
                all = false;
                continue;
            }
            files.emplace_back(file, std::move(data));
        }

        // Until it is all written again, nothing is remembered.
        (void)std::remove(paths.stamp.c_str());
        // Here first, where the folders are seen; else, or when refused, by the helper.
        bool direct = !targets.empty();
        for (const auto& [file, data] : files)
            for (const Target& target : targets)
                if (target.name == file) direct = Write(target.path, data, log) && direct;
        std::string record;
        if (direct) {
            record = "direct\n";
            for (const Target& target : targets) record += target.path + " " + Mark(target.path) + "\n";
        } else if (!helper.ask || helper.unreachable) {
            all = false;
        } else {
            go_on();
            record = "helper\n";
            const auto clear = [&] {
                for (const char* name : kNames) (void)std::remove((paths.staging + "/" + name).c_str());
            };
            (void)::mkdir(paths.staging.c_str(), 0777);
            clear();
            std::vector<std::string> made;
            for (const auto& [file, data] : files) {
                if (Write(paths.staging + "/" + file, data, log, false))
                    made.push_back(file);
                else
                    all = false;
            }
            log("asking the helper to copy " + picture);
            const Answer answer = helper.ask(paths.staging);
            if (answer.status == Answer::Status::stopped) throw Stopped{};
            helper.unreachable = answer.status == Answer::Status::no_loader;
            // (A helper that may still be copying keeps its sources: the next run clears them.)
            if (answer.status != Answer::Status::failed) clear();
            all = Told(paths, answer, made, log, &record) && all;
            // (Its one line has said that nothing was done, and why.)
            if (answer.status != Answer::Status::done || answer.copies.empty()) return false;
        }
        // Remembered only when all of it is as wanted: what failed is tried again at the next start.
        if (all) {
            const std::string stamp = key + record;
            Write(paths.stamp, {stamp.begin(), stamp.end()}, log, false);
        }
    } catch (const Stopped&) {
        log("stopped, the launcher is closing: done at the next start");
        return false;
    }
    log((all ? "done: " : "not all done, tried again at the next start: ") + picture);
    return all;
}

} // namespace Eden::HomeArt
