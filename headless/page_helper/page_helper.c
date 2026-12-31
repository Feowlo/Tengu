/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - The helper of the launcher's local web page, a payload for the console's loader.
 *
 * The launcher shows a page to a phone or a PC (a picture upload, the SteamGridDB API key), but the
 * console refuses to let an app listen on a port. So the launcher sends this program to the ELF
 * loader on loopback port 9021, which starts it outside the sandbox with the connection as its
 * standard input and output. It listens on one port and passes bytes between the browser and the
 * launcher (page_protocol.h), one browser connection at a time. It knows nothing of the page: the
 * address's token, what is allowed and how large it may be are all the launcher's business. For
 * the page it reads and writes no file, and logs no byte of what passes.
 *
 * Sent for the home screen's pictures instead (PAGE_ART), it opens no port: it copies the four
 * picture files of the fixed staging folder into the console's folders of EglantinePS5 that are
 * there (or the icon and the background of a game's tile into that tile's folders), answers for
 * each, and exits. It writes no other name and never param.json.
 *
 * Sent for the console's interface sounds (PAGE_SOUNDS), it reads the end of the one file they are in to the app.
 *
 * Sent to write large files for the app (PAGE_FILES, file_writer.h), it opens no port either: it fills empty files the
 * app has just made in its own places, and no other, until the app has none left.
 *
 * It lives as long as the page is open: it exits, and the port closes with it, when the launcher
 * closes the connection or is gone, says anything unexpected, or leaves it without an answer, and
 * after PAGE_IDLE_SECONDS without a visitor. No wait in here is without a limit.
 */
#include "page_protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef PAGE_IDLE_SECONDS
#define PAGE_IDLE_SECONDS (15 * 60)
#endif
#define SPEAK_MS 2000       /* a browser may open a connection ahead and send nothing on it */
#define QUIET_MS 20000      /* a visitor that stopped sending */
#define VISIT_MS 600000     /* one connection at most */
#define ANSWER_MS 60000     /* the launcher, once it has everything */
#define LINGER_MS 2000      /* for the visitor to read an answer given before it had sent everything */

extern int klog_puts(const char *text);

/* The launcher's connection: the same socket at both. */
static const int from_app = STDIN_FILENO;
static const int to_app = STDOUT_FILENO;
static unsigned char payload[PAGE_FRAME_MAX];

/* Why it ends, for its last line in the kernel log. */
static const char *done = "the launcher closed the page";

static void log_line(const char *what, long number)
{
    char line[160];
    (void)snprintf(line, sizeof(line), "[eglantine-page] %s %ld", what, number);
    (void)klog_puts(line);
}

static int64_t now_ms(void)
{
    struct timespec now = {0, 0};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void limit(int fd, int seconds)
{
    const struct timeval wait = {seconds, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
}

static int write_all(int fd, const unsigned char *data, size_t size)
{
    while (size > 0)
    {
        const ssize_t count = write(fd, data, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0 || (size_t)count > size)
            return 0;
        data += count;
        size -= (size_t)count;
    }
    return 1;
}

/* A frame to the launcher. 0 when it is gone or takes nothing any more. */
static int tell(char type, const void *data, uint32_t length)
{
    unsigned char header[PAGE_FRAME_HEADER];
    page_pack(header, type, length);
    if (write_all(to_app, header, sizeof(header)) && write_all(to_app, data, length))
        return 1;
    done = "the launcher is gone";
    return 0;
}

static int read_all(unsigned char *data, size_t size)
{
    while (size > 0)
    {
        const ssize_t count = read(from_app, data, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return 0;
        data += count;
        size -= (size_t)count;
    }
    return 1;
}

/* The launcher's next frame, into `payload`. 0 when it closed the page or sent no frame. */
static int hear(char *type, uint32_t *length)
{
    unsigned char header[PAGE_FRAME_HEADER];
    if (!read_all(header, sizeof(header)))
        return 0;
    if (!page_unpack(header, type, length))
    {
        done = "the launcher sent something that is not a frame";
        return 0;
    }
    return read_all(payload, *length);
}

/* The first free port of the ones asked for; -1 with errno when none could be opened. */
static int open_port(uint32_t first, uint32_t count, uint32_t *port)
{
    int error = EINVAL;
    for (uint32_t index = 0; index < count; ++index)
    {
        struct sockaddr_in address;
        const int on = 1;
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons((uint16_t)(first + index));
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        /* Not blocking: a visitor may be gone again between poll and accept. */
        if (bind(fd, (const struct sockaddr *)&address, sizeof(address)) == 0 && listen(fd, 4) == 0 &&
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != -1)
        {
            *port = first + index;
            return fd;
        }
        error = errno;
        (void)close(fd);
    }
    errno = error;
    return -1;
}

/* Waits for the visitor to speak. 1 when it did, 0 when it did not, -1 when the launcher did. */
static int speaks(int visitor)
{
    struct pollfd wait[2] = {{from_app, POLLIN, 0}, {visitor, POLLIN, 0}};
    if (poll(wait, 2, SPEAK_MS) <= 0)
        return 0;
    return wait[0].revents != 0 ? -1 : 1;
}

/* Lets the visitor read the whole answer: closing while it still sends would throw the answer
 * away. What it sends is dropped. The launcher closing the page ends this as well. */
static void linger(int visitor)
{
    const int64_t end = now_ms() + LINGER_MS;
    (void)shutdown(visitor, SHUT_WR);
    for (int64_t now = now_ms(); now < end; now = now_ms())
    {
        struct pollfd wait[2] = {{from_app, POLLIN, 0}, {visitor, POLLIN, 0}};
        if (poll(wait, 2, (int)(end - now)) <= 0 || wait[0].revents != 0 ||
            read(visitor, payload, sizeof(payload)) <= 0)
            return;
    }
}

/* One visitor, until the launcher is done with it. 0 when the helper has to end. */
static int pass(int visitor, const struct sockaddr_in *from)
{
    const int64_t began = now_ms();
    int64_t heard = began; /* the visitor's last byte, then when its end was told */
    int sending = 1;       /* the visitor may still send */
    int reading = 1;       /* the visitor still takes the answer */
    if (!tell(PAGE_OPEN, &from->sin_addr.s_addr, 4))
        return 0;
    for (;;)
    {
        struct pollfd wait[2] = {{from_app, POLLIN, 0}, {sending ? visitor : -1, POLLIN, 0}};
        const int ready = poll(wait, 2, 1000);
        const int64_t now = now_ms();
        if (ready < 0 && errno != EINTR)
        {
            done = "poll failed";
            return 0;
        }
        if (ready > 0 && wait[0].revents != 0)
        {
            char type = 0;
            uint32_t length = 0;
            if (!hear(&type, &length))
                return 0;
            if (type == PAGE_DATA)
                reading = reading && write_all(visitor, payload, length);
            else if (type == PAGE_CLOSE && length == 0)
            {
                if (!tell(PAGE_CLOSE, "", 0))
                    return 0;
                if (reading)
                    linger(visitor);
                return 1;
            }
            else
            {
                done = "the launcher sent an unexpected frame";
                return 0;
            }
            continue;
        }
        if (sending)
        {
            ssize_t count = 1;
            if (ready > 0 && wait[1].revents != 0)
            {
                count = read(visitor, payload, sizeof(payload));
                if (count > 0)
                {
                    heard = now;
                    if (!tell(PAGE_DATA, payload, (uint32_t)count))
                        return 0;
                }
            }
            if (count <= 0 || now - heard > QUIET_MS || now - began > VISIT_MS)
            {
                sending = 0;
                heard = now;
                if (!tell(PAGE_END, "", 0))
                    return 0;
            }
        }
        else if (now - heard > ANSWER_MS)
        {
            done = "the launcher does not answer";
            return 0;
        }
    }
}

static void serve(int listener)
{
    int64_t last = now_ms();
    for (;;)
    {
        struct pollfd wait[2] = {{from_app, POLLIN, 0}, {listener, POLLIN, 0}};
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        int visitor;
        int spoke;
        int goes_on = 1;
        if (poll(wait, 2, 1000) < 0 && errno != EINTR)
        {
            done = "poll failed";
            return;
        }
        /* Between visitors the launcher has nothing to say but goodbye, which is an end of file. */
        if (wait[0].revents != 0)
            return;
        if (now_ms() - last > (int64_t)PAGE_IDLE_SECONDS * 1000)
        {
            done = "nobody came for too long";
            (void)tell(PAGE_IDLE, "", 0);
            return;
        }
        if (wait[1].revents == 0)
            continue;
        memset(&from, 0, sizeof(from));
        visitor = accept(listener, (struct sockaddr *)&from, &size);
        if (visitor < 0)
            continue;
        (void)fcntl(visitor, F_SETFL, fcntl(visitor, F_GETFL) & ~O_NONBLOCK);
        limit(visitor, 5);
        spoke = speaks(visitor);
        if (spoke > 0)
        {
            goes_on = pass(visitor, &from);
            last = now_ms();
        }
        (void)close(visitor);
        if (!goes_on || spoke < 0)
            return;
    }
}

/* ---- the home screen's pictures (PAGE_ART) ---- */

#define ART_MAX (32 << 20) /* no picture of these is larger */
#define ART_PATH 512

/* Copies the open file `from` to `target`: written beside it, then renamed over it. 0 or the errno. */
static int copy_to(int from, const char *target, struct stat *copy)
{
    char staged[ART_PATH + 8];
    struct stat old;
    const int had = lstat(target, &old) == 0 && S_ISREG(old.st_mode);
    int error = 0;
    off_t at = 0;
    int to;
    (void)snprintf(staged, sizeof(staged), "%s.new", target);
    (void)unlink(staged);
    to = open(staged, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0666);
    if (to < 0)
        return errno;
    for (;;)
    {
        const ssize_t count = pread(from, payload, sizeof(payload), at);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            error = errno;
        if (count <= 0)
            break;
        at += count;
        if (at > ART_MAX || !write_all(to, payload, (size_t)count))
        {
            error = at > ART_MAX ? EFBIG : errno != 0 ? errno : EIO;
            break;
        }
    }
    /* As the file it replaces, and readable by the console's home screen. */
    (void)fchmod(to, (had ? old.st_mode & 0777 : 0666) | 0444);
    if (had)
        (void)fchown(to, old.st_uid, old.st_gid); /* best effort */
    if (close(to) != 0 && error == 0)
        error = errno;
    if (error == 0 && rename(staged, target) != 0)
        error = errno;
    if (error == 0 && stat(target, copy) != 0)
        error = errno;
    if (error != 0)
        (void)unlink(staged);
    return error;
}

static void written(const char *path, int error, const struct stat *copy)
{
    unsigned char answer[PAGE_ART_WRITTEN_HEAD + ART_PATH];
    const size_t length = strlen(path);
    page_put(answer, (uint32_t)error, 4);
    page_put(answer + 4, error == 0 ? (uint32_t)copy->st_size : 0, 4);
    page_put(answer + 8, error == 0 ? (uint32_t)copy->st_mtime : 0, 4);
    memcpy(answer + PAGE_ART_WRITTEN_HEAD, path, length);
    log_line(path, (long)error);
    (void)tell(PAGE_WRITTEN, answer, (uint32_t)(PAGE_ART_WRITTEN_HEAD + length));
}

static void refuse(int error)
{
    unsigned char answer[4];
    log_line("pictures refused, errno", error);
    page_put(answer, (uint32_t)error, 4);
    (void)tell(PAGE_FAILED, answer, 4);
    done = "pictures refused";
}

/* Copies one picture into the folders of `title` that are there; counts what was tried and what failed. */
static void copy_picture(const char *from_folder, const char *name, const char *title, uint32_t *tried, uint32_t *failed)
{
    static const char *const places[] = {PAGE_ART_USER "/appmeta/%s", PAGE_ART_USER "/app/%s/sce_sys",
                                         PAGE_ART_USER "/app/%s"};
    const int icon = strcmp(name, "icon0.png") == 0;
    char path[ART_PATH];
    struct stat info;
    int from, error = 0;
    (void)snprintf(path, sizeof(path), "%s/%s", from_folder, name);
    if (lstat(path, &info) != 0 && errno == ENOENT)
        return; /* the launcher has none of this one */
    from = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (from < 0)
        error = errno;
    else if (fstat(from, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size > ART_MAX)
        error = EINVAL;
    for (size_t place = 0; place < sizeof(places) / sizeof(places[0]); ++place)
    {
        char folder[ART_PATH / 2], target[ART_PATH];
        struct stat there, copy;
        int result = error;
        (void)snprintf(folder, sizeof(folder), places[place], title);
        if (stat(folder, &there) != 0 || !S_ISDIR(there.st_mode))
            continue;
        (void)snprintf(target, sizeof(target), "%s/%s", folder, name);
        /* Beside sce_sys the console keeps a copy of the icon only, where it has one. */
        if (place == 2 && (!icon || lstat(target, &there) != 0 || !S_ISREG(there.st_mode)))
            continue;
        if (result == 0)
            result = copy_to(from, target, &copy);
        ++*tried;
        *failed += result != 0;
        written(target, result, &copy);
    }
    if (from >= 0)
        (void)close(from);
}

/* `asked` is the folder as the launcher says it: the fixed staging folder, or a tile's (page_tile_id, holding
 * forward.txt), and a folder itself, not a link to one. */
static void copy_pictures(const unsigned char *asked, size_t length)
{
    static const char *const names[] = {"icon0.png", "pic0.dds", "pic1.dds", "snd0.at9"};
    char folder[ART_PATH - 32], from[ART_PATH - 16], id[10] = PAGE_ART_TITLE;
    struct stat info;
    unsigned char totals[8];
    uint32_t tried = 0, failed = 0;
    size_t count = sizeof(names) / sizeof(names[0]);
    int tile = 0;
    if (length < sizeof(folder) && memchr(asked, '\0', length) == NULL)
    {
        memcpy(folder, asked, length);
        folder[length] = '\0';
        tile = page_tile_id(folder, id);
    }
    int own = length == strlen(PAGE_ART_STAGING) && memcmp(asked, PAGE_ART_STAGING, length) == 0;
#ifdef PAGE_ART_STAGING_2
    own = own || (length == strlen(PAGE_ART_STAGING_2) && memcmp(asked, PAGE_ART_STAGING_2, length) == 0);
#endif
    if (!tile && !own)
    {
        refuse(EPERM);
        return;
    }
    if (lstat(folder, &info) != 0 || !S_ISDIR(info.st_mode))
    {
        refuse(ENOTDIR);
        return;
    }
    (void)snprintf(from, sizeof(from), "%s", folder);
    if (tile)
    {
        count = 2; /* the icon and the background */
        (void)snprintf(from, sizeof(from), "%s/forward.txt", folder);
        if (lstat(from, &info) != 0 || !S_ISREG(info.st_mode))
        {
            refuse(EPERM);
            return;
        }
        (void)snprintf(from, sizeof(from), "%s/sce_sys", folder);
        if (lstat(from, &info) != 0 || !S_ISDIR(info.st_mode))
        {
            refuse(ENOTDIR);
            return;
        }
    }
    for (size_t name = 0; name < count; ++name)
        copy_picture(from, names[name], id, &tried, &failed);
    page_put(totals, tried, 4);
    page_put(totals + 4, failed, 4);
    (void)tell(PAGE_ART_DONE, totals, sizeof(totals));
    done = "the pictures were copied";
}

/* The end of the file the console keeps its interface sounds in, as it is; the app finds its sounds in it. */
static void read_sounds(void)
{
    unsigned char answer[4];
    struct stat info;
    int error = 0;
    const int from = open(PAGE_SOUNDS_FILE, O_RDONLY | O_NONBLOCK);
    if (from < 0)
        error = errno;
    else if (fstat(from, &info) != 0 || !S_ISREG(info.st_mode))
        error = EINVAL;
    if (error == 0)
    {
        off_t at = info.st_size > PAGE_SOUNDS_MAX ? info.st_size - PAGE_SOUNDS_MAX : 0;
        done = "the sounds were read";
        while (at < info.st_size)
        {
            const ssize_t count = pread(from, payload, sizeof(payload), at);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
            {
                error = count < 0 ? errno : EIO;
                break;
            }
            if (!tell(PAGE_DATA, payload, (uint32_t)count))
                break;
            at += count;
        }
        if (error == 0 && at >= info.st_size)
            (void)tell(PAGE_END, "", 0);
    }
    if (from >= 0)
        (void)close(from);
    if (error != 0)
    {
        page_put(answer, (uint32_t)error, 4);
        (void)tell(PAGE_FAILED, answer, 4);
        done = "no sounds";
    }
}

#include "file_writer.h"

int main(void)
{
    char type = 0;
    uint32_t length = 0;
    (void)signal(SIGPIPE, SIG_IGN);
    limit(from_app, 30);
    const int heard = hear(&type, &length);
    if (heard && type == PAGE_ART && length >= PAGE_ART_MAGIC_SIZE &&
        memcmp(payload, PAGE_ART_MAGIC, sizeof(PAGE_ART_MAGIC)) == 0)
    {
        /* (The copying reads into `payload`: the path is kept aside.) */
        static unsigned char asked[PAGE_FRAME_MAX];
        memcpy(asked, payload + PAGE_ART_MAGIC_SIZE, length - PAGE_ART_MAGIC_SIZE);
        copy_pictures(asked, length - PAGE_ART_MAGIC_SIZE);
    }
    else if (heard && type == PAGE_SOUNDS && length == PAGE_SOUNDS_MAGIC_SIZE && memcmp(payload, PAGE_SOUNDS_MAGIC, PAGE_SOUNDS_MAGIC_SIZE) == 0)
        read_sounds();
    else if (heard && type == PAGE_FILES && length > FILES_MAGIC_SIZE && memcmp(payload, FILES_MAGIC, FILES_MAGIC_SIZE) == 0)
        write_files(payload + FILES_MAGIC_SIZE, length - FILES_MAGIC_SIZE);
    else if (!heard || type != PAGE_HELLO || length != PAGE_HELLO_SIZE ||
             memcmp(payload, PAGE_HELLO_MAGIC, sizeof(PAGE_HELLO_MAGIC)) != 0)
        done = "no request arrived";
    else
    {
        const uint32_t first = page_get(payload + 8, 2);
        const uint32_t count = page_get(payload + 10, 2);
        uint32_t port = 0;
        unsigned char answer[4];
        errno = EINVAL;
        const int listener = first >= 1024 && count >= 1 && count <= 16 && first + count <= 65536
                                 ? open_port(first, count, &port)
                                 : -1;
        if (listener < 0)
        {
            const int error = errno;
            log_line("no port could be opened, errno", error);
            page_put(answer, (uint32_t)error, 4);
            (void)tell(PAGE_FAILED, answer, 4);
            done = "no port";
        }
        else
        {
            log_line("listening on port", (long)port);
            page_put(answer, port, 2);
            if (tell(PAGE_LISTENING, answer, 2))
                serve(listener);
            (void)close(listener);
        }
    }
    {
        char line[160];
        (void)snprintf(line, sizeof(line), "[eglantine-page] done: %s, exiting", done);
        (void)klog_puts(line);
    }
    /* The connection (standard input, output and errors) and the process itself go here. */
    for (int fd = 0; fd < 16; ++fd)
        (void)close(fd);
    _exit(0);
}
