/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - A home screen tile's program (docs/FORWARDER.md).
 *
 * Every tile's eboot.bin is this one program. It reads which game its tile stands for from
 * /app0/forward.txt, hands that to the launch helper through the console's ELF loader (a title
 * cannot start another one itself: the helper runs outside the sandbox and can), and closes: the
 * helper starts EglantinePS5 with --rom once this app is gone. Without a loader it asks the
 * system directly, which a console may allow, and says so in a notification when nothing worked.
 *
 * It draws nothing: the console shows the tile's launch picture for the second it runs.
 */
#include "../app_name.h"
#include "forward_request.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

int sceKernelOpen(const char *path, int flags, mode_t mode);
int sceKernelClose(int descriptor);
int64_t sceKernelRead(int descriptor, void *buffer, size_t length);
int sceKernelUsleep(unsigned int microseconds);
int sceKernelSendNotificationRequest(int device, void *request, size_t size, int blocking);
int sceNetConnect(int socket, const void *address, uint32_t address_length);
int sceNetSend(int socket, const void *data, size_t length, int flags);
int sceNetRecv(int socket, void *data, size_t length, int flags);
int sceNetSetsockopt(int socket, int level, int option, const void *value, uint32_t size);
int sceNetSocket(const char *name, int domain, int type, int protocol);
int sceNetSocketClose(int socket);
int sceSystemServiceLoadExec(const char *path, char *const argv[]);

typedef struct net_address
{
    uint8_t length;
    uint8_t family;
    uint16_t port;
    uint32_t address;
    uint16_t virtual_port;
    uint8_t zero[6];
} net_address;

typedef struct notification
{
    uint8_t reserved[45];
    char message[3075];
} notification;

static void notify(const char *message)
{
    static notification request;
    memset(&request, 0, sizeof(request));
    (void)snprintf(request.message, sizeof(request.message), "%s", message);
    (void)sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

static size_t read_file(const char *path, char *data, size_t capacity)
{
    size_t length = 0;
    const int file = sceKernelOpen(path, O_RDONLY, 0);
    if (file < 0)
        return 0;
    while (length < capacity)
    {
        const int64_t count = sceKernelRead(file, data + length, capacity - length);
        if (count <= 0)
            break;
        length += (size_t)count;
    }
    (void)sceKernelClose(file);
    return length;
}

static int send_all(int socket, const void *data, size_t size)
{
    size_t done = 0;
    while (done < size)
    {
        const int moved = sceNetSend(socket, (const char *)data + done, size - done, 0);
        if (moved <= 0)
            return 0;
        done += (size_t)moved;
    }
    return 1;
}

/* The helper to the loader, then the request; 1 when all of it was sent. The loader reads
 * the program up to the end of its section table and gives the rest of the connection to the
 * program as its standard input and output (headless/update_check/self_update_ps5.c). */
static int hand_over(const char *text, size_t length)
{
    static unsigned char buffer[65536];
    const int io_timeout_us = 15000000;
    const int connect_timeout_us = 3000000;
    const uint16_t port = FORWARD_LOADER_PORT;
    const net_address address = {sizeof(net_address), 2, (uint16_t)((port << 8) | (port >> 8)),
                                 0x0100007f,          0, {0}};
    static char answer[1024];
    size_t answered = 0;
    int sent = 0;
    int socket;
    const int program = sceKernelOpen("/app0/forward-launch.elf", O_RDONLY, 0);
    if (program < 0)
        return 0;
    socket = sceNetSocket("eglantine_forward", 2, 1, 6);
    if (socket >= 0 &&
        sceNetSetsockopt(socket, 0xffff, 0x1105, &io_timeout_us, sizeof(io_timeout_us)) >= 0 &&
        sceNetSetsockopt(socket, 0xffff, 0x1106, &io_timeout_us, sizeof(io_timeout_us)) >= 0 &&
        sceNetSetsockopt(socket, 0xffff, 0x1109, &connect_timeout_us, sizeof(connect_timeout_us)) >= 0 &&
        sceNetConnect(socket, &address, sizeof(address)) >= 0)
    {
        sent = 1;
        for (;;)
        {
            const int64_t count = sceKernelRead(program, buffer, sizeof(buffer));
            if (count == 0)
                break;
            if (count < 0 || !send_all(socket, buffer, (size_t)count))
            {
                sent = 0;
                break;
            }
        }
        sent = sent && send_all(socket, text, length) &&
               send_all(socket, "\ngo\n", 4);
        /* Its answer, only to stay until it is at work: a loader may put words of its own before it. */
        while (sent && answered < sizeof(answer) - 1 && strstr(answer, "ok\n") == NULL)
        {
            const int count = sceNetRecv(socket, answer + answered, sizeof(answer) - 1 - answered, 0);
            if (count <= 0)
                break;
            answered += (size_t)count;
        }
    }
    (void)sceKernelClose(program);
    if (socket >= 0)
        (void)sceNetSocketClose(socket);
    /* All of it sent: the helper has the request, starts the app and says itself when it cannot. (Taken for a failure when
       the answer was not "ok" alone, the tile once went on to a call this console does not have, and crashed.) */
    return sent;
}

int main(void)
{
    static char text[FORWARD_TEXT + 1];
    forward_request request;
    const size_t length = read_file("/app0/forward.txt", text, FORWARD_TEXT);
    if (length == 0 || !forward_parse(text, length, &request))
        notify(EDEN_APP_NAME ": this tile does not say which game it starts. Add the game to the home screen again "
               "from " EDEN_APP_NAME ".");
    else if (!hand_over(text, length))
        notify(EDEN_APP_NAME ": the game could not be started. The console's ELF loader (port 9021) did not answer. "
               "Start the game from " EDEN_APP_NAME ".");
    /* The launch picture has a moment to settle before this app is gone again. */
    (void)sceKernelUsleep(1000000);
    (void)sceSystemServiceLoadExec("exit", NULL);
    return 0;
}
