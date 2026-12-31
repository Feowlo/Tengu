/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Tengu - The page helper writing large files for the app (file_protocol.h). Part of page_helper.c, whose connection and
 * log it uses. It makes, renames and removes nothing: it only fills files the app has just made, so they stay the app's.
 *
 * One thread takes what the app sends, the other does it, in the same order, and answers. The console brings a write to
 * the disk before it returns, and a larger one faster (one file, measured 2026-12-29: 128 KiB 35 MB/s, 4 MiB 150,
 * 16 MiB 169): so what waits and belongs together goes in one write.
 */
#ifndef TENGU_FILE_WRITER_H
#define TENGU_FILE_WRITER_H

#include "file_protocol.h"

#include <pthread.h>
#include <sys/mman.h>
#include <sys/uio.h>

#ifdef __linux__
#include <sys/vfs.h>
#else
#include <sys/param.h>
#include <sys/mount.h>
#endif

#ifndef FILES_IDLE_SECONDS
#define FILES_IDLE_SECONDS (30 * 60) /* the app reads and compares for long between two files */
#endif

#define FILES_BUFFERS 10                    /* what the app sent and is not written yet, 4 MiB each */
#define FILES_TOGETHER 4                    /* so many of them in one write */
#define FILES_BUFFER (FILES_DATA_MAX + 4096) /* (a path is read into one too, with a zero behind it) */

static struct
{
    int used, fd, error;
    uint32_t number;
    uint64_t written;
} files[FILES_OPEN];
/* What is to be done, oldest first. */
static struct
{
    char type; /* DATA, SYNC, SHUT, DROP, ROOM */
    int file, buffer;
    uint32_t length;
    uint64_t place;
} jobs[64];
static unsigned jobs_first, jobs_count;
static int jobs_over;                     /* no more come */
static unsigned char *files_memory;       /* FILES_BUFFERS of them */
static int files_free[FILES_BUFFERS], files_free_count;
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER; /* all of the above but fd, error and written: the second thread's, once a file is open */
static pthread_cond_t files_moved = PTHREAD_COND_INITIALIZER;
static const char *files_place, *files_games;

static unsigned char *files_buffer_at(int which) { return files_memory + (size_t)which * FILES_BUFFER; }
/* Below `root` every folder of the path is one, no link. */
static int files_folders(const char *root, const char *path)
{
    char folder[FILES_PATH];
    struct stat info;
    for (const char *at = strchr(path + strlen(root) + 1, '/'); at != NULL; at = strchr(at + 1, '/'))
    {
        memcpy(folder, path, (size_t)(at - path));
        folder[at - path] = '\0';
        if (lstat(folder, &info) != 0 || !S_ISDIR(info.st_mode))
            return 0;
    }
    return 1;
}
/* The empty file the app has made, or -1 with errno. */
static int files_open(const char *place, const char *games, const char *path, uint64_t inode)
{
    struct stat info;
    if (!files_allowed(place, games, path) || !files_folders(files_under(place, path) != NULL ? place : games, path))
    {
        errno = EPERM;
        return -1;
    }
    const int fd = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return -1;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == 0 && info.st_nlink <= 1 && (uint64_t)info.st_ino == inode)
        return fd;
    (void)close(fd);
    errno = EPERM;
    return -1;
}
/* (Under the lock.) */
static int files_find(uint32_t number)
{
    for (int i = 0; i < FILES_OPEN; ++i)
        if (files[i].used && files[i].number == number)
            return i;
    return -1;
}
/* Its number is free again once that has been answered (files_do). */
static void files_close(int i)
{
    if (files[i].fd >= 0 && close(files[i].fd) != 0 && files[i].error == 0)
        files[i].error = errno;
    files[i].fd = -1;
}
static int files_tell(char type, int i)
{
    unsigned char frame[FILES_HEADER + 4];
    const files_frame head = {type, i < 0 ? 0 : files[i].number, 4, i < 0 ? 0 : files[i].written};
    files_pack(frame, head);
    page_put(frame + FILES_HEADER, i < 0 ? 0 : (uint32_t)files[i].error, 4);
    return write_all(to_app, frame, sizeof(frame));
}

/* What is free where a folder is. */
static int files_room(uint32_t number, const char *folder)
{
    unsigned char frame[FILES_HEADER + 4];
    struct statfs info;
    const int error = statfs(folder, &info) != 0 ? errno : 0;
    const files_frame head = {FILES_DONE, number, 4, error != 0 || info.f_bavail < 0 ? 0 : (uint64_t)info.f_bavail * (uint64_t)info.f_bsize};
    files_pack(frame, head);
    page_put(frame + FILES_HEADER, (uint32_t)error, 4);
    return write_all(to_app, frame, sizeof(frame));
}

/* ---- the second thread: what is asked for, in order ---- */

/* The data of `count` jobs, one behind the other in one file. */
static void files_write(int i, const int *buffers, const uint32_t *lengths, int count, uint64_t place)
{
    struct iovec parts[FILES_TOGETHER];
    int at = 0;
    for (int k = 0; k < count; ++k)
    {
        parts[k].iov_base = files_buffer_at(buffers[k]);
        parts[k].iov_len = lengths[k];
    }
    while (at < count && files[i].error == 0)
    {
        ssize_t done_now = pwritev(files[i].fd, parts + at, count - at, (off_t)place);
        if (done_now < 0 && errno == EINTR)
            continue;
        if (done_now <= 0)
        {
            files[i].error = done_now < 0 ? errno : EIO;
            break;
        }
        files[i].written += (uint64_t)done_now;
        place += (uint64_t)done_now;
        while (at < count && (size_t)done_now >= parts[at].iov_len)
            done_now -= (ssize_t)parts[at++].iov_len;
        if (at < count)
        {
            parts[at].iov_base = (char *)parts[at].iov_base + done_now;
            parts[at].iov_len -= (size_t)done_now;
        }
    }
}
static void *files_work(void *unused)
{
    (void)unused;
    (void)pthread_mutex_lock(&files_lock);
    for (;;)
    {
        while (jobs_count == 0 && !jobs_over)
            (void)pthread_cond_wait(&files_moved, &files_lock);
        if (jobs_count == 0)
            break;
        const char type = jobs[jobs_first].type;
        const int i = jobs[jobs_first].file;
        const uint64_t place = jobs[jobs_first].place;
        const uint32_t number = jobs[jobs_first].length; /* (ROOM's) */
        int buffers[FILES_TOGETHER], count = 0;
        uint32_t lengths[FILES_TOGETHER];
        uint64_t end = place;
        if (type == FILES_DATA)
        {
            while (count < FILES_TOGETHER && jobs_count > 0 && jobs[jobs_first].type == FILES_DATA && jobs[jobs_first].file == i &&
                   jobs[jobs_first].place == end)
            {
                buffers[count] = jobs[jobs_first].buffer;
                lengths[count] = jobs[jobs_first].length;
                end += lengths[count++];
                jobs_first = (jobs_first + 1) % (sizeof(jobs) / sizeof(jobs[0]));
                --jobs_count;
            }
        }
        else
        {
            jobs_first = (jobs_first + 1) % (sizeof(jobs) / sizeof(jobs[0]));
            --jobs_count;
        }
        (void)pthread_cond_broadcast(&files_moved);
        (void)pthread_mutex_unlock(&files_lock);
        int closed = 0;
        switch (type)
        {
        case FILES_DATA:
            files_write(i, buffers, lengths, count, place);
            break;
        case FILES_SYNC:
        case FILES_SHUT:
            if (files[i].error == 0 && fsync(files[i].fd) != 0)
                files[i].error = errno;
            if (type == FILES_SHUT)
                files_close(i);
            closed = type == FILES_SHUT;
            (void)files_tell(FILES_DONE, i); /* (when the app is gone the other thread sees it) */
            break;
        case FILES_DROP:
            files_close(i);
            closed = 1;
            break;
        case FILES_ROOM:
            (void)files_room(number, number == FILES_ROOM_GAMES ? files_games : files_place);
            break;
        default:
            break;
        }
        (void)pthread_mutex_lock(&files_lock);
        for (int k = 0; k < count; ++k)
            files_free[files_free_count++] = buffers[k];
        if (closed)
            files[i].used = 0;
        (void)pthread_cond_broadcast(&files_moved);
    }
    (void)pthread_mutex_unlock(&files_lock);
    return NULL;
}

/* ---- the first: what the app sends ---- */

static void files_ask(char type, int file, int buffer, uint32_t length, uint64_t place)
{
    (void)pthread_mutex_lock(&files_lock);
    while (jobs_count == sizeof(jobs) / sizeof(jobs[0]))
        (void)pthread_cond_wait(&files_moved, &files_lock);
    const unsigned at = (jobs_first + jobs_count++) % (sizeof(jobs) / sizeof(jobs[0]));
    jobs[at].type = type;
    jobs[at].file = file;
    jobs[at].buffer = buffer;
    jobs[at].length = length;
    jobs[at].place = place;
    (void)pthread_cond_broadcast(&files_moved);
    (void)pthread_mutex_unlock(&files_lock);
}
static int files_take_buffer(void)
{
    (void)pthread_mutex_lock(&files_lock);
    while (files_free_count == 0)
        (void)pthread_cond_wait(&files_moved, &files_lock);
    const int buffer = files_free[--files_free_count];
    (void)pthread_mutex_unlock(&files_lock);
    return buffer;
}
static void files_give_buffer(int buffer)
{
    (void)pthread_mutex_lock(&files_lock);
    files_free[files_free_count++] = buffer;
    (void)pthread_mutex_unlock(&files_lock);
}
static int files_known(uint32_t number)
{
    (void)pthread_mutex_lock(&files_lock);
    const int i = files_find(number);
    (void)pthread_mutex_unlock(&files_lock);
    return i;
}
/* A place for one more file: those that are being closed are waited for. */
static int files_place_for(uint32_t number)
{
    int i;
    (void)pthread_mutex_lock(&files_lock);
    for (;;)
    {
        for (i = 0; i < FILES_OPEN && files[i].used; ++i)
            ;
        if (i < FILES_OPEN || jobs_count == 0)
            break;
        (void)pthread_cond_wait(&files_moved, &files_lock);
    }
    if (i < FILES_OPEN)
    {
        files[i].used = 1;
        files[i].number = number;
        files[i].written = 0;
        files[i].fd = -1;
        files[i].error = 0;
    }
    (void)pthread_mutex_unlock(&files_lock);
    return i < FILES_OPEN ? i : -1;
}
static int files_open_one(const char *place, const char *games, uint32_t number, unsigned char *asked, uint32_t length)
{
    if (files_known(number) >= 0 || length < 9 || memchr(asked + 8, '\0', length - 8) != NULL)
        return 0;
    const int i = files_place_for(number);
    if (i < 0)
        return 0;
    asked[length] = '\0';
    /* (Nobody else looks at it before its first job.) */
    files[i].fd = files_open(place, games, (const char *)asked + 8, files_get64(asked));
    files[i].error = files[i].fd < 0 ? errno : 0;
    if (files[i].error != 0)
        log_line("a file was refused, errno", files[i].error);
    return 1;
}
/* One frame. 0 when it is over. */
static int files_obey(const char *place, const char *games)
{
    unsigned char header[FILES_HEADER];
    files_frame frame;
    done = "the app is gone";
    if (!read_all(header, sizeof(header)) || !files_unpack(header, &frame))
        return 0;
    const int buffer = frame.length != 0 ? files_take_buffer() : -1;
    if (frame.length != 0 && !read_all(files_buffer_at(buffer), frame.length))
    {
        files_give_buffer(buffer);
        return 0;
    }
    done = "the app sent an unexpected frame";
    const int i = files_known(frame.file);
    int well = 0;
    switch (frame.type)
    {
    case FILES_BYE:
        done = "the files are written";
        break;
    case FILES_ROOM:
        if (frame.length != 0 || (frame.file != FILES_ROOM_GAMES && frame.file != FILES_ROOM_PLACE))
            break;
        files_ask(FILES_ROOM, 0, -1, frame.file, 0);
        return 1;
    case FILES_OPEN_ONE:
        well = buffer >= 0 && files_open_one(place, games, frame.file, files_buffer_at(buffer), frame.length);
        break;
    case FILES_DATA:
        if (i < 0)
            break;
        if (buffer >= 0)
            files_ask(FILES_DATA, i, buffer, frame.length, frame.place);
        return 1;
    case FILES_SYNC:
    case FILES_SHUT:
    case FILES_DROP:
        if (i < 0 || frame.length != 0)
            break;
        files_ask(frame.type, i, -1, 0, 0);
        return 1;
    default:
        break;
    }
    if (buffer >= 0)
        files_give_buffer(buffer);
    return well;
}

/* `asked`: what follows the magic. */
static void write_files(const unsigned char *asked, size_t length)
{
    char place[FILES_PATH], games[FILES_PATH];
    const unsigned char *first = memchr(asked, '\0', length);
    const size_t one = first != NULL ? (size_t)(first - asked) : length, two = first != NULL ? length - one - 1 : 0;
    done = "files refused";
    if (first == NULL || one >= sizeof(place) || two < 1 || two > sizeof(games) || memchr(first + 1, '\0', two) != first + two)
        return;
    memcpy(place, asked, one + 1);
    memcpy(games, first + 1, two);
    if (!files_plain(place) || !files_plain(games))
        return;
    files_memory = mmap(NULL, (size_t)FILES_BUFFERS * FILES_BUFFER, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (files_memory == MAP_FAILED)
        return;
    for (files_free_count = 0; files_free_count < FILES_BUFFERS; ++files_free_count)
        files_free[files_free_count] = files_free_count;
    files_place = place;
    files_games = games;
    const int buffer = files_buffer(from_app, SO_RCVBUF);
    pthread_t worker;
    if (pthread_create(&worker, NULL, files_work, NULL) != 0)
        return;
    if (!files_tell(FILES_READY, -1))
        return; /* (the program ends with it) */
    log_line("writing files for the app, its buffer in KiB", buffer / 1024);
    for (int64_t last = now_ms();;)
    {
        struct pollfd wait = {from_app, POLLIN, 0};
        const int ready = poll(&wait, 1, 1000);
        if (ready < 0 && errno != EINTR)
        {
            done = "poll failed";
            break;
        }
        if (ready > 0)
        {
            if (!files_obey(place, games))
                break;
            last = now_ms();
        }
        else if (now_ms() - last > (int64_t)FILES_IDLE_SECONDS * 1000)
        {
            done = "nothing to write for too long";
            break;
        }
    }
    (void)pthread_mutex_lock(&files_lock);
    jobs_over = 1;
    (void)pthread_cond_broadcast(&files_moved);
    (void)pthread_mutex_unlock(&files_lock);
    (void)pthread_join(worker, NULL);
    for (int i = 0; i < FILES_OPEN; ++i)
        if (files[i].used)
            files_close(i);
}

#endif
