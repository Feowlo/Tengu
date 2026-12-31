/* SPDX-License-Identifier: GPL-3.0-or-later
 * The app's data folder: /data/Tengu, or /data/tengu when that is the one on the console (its file names tell capital
 * from small letters). C, for the app (storage_paths.h) and for the programs it starts, which look for themselves.
 *
 * With both there, the player chooses once (the launcher asks): the choice is the file config/data-folder.txt, written
 * in both folders, which holds the chosen path. Until then it is /data/Tengu. Nothing is moved or deleted. */
#pragma once
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifndef EDEN_DATA_DIR_A
#define EDEN_DATA_DIR_A "/data/Tengu"
#define EDEN_DATA_DIR_B "/data/tengu"
#endif
#define EDEN_DATA_DIR_CHOICE "/config/data-folder.txt"

enum eden_data_dirs
{
    EDEN_DATA_NONE = 0, /* neither is there: the app makes the first */
    EDEN_DATA_ONE,      /* one, or both names lead to the same folder */
    EDEN_DATA_CHOSEN,   /* both, and the player has chosen */
    EDEN_DATA_OPEN      /* both, not chosen yet */
};

/* The choice written in `folder`: 1 the first, 2 the second, 0 none. */
static inline int eden_data_dir_written(const char *folder)
{
    char line[64] = "", path[256];
    (void)snprintf(path, sizeof(path), "%s" EDEN_DATA_DIR_CHOICE, folder);
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    line[fread(line, 1, sizeof(line) - 1, file)] = 0;
    (void)fclose(file);
    line[strcspn(line, "\r\n")] = 0;
    return !strcmp(line, EDEN_DATA_DIR_A) ? 1 : !strcmp(line, EDEN_DATA_DIR_B) ? 2 : 0;
}

/* Looks every time it is called. `state` may be null. */
static inline const char *eden_find_data_dir(enum eden_data_dirs *state)
{
    struct stat a, b;
    const int has_a = stat(EDEN_DATA_DIR_A, &a) == 0 && S_ISDIR(a.st_mode);
    const int has_b = stat(EDEN_DATA_DIR_B, &b) == 0 && S_ISDIR(b.st_mode);
    enum eden_data_dirs found = has_a || has_b ? EDEN_DATA_ONE : EDEN_DATA_NONE;
    int second = has_b && !has_a;
    if (has_a && has_b && (a.st_ino != b.st_ino || a.st_dev != b.st_dev))
    {
        int written = eden_data_dir_written(EDEN_DATA_DIR_A);
        if (!written)
            written = eden_data_dir_written(EDEN_DATA_DIR_B);
        found = written ? EDEN_DATA_CHOSEN : EDEN_DATA_OPEN;
        second = written == 2;
    }
    if (state)
        *state = found;
    return second ? EDEN_DATA_DIR_B : EDEN_DATA_DIR_A;
}
