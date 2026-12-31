/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What a home screen tile says about itself, and how its two programs talk.
 *
 * forward.txt, in the tile's folder (written by headless/home_tiles.h), one key=value a line:
 *
 *   rom=/data/Tengu/roms/Game.nsp    what EglantinePS5's --rom gets
 *   exit-after-game=1                       --exit-after-game: the game's end closes EglantinePS5
 *   id=PPSA96123                            the tile's own title ID
 *   app=PPSA73648                           EglantinePS5's
 *
 * The forwarder (forwarder.c, the tile's eboot.bin) sends the helper (launch_helper.c,
 * forward-launch.elf) to the console's ELF loader on loopback port 9021, then, on the same
 * connection, forward.txt as it is and a line "go". The helper answers "ok" and the forwarder
 * closes; the helper starts EglantinePS5 once the tile's app is gone.
 */
#ifndef EGLANTINEPS5_FORWARD_REQUEST_H
#define EGLANTINEPS5_FORWARD_REQUEST_H

#include <stddef.h>
#include <string.h>

#define FORWARD_APP "PPSA73648"
#define FORWARD_LOADER_PORT 9021
#define FORWARD_TEXT 2048 /* the most forward.txt holds */
#define FORWARD_ROM 1024

typedef struct forward_request
{
    char rom[FORWARD_ROM];
    char id[10];
    char app[10];
    int exit_after_game;
} forward_request;

/* Reads forward.txt's lines. 1 when it names a game and EglantinePS5 (the only app a tile starts). */
static inline int forward_parse(const char *text, size_t length, forward_request *request)
{
    size_t start = 0;
    memset(request, 0, sizeof(*request));
    while (start < length)
    {
        size_t end = start;
        size_t size;
        const char *line = text + start;
        while (end < length && text[end] != '\n')
            ++end;
        size = end - start;
        if (size > 0 && line[size - 1] == '\r')
            --size;
        if (size > 4 && size - 4 < sizeof(request->rom) && memcmp(line, "rom=", 4) == 0)
        {
            memcpy(request->rom, line + 4, size - 4);
            request->rom[size - 4] = '\0';
        }
        else if (size == 3 + 9 && memcmp(line, "id=", 3) == 0)
            memcpy(request->id, line + 3, 9);
        else if (size == 4 + 9 && memcmp(line, "app=", 4) == 0)
            memcpy(request->app, line + 4, 9);
        else if (size == 17 && memcmp(line, "exit-after-game=1", 17) == 0)
            request->exit_after_game = 1;
        start = end + 1;
    }
    return request->rom[0] != '\0' && strcmp(request->app, FORWARD_APP) == 0;
}

/* The arguments EglantinePS5 is started with (docs/FORWARDER.md); rom_argument holds the first. */
static inline void forward_arguments(const forward_request *request, char *rom_argument, size_t size,
                                     const char *argv[3])
{
    const size_t length = strlen(request->rom);
    memcpy(rom_argument, "--rom=", 6);
    memcpy(rom_argument + 6, request->rom, length < size - 7 ? length : size - 7);
    rom_argument[6 + (length < size - 7 ? length : size - 7)] = '\0';
    argv[0] = rom_argument;
    argv[1] = request->exit_after_game ? "--exit-after-game" : NULL;
    argv[2] = NULL;
}

/* The launch parameter etaHEN's launcher passes, field for field (a test tool of the author's). */
typedef struct forward_launch_param
{
    unsigned int size;
    int user_id;
    unsigned int app_opt;
    unsigned long long crash_report;
    unsigned long long check_flag;
} forward_launch_param;

#endif
