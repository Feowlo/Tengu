// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 - Reading the browser's network process, and nothing else: the parts of the helper
// (helper.c) that a PC cannot have (watch_ps5.c), behind functions a test can stand in for.
//
// The bounded reader below, with its overlap between pieces, its read budget and the wiping of what
// was read, is adapted from browser_scan.c/.h of Orbit Store by saawant12
// (https://github.com/saawant12/orbit-store-ps5), as carried by PS5 React - created by half144 and
// PS5 React contributors (https://github.com/half144/ps5-react); see LICENSE-ATTRIBUTION.
#ifndef EGLANTINE_BROWSER_WATCH_H
#define EGLANTINE_BROWSER_WATCH_H

#include "link.h"

#define WATCH_CHUNK 65536u
#define WATCH_OVERLAP (LINK_SIZE * 4u) /* a whole address, also as UTF-16 with escaped slashes */
#define WATCH_BUDGET (3ULL << 30)     /* read in one session, all passes together */
#define WATCH_FIRST_BUDGET (768ULL << 20) /* of it, for what was there before the page opened */

typedef struct watch_target
{
    int pid;
    int64_t seconds, microseconds; /* when it began: a number used again is another process */
    char name[20];
} watch_target;

/* 1: the one network process the browser has; 0: none; -1: the console does not say;
 * -2: more than one, so none of them is read. */
int watch_find(watch_target *target);
/* Whether it is still that process. */
int watch_same(const watch_target *target);
/* Reads its memory. 0 when it could. There is no function here that writes any. */
int watch_read(const watch_target *target, uint64_t address, void *bytes, size_t length);
/* Its private, readable and writable, not executable memory, without any file's. Stops when `each`
 * says 0. 0 when the console does not tell. */
int watch_regions(const watch_target *target, int (*each)(void *context, uint64_t start, uint64_t end), void *context);

/* The applications there are before the page opens: only one that comes after may be closed. */
void watch_remember(void);
enum watch_way
{
    WATCH_CLOSE = 1,       /* sceLncUtilKillApp on the browser's own application */
    WATCH_LAUNCH = 2,      /* sceLncUtilLaunchApp for our title, which is running already */
    WATCH_LAUNCH_LATER = 3 /* the same through sceSystemServiceLaunchApp */
};
/* One way to have the player back in the launcher (process `app`). What the console answered; `said`
 * gets a line for the log. */
uint32_t watch_back(int way, int app, char *said, size_t size);
/* A line for the console's log. Never an address. */
void watch_log(const char *line);

typedef struct watch_reader
{
    const watch_target *target;
    int (*go_on)(void); /* asked before each read: the time, the launcher, the process */
    int unpaced;
    void (*rest)(void); /* the pause between reads */
    uint64_t left;      /* of the budget */
    uint64_t read;
    unsigned failed;
    link_found found;
    void *context;
    int ended; /* go_on, the budget or `found` ended it */
} watch_reader;

/* For watch_regions. */
static inline int watch_region(void *user, uint64_t start, uint64_t end)
{
    static unsigned char buffer[WATCH_CHUNK + WATCH_OVERLAP];
    watch_reader *reader = (watch_reader *)user;
    size_t carried = 0;
    while (start < end && !reader->ended)
    {
        size_t take = end - start < WATCH_CHUNK ? (size_t)(end - start) : WATCH_CHUNK;
        if (take > reader->left)
            take = (size_t)reader->left;
        if (take == 0 || !reader->go_on())
        {
            reader->ended = 1;
            break;
        }
        if (!reader->unpaced)
            reader->rest();
        reader->left -= take;
        if (watch_read(reader->target, start, buffer + carried, take) != 0)
        {
            /* Bytes from both sides of a hole are never joined. */
            ++reader->failed;
            carried = 0;
        }
        else
        {
            const size_t have = carried + take;
            reader->read += take;
            if (link_scan(buffer, have, reader->found, reader->context))
                reader->ended = 1;
            carried = have < WATCH_OVERLAP ? have : WATCH_OVERLAP;
            memmove(buffer, buffer + have - carried, carried);
        }
        start += take;
    }
    volatile unsigned char *wipe = buffer;
    for (size_t i = 0; i < sizeof(buffer); ++i)
        wipe[i] = 0;
    return !reader->ended;
}

#endif
