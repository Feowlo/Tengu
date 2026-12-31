// SPDX-License-Identifier: GPL-3.0-or-later
// fprintf and vfprintf for the whole program (--wrap, tools/link-headless-native.sh): text for stderr
// or stdout goes to memory while the log writer's fronts are on (log_flusher.h), so a print never
// waits for the drive; any other stream, or the fronts off, goes to the C library as before.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include "log_flusher.h"

extern "C" int __real_vfprintf(std::FILE* stream, const char* format, std::va_list arguments);

namespace {
int ToFront(Eden::LogFront::Front& front, const char* format, std::va_list arguments) {
    char small[1024];
    std::va_list again;
    va_copy(again, arguments);
    const int n = std::vsnprintf(small, sizeof small, format, arguments);
    if (n < 0) {
        va_end(again);
        return n;
    }
    const char* text = small;
    char* large = nullptr;
    if (static_cast<std::size_t>(n) >= sizeof small) {
        large = static_cast<char*>(std::malloc(static_cast<std::size_t>(n) + 1));
        if (large != nullptr) {
            (void)std::vsnprintf(large, static_cast<std::size_t>(n) + 1, format, again);
            text = large;
        }
    }
    va_end(again);
    const std::size_t size = large != nullptr || static_cast<std::size_t>(n) < sizeof small
                                 ? static_cast<std::size_t>(n) : sizeof small - 1;
    front.Put(text, size); // (nothing under its lock allocates: log_flusher.h)
    std::free(large);
    return n;
}

int Print(std::FILE* stream, const char* format, std::va_list arguments) {
    if (Eden::LogFront::on.load(std::memory_order_acquire)) {
        if (stream == stderr) return ToFront(Eden::LogFront::err, format, arguments);
        if (stream == stdout) return ToFront(Eden::LogFront::out, format, arguments);
    }
    return __real_vfprintf(stream, format, arguments);
}
} // namespace

extern "C" int __wrap_vfprintf(std::FILE* stream, const char* format, std::va_list arguments) {
    return Print(stream, format, arguments);
}

extern "C" int __wrap_fprintf(std::FILE* stream, const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    const int n = Print(stream, format, arguments);
    va_end(arguments);
    return n;
}
