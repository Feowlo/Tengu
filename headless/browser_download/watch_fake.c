/* SPDX-License-Identifier: GPL-3.0-or-later
 * EglantinePS5 - A browser made of files, for tools/check-browser-download.py: watch_ps5.c's stand-in.
 * $BROWSER_FAKE/memory: what the network process has in memory; there is none without it.
 * $BROWSER_FAKE/twice: there are two. closed, back: what was asked for. log: the console's log. */
#include "watch.h"

#include <sys/stat.h>
#include <unistd.h>

static const char *path(const char *name)
{
    static char text[1024];
    (void)snprintf(text, sizeof(text), "%s/%s", getenv("BROWSER_FAKE"), name);
    return text;
}

static int there(const char *name) { return access(path(name), F_OK) == 0; }

static int before;

static void note(const char *name, const char *line)
{
    FILE *file = fopen(path(name), "a");
    if (file != NULL)
    {
        (void)fprintf(file, "%s\n", line);
        (void)fclose(file);
    }
}

int watch_find(watch_target *target)
{
    memset(target, 0, sizeof(*target));
    if (!there("memory"))
        return 0;
    target->pid = 4242;
    return there("twice") ? -2 : 1;
}

int watch_same(const watch_target *target) { return target->pid == 4242 && there("memory"); }

int watch_read(const watch_target *target, uint64_t address, void *bytes, size_t length)
{
    FILE *file = watch_same(target) ? fopen(path("memory"), "rb") : NULL;
    const int good = file != NULL && fseek(file, (long)(address - 0x4000), SEEK_SET) == 0 &&
                     fread(bytes, 1, length, file) == length;
    if (file != NULL)
        (void)fclose(file);
    return good ? 0 : -1;
}

int watch_regions(const watch_target *target, int (*each)(void *, uint64_t, uint64_t), void *context)
{
    struct stat info;
    if (!watch_same(target) || stat(path("memory"), &info) != 0)
        return 0;
    (void)each(context, 0x4000, 0x4000 + (uint64_t)info.st_size);
    return 1;
}

void watch_remember(void) { before = there("memory"); }

uint32_t watch_back(int way, int app, char *said, size_t size)
{
    char line[64];
    (void)snprintf(line, sizeof(line), "%d", way);
    note("back", line);
    (void)snprintf(said, size, "app %d", app);
    if (way != WATCH_CLOSE)
        return 0;
    if (before || !there("memory"))
        return 0xffffffffu;
    note("closed", "1");
    (void)unlink(path("memory"));
    return 0;
}

void watch_log(const char *line) { note("log", line); }
