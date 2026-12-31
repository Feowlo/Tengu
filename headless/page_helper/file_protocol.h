/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Tengu - What the app (disk_writer.h) and its page helper say to each other when the helper writes large files for it
 * (page_protocol.h, PAGE_FILES; file_writer.h is the helper's side).
 *
 * The console slows down what one process writes, the more it has written since it started; another process writes at
 * full speed at the same moment. So the app hands over the bytes, and does all the rest itself: it makes the file,
 * empty, reads it back afterwards, compares and renames it. All goes over the connection the loader hands to the
 * helper: no port is opened, nobody else can speak to it, and it ends with the app.
 *
 *   app     PAGE_FILES  FILES_MAGIC, the folder mod-downloads/ is in, a zero, the folder of the games, a zero
 *   helper  READY       or it closes the connection
 * Then frames of FILES_HEADER bytes: the type, three zeros, the file's number (32 bits, the app's choice), the length of
 * what follows (32), four zeros, a place in the file (64); numbers are little endian.
 *   app     OPEN   the file's inode (64), its path: files_allowed, there, empty, no link
 *           DATA   bytes, and where they go
 *           SYNC   answered by DONE when all of it is on the disk
 *           SHUT   the same, and the file is closed
 *           DROP   the file is closed, no answer
 *           ROOM   answered by DONE for the same number: the errno, and as the place the bytes free where the games are
 *                  (number FILES_ROOM_GAMES) or mod-downloads/ is (FILES_ROOM_PLACE). The console tells the app of 16 GiB at most
 *           BYE    the helper ends
 *   helper  DONE   the errno of the file's first failure (32; 0: none), and as the place the bytes written so far
 * After a failure the file's data is read and dropped until SYNC or SHUT tells it.
 */
#ifndef TENGU_FILE_PROTOCOL_H
#define TENGU_FILE_PROTOCOL_H

#include "page_protocol.h"

#include <sys/socket.h>

#define FILES_MAGIC "EGFILE1" /* with its final zero: 8 bytes */
#define FILES_MAGIC_SIZE 8
#define FILES_HEADER 24
#define FILES_DATA_MAX (4 << 20) /* disk_writer.h kBlock: a write of less is slower */
#define FILES_PATH 768
#define FILES_ROOM_GAMES 0xFFFFFFFFu /* no file has these numbers */
#define FILES_ROOM_PLACE 0xFFFFFFFEu
#define FILES_OPEN 288 /* at once: mods_pack.h's threads, each with its batch */

enum files_frame_type
{
    FILES_READY = 'R',
    FILES_OPEN_ONE = 'O',
    FILES_DATA = 'D',
    FILES_SYNC = 'S',
    FILES_SHUT = 'C',
    FILES_DROP = 'X',
    FILES_ROOM = 'F',
    FILES_BYE = 'B',
    FILES_DONE = 'W'
};

/* A socket's buffer, as large as the system lets it be. What it is then. */
static inline int files_buffer(int fd, int which)
{
    int size = 0;
    socklen_t length = sizeof(size);
    for (int asked = 4 << 20; asked >= 128 << 10 && setsockopt(fd, SOL_SOCKET, which, &asked, sizeof(asked)) != 0; asked /= 2)
        ;
    (void)getsockopt(fd, SOL_SOCKET, which, &size, &length);
    return size;
}

typedef struct
{
    char type;
    uint32_t file, length;
    uint64_t place;
} files_frame;

static inline void files_put64(unsigned char *at, uint64_t value)
{
    page_put(at, (uint32_t)value, 4);
    page_put(at + 4, (uint32_t)(value >> 32), 4);
}
static inline uint64_t files_get64(const unsigned char *at)
{
    return page_get(at, 4) | (uint64_t)page_get(at + 4, 4) << 32;
}
static inline void files_pack(unsigned char header[FILES_HEADER], files_frame frame)
{
    memset(header, 0, FILES_HEADER);
    header[0] = (unsigned char)frame.type;
    page_put(header + 4, frame.file, 4);
    page_put(header + 8, frame.length, 4);
    files_put64(header + 16, frame.place);
}
/* 0 for anything that is no frame's header. */
static inline int files_unpack(const unsigned char header[FILES_HEADER], files_frame *frame)
{
    frame->type = (char)header[0];
    frame->file = page_get(header + 4, 4);
    frame->length = page_get(header + 8, 4);
    frame->place = files_get64(header + 16);
    return (header[1] | header[2] | header[3]) == 0 && page_get(header + 12, 4) == 0 && frame->length <= FILES_DATA_MAX;
}

/* An absolute path that says each folder plainly. */
static inline int files_plain(const char *path)
{
    const size_t length = strlen(path);
    return length > 1 && length < FILES_PATH && path[0] == '/' && path[length - 1] != '/' && strstr(path, "//") == NULL &&
           strstr(path, "/./") == NULL && strstr(path, "/../") == NULL && strcmp(path + length - 2, "/.") != 0 &&
           (length < 3 || strcmp(path + length - 3, "/..") != 0);
}
/* What stands after "<folder>/", or NULL. */
static inline const char *files_under(const char *folder, const char *path)
{
    const size_t length = strlen(folder);
    return strncmp(path, folder, length) == 0 && path[length] == '/' ? path + length + 1 : NULL;
}
/* The only files it writes: <place>/mod-downloads/job-<16 hex digits>/file-<number> (mod_temp.h, mods_pack.h) and what is
 * under unpacked/0/ or shared/ there, <games>/...<name>.nup.slim.part (nup_slim.h) or .nup.join.part (nup_join.h), and
 * <games>/...<name>.move.part or what is under a folder of such a name (drive_move.h). */
static inline int files_allowed(const char *place, const char *games, const char *path)
{
    static const char job[] = "mod-downloads/job-", file[] = "/file-", part[] = ".nup.slim.part", join[] = ".nup.join.part",
                      moved[] = ".move.part";
    const char *name = files_plain(path) ? files_under(place, path) : NULL;
    if (name != NULL && strncmp(name, job, sizeof(job) - 1) == 0)
    {
        const char *rest = name + sizeof(job) - 1;
        if (strspn(rest, "0123456789abcdef") == 16 && ((strncmp(rest + 16, "/unpacked/0/", 12) == 0 && rest[28] != '\0') ||
                                                       (strncmp(rest + 16, "/shared/", 8) == 0 && rest[24] != '\0')))
            return 1;
        const size_t number = strspn(rest, "0123456789abcdef") == 16 && strncmp(rest + 16, file, sizeof(file) - 1) == 0
                                  ? strlen(rest + 16 + sizeof(file) - 1) : 0;
        return number >= 1 && number <= 10 && strspn(rest + 16 + sizeof(file) - 1, "0123456789") == number;
    }
    name = files_plain(path) ? files_under(games, path) : NULL;
    if (name == NULL)
        return 0;
    for (const char *at = strstr(name, moved); at != NULL; at = strstr(at + 1, moved))
        if (at != name && at[-1] != '/' && (at[sizeof(moved) - 1] == '\0' || at[sizeof(moved) - 1] == '/'))
            return 1;
    if (strlen(name) < sizeof(part))
        return 0;
    name += strlen(name) - (sizeof(part) - 1);
    return (strcmp(name, part) == 0 || strcmp(name, join) == 0) && name[-1] != '/'; /* (of one length) */
}

#endif
