/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The app's name and logo as the player sees them. This is their one place: every text the app shows
 * has the name from here (C strings: EDEN_APP_NAME " closes now."), the catalogs of ui/lang write
 * {app} for it (pe/core/strings.hpp) and tools/launcher/strings.py reads it so.
 * sce_sys/param.json (titleName, what the console shows) and the baked lettering of the loading
 * screen (tools/launcher/bake-loading-text.py) cannot include a header: tools/check-app-name.py
 * fails when they say something else.
 *
 * They are for people only. The data folder, the title ID, file names, environment variables, log
 * tags and what servers know the app by stay as they are. Another name wants a look at the catalogs
 * that bend it: fi-FI, hu-HU, ko-KR, tr-TR. */
#pragma once

#define EDEN_APP_NAME "Tengu"
/* Where there is little room: the loading screen's corner, a device's name in a server's list. */
#define EDEN_APP_SHORT_NAME "Tengu"
/* The logo, in the app's ui folder: the page bar, About, games without cover art. */
#define EDEN_APP_LOGO "art/brand.tga"
/* Its squares for the PS5 home screen, in the app's folder: <this><look>.png, 512 x 512, 8-bit RGB, with
 * "classic" for the first look. While there are none, the square is cut from the app's background
 * (home_art.h). */
#define EDEN_APP_LOGO_SQUARE "ui/art/logo/square-"
