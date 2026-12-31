/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - What the launcher (eglantineps5/art_upload.cpp) and its page helper (page_helper.c)
 * say to each other, over the connection the console's ELF loader hands to the helper.
 *
 * The console does not let the app listen on a port, so the helper does, and passes what a phone's
 * browser sends and gets back. Everything is in frames: a type, three zero bytes, the length of
 * what follows (32 bits, little endian, at most PAGE_FRAME_MAX), then that many bytes.
 *
 *   app     HELLO      "EGPAGE1\0", the first port to try (16 bits), how many (16 bits)
 *   helper  LISTENING  the port (16 bits)        or  FAILED  the errno (32 bits), and it exits
 * and for each connection, one at a time:
 *   helper  OPEN       the other side's IPv4 address (4 bytes, as it is on the network)
 *   helper  DATA ...   what it sent; END once when nothing more will come
 *   app     DATA ...   what it gets
 *   app     CLOSE      the app is done with it; the helper answers CLOSE, always last
 * The page closes when the app closes its side. IDLE: the helper gave up waiting, and exits.
 *
 * The helper's other errand (home_art.h, home_art_helper.h): the app may not see /user, so the
 * helper copies the pictures of the app's home screen there. One run, one errand:
 *   app     ART        "EGART1\0", then where the pictures are: PAGE_ART_STAGING (the app's own), or the
 *                      folder of a game's tile (home_tiles.h), whose icon and background go to that tile's
 *                      own copies; no other
 *   helper  WRITTEN    for each file and place: errno (32 bits, 0: written), the copy's size (32)
 *                      and time (32), its path
 *           ART_DONE   how many of those there were (32 bits), how many failed (32), and it exits
 *   or      FAILED     the errno (32 bits): refused, nothing was written
 * No picture passes over the connection.
 *
 * And one more: the console's own interface sounds (pe/audio/console_sounds.hpp), in a file the app may not see. The
 * helper only reads, and only that file:
 *   app     SOUNDS     "EGSND1\0"
 *   helper  DATA ...   the file's last PAGE_SOUNDS_MAX bytes (the sounds stand at its end), then END, and it exits
 *   or      FAILED     the errno (32 bits)
 */
#ifndef EGLANTINE_PAGE_PROTOCOL_H
#define EGLANTINE_PAGE_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PAGE_LOADER_PORT 9021
#define PAGE_FRAME_HEADER 8
#define PAGE_FRAME_MAX 16384
#define PAGE_HELLO_MAGIC "EGPAGE1" /* with its final zero: 8 bytes */
#define PAGE_HELLO_SIZE 12
#define PAGE_ART_MAGIC "EGART1" /* with its final zero: 7 bytes */
#define PAGE_ART_MAGIC_SIZE 7
#define PAGE_SOUNDS_MAGIC "EGSND1" /* with its final zero: 7 bytes */
#define PAGE_SOUNDS_MAGIC_SIZE 7
#define PAGE_SOUNDS_MAX (12 << 20)
#ifndef PAGE_SOUNDS_FILE
#define PAGE_SOUNDS_FILE "/system_ex/vsh_asset/Sce.PlayStation.PUI_UI3.rco"
#endif
#define PAGE_ART_WRITTEN_HEAD 12 /* what stands before the path in WRITTEN */
/* What the errand is about; fixed in the helper (the PC's check builds it with folders of its own). */
#ifndef PAGE_ART_STAGING
#define PAGE_ART_STAGING "/data/Tengu/home-art"
#define PAGE_ART_STAGING_2 "/data/tengu/home-art" /* the data folder in small letters (data_dir.h) */
#endif
#ifndef PAGE_ART_USER
#define PAGE_ART_USER "/user"
#endif
#ifndef PAGE_ART_TILES
#define PAGE_ART_TILES "/data/homebrew"
#endif
#define PAGE_ART_TITLE "PPSA73648"

enum page_frame_type
{
    PAGE_HELLO = 'H',
    PAGE_LISTENING = 'L',
    PAGE_FAILED = 'F',
    PAGE_OPEN = 'O',
    PAGE_DATA = 'D',
    PAGE_END = 'E',
    PAGE_CLOSE = 'C',
    PAGE_IDLE = 'I',
    PAGE_ART = 'A',
    PAGE_WRITTEN = 'W',
    PAGE_ART_DONE = 'Z',
    PAGE_SOUNDS = 'S',
    PAGE_FILES = 'Y' /* the third errand, large files written for the app: file_protocol.h */
};

static inline void page_put(unsigned char *at, uint32_t value, int bytes)
{
    for (int index = 0; index < bytes; ++index)
        at[index] = (unsigned char)(value >> (8 * index));
}

static inline uint32_t page_get(const unsigned char *at, int bytes)
{
    uint32_t value = 0;
    for (int index = 0; index < bytes; ++index)
        value |= (uint32_t)at[index] << (8 * index);
    return value;
}

static inline void page_pack(unsigned char header[PAGE_FRAME_HEADER], char type, uint32_t length)
{
    memset(header, 0, PAGE_FRAME_HEADER);
    header[0] = (unsigned char)type;
    page_put(header + 4, length, 4);
}

/* The title ID a tile's folder is of ("<PAGE_ART_TILES>/PPSA96123 - Some Game"): `id` gets it. 0 for anything else:
 * only a folder right in PAGE_ART_TILES, only PPSA96000 to PPSA97999. */
static inline int page_tile_id(const char *folder, char id[10])
{
    const size_t root = strlen(PAGE_ART_TILES);
    const char *name = folder + root + 1;
    if (strncmp(folder, PAGE_ART_TILES "/", root + 1) != 0 || strlen(name) < 9 || strchr(name, '/') != NULL ||
        strstr(name, "..") != NULL || memcmp(name, "PPSA9", 5) != 0 || (name[5] != '6' && name[5] != '7') ||
        (name[9] != '\0' && strncmp(name + 9, " - ", 3) != 0))
        return 0;
    for (int digit = 6; digit < 9; ++digit)
        if (name[digit] < '0' || name[digit] > '9')
            return 0;
    memcpy(id, name, 9);
    id[9] = '\0';
    return 1;
}

/* 0 for anything that is not a frame's header, or says more than PAGE_FRAME_MAX. */
static inline int page_unpack(const unsigned char header[PAGE_FRAME_HEADER], char *type, uint32_t *length)
{
    *type = (char)header[0];
    *length = page_get(header + 4, 4);
    return header[1] == 0 && header[2] == 0 && header[3] == 0 && *length <= PAGE_FRAME_MAX;
}

#endif
