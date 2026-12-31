// EglantinePS5 - What browser_download.h needs from the console: its browser, and whether the
// launcher is in front.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "browser_download.h"

#include "assets_dir.h"

#include <cstdio>

// libSceSystemService, as eden_services.cpp and frontend.cpp call it.
extern "C" int sceSystemServiceLaunchWebBrowser(const char* uri, void* options);
struct SystemServiceStatus {
    std::int32_t event_count;
    bool system_ui_overlaid;
    bool in_background;
    bool cpu_mode7_normal;
    bool live_streaming;
    bool out_of_vr_play_area;
    std::uint8_t reserved[251];
};
extern "C" int sceSystemServiceGetStatus(SystemServiceStatus* status);

namespace Eden {

BrowserDownload::Setup ConsoleBrowser() {
    BrowserDownload::Setup setup;
    setup.helper = AppFile("browser-helper.elf");
    setup.open = [](const std::string& page) {
        const int rc = sceSystemServiceLaunchWebBrowser(page.c_str(), nullptr);
        std::fprintf(stderr, "[Tengu] browser download: sceSystemServiceLaunchWebBrowser returned %#x\n",
                     static_cast<unsigned>(rc));
        return rc >= 0;
    };
    setup.front = [seen = -1]() mutable {
        SystemServiceStatus status{};
        if (sceSystemServiceGetStatus(&status) != 0) return -1;
        if (const int now = status.system_ui_overlaid + 2 * status.in_background; now != seen) {
            seen = now;
            std::fprintf(stderr, "[Tengu] browser download: overlaid=%d background=%d\n", status.system_ui_overlaid,
                         status.in_background);
        }
        return status.system_ui_overlaid || status.in_background ? 0 : 1;
    };
    return setup;
}

} // namespace Eden
