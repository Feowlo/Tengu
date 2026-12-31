// SPDX-License-Identifier: GPL-3.0-or-later
// Small things of the achievements' engine: clocks, names, JSON and whole files. For achievements.cpp alone, after TrophyNX's
// headers.
#pragma once
#include <cerrno>
#include <cinttypes>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <string_view>
#include <unistd.h>

namespace Eden::Achievements {
namespace {
using namespace TrophyNx;

std::int64_t Now() { return static_cast<std::int64_t>(std::time(nullptr)); }
std::uint64_t BaseTitle(std::uint64_t title) { return title & ~0xFFFull; }

double Seconds(clockid_t clock) {
    struct timespec t{};
    clock_gettime(clock, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
}
double Steady() { return Seconds(CLOCK_MONOTONIC); }
double ThreadCpu() {
#ifdef CLOCK_THREAD_CPUTIME_ID
    return Seconds(CLOCK_THREAD_CPUTIME_ID);
#else
    return 0;
#endif
}

std::string Hex(std::uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016" PRIX64, value);
    return text;
}
std::string Lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}
std::string Fnv(std::string_view text) {
    std::uint64_t hash = 1469598103934665603ull;
    for (const unsigned char c : text) hash = (hash ^ c) * 1099511628211ull;
    return Hex(hash);
}

// TrophyNX's code is for one thread: cJSON keeps its last error in a global, the crc32 table is made at the first use.
// Its parsers run under this, a list or a save at a time (ms).
std::mutex library_mutex;

// ---- JSON (cJSON's own types stay in here) ----

struct Json {
    cJSON* root = nullptr;
    explicit Json(cJSON* node) : root(node) {}
    ~Json() { cJSON_Delete(root); }
    Json(const Json&) = delete;
    Json& operator=(const Json&) = delete;
    explicit operator bool() const { return root != nullptr; }
};
cJSON* Get(const cJSON* node, const char* key) { return cJSON_GetObjectItemCaseSensitive(node, key); }
std::string Text(const cJSON* node, const char* key) {
    const cJSON* v = Get(node, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}
double Number(const cJSON* node, const char* key, double otherwise = 0) {
    const cJSON* v = Get(node, key);
    return cJSON_IsNumber(v) && std::isfinite(v->valuedouble) ? v->valuedouble : otherwise;
}
std::int64_t Whole(const cJSON* node, const char* key) {
    const double v = Number(node, key);
    return v > -9e15 && v < 9e15 ? static_cast<std::int64_t>(v) : 0;
}
std::string Print(const cJSON* node) {
    char* text = cJSON_PrintUnformatted(node);
    std::string out = text ? text : "";
    cJSON_free(text);
    return out;
}

// How a list says that the save is read: everything in it but its texts and achievements.
std::string ReadsOf(const cJSON* root) {
    std::string text;
    const cJSON* node = nullptr;
    cJSON_ArrayForEach(node, root) {
        const std::string_view key = node->string ? node->string : "";
        if (!key.starts_with('_') && key != "title_id" && key != "name" && key != "note" && key != "support" && key != "min_app" && key != "achievements")
            text += std::string(key) + Print(node);
    }
    return text;
}

// ---- files ----

bool ReadText(const std::string& path, std::string& out, std::size_t limit = 16u << 20) {
    out.clear();
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    char part[16384];
    std::size_t got;
    while (out.size() <= limit && (got = std::fread(part, 1, sizeof(part), file)) != 0) out.append(part, got);
    const bool ok = !std::ferror(file) && out.size() <= limit;
    std::fclose(file);
    return ok;
}

// Whole, beside the old file, on the disk, then renamed over it: the old state or the new one, never half of one.
bool WriteText(const std::string& path, std::string_view text) {
    const std::string staged = path + ".tmp";
    const int fd = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return false;
    bool ok = true;
    for (std::size_t done = 0; ok && done < text.size();) {
        const auto count = ::write(fd, text.data() + done, text.size() - done);
        if (count > 0) done += static_cast<std::size_t>(count);
        else if (count == 0 || errno != EINTR) ok = false;
    }
    ok = ok && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    ok = ok && std::rename(staged.c_str(), path.c_str()) == 0;
    if (!ok) (void)::unlink(staged.c_str());
    return ok;
}

} // namespace
} // namespace Eden::Achievements
