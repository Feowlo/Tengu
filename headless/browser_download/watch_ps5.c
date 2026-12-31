/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - The browser helper's console side: finding and reading the browser's network
 * process, closing the browser, and having the launcher back in front. See watch.h.
 *
 * Finding the one network process, asking again who it is before every read, and which of its
 * memory is looked at are adapted from browser_platform.c of Orbit Store by saawant12
 * (https://github.com/saawant12/orbit-store-ps5), as carried by PS5 React - created by half144 and
 * PS5 React contributors (https://github.com/half144/ps5-react); see LICENSE-ATTRIBUTION.
 * Closing the browser and going back are EglantinePS5's own: neither project does it.
 *
 * It never writes to a process, attaches to one or sends one a signal.
 */
#include "watch.h"

#include "browser_metadata.h"

#include <ps5/kernel.h>
#include <sys/types.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

#define METADATA_MOST (4u << 20)
#define APPS 256

/* As the payload SDK's samples/ps has it. */
typedef struct app_info
{
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
    char room[64]; /* ours: a later console may fill in more */
} app_info;

/* As ../home_forwarder/forward_request.h has it. */
typedef struct launch_param
{
    unsigned int size;
    int user_id;
    unsigned int app_opt;
    unsigned long long crash_report;
    unsigned long long check_flag;
} launch_param;

extern int sceKernelGetAppInfo(int pid, app_info *info);
extern uint32_t sceLncUtilGetAppIdOfRunningBigApp(void);
extern uint32_t sceLncUtilKillApp(uint32_t app_id);
extern int sceLncUtilLaunchApp(const char *title_id, const char *argv[], launch_param *param);
extern int sceSystemServiceLaunchApp(const char *title_id, const char *argv[], launch_param *param);
extern int sceUserServiceInitialize(void *param);
extern int sceUserServiceGetForegroundUser(int *user_id);
extern int klog_puts(const char *text);

void watch_log(const char *line) { (void)klog_puts(line); }

static int ask(void *context, void *bytes, size_t *size) { return sysctl((int *)context, 4, bytes, size, NULL, 0); }

static void *query(int kind, int pid, size_t *size)
{
    int mib[4] = {CTL_KERN, KERN_PROC, kind, pid};
    return browser_metadata_snapshot(ask, mib, METADATA_MOST, size);
}

/* The next record of a process list: they say their own length. 0 at the end, -1 for a broken one. */
static int next_process(const unsigned char *bytes, size_t size, size_t *at, struct kinfo_proc *entry)
{
    int length = 0;
    if (*at >= size)
        return 0;
    if (size - *at < sizeof(length))
        return -1;
    memcpy(&length, bytes + *at, sizeof(length));
    if (length < (int)(offsetof(struct kinfo_proc, ki_comm) + sizeof(entry->ki_comm)) || (size_t)length > size - *at)
        return -1;
    memset(entry, 0, sizeof(*entry));
    memcpy(entry, bytes + *at, (size_t)length < sizeof(*entry) ? (size_t)length : sizeof(*entry));
    *at += (size_t)length;
    return 1;
}

static int network_name(const char *name)
{
    return strcmp(name, "SceNKNetworkProcess") == 0 || strcmp(name, "SceNKNetworkProc") == 0;
}

int watch_find(watch_target *target)
{
    size_t size = 0;
    size_t at = 0;
    int count = 0;
    int got;
    struct kinfo_proc entry;
    unsigned char *bytes = query(KERN_PROC_PROC, 0, &size);
    memset(target, 0, sizeof(*target));
    if (bytes == NULL)
        return -1;
    while ((got = next_process(bytes, size, &at, &entry)) == 1)
    {
        entry.ki_comm[sizeof(entry.ki_comm) - 1] = '\0';
        if (entry.ki_pid <= 0 || entry.ki_pid == getpid() || !network_name(entry.ki_comm))
            continue;
        if (++count > 1)
            break;
        target->pid = entry.ki_pid;
        target->seconds = entry.ki_start.tv_sec;
        target->microseconds = entry.ki_start.tv_usec;
        (void)snprintf(target->name, sizeof(target->name), "%s", entry.ki_comm);
    }
    free(bytes);
    return got < 0 ? -1 : count > 1 ? -2 : count;
}

int watch_same(const watch_target *target)
{
    size_t size = 0;
    size_t at = 0;
    struct kinfo_proc entry;
    unsigned char *bytes = target->pid > 0 ? query(KERN_PROC_PID, target->pid, &size) : NULL;
    const int same = bytes != NULL && next_process(bytes, size, &at, &entry) == 1 && entry.ki_pid == target->pid &&
                     entry.ki_start.tv_sec == target->seconds && entry.ki_start.tv_usec == target->microseconds &&
                     strncmp(entry.ki_comm, target->name, sizeof(target->name) - 1) == 0;
    free(bytes);
    return same;
}

int watch_read(const watch_target *target, uint64_t address, void *bytes, size_t length)
{
    return kernel_proc_copyout(target->pid, (intptr_t)address, bytes, length);
}

int watch_regions(const watch_target *target, int (*each)(void *, uint64_t, uint64_t), void *context)
{
    size_t size = 0;
    int whole = 1;
    unsigned char *bytes = watch_same(target) ? query(KERN_PROC_VMMAP, target->pid, &size) : NULL;
    if (bytes == NULL)
        return 0;
    for (size_t at = 0; at < size;)
    {
        struct kinfo_vmentry entry;
        int length = 0;
        if (size - at < sizeof(length))
        {
            whole = 0;
            break;
        }
        memcpy(&length, bytes + at, sizeof(length));
        if (length < (int)offsetof(struct kinfo_vmentry, kve_path) + 1 || (size_t)length > size - at)
        {
            whole = 0;
            break;
        }
        memset(&entry, 0, sizeof(entry));
        memcpy(&entry, bytes + at, (size_t)length < sizeof(entry) ? (size_t)length : sizeof(entry));
        at += (size_t)length;
        if ((entry.kve_type == KVME_TYPE_DEFAULT || entry.kve_type == KVME_TYPE_SWAP) &&
            (entry.kve_protection & KVME_PROT_READ) && (entry.kve_protection & KVME_PROT_WRITE) &&
            !(entry.kve_protection & KVME_PROT_EXEC) && !(entry.kve_flags & KVME_FLAG_NOCOREDUMP) &&
            entry.kve_path[0] == '\0' && entry.kve_start >= 0x4000 && entry.kve_start < entry.kve_end &&
            entry.kve_end <= INT64_MAX && !each(context, entry.kve_start, entry.kve_end))
            break;
    }
    free(bytes);
    return whole;
}

/* ---- closing the browser, and back to the launcher ------------------------------------------ */

static uint32_t apps_before[APPS];
static size_t apps_before_count;
static int remembered;

static int was_there(uint32_t app)
{
    for (size_t i = 0; i < apps_before_count; ++i)
        if (apps_before[i] == app)
            return 1;
    return 0;
}

/* The application a process belongs to: 0 for the console's own processes, and when it is not said. */
static uint32_t app_of(int pid, char title[16])
{
    app_info info;
    memset(&info, 0, sizeof(info));
    title[0] = '\0';
    if (sceKernelGetAppInfo(pid, &info) != 0 || info.app_id == 0xffffffffu)
        return 0;
    (void)snprintf(title, 16, "%.9s", info.title_id);
    for (char *at = title; *at != '\0'; ++at)
        if (!link_letter(*at) && !link_digit(*at))
            *at = '?';
    return info.app_id;
}

void watch_remember(void)
{
    size_t size = 0;
    size_t at = 0;
    int got = -1;
    struct kinfo_proc entry;
    char title[16];
    unsigned char *bytes = query(KERN_PROC_PROC, 0, &size);
    apps_before_count = 0;
    while (bytes != NULL && (got = next_process(bytes, size, &at, &entry)) == 1)
    {
        const uint32_t app = app_of(entry.ki_pid, title);
        if (app == 0 || was_there(app))
            continue;
        if (apps_before_count == APPS)
        {
            got = -1;
            break;
        }
        apps_before[apps_before_count++] = app;
    }
    free(bytes);
    remembered = got == 0; /* without the whole list nothing is ever closed */
}

/* The browser's own application, when it may be closed: the one the network process belongs to, not
 * there before the page was opened, not ours, and one of the console's own (NPXS). 0 with why. */
static uint32_t browser_app(int ours, char *said, size_t size)
{
    watch_target target;
    char title[16];
    char own[16];
    if (!remembered)
    {
        (void)snprintf(said, size, "not closed: the applications from before are not known");
        return 0;
    }
    if (watch_find(&target) != 1)
    {
        (void)snprintf(said, size, "not closed: no single network process");
        return 0;
    }
    const uint32_t app = app_of(target.pid, title);
    const char *why = app == 0                              ? "the network process belongs to no application"
                      : app == app_of(ours, own)            ? "it belongs to the launcher"
                      : was_there(app)                      ? "it was open before"
                      : strncmp(title, "NPXS", 4) != 0      ? "it is not one of the console's own"
                                                            : NULL;
    if (why != NULL)
    {
        (void)snprintf(said, size, "not closed: %s (application %u %s)", why, app, title);
        return 0;
    }
    (void)snprintf(said, size, "browser application %u %s", app, title);
    return app;
}

uint32_t watch_back(int way, int ours, char *said, size_t size)
{
    if (way == WATCH_CLOSE)
    {
        const uint32_t app = browser_app(ours, said, size);
        if (app == 0)
            return 0xffffffffu;
        const uint32_t answer = sceLncUtilKillApp(app);
        int tenth = 0;
        for (; tenth < 30; ++tenth)
        {
            watch_target target;
            if (watch_find(&target) == 0)
                break;
            (void)usleep(100000);
        }
        const size_t used = strlen(said);
        (void)snprintf(said + used, size - used, tenth < 30 ? ", gone after %d ms" : ", still there after %d ms", tenth * 100);
        return answer;
    }
    if (way == WATCH_LAUNCH || way == WATCH_LAUNCH_LATER)
    {
        char title[16];
        int user = -1;
        launch_param param;
        const uint32_t app = app_of(ours, title);
        if (app == 0 || strncmp(title, "PPSA", 4) != 0 || strlen(title) != 9)
        {
            (void)snprintf(said, size, "the launcher's own title is not known");
            return 0xffffffffu;
        }
        (void)sceUserServiceInitialize(NULL);
        if (sceUserServiceGetForegroundUser(&user) != 0 || user < 0)
        {
            (void)snprintf(said, size, "no user is in front");
            return 0xffffffffu;
        }
        memset(&param, 0, sizeof(param));
        param.size = (unsigned int)sizeof(param);
        param.user_id = user;
        const char *argv[1] = {NULL};
        const uint32_t before = sceLncUtilGetAppIdOfRunningBigApp();
        const uint32_t answer = (uint32_t)(way == WATCH_LAUNCH ? sceLncUtilLaunchApp(title, argv, &param)
                                                               : sceSystemServiceLaunchApp(title, argv, &param));
        (void)snprintf(said, size, "%s application %u, big application %u before and %u after", title, app, before,
                       sceLncUtilGetAppIdOfRunningBigApp());
        return answer;
    }
    (void)snprintf(said, size, "no such way");
    return 0xffffffffu;
}
