/*
 * ps5-native-app-boilerplate - What the update check reads: versions, JSON and param.json.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The app's releases are the GitHub releases of the repository named below, and
 * nothing else is asked about updates. self_update.h does the check and the
 * update; this header has the pieces that need no console.
 *
 * Define UPDATE_CHECK_NO_NETWORK to leave out the console's file calls, for
 * host tests.
 */
#ifndef PS5_BOILERPLATE_UPDATE_CHECK_H
#define PS5_BOILERPLATE_UPDATE_CHECK_H

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* The repository whose releases are the app's updates. This is its one place. */
#define UPDATE_CHECK_REPO_OWNER "Feowlo"
#define UPDATE_CHECK_REPO_NAME "Tengu"

#define UPDATE_CHECK_RELEASES_URL                                                                  \
    "https://api.github.com/repos/" UPDATE_CHECK_REPO_OWNER "/" UPDATE_CHECK_REPO_NAME "/releases"
/* Stable: the newest release not marked as a pre-release. Beta: the newest of either kind. */
#define UPDATE_CHECK_STABLE_URL UPDATE_CHECK_RELEASES_URL "/latest"
#define UPDATE_CHECK_BETA_URL UPDATE_CHECK_RELEASES_URL "?per_page=10"

/* The update channels, and the one a console starts with. */
#define UPDATE_CHANNEL_BETA 0
#define UPDATE_CHANNEL_STABLE 1
#define UPDATE_CHECK_DEFAULT_CHANNEL UPDATE_CHANNEL_BETA
/* A release's ZIP is only taken from here. */
#define UPDATE_CHECK_DOWNLOAD_PREFIX                                                               \
    "https://github.com/" UPDATE_CHECK_REPO_OWNER "/" UPDATE_CHECK_REPO_NAME "/releases/download/"
/* The ZIP's name is this, a version (1.000.060, as tools/ci/make-dist.py writes it) and ".zip". */
#define UPDATE_CHECK_ASSET_PREFIX "Tengu-v"
/* The same ZIP once more, for the app's own updates: taken first where a release has it, so that the
 * downloads of the other one are those of people. */
#define UPDATE_CHECK_UPDATE_PREFIX "Tengu-update-v"

    /* 1 when `text` is a content version (NN.NNN.NNN); `parts` then holds its three numbers. */
    int update_check_version_parse(const char *text, unsigned parts[3]);

    /* Compares two content versions: negative, zero or positive like strcmp.
     * Returns 0 and sets *comparable to 0 when either isn't a content version. */
    int update_check_version_compare(const char *left, const char *right, int *comparable);

    /* The content version of a release's tag or name ("v1.000.060", "1.000.060"). 1: written. */
    int update_check_version_from_tag(const char *tag, char out[12]);

    /* 1 when the text is one whole JSON object and nothing else. */
    int update_check_json_complete(const char *json, size_t length);

    /* 1 when the text is one whole JSON array and nothing else. */
    int update_check_json_complete_array(const char *json, size_t length);

    /* The raw text of a top-level `key` of a JSON object.
     * 1: found. 0: no such key. -1: malformed. */
    int update_check_json_member(const char *json, size_t length, const char *key,
                                 const char **value, size_t *value_length);

    /* Copies the string value of a top-level `key` into `out`. With `cut`, a string that doesn't
     * fit keeps its whole characters that do and sets *cut.
     * 1: copied. 0: no such key. 2: the value is null. -1: malformed, not a string, or too long. */
    int update_check_json_text(const char *json, size_t length, const char *key, char *out,
                               size_t size, int *cut);
    int update_check_json_string(const char *json, size_t length, const char *key, char *out,
                                 size_t size);

    /* The elements of a JSON array, one a call; set *at to 0 before the first.
     * 1: an element. 0: no more. -1: malformed or not an array. */
    int update_check_json_next(const char *array, size_t length, size_t *at, const char **element,
                               size_t *element_length);

#ifndef UPDATE_CHECK_NO_NETWORK
    /* Reads titleId and contentVersion from a param.json. 1 on success. */
    int update_check_read_param(const char *path, char title_id[10], char content_version[12]);
#endif

#ifdef __cplusplus
}
#endif

#endif
