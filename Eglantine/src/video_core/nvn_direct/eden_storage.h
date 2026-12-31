// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: a file's bytes to the console's storage in as few writes as they are, counted for the log's EDEN_STORAGE_WRITES
// line (headless/storage_writes.h). A write costs the same whatever its size once the storage is behind (~0.96 s each), and
// stdio may hand a large fwrite on in pieces of its buffer's size.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifndef O_BINARY
#define O_BINARY 0
#endif
void eden_storage_wrote(const char* who, unsigned long long bytes, unsigned writes, unsigned long long ns) __attribute__((weak));   // (headless/performance.cpp)
static inline int eden_quiet_writes(void) {   // EDEN_QUIET_WRITES, default 1; 0: each writer's times as before
    static int on = -1;
    if (on < 0) { const char* v = getenv("EDEN_QUIET_WRITES"); on = !(v && v[0] == '0'); }
    return on;
}
static inline int eden_write_all(int fd, const void* from, size_t size, const char* who) {   // 1: all of it written
    const uint8_t* p = (const uint8_t*)from; size_t left = size; unsigned writes = 0;
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    while (left) {
        const ssize_t n = write(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        p += n; left -= (size_t)n; writes++;
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    if (eden_storage_wrote) eden_storage_wrote(who, size - left, writes, (unsigned long long)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)));
    return !left;
}
static inline int eden_write_file(const char* path, const void* from, size_t size, const char* who) {   // a new file with these bytes: 1 = whole
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0) return 0;
    const int ok = eden_write_all(fd, from, size, who);
    return !close(fd) && ok;
}
