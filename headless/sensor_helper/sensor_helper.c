/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - The sensor helper, a payload for the console's loader.
 *
 * The console refuses an app the calls for its temperatures, power draw and fan. So the app sends
 * this program to the ELF loader on loopback port 9021, which starts it outside the sandbox with the
 * connection as its standard input and output (sensor_protocol.h). Once a second it reads them and
 * writes one record. It opens no port and reads and writes no file.
 *
 * It lives as long as the app wants it: it exits when the connection closes (the app is done with
 * it, or is gone), or when the app has said nothing for SENSOR_SILENT_MS. It runs at the lowest
 * priority, and no wait in here is without a limit.
 */
#include "sensor_protocol.h"

#include <errno.h>
#include <ps5/klog.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* libkernel_sys. (Power and fan are called with three buffers, as they were found to work.) */
int sceKernelGetCpuTemperature(int *celsius);
int sceKernelGetSocSensorTemperature(int sensor, int *celsius);
long sceKernelGetCpuFrequency(void);
int sceKernelGetSocPowerConsumption(void *first, void *second, void *third);
int sceKernelGetCurrentFanDuty(void *first, void *second, void *third);

/* The app's connection: the same socket at both. */
static const int from_app = STDIN_FILENO;
static const int to_app = STDOUT_FILENO;

static int64_t now_ms(void)
{
    struct timespec now = {0, 0};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static struct sensor_record read_sensors(void)
{
    struct sensor_record now = {SENSOR_MAGIC, -1, -1, -1, -1, -1};
    static uint32_t words[3][64]; /* (more than any of the calls writes) */
    int celsius = 0;
    long hertz;
    if (sceKernelGetCpuTemperature(&celsius) == 0)
        now.cpu = celsius;
    for (int sensor = 0; sensor < 6; ++sensor)
        if (sceKernelGetSocSensorTemperature(sensor, &celsius) == 0 && celsius > now.chip)
            now.chip = celsius;
    memset(words, 0, sizeof(words));
    if (sceKernelGetSocPowerConsumption(words[0], words[1], words[2]) == 0 && words[0][0] != 0)
        now.milliwatts = (int32_t)words[0][0];
    memset(words, 0, sizeof(words));
    if (sceKernelGetCurrentFanDuty(words[0], words[1], words[2]) == 0 && words[0][0] <= 255)
        now.duty = (int32_t)words[0][0];
    hertz = sceKernelGetCpuFrequency();
    if (hertz > 0)
        now.mhz = (int32_t)(hertz / 1000000);
    return now;
}

static int read_hello(void)
{
    char hello[SENSOR_HELLO_SIZE];
    size_t got = 0;
    while (got < sizeof(hello))
    {
        const ssize_t count = read(from_app, hello + got, sizeof(hello) - got);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return 0;
        got += (size_t)count;
    }
    return memcmp(hello, SENSOR_HELLO, sizeof(hello)) == 0;
}

/* Why it ended. */
static const char *serve(void)
{
    int64_t heard = now_ms();
    int64_t due = heard;
    for (;;)
    {
        struct pollfd wait = {from_app, POLLIN, 0};
        int64_t now = now_ms();
        int ready;
        if (now - heard > SENSOR_SILENT_MS)
            return "the app says nothing";
        if (now >= due)
        {
            const struct sensor_record record = read_sensors();
            /* (A record goes whole or the app takes nothing any more.) */
            if (write(to_app, &record, sizeof(record)) != (ssize_t)sizeof(record))
                return "the app takes nothing";
            due = now + 1000;
            now = now_ms();
        }
        ready = poll(&wait, 1, due > now ? (int)(due - now) : 0);
        if (ready < 0 && errno != EINTR)
            return "poll failed";
        if (ready > 0)
        {
            char bytes[64];
            const ssize_t count = read(from_app, bytes, sizeof(bytes));
            if (count == 0 || (count < 0 && errno != EINTR))
                return "the app closed the connection";
            heard = now_ms();
        }
    }
}

int main(void)
{
    const struct timeval limit = {2, 0};
    const char *done = "no request arrived";
    char line[96] = "[eglantine-sensors] done: ";
    (void)signal(SIGPIPE, SIG_IGN);
    (void)setpriority(PRIO_PROCESS, 0, PRIO_MAX);
    (void)setsockopt(from_app, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    (void)setsockopt(to_app, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    if (read_hello())
        done = serve();
    (void)strncat(line, done, sizeof(line) - strlen(line) - 1);
    (void)klog_puts(line);
    /* The connection (standard input, output and errors) and the process itself go here. */
    for (int fd = 0; fd < 16; ++fd)
        (void)close(fd);
    _exit(0);
}
