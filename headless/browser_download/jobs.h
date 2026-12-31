// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 - The one temporary folder of the browser and Mega downloads, and keeping it clean.
// Copyright (C) 2026 BlackBearReloaded
//
//   <drive's work folder>/browser-downloads/      kFolder, ours alone
//     job-<16 hex digits>/                        one download
//       state.txt                                 key=value: what it is and how far it came
//       file.part                                 what arrived
//       <the file's name>                         when it is whole
//
// A job is deleted when it ends, however it ends. One the app left behind (it was closed or
// crashed) is deleted at the next start, before anything new begins: only "state=paused" stays,
// for kKeepDays, as long as its part is as long as it says. No address and no key is written down;
// a paused job knows its page by a 64-bit sum, so going on needs the page again.
//
// Deleting happens inside kFolder only, in folders named as above. A link is never followed: the
// link itself is deleted, and when kFolder is one, nothing is.
#pragma once

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

extern "C" int sceKernelGetdents(int, char*, int);

namespace Eden::BrowserJobs {

inline constexpr const char* kFolder = "browser-downloads";
inline constexpr int kKeepDays = 3;

struct Job {
    std::string id;   // "job-..."
    std::string name; // the file's
    std::string host;
    std::string tag;  // the caller's own word for what it is for (a mod's number, say)
    std::string kind; // "https", "mega"
    std::uint64_t page = 0; // the page's sum
    std::uint64_t size = 0; // 0: not known
    std::uint64_t done = 0;
    std::string etag;
    std::string mark;       // Mega: the checksum up to `done`
    std::int64_t when = 0;  // last written
    bool paused = false;
};

inline std::string Root(const std::string& work) { return work + "/" + kFolder; }
inline std::string Folder(const std::string& work, const Job& job) { return Root(work) + "/" + job.id; }
inline std::string PartPath(const std::string& work, const Job& job) { return Folder(work, job) + "/file.part"; }

inline bool IsJobName(const std::string& name) {
    return name.size() == 20 && name.compare(0, 4, "job-") == 0 &&
           name.find_first_not_of("0123456789abcdef", 4) == std::string::npos;
}

// Asked by opening, without following a link: the console refuses an app lstat (native_directory.h).
inline bool IsRealFolder(const std::string& path) {
    const int folder = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (folder >= 0) ::close(folder);
    return folder >= 0;
}

// -1 for anything but a plain file.
inline std::int64_t SizeOf(const std::string& path) {
    const int file = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (file < 0) return -1;
    struct stat info {};
    const bool plain = fstat(file, &info) == 0 && S_ISREG(info.st_mode);
    ::close(file);
    return plain ? static_cast<std::int64_t>(info.st_size) : -1;
}

// The names in a real folder, links among them as they are. false when it cannot be read.
inline bool NamesIn(const std::string& path, std::vector<std::string>* names) {
    const int folder = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (folder < 0) return false;
    std::vector<char> buffer(65536);
    int count = 0;
    bool good = true;
    while (good && (count = sceKernelGetdents(folder, buffer.data(), static_cast<int>(buffer.size()))) > 0) {
        for (std::size_t at = 0; at < static_cast<std::size_t>(count);) {
            constexpr std::size_t kName = offsetof(dirent, d_name);
            const std::size_t left = static_cast<std::size_t>(count) - at;
            std::uint16_t length = 0;
            if (left > kName) std::memcpy(&length, buffer.data() + at + offsetof(dirent, d_reclen), sizeof(length));
            good = length > kName && length <= left;
            if (!good) break;
            decltype(dirent::d_fileno) number; // 0: the gap a removed file leaves (native_directory.h)
            std::memcpy(&number, buffer.data() + at + offsetof(dirent, d_fileno), sizeof(number));
            const char* name = buffer.data() + at + kName;
            const std::string text(name, strnlen(name, length - kName));
            if (number != 0 && !text.empty() && text != "." && text != ".." && text.find('/') == std::string::npos) names->push_back(text);
            at += length;
        }
    }
    ::close(folder);
    return good && count == 0;
}

// Makes the folder, and the ones above it. false when it is not a real folder afterwards.
inline bool MakeRoot(const std::string& work) {
    for (std::size_t slash = work.find('/', 1); slash != std::string::npos; slash = work.find('/', slash + 1))
        (void)mkdir(work.substr(0, slash).c_str(), 0777);
    (void)mkdir(work.c_str(), 0777);
    (void)mkdir(Root(work).c_str(), 0777);
    return IsRealFolder(Root(work));
}

namespace detail {
inline bool Empty(const std::string& folder, int depth) {
    std::vector<std::string> names;
    bool good = NamesIn(folder, &names);
    for (const std::string& name : names) {
        const std::string path = folder + "/" + name;
        if (IsRealFolder(path)) good = depth > 0 && Empty(path, depth - 1) && ::rmdir(path.c_str()) == 0 && good;
        else good = ::unlink(path.c_str()) == 0 && good; // of a link: the link
    }
    return good;
}
inline std::string OneLine(std::string text) {
    for (char& c : text)
        if (static_cast<unsigned char>(c) < 32) c = ' ';
    return text;
}
} // namespace detail

// Deletes one job's folder with all in it. false when something of it is still there.
inline bool Delete(const std::string& work, const std::string& id) {
    if (!IsJobName(id) || !IsRealFolder(Root(work))) return false;
    const std::string folder = Root(work) + "/" + id;
    if (!IsRealFolder(folder)) return ::unlink(folder.c_str()) == 0 || errno == ENOENT;
    const bool emptied = detail::Empty(folder, 8);
    return ::rmdir(folder.c_str()) == 0 && emptied;
}

inline bool Save(const std::string& work, Job& job) {
    job.when = static_cast<std::int64_t>(std::time(nullptr));
    char sums[80];
    std::snprintf(sums, sizeof(sums), "page=%016llx\nsize=%llu\ndone=%llu\n", static_cast<unsigned long long>(job.page),
                  static_cast<unsigned long long>(job.size), static_cast<unsigned long long>(job.done));
    const std::string text = "state=" + std::string{job.paused ? "paused" : "running"} + "\nname=" + detail::OneLine(job.name) +
                             "\nhost=" + detail::OneLine(job.host) + "\ntag=" + detail::OneLine(job.tag) + "\nkind=" + job.kind +
                             "\n" + sums + "etag=" + detail::OneLine(job.etag) + "\nmark=" + job.mark +
                             "\nwhen=" + std::to_string(job.when) + "\n";
    const std::string path = Folder(work, job) + "/state.txt";
    std::FILE* file = std::fopen((path + ".new").c_str(), "wb");
    if (!file) return false;
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    return std::fclose(file) == 0 && written && std::rename((path + ".new").c_str(), path.c_str()) == 0;
}

inline bool Load(const std::string& work, const std::string& id, Job* job) {
    *job = {};
    job->id = id;
    if (!IsJobName(id) || !IsRealFolder(Folder(work, *job)) || SizeOf(Folder(work, *job) + "/state.txt") < 0) return false;
    std::FILE* file = std::fopen((Folder(work, *job) + "/state.txt").c_str(), "rb");
    if (!file) return false;
    std::map<std::string, std::string> said;
    char line[1024];
    while (std::fgets(line, sizeof(line), file)) {
        std::string text = line;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (const std::size_t equals = text.find('='); equals != std::string::npos)
            said[text.substr(0, equals)] = text.substr(equals + 1);
    }
    std::fclose(file);
    job->paused = said["state"] == "paused";
    job->name = said["name"];
    job->host = said["host"];
    job->tag = said["tag"];
    job->kind = said["kind"];
    job->etag = said["etag"];
    job->mark = said["mark"];
    job->page = std::strtoull(said["page"].c_str(), nullptr, 16);
    job->size = std::strtoull(said["size"].c_str(), nullptr, 10);
    job->done = std::strtoull(said["done"].c_str(), nullptr, 10);
    job->when = std::strtoll(said["when"].c_str(), nullptr, 10);
    return !job->name.empty();
}

// Deletes everything but the paused downloads that may still be gone on with, and returns those.
// Runs at the app's start and before each new job, when none is running.
inline std::vector<Job> Clean(const std::string& work, std::int64_t now, const std::string& open = {}) {
    std::vector<Job> kept;
    if (!IsRealFolder(Root(work))) return kept;
    std::vector<std::string> names;
    (void)NamesIn(Root(work), &names);
    for (const std::string& id : names) {
        if (!IsJobName(id)) continue; // not ours: left alone
        if (id == open) continue;     // to be tried again while its page is open
        Job job;
        if (Load(work, id, &job) && job.paused && job.done > 0 && now - job.when < kKeepDays * 86400 &&
            job.when - now < 86400 && SizeOf(PartPath(work, job)) >= static_cast<std::int64_t>(job.done))
            kept.push_back(job);
        else (void)Delete(work, id);
    }
    return kept;
}

} // namespace Eden::BrowserJobs
