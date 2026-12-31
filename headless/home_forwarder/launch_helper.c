/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - The launch helper of the home screen tiles, a payload for the console's loader.
 *
 * A tile's program (forwarder.c) sends this to the ELF loader on loopback port 9021. The loader
 * starts it outside the sandbox and hands it the connection as its standard input and output,
 * where it reads the tile's forward.txt and a line "go" (forward_request.h). It answers "ok",
 * waits until the tile's app has closed (and EglantinePS5, when the console is still closing it
 * to make room for the tile), and starts EglantinePS5 with --rom, the way a test tool of the author's
 * starts it for the test runs. It starts nothing but EglantinePS5.
 *
 * EglantinePS5 itself sends it with one line "open=<a tile's folder>" after making a tile: the
 * console starts an app only when everyone may read and run its files (mode 0777, owner 0, as a
 * folder copied over FTP has them), and an app may not set that on files it made (chmod and chown
 * end it). The helper sets it on the tile's own files, and on nothing else: the folder must be a
 * PPSA96000-PPSA97999 one and hold a forward.txt.
 */
#include "../app_name.h"
#include "../data_dir.h"
#include "forward_request.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#define ALREADY_RUNNING 0x8094000cu
/* A file of the app's data folder, found the first time it is asked for (data_dir.h). */
__attribute__((unused)) static const char *data_file(int which, const char *name)
{
    static char paths[3][128];
    if (!paths[which][0])
        (void)snprintf(paths[which], sizeof(paths[which]), "%s%s", eden_find_data_dir(0), name);
    return paths[which];
}
/* The tiles ShadowMountPlus has yet to take off the home screen (headless/home_tiles.h, Paths::pending). */
#ifndef PENDING_FILE
#define PENDING_FILE data_file(0, "/config/home-tiles-unregister.txt")
#endif
#define PENDING_IDS 64
/* The IDs taken off, a line each: EglantinePS5's next run asks for those no more (Paths::taken_off). A tile
 * whose name or first background is new is found again by the scan: asked for twice, it would go twice. */
#ifndef TAKEN_FILE
#define TAKEN_FILE data_file(1, "/config/home-tiles-taken-off.txt")
#endif
/* The one helper that waits for Tengu to close: its process ID and when it began. */
#ifndef PENDING_LOCK
#define PENDING_LOCK data_file(2, "/config/home-tiles-unregister.lock")
#endif
/* How long it waits at most. What is left then stays marked in home-tiles.txt, and the next
 * start of EglantinePS5 hands it to a new helper. */
#ifndef PENDING_SECONDS
#define PENDING_SECONDS (2 * 3600)
#endif
#define NO_APP 0xffffffffu

typedef struct login_users
{
    int user_id[4];
} login_users;

typedef struct notification
{
    uint8_t reserved[45];
    char message[3075];
} notification;

extern uint32_t sceLncUtilGetAppIdOfRunningBigApp(void);
extern int sceLncUtilGetAppTitleId(uint32_t app_id, char *title_id);
extern int sceLncUtilLaunchApp(const char *title_id, const char *argv[], forward_launch_param *param);
extern int sceSystemServiceLaunchApp(const char *title_id, const char *argv[], forward_launch_param *param);
extern int sceUserServiceInitialize(void *param);
extern int sceUserServiceGetForegroundUser(int *user_id);
extern int sceUserServiceGetLoginUserIdList(login_users *list);
extern int sceKernelSendNotificationRequest(int device, void *request, size_t size, int blocking);
extern int sceKernelUsleep(unsigned int microseconds);
extern int klog_puts(const char *text);

static void log_line(const char *what, const char *text, uint32_t code)
{
    char line[256];
    (void)snprintf(line, sizeof(line), "[eglantine-forward] %s %s 0x%08x", what, text, code);
    (void)klog_puts(line);
}

static void notify(const char *message)
{
    static notification request;
    memset(&request, 0, sizeof(request));
    (void)snprintf(request.message, sizeof(request.message), "%s", message);
    (void)sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

/* Whether the application the console runs is this title. */
static int running(const char *title)
{
    char name[32] = {0};
    const uint32_t app = sceLncUtilGetAppIdOfRunningBigApp();
    if (app == NO_APP || app == 0 || sceLncUtilGetAppTitleId(app, name) != 0)
        return 0;
    return strncmp(name, title, 9) == 0;
}

/* Waits while the title runs, at most `seconds`. 1 when it is gone. */
static int wait_gone(const char *title, int seconds)
{
    for (int tenth = 0; tenth < seconds * 10; ++tenth)
    {
        if (!running(title))
            return 1;
        (void)sceKernelUsleep(100000);
    }
    return !running(title);
}

static int login_user(void)
{
    login_users users;
    memset(&users, 0xff, sizeof(users));
    if (sceUserServiceGetLoginUserIdList(&users) != 0)
        return -1;
    for (int index = 0; index < 4; ++index)
        if (users.user_id[index] >= 0)
            return users.user_id[index];
    return -1;
}

/* Starts EglantinePS5 with the game. Which call and which user a console takes differs (etaHEN's
 * launcher: sceLncUtilLaunchApp as the foreground user; AirPSX: sceSystemServiceLaunchApp as a
 * logged-in one), so each is tried, and the console is asked which application runs rather than
 * the return code trusted alone. The last code when none worked, 0 when it runs. */
static uint32_t start(const forward_request *request)
{
    static char rom_argument[FORWARD_ROM + 8];
    const char *argv[3];
    int foreground = -1;
    uint32_t code = 0xffffffffu;
    forward_arguments(request, rom_argument, sizeof(rom_argument), argv);
    if (sceUserServiceGetForegroundUser(&foreground) != 0)
        foreground = -1;
    const int login = login_user();
    const struct
    {
        const char *name;
        int (*call)(const char *, const char *[], forward_launch_param *);
        int user;
        unsigned long long check_flag;
    } attempts[] = {
        {"lncUtil/foreground", sceLncUtilLaunchApp, foreground, 0},
        {"lncUtil/login", sceLncUtilLaunchApp, login, 0},
        {"systemService/login", sceSystemServiceLaunchApp, login, 0},
        {"lncUtil/login+skipCheck", sceLncUtilLaunchApp, login, 1},
    };
    for (size_t index = 0; index < sizeof(attempts) / sizeof(attempts[0]); ++index)
    {
        forward_launch_param param;
        if (attempts[index].user < 0)
            continue;
        memset(&param, 0, sizeof(param));
        param.size = (unsigned int)sizeof(param);
        param.user_id = attempts[index].user;
        param.check_flag = attempts[index].check_flag;
        code = (uint32_t)attempts[index].call(request->app, argv, &param);
        log_line("launch", attempts[index].name, code);
        for (int tenth = 0; tenth < 50; ++tenth)
        {
            if (running(request->app))
                return 0;
            if (code != 0 && code != ALREADY_RUNNING && tenth >= 10)
                break;
            (void)sceKernelUsleep(100000);
        }
    }
    return code == 0 ? 0xffffffffu : code;
}

/* "open=<folder>": the rights of a tile's folder and files. 1 when the eboot can be run by all. */
static int open_tile(const char *text, size_t length)
{
    static const char *const names[] = {"", "/sce_sys", "/sce_module", "/forward.txt", "/eboot.bin",
                                        "/forward-launch.elf", "/sce_module/libc.prx",
                                        "/sce_sys/param.json", "/sce_sys/icon0.png", "/sce_sys/pic0.dds"};
    char folder[FORWARD_ROM];
    char path[FORWARD_ROM + 32];
    struct stat info;
    size_t size = 0;
    const char *name;
    while (5 + size < length && text[5 + size] != '\n' && text[5 + size] != '\r')
        ++size;
    if (size == 0 || size >= sizeof(folder) || text[5] != '/')
        return 0;
    memcpy(folder, text + 5, size);
    folder[size] = '\0';
    if (strstr(folder, "..") != NULL)
        return 0;
    /* The folder's own name: PPSA96xxx or PPSA97xxx, alone or followed by " - name". */
    name = strrchr(folder, '/') + 1;
    if (strlen(name) < 9 || memcmp(name, "PPSA9", 5) != 0 || (name[5] != '6' && name[5] != '7') ||
        (name[9] != '\0' && memcmp(name + 9, " - ", 3) != 0))
        return 0;
    for (int digit = 6; digit < 9; ++digit)
        if (name[digit] < '0' || name[digit] > '9')
            return 0;
    (void)snprintf(path, sizeof(path), "%s/forward.txt", folder);
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode))
        return 0;
    for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); ++index)
    {
        (void)snprintf(path, sizeof(path), "%s%s", folder, names[index]);
        if (stat(path, &info) != 0)
            continue; /* (not every tile has a background) */
        if (chmod(path, 0777) != 0)
            log_line("chmod failed", path, 0);
        (void)chown(path, 0, 0); /* best effort: the mode is what decides */
    }
    (void)snprintf(path, sizeof(path), "%s/eboot.bin", folder);
    log_line("opened", folder, stat(path, &info) == 0 ? (uint32_t)(info.st_mode & 07777) : 0xffffffffu);
    return stat(path, &info) == 0 && (info.st_mode & 0555) == 0555;
}

/* One POST of a JSON object to ShadowMountPlus on the console itself. The HTTP status; -1 without an answer. */
static int post(int port, const char *route, const char *body)
{
    char message[512];
    char answer[64] = {0};
    struct sockaddr_in address;
    struct timeval wait = {5, 0};
    size_t got = 0;
    const int length = snprintf(message, sizeof(message),
                                "POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
                                route, (unsigned)strlen(body), body);
    int fd;
    if (length <= 0 || (size_t)length >= sizeof(message))
        return -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (const struct sockaddr *)&address, sizeof(address)) == 0 &&
        write(fd, message, (size_t)length) == length)
    {
        while (got < 12)
        {
            const ssize_t count = read(fd, answer + got, sizeof(answer) - 1 - got);
            if (count <= 0)
                break;
            got += (size_t)count;
        }
    }
    (void)close(fd);
    /* "HTTP/1.1 200 ..." */
    return got >= 12 && memcmp(answer, "HTTP/", 5) == 0 ? atoi(answer + 9) : -1;
}

/* What a helper did, for its last line in the kernel log. */
static const char *done = "nothing to do";

/* Whether another helper is the one that waits: PENDING_LOCK names a process that is alive and
 * began less than the longest wait ago. Otherwise this one takes the lock. */
static int another_waits(void)
{
    char text[64] = {0};
    long pid = 0;
    long long began = 0;
    int length;
    int file = open(PENDING_LOCK, O_RDONLY);
    if (file >= 0)
    {
        const ssize_t count = read(file, text, sizeof(text) - 1);
        (void)close(file);
        if (count > 0 && sscanf(text, "%ld %lld", &pid, &began) == 2 && pid > 0 && pid != (long)getpid() &&
            kill((pid_t)pid, 0) == 0 && (long long)time(NULL) - began < PENDING_SECONDS + 600 &&
            (long long)time(NULL) >= began)
            return 1;
        (void)unlink(PENDING_LOCK); /* left behind by a helper that is gone */
    }
    file = open(PENDING_LOCK, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (file < 0)
        return 1; /* another helper took it this very moment */
    length = snprintf(text, sizeof(text), "%ld %lld\n", (long)getpid(), (long long)time(NULL));
    (void)write(file, text, (size_t)length);
    (void)close(file);
    return 0;
}

/* The list as it is now: EglantinePS5 writes it again when more tiles are waiting, and the one
 * helper that waits reads it at every look. Returns how many IDs, -1 without a file. */
/* A tile's folder, as the app made it: /data/homebrew/PPSA96xxx or PPSA97xxx (" - name" after it)
 * holding forward.txt, no "..". */
static int tile_folder(const char *folder)
{
    const char *name;
    char path[FORWARD_ROM + 32];
    struct stat info;
    if (folder[0] != '/' || strstr(folder, "..") != NULL || strncmp(folder, "/data/homebrew/", 15) != 0)
        return 0;
    name = strrchr(folder, '/') + 1;
    if (strlen(name) < 9 || memcmp(name, "PPSA9", 5) != 0 || (name[5] != '6' && name[5] != '7') ||
        (name[9] != '\0' && memcmp(name + 9, " - ", 3) != 0))
        return 0;
    for (int digit = 6; digit < 9; ++digit)
        if (name[digit] < '0' || name[digit] > '9')
            return 0;
    (void)snprintf(path, sizeof(path), "%s/forward.txt", folder);
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

/* Deletes a tile's folder: the files the app writes there, then the folders. */
static void remove_tile(const char *folder)
{
    static const char *const files[] = {"/sce_sys/param.json", "/sce_sys/icon0.png", "/sce_sys/pic0.dds",
                                        "/sce_sys/pic0.dds.new", "/sce_module/libc.prx",
                                        "/forward-launch.elf", "/eboot.bin", "/forward.txt"};
    static const char *const folders[] = {"/sce_sys", "/sce_module", ""};
    char path[FORWARD_ROM + 32];
    struct stat info;
    if (!tile_folder(folder))
        return;
    for (size_t index = 0; index < sizeof(files) / sizeof(files[0]); ++index)
    {
        (void)snprintf(path, sizeof(path), "%s%s", folder, files[index]);
        (void)unlink(path);
    }
    for (size_t index = 0; index < sizeof(folders) / sizeof(folders[0]); ++index)
    {
        (void)snprintf(path, sizeof(path), "%s%s", folder, folders[index]);
        (void)rmdir(path);
    }
    log_line("removed", folder, stat(folder, &info) == 0 ? 1u : 0u);
}

static void note_taken_off(const char *id)
{
    FILE *file = fopen(TAKEN_FILE, "ab");
    if (file == NULL)
        return;
    (void)fprintf(file, "%s\n", id);
    (void)fclose(file);
}

static char pending_folders[PENDING_IDS][FORWARD_ROM];

static int read_pending(char ids[PENDING_IDS][10], int *port)
{
    static char text[2048];
    int count = 0;
    size_t length;
    FILE *file = fopen(PENDING_FILE, "rb");
    if (file == NULL)
        return -1;
    length = fread(text, 1, sizeof(text) - 1, file);
    (void)fclose(file);
    text[length] = '\0';
    for (char *line = strtok(text, "\r\n"); line != NULL; line = strtok(NULL, "\r\n"))
    {
        if (memcmp(line, "port=", 5) == 0 && atoi(line + 5) > 0 && atoi(line + 5) < 65536)
            *port = atoi(line + 5);
        /* Only the tiles' own IDs: PPSA96000 to PPSA97999. */
        /* "ID", or "ID<TAB>folder" for a tile whose folder goes once it is off the home screen. */
        else if (strlen(line) >= 9 && (line[9] == '\0' || line[9] == '\t') && memcmp(line, "PPSA9", 5) == 0 &&
                 (line[5] == '6' || line[5] == '7') && line[6] >= '0' && line[6] <= '9' && line[7] >= '0' &&
                 line[7] <= '9' && line[8] >= '0' && line[8] <= '9' && count < PENDING_IDS)
        {
            pending_folders[count][0] = '\0';
            if (line[9] == '\t' && strlen(line + 10) < FORWARD_ROM)
                (void)snprintf(pending_folders[count], FORWARD_ROM, "%s", line + 10);
            memcpy(ids[count], line, 9);
            ids[count][9] = '\0';
            ++count;
        }
    }
    return count;
}

/* Takes the tiles listed in PENDING_FILE off the home screen: ShadowMountPlus refuses that while
 * an app is open (409), so this waits until EglantinePS5 has closed (a look every 5 s, two hours
 * at most), then asks for each (again while it says busy), and for a scan at the end. One helper
 * waits at a time; it ends as soon as the list is done or the time is up. */
static int unregister_tiles(void)
{
    static char ids[PENDING_IDS][10];
    static char taken_off[PENDING_IDS][10];
    int taken = 0;
    int port = 10101;
    int result = 1;
    const time_t began = time(NULL);
    if (read_pending(ids, &port) <= 0)
    {
        done = "no tiles to take off the home screen";
        return 1;
    }
    if (another_waits())
    {
        done = "another helper already waits for Tengu to close and has the list";
        return 0;
    }
    log_line("unregister:", "waiting for Tengu to close", 0);
    (void)sceUserServiceInitialize(NULL);
    done = "Tengu stayed open for two hours; the tiles are taken off after its next start";
    while (time(NULL) - began < PENDING_SECONDS && time(NULL) >= began)
    {
        int count;
        int left = 0;
        if (running(FORWARD_APP))
        {
            (void)sceKernelUsleep(5000000);
            continue;
        }
        /* Read again each time: the app withdraws the list (or a tile in it) when the game is
         * turned back on meanwhile. */
        count = read_pending(ids, &port);
        if (count <= 0)
        {
            done = "the list was withdrawn (turned back on); nothing to take off";
            result = 0;
            break;
        }
        for (int index = 0; index < count; ++index)
        {
            char body[48];
            int status;
            int already = 0;
            for (int other = 0; other < taken; ++other)
                already = already || memcmp(taken_off[other], ids[index], 10) == 0;
            if (already)
                continue;
            (void)snprintf(body, sizeof(body), "{\"title_id\":\"%s\"}", ids[index]);
            status = post(port, "/api/v1/games/uninstall", body);
            log_line("unregister", ids[index], (uint32_t)status);
            /* Done, or it has no such title. Busy and no answer: again in a moment. */
            if ((status == 200 || status == 404) && taken < PENDING_IDS)
            {
                memcpy(taken_off[taken++], ids[index], 10);
                if (pending_folders[index][0] != '\0')
                    remove_tile(pending_folders[index]);
                note_taken_off(ids[index]);
            }
            else
                ++left;
        }
        if (left == 0)
        {
            log_line("unregister", "scan", (uint32_t)post(port, "/api/v1/scan", "{}"));
            done = "the tiles are off the home screen";
            result = 0;
            break;
        }
        (void)sceKernelUsleep(5000000);
    }
    (void)unlink(PENDING_FILE);
    (void)unlink(PENDING_LOCK);
    return result;
}

static int run(void)
{
    static char text[FORWARD_TEXT + 8];
    forward_request request;
    size_t length = 0;
    int complete = 0;
    struct timeval wait = {10, 0};
    (void)signal(SIGPIPE, SIG_IGN);
    (void)setsockopt(STDIN_FILENO, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    while (!complete && length < FORWARD_TEXT + 4)
    {
        const ssize_t count = read(STDIN_FILENO, text + length, FORWARD_TEXT + 4 - length);
        if (count <= 0)
            break;
        length += (size_t)count;
        complete = length >= 4 && memcmp(text + length - 4, "\ngo\n", 4) == 0;
    }
    log_line("request", complete ? (memcmp(text, "open=", 5) == 0 ? "open" : memcmp(text, "unregister=", 11) == 0 ?
                                    "unregister" : "start a game") : "none arrived", (uint32_t)length);
    /* The tiles to take off the home screen are in a file: that is done as well when the request
     * did not arrive (the app only waits for the answer to know). */
    if (!complete || (length > 11 && memcmp(text, "unregister=", 11) == 0))
    {
        (void)write(STDOUT_FILENO, complete ? "ok\n" : "no\n", 3);
        /* The app has its answer: the connection is given back before the wait. */
        (void)close(STDIN_FILENO);
        (void)close(STDOUT_FILENO);
        return unregister_tiles();
    }
    if (complete && length > 5 && memcmp(text, "open=", 5) == 0)
    {
        const int opened = open_tile(text, length - 3);
        (void)write(STDOUT_FILENO, opened ? "ok\n" : "no\n", 3);
        done = opened ? "a tile's rights set" : "a tile's rights not set";
        return opened ? 0 : 1;
    }
    if (!complete || !forward_parse(text, length - 3, &request))
    {
        (void)write(STDOUT_FILENO, "no\n", 3);
        done = "a request that is not a tile's";
        return 1;
    }
    (void)write(STDOUT_FILENO, "ok\n", 3);
    (void)close(STDIN_FILENO);
    (void)close(STDOUT_FILENO);
    (void)sceUserServiceInitialize(NULL);
    log_line("tile", request.id[0] ? request.id : "?", 0);
    /* The tile's app closes itself once it has the answer. */
    if (request.id[0] != '\0')
        (void)wait_gone(request.id, 20);
    /* The console closed EglantinePS5 for the tile when it was open: that may still be going on,
     * and arguments only reach a new process. */
    if (!wait_gone(request.app, 45))
    {
        notify(EDEN_APP_NAME " is still closing. Open the game's tile again in a moment.");
        done = "Tengu did not close in time, the game was not started";
        return 1;
    }
    uint32_t code = start(&request);
    if (code == ALREADY_RUNNING)
    {
        /* Not gone after all: once more when it is. */
        (void)wait_gone(request.app, 20);
        code = start(&request);
    }
    if (code != 0)
    {
        char message[160];
        (void)snprintf(message, sizeof(message),
                       EDEN_APP_NAME " could not be started from the home screen (0x%08x). Start the game from "
                       EDEN_APP_NAME ".", code);
        notify(message);
        done = "the game could not be started";
        return 1;
    }
    done = "the game is starting";
    return 0;
}

/* Every run ends here as soon as its job is done or cannot be done: its last line in the kernel
 * log, the connection and its files closed, and the process gone (its memory with it). */
int main(void)
{
    char line[200];
    const int code = run();
    (void)snprintf(line, sizeof(line), "[eglantine-forward] done: %s, exiting", done);
    (void)klog_puts(line);
    for (int fd = 0; fd < 16; ++fd)
        (void)close(fd);
    _exit(code);
}
