// ps5-native-app-boilerplate - The self-update helper, a payload for the console's loader.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The app sends this program to the payload loader (loopback port 9021). The
// loader starts it and hands it the same connection as its standard input and
// output, where it speaks self_update_protocol.h. It stays alive after the
// app has closed, which is when it puts the new files in place.
#include "../data_dir.h"
#include "../home_forwarder/forward_request.h"
#include "reopen.hpp"
#include "updater.hpp"
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>

extern "C"
{
    int sceKernelSendNotificationRequest(int device, void *request, std::size_t size, int blocking);
    int klog_puts(const char *text);
    std::uint32_t sceLncUtilGetAppIdOfRunningBigApp(void);
    int sceLncUtilGetAppTitleId(std::uint32_t app_id, char *title_id);
    int sceLncUtilLaunchApp(const char *title_id, const char *argv[], forward_launch_param *param);
    int sceSystemServiceLaunchApp(const char *title_id, const char *argv[], forward_launch_param *param);
    int sceUserServiceInitialize(void *param);
    int sceUserServiceGetForegroundUser(int *user_id);
}

namespace
{
struct NotificationRequest
{
    std::uint8_t reserved[45];
    char message[3075];
};

void notify(const std::string &message)
{
    static NotificationRequest request;
    std::memset(&request, 0, sizeof(request));
    std::snprintf(request.message, sizeof(request.message), "%s", message.c_str());
    (void)sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

std::string running_title()
{
    char name[32] = {};
    const std::uint32_t app = sceLncUtilGetAppIdOfRunningBigApp();
    if (app == 0 || app == 0xffffffffu || sceLncUtilGetAppTitleId(app, name) != 0)
        return {};
    return std::string(name).substr(0, 9);
}

// One launch: the second call is only for a console that refuses the first (home_forwarder/launch_helper.c, start).
bool launch(const std::string &title)
{
    int user = -1;
    (void)sceUserServiceInitialize(nullptr);
    if (sceUserServiceGetForegroundUser(&user) != 0 || user < 0)
        return false;
    for (auto *call : {sceLncUtilLaunchApp, sceSystemServiceLaunchApp})
    {
        const char *argv[] = {nullptr};
        forward_launch_param param;
        std::memset(&param, 0, sizeof(param));
        param.size = sizeof(param);
        param.user_id = user;
        const int code = call(title.c_str(), argv, &param);
        char line[96];
        std::snprintf(line, sizeof(line), "[self-update] open again: 0x%08x\n", static_cast<unsigned>(code));
        (void)klog_puts(line);
        if (code >= 0)
            return true;
    }
    return false;
}

bool free_space(const std::string &path, std::uint64_t &bytes)
{
    struct statfs info
    {
    };
    if (statfs(path.c_str(), &info) != 0 || info.f_bavail < 0)
        return false;
    bytes = static_cast<std::uint64_t>(info.f_bavail) * static_cast<std::uint64_t>(info.f_bsize);
    return true;
}
} // namespace

int main()
{
    std::signal(SIGPIPE, SIG_IGN);
    self_update::Environment environment;
    environment.roots = self_update::default_roots();
    environment.drives = self_update::default_drives();
    environment.space = free_space;
    environment.notify = notify;
    // The version an update replaces stays here until the next update.
    environment.previous = std::string{eden_find_data_dir(nullptr)} + "/previous-version";
    environment.log = [](const std::string &line)
    { (void)klog_puts(("[self-update] " + line).c_str()); };
    environment.reopen = [](const std::string &title)
    {
        return self_update::reopen({running_title, launch, [](unsigned ms) { (void)usleep(ms * 1000u); }}, title) == self_update::Reopened::yes;
    };
    const self_update::Io io{[](void *data, std::size_t size)
                             { return static_cast<long>(read(STDIN_FILENO, data, size)); },
                             [](const void *data, std::size_t size)
                             { return static_cast<long>(write(STDOUT_FILENO, data, size)); }};
    return self_update::run(environment, io);
}
