// SPDX-License-Identifier: GPL-3.0-or-later
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
extern int sceKernelUsleep(uint32_t microseconds);
extern int sceKernelDebugOutText(int channel, const char *text);
extern int sceSystemServiceLoadExec(const char *path, const char **args);
// headless/performance.cpp: the alive record marked with how the process leaves (async-signal-safe; absent: nothing)
extern void eden_alive_mark(const char *state) __attribute__((weak));
static void alive_mark(const char *state) { if (eden_alive_mark) eden_alive_mark(state); }
// main returned: ask the system to end this title. The C library's exit() and _Exit() are not a
// way out for a native title: the kernel answers them with signal 12, so the app "crashes", the
// system writes a crash report and force-kills it (every development run ended that way, and three
// console losses followed forced kills). If the request is refused, wait to be closed as before.
__attribute__((noreturn)) void catchReturnFromMain(int status) {
    char marker[96];
    fflush(NULL);
    snprintf(marker, sizeof(marker), "EDEN_PPSA99121_MAIN_RETURN status=%d\n", status);
    sceKernelDebugOutText(0, marker);
    alive_mark("exit");
    const int refused = sceSystemServiceLoadExec("exit", NULL);
    snprintf(marker, sizeof(marker), "EDEN_PPSA99121_EXIT_REFUSED rc=%x\n", (unsigned)refused);
    sceKernelDebugOutText(0, marker);
    for (;;) sceKernelUsleep(100000);
}
// Start this app again in a fresh process: the system ends this one and runs the app's own
// executable. After a crash report was written (headless/crash_report.cpp), and for a game that
// will not stop (headless/stop_limit.h). No stdio: the caller is a helper beside a crashed or a
// stuck thread. Returns only when the system refuses.
//
// What the next start is to know (headless/player_start.h): `text`, which must stay where it is, is written to
// `path` with the time just before the restart; an empty text writes nothing.
static char carry_path[512];
static const char *carry_text;
void eden_restart_carry(const char *path, const char *text) {
    carry_text = NULL;
    if (snprintf(carry_path, sizeof(carry_path), "%s", path) < (int)sizeof(carry_path)) carry_text = text;
}
static void write_carry(void) {
    char line[96], digits[24];
    size_t length = 0, count = 0;
    if (carry_text == NULL || carry_text[0] == 0) return;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return;
    unsigned long long seconds = (unsigned long long)now.tv_sec;
    do digits[count++] = (char)('0' + seconds % 10); while ((seconds /= 10) != 0);
    while (count != 0) line[length++] = digits[--count];
    line[length++] = ' ';
    for (const char *from = carry_text; *from != 0 && length < sizeof(line) - 1; ++from) line[length++] = *from;
    line[length++] = '\n';
    const int fd = open(carry_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    (void)!write(fd, line, length);
    close(fd);
}
int eden_restart_app(void) {
    char marker[96];
    write_carry();
    sceKernelDebugOutText(0, "EDEN_PPSA99121_RESTART\n");
    alive_mark("restart");
    const int refused = sceSystemServiceLoadExec("/app0/eboot.bin", NULL);
    snprintf(marker, sizeof(marker), "EDEN_PPSA99121_RESTART_REFUSED rc=%x\n", (unsigned)refused);
    sceKernelDebugOutText(0, marker);
    return refused;
}
// End the app the way a return from main does, from any thread. Returns only when refused.
int eden_exit_app(void) {
    char marker[96];
    sceKernelDebugOutText(0, "EDEN_PPSA99121_EXIT\n");
    alive_mark("exit");
    const int refused = sceSystemServiceLoadExec("exit", NULL);
    snprintf(marker, sizeof(marker), "EDEN_PPSA99121_EXIT_REFUSED rc=%x\n", (unsigned)refused);
    sceKernelDebugOutText(0, marker);
    return refused;
}
__attribute__((noreturn)) void __assert(const char *function, const char *file,
                                      int line, const char *expression) {
    fprintf(stderr, "assertion failed: %s (%s:%d, %s)\n", expression, file, line, function);
    abort();
}
