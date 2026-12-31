/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - The browser helper of a download, a payload for the console's loader.
 *
 * Some mods are only to be had through a web page with a wait or an "I'm human" check. The player
 * passes that by hand in the console's browser, which cannot save the file. Between the player's
 * own press on "open in browser" and the result, this program looks for the file's address in the
 * memory of the browser's network process, which the app may not read, and tells it the launcher;
 * then it closes the browser and brings the launcher back. The launcher sends it to the ELF loader
 * on loopback port 9021, as it does its page helper (../page_helper), with protocol.h on the
 * connection.
 *
 * It only reads, and only that one process. It keeps no byte of what it read: links are remembered
 * as 64-bit sums, and an address is told only when it is an https one that says a wanted kind of
 * file or is a known file route (link.h). No cookie, header, password or page leaves this program,
 * nothing is written to a file, and no address to a log. Time and reading are limited.
 *
 * The course of it (a first pass over what was there before the page opened, passes until a link
 * comes, checks before each read) follows browser_capture.c of PS5 React - created by half144 and
 * PS5 React contributors (https://github.com/half144/ps5-react) - and Orbit Store by saawant12
 * (https://github.com/saawant12/orbit-store-ps5); see LICENSE-ATTRIBUTION.
 */
#include "protocol.h"
#include "watch.h"

#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef HELPER_REST_MS
#define HELPER_REST_MS 8 /* 64 KiB every 8 ms: about 8 MB/s at most */
#endif
#define ALIVE_MS 2000
#define FIRST_PASS_MS 20000
#define AFTER_MS 90000 /* for the launcher to say "back" and "bye" once there is nothing to watch */
#define SEEN 8192

static uint64_t seen[SEEN];
static size_t seen_count;
static char extensions[64] = "zip,7z,rar";
static char wanted[LINK_NAME];
static int first_pass;
static int told;
static int built_before, built; /* the page made something itself (a blob: address) */
static int gone; /* the launcher's side is closed */
static int64_t deadline;
static int64_t last_alive;
static watch_target target;
static int helper_app; /* the launcher's process */

static int64_t now_ms(void)
{
    struct timespec now = {0, 0};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void rest_ms(long ms)
{
    const struct timespec time = {ms / 1000, (ms % 1000) * 1000000};
    (void)nanosleep(&time, NULL);
}
static void rest(void) { rest_ms(HELPER_REST_MS); }

static void tell(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void tell(const char *format, ...)
{
    static char text[LINK_SIZE + 64];
    va_list arguments;
    va_start(arguments, format);
    const int length = vsnprintf(text, sizeof(text) - 1, format, arguments);
    va_end(arguments);
    if (length <= 0 || (size_t)length >= sizeof(text) - 1)
        return;
    text[length] = '\n';
    for (size_t at = 0; at < (size_t)length + 1;)
    {
        const ssize_t count = write(STDOUT_FILENO, text + at, (size_t)length + 1 - at);
        if (count <= 0)
        {
            gone = 1;
            break;
        }
        at += (size_t)count;
    }
    volatile char *wipe = text;
    for (size_t i = 0; i < sizeof(text); ++i)
        wipe[i] = 0;
    last_alive = now_ms();
}

/* The launcher's next line. 0 when it is gone or says something no line has. */
static int hear(char *line, size_t size)
{
    size_t used = 0;
    for (;;)
    {
        char c;
        if (read(STDIN_FILENO, &c, 1) != 1 || (unsigned char)c == 0 || used + 1 >= size)
        {
            gone = 1;
            return 0;
        }
        if (c == '\n')
            break;
        line[used++] = c;
    }
    line[used] = '\0';
    return 1;
}

/* Whether the launcher said something (or left). */
static int spoken_to(int wait)
{
    struct pollfd in = {STDIN_FILENO, POLLIN, 0};
    return poll(&in, 1, wait) > 0;
}

static int go_on(void)
{
    const int64_t now = now_ms();
    if (now - last_alive >= ALIVE_MS)
        tell("alive");
    return !gone && now < deadline && !spoken_to(0) && watch_same(&target);
}

static int is_wanted(const char *url)
{
    link_parts parts;
    char name[LINK_NAME];
    return wanted[0] != '\0' && link_split(url, &parts) && link_name(url, &parts, name, sizeof(name)) &&
           link_same_name(name, wanted);
}

static int on_link(void *context, const char *url)
{
    (void)context;
    if (strcmp(url, "blob:") == 0)
    {
        if (first_pass)
            built_before = 1;
        else if (!built_before && !built)
        {
            built = 1;
            tell("built");
        }
        return gone;
    }
    if (link_kind_of(url, extensions, (int64_t)time(NULL)) == LINK_NOT)
        return 0;
    const uint64_t print = link_print(url);
    for (size_t i = 0; i < seen_count; ++i)
        if (seen[i] == print)
            return 0;
    /* From before the page opened: another file's, as the browser keeps old addresses. The very file
     * asked for is told all the same; the launcher checks each. */
    if (first_pass && is_wanted(url))
        return 0;
    if (seen_count == SEEN)
        return 0;
    seen[seen_count++] = print;
    if (first_pass)
        return 0;
    tell("found %s", url);
    return ++told >= BROWSER_FOUND || gone;
}

/* "back <way>" and "bye". 0 when the helper has to exit. */
static int obey(void)
{
    char line[64];
    char said[200] = "";
    if (!hear(line, sizeof(line)) || strcmp(line, "bye") == 0)
        return 0;
    if (strncmp(line, "back ", 5) == 0)
    {
        const int way = atoi(line + 5);
        const uint32_t answer = watch_back(way, helper_app, said, sizeof(said));
        tell("did %d %u %s", way, answer, said);
    }
    return !gone;
}

int main(void)
{
    char line[LINK_NAME + 32];
    long seconds = 0;
    int valid;
    const struct timeval limit = {30, 0};
    (void)signal(SIGPIPE, SIG_IGN);
    (void)setsockopt(STDIN_FILENO, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    (void)setsockopt(STDOUT_FILENO, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    valid = hear(line, sizeof(line)) && strcmp(line, BROWSER_HELLO) == 0;
    while (valid && (valid = hear(line, sizeof(line))) != 0 && strcmp(line, "go") != 0)
    {
        if (strncmp(line, "name ", 5) == 0)
            (void)snprintf(wanted, sizeof(wanted), "%s", line + 5);
        else if (strncmp(line, "extensions ", 11) == 0)
            (void)snprintf(extensions, sizeof(extensions), "%s", line + 11);
        else if (strncmp(line, "app ", 4) == 0)
            helper_app = atoi(line + 4);
        else if (strncmp(line, "seconds ", 8) == 0)
            seconds = strtol(line + 8, NULL, 10);
        else
            valid = 0;
    }
    if (!valid || seconds < 1 || seconds > BROWSER_LONG)
    {
        watch_log("[eglantine-browser] no request arrived");
        return 1;
    }
    watch_log("[eglantine-browser] started");

    watch_reader reader = {.target = &target, .go_on = go_on, .rest = rest, .left = WATCH_FIRST_BUDGET, .found = on_link};
    int there;
    watch_remember();
    deadline = now_ms() + FIRST_PASS_MS;
    there = watch_find(&target);
    if (there == 1)
    {
        first_pass = 1;
        reader.unpaced = 1;
        (void)watch_regions(&target, watch_region, &reader);
        first_pass = 0;
        reader.unpaced = 0;
    }
    tell("note before the page: network process %s, %llu KiB read, %u reads failed",
         there == 1 ? "there" : there == 0 ? "not there" : "not to be told apart", (unsigned long long)(reader.read >> 10),
         reader.failed);
    tell("armed %u", (unsigned)seen_count);

    deadline = now_ms() + seconds * 1000;
    /* A long watch rests more between its passes, and may read more in all. */
    const int pause = seconds > BROWSER_SECONDS ? 3000 : 500;
    reader.left = WATCH_BUDGET * (uint64_t)(seconds > BROWSER_SECONDS ? BROWSER_LONG / BROWSER_SECONDS : 1) - reader.read;
    const char *over = NULL;
    unsigned passes = 0;
    int watching = 0;
    int serve = !gone;
    uint64_t read_before = 0;
    while (serve && over == NULL)
    {
        if (spoken_to(0))
        {
            serve = obey();
            continue;
        }
        if (now_ms() - last_alive >= ALIVE_MS)
            tell("alive");
        if (gone || now_ms() >= deadline)
        {
            over = "time";
            break;
        }
        there = watch_find(&target);
        if (there == -2)
            over = "twice";
        else if (there != 1)
        {
            /* Not opened yet, or the player closed it and may open it again. */
            rest_ms(200);
            continue;
        }
        if (over != NULL)
            break;
        if (passes == 0 && !watching)
        {
            watching = 1;
            tell("watching");
        }
        reader.ended = 0;
        read_before = reader.read;
        const int known = watch_regions(&target, watch_region, &reader);
        if (reader.left == 0)
            over = "budget";
        else if (told >= BROWSER_FOUND)
            over = "many";
        else if (known && !reader.ended)
        {
            if (reader.read == read_before && reader.failed > 0)
                over = "unreadable";
            else
                tell("pass %u", ++passes);
        }
        for (int waited = 0; waited < pause && !gone && !spoken_to(500); waited += 500)
            if (now_ms() - last_alive >= ALIVE_MS)
                tell("alive");
    }
    if (serve && over != NULL)
    {
        tell("note watched: %u passes, %llu KiB read, %u reads failed", passes, (unsigned long long)(reader.read >> 10),
             reader.failed);
        tell("nothing %s", over);
        while (!gone && spoken_to(AFTER_MS) && obey())
            ;
    }
    if (gone)
    {
        char said[200] = "";
        (void)watch_back(WATCH_CLOSE, helper_app, said, sizeof(said));
        watch_log("[eglantine-browser] the launcher is gone");
    }
    memset(wanted, 0, sizeof(wanted));
    watch_log("[eglantine-browser] done");
    return 0;
}
