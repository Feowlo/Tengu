/*
 * ps5-native-app-boilerplate - Self-update from the app's GitHub releases.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * See self_update.h. This file is C11 and also compiles as C++. It holds no
 * console calls: everything it needs from the console comes through
 * self_update_platform, so the same code runs in the host tests.
 *
 * Trust: the release is asked for over HTTPS from the one repository of
 * update_check.h; its ZIP must be that repository's, and is installed only
 * when its size and SHA-256 are the ones GitHub lists for it. The helper
 * checks the archive again before it touches anything.
 */
#include "self_update.h"

#include "update_check.h"
#include "self_update_protocol.h"
#include "self_update_sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The longest answer kept: ten releases, and notes can be 125,000 characters. */
#define RELEASE_MAX (2u * 1024u * 1024u)
#define ETAG_MAX 128u
#define HEADER_MAX 256u /* the kept answer's first line */
/* Release notes shown, in characters (as many bytes as four each at most). */
#define NOTES_MAX_CHARACTERS 4000u

static int starts_with(const char *text, const char *prefix)
{
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

int self_update_url_allowed(const char *url, int redirected)
{
    size_t i;
    size_t length;
    if (url == NULL)
        return 0;
    length = strlen(url);
    if (length < 20 ||
        length >= (redirected ? SELF_UPDATE_MAX_URL : sizeof(((self_update_offer *)0)->artifact)))
        return 0;
    for (i = 0; i < length; ++i)
        if ((unsigned char)url[i] <= 0x20 || (unsigned char)url[i] >= 0x7f || url[i] == '\\' ||
            url[i] == '@')
            return 0;
    if (starts_with(url, "https://github.com/"))
        return 1;
    return redirected && starts_with(url, "https://release-assets.githubusercontent.com/");
}

void self_update_time_left(uint64_t done, uint64_t total, double rate, char *out, size_t size)
{
    double seconds;
    if (size == 0)
        return;
    out[0] = '\0';
    if (rate < 1024.0 || total <= done)
        return;
    seconds = (double)(total - done) / rate;
    if (seconds < 8.0)
        (void)snprintf(out, size, "a few seconds left");
    else if (seconds < 55.0)
        (void)snprintf(out, size, "about %d s left", ((int)((seconds + 4.999) / 5.0)) * 5);
    else if (seconds < 3600.0 * 3.0)
        (void)snprintf(out, size, "about %d min left", (int)((seconds + 59.999) / 60.0));
}

/* ---- 1. The check -------------------------------------------------------------------------- */

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* 1 when url is a release file of the app's repository (GitHub's names don't mind case). */
static int url_of_repository(const char *url)
{
    static const char prefix[] = UPDATE_CHECK_DOWNLOAD_PREFIX;
    size_t i;
    if (!self_update_url_allowed(url, 0))
        return 0;
    for (i = 0; prefix[i] != '\0'; ++i)
        if (lower(url[i]) != lower(prefix[i]))
            return 0;
    /* Nothing that could lead out of the folder, and no query. */
    return strstr(url + i, "..") == NULL && strpbrk(url + i, "%?#") == NULL;
}

/* 1 when name is `start`, a version and ".zip"; version is then the content version in it. */
static int package_name(const char *name, const char *start, char version[12])
{
    const size_t prefix = strlen(start);
    const size_t length = strlen(name);
    char number[11];
    if (length < prefix + 4 || !starts_with(name, start) ||
        strcmp(name + length - 4, ".zip") != 0 || length - prefix - 4 >= sizeof(number))
        return 0;
    memcpy(number, name + prefix, length - prefix - 4);
    number[length - prefix - 4] = '\0';
    return number[0] != 'v' && number[0] != 'V' && update_check_version_from_tag(number, version);
}

/* One asset's "size": a whole number over 0. */
static int asset_size(const char *json, size_t length, uint64_t *size)
{
    const char *at = NULL;
    size_t digits = 0;
    size_t i;
    uint64_t value = 0;
    if (update_check_json_member(json, length, "size", &at, &digits) != 1 || digits == 0 ||
        digits > 18)
        return 0;
    for (i = 0; i < digits; ++i)
    {
        if (at[i] < '0' || at[i] > '9')
            return 0;
        value = value * 10u + (uint64_t)(at[i] - '0');
    }
    *size = value;
    return value != 0;
}

/* "sha256:<64 hexadecimal digits>", as GitHub writes an asset's digest. */
static int asset_digest(const char *json, size_t length, char sha256[65])
{
    char text[80];
    size_t i;
    if (update_check_json_string(json, length, "digest", text, sizeof(text)) != 1 ||
        !starts_with(text, "sha256:") || strlen(text) != 7 + 64)
        return 0;
    for (i = 0; i < 64; ++i)
    {
        const char c = lower(text[7 + i]);
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return 0;
        sha256[i] = c;
    }
    sha256[64] = '\0';
    return 1;
}

/* The release's package among its assets: fills the offer's file, or says why not. */
static const char *take_package(const char *json, size_t length, self_update_offer *offer)
{
    const char *assets = NULL;
    const char *asset = NULL;
    const char *package = NULL;
    size_t assets_length = 0;
    size_t asset_length = 0;
    size_t package_length = 0;
    size_t at = 0;
    int packages = 0;
    int updates = 0;
    int next;
    char name[96];
    char version[12];
    if (update_check_json_member(json, length, "assets", &assets, &assets_length) != 1)
        return "the release lists no assets";
    while ((next = update_check_json_next(assets, assets_length, &at, &asset, &asset_length)) == 1)
    {
        /* A name too long for `name` is not the package's. */
        if (update_check_json_string(asset, asset_length, "name", name, sizeof(name)) != 1)
            continue;
        if (!package_name(name, UPDATE_CHECK_ASSET_PREFIX, version))
        {
            if (!package_name(name, UPDATE_CHECK_UPDATE_PREFIX, version))
                continue;
            ++updates;
        }
        else
        {
            ++packages;
            if (updates > 0)
                continue;
        }
        package = asset;
        package_length = asset_length;
        if (strcmp(version, offer->available) != 0)
            return "the ZIP's version is not the tag's";
    }
    if (next != 0)
        return "the list of assets can't be read";
    if (packages + updates == 0)
        return "no asset has the package's name (" UPDATE_CHECK_ASSET_PREFIX "X.YYY.ZZZ.zip)";
    if (packages > 1 || updates > 1)
        return "several assets have the package's name";
    if (!asset_size(package, package_length, &offer->size))
        return "the ZIP's size is not listed";
    if (offer->size > SELF_UPDATE_MAX_ARCHIVE)
        return "the ZIP is larger than the app installs";
    if (!asset_digest(package, package_length, offer->sha256))
        return "the ZIP has no SHA-256 digest";
    if (update_check_json_string(package, package_length, "browser_download_url", offer->artifact,
                                 sizeof(offer->artifact)) != 1 ||
        !url_of_repository(offer->artifact))
        return "the ZIP is not a release file of " UPDATE_CHECK_REPO_OWNER
               "/" UPDATE_CHECK_REPO_NAME;
    return NULL;
}

/* The notes are Markdown; the view shows plain lines, list items starting "- ". Headings lose
 * their "#", emphasis and code marks go, a link keeps its text, and GitHub's "> [!WARNING]"
 * boxes become "Warning: ...". Done in place: the result is never longer. */
static void plain_notes(char *text)
{
    static const char *const boxes[][2] = {{"> [!WARNING]", "Warning: "},
                                           {"> [!CAUTION]", "Caution: "},
                                           {"> [!IMPORTANT]", "Important: "},
                                           {"> [!NOTE]", "Note: "},
                                           {"> [!TIP]", "Tip: "}};
    const char *in = text;
    char *out = text;
    int line_start = 1;
    while (*in != '\0')
    {
        if (line_start)
        {
            size_t i;
            line_start = 0;
            for (i = 0; i < sizeof(boxes) / sizeof(boxes[0]); ++i)
                if (starts_with(in, boxes[i][0]))
                    break;
            if (i < sizeof(boxes) / sizeof(boxes[0]))
            {
                const size_t added = strlen(boxes[i][1]);
                in += strlen(boxes[i][0]);
                while (*in == '\r' || *in == '\n')
                    ++in;
                if (starts_with(in, "> "))
                    in += 2;
                memmove(out, boxes[i][1], added);
                out += added;
                continue;
            }
            if (*in == '#')
            {
                while (*in == '#')
                    ++in;
                while (*in == ' ')
                    ++in;
                continue;
            }
            if (starts_with(in, "> "))
            {
                in += 2;
                continue;
            }
            if (starts_with(in, "* "))
            {
                *out++ = '-';
                ++in;
                continue;
            }
        }
        if (starts_with(in, "**") || starts_with(in, "__"))
        {
            in += 2;
            continue;
        }
        if (*in == '`' || *in == '\r')
        {
            ++in;
            continue;
        }
        if (*in == '[')
        {
            const char *close = strchr(in, ']');
            const char *end = close != NULL && close[1] == '(' ? strchr(close, ')') : NULL;
            if (end != NULL && memchr(in, '\n', (size_t)(end - in)) == NULL)
            {
                const size_t kept = (size_t)(close - in) - 1;
                memmove(out, in + 1, kept);
                out += kept;
                in = end + 1;
                continue;
            }
        }
        line_start = *in == '\n';
        *out++ = *in++;
    }
    *out = '\0';
}

static void take_notes(const char *json, size_t length, self_update_offer *offer)
{
    size_t i;
    unsigned characters = 0;
    int cut = 0;
    if (update_check_json_text(json, length, "body", offer->notes, sizeof(offer->notes), &cut) != 1)
    {
        offer->notes[0] = '\0'; /* null or missing: a release without notes */
        return;
    }
    plain_notes(offer->notes);
    for (i = 0; offer->notes[i] != '\0'; ++i)
    {
        if (((unsigned char)offer->notes[i] & 0xC0u) == 0x80u)
            continue;
        if (++characters > NOTES_MAX_CHARACTERS)
        {
            offer->notes[i] = '\0';
            cut = 1;
            break;
        }
    }
    offer->notes_truncated = cut;
}

static self_update_check_result because(self_update_offer *offer, self_update_check_result result,
                                        const char *why)
{
    (void)snprintf(offer->why, sizeof(offer->why), "%s", why);
    return result;
}

/* 1 when the member is the literal true. */
static int member_true(const char *json, size_t length, const char *key)
{
    const char *value = NULL;
    size_t value_length = 0;
    return update_check_json_member(json, length, key, &value, &value_length) == 1 &&
           value_length == 4 && memcmp(value, "true", 4) == 0;
}

/* One release's JSON against the installed version. */
static self_update_check_result read_release(const char *json, size_t length, int prereleases,
                                             self_update_offer *offer)
{
    const char *problem;
    char tag[40];
    int comparable = 0;
    if (!update_check_json_complete(json, length) ||
        update_check_json_string(json, length, "tag_name", tag, sizeof(tag)) != 1)
        return because(offer, SELF_UPDATE_UNKNOWN, "the answer can't be read");
    if (member_true(json, length, "draft") ||
        (!prereleases && member_true(json, length, "prerelease")))
        return because(offer, SELF_UPDATE_UNKNOWN, "a draft or a pre-release is not an update");
    if (!update_check_version_from_tag(tag, offer->available))
        return because(offer, SELF_UPDATE_NOT_INSTALLABLE, "the tag is not a version (v1.000.060)");
    (void)snprintf(offer->version, sizeof(offer->version), "%s", tag);
    if (update_check_version_compare(offer->available, offer->installed, &comparable) <= 0)
        return because(offer, SELF_UPDATE_UP_TO_DATE, "no newer release");
    problem = take_package(json, length, offer);
    if (problem != NULL)
    {
        offer->artifact[0] = offer->sha256[0] = '\0';
        offer->size = 0;
        return because(offer, SELF_UPDATE_NOT_INSTALLABLE, problem);
    }
    take_notes(json, length, offer);
    return SELF_UPDATE_AVAILABLE;
}

/* What a release filled in, taken out again. */
static void clear_release(self_update_offer *offer)
{
    offer->available[0] = offer->version[0] = offer->artifact[0] = '\0';
    offer->sha256[0] = offer->notes[0] = offer->why[0] = '\0';
    offer->notes_truncated = 0;
    offer->size = 0;
}

/* The beta channel's list: the highest version that can be installed, pre-release or not. An
 * entry that can't be read or installed is passed over. */
static self_update_check_result read_releases(const char *json, size_t length,
                                              self_update_offer *offer)
{
    const char *release = NULL;
    const char *best = NULL;
    size_t release_length = 0;
    size_t best_length = 0;
    size_t at = 0;
    char best_version[12] = "";
    char broken_version[12] = "";
    char broken_why[sizeof(offer->why)] = "";
    int releases = 0;
    int comparable = 0;
    int next;
    while ((next = update_check_json_next(json, length, &at, &release, &release_length)) == 1)
    {
        self_update_check_result result;
        clear_release(offer);
        result = read_release(release, release_length, 1, offer);
        if (result == SELF_UPDATE_UNKNOWN)
            continue; /* a draft, or not a release */
        ++releases;
        if (result == SELF_UPDATE_AVAILABLE &&
            (best == NULL ||
             update_check_version_compare(offer->available, best_version, &comparable) > 0))
        {
            best = release;
            best_length = release_length;
            memcpy(best_version, offer->available, sizeof(best_version));
        }
        /* Newer than installed (it has a version, and it isn't "no newer release"). */
        else if (result == SELF_UPDATE_NOT_INSTALLABLE && offer->available[0] != '\0' &&
                 (broken_version[0] == '\0' ||
                  update_check_version_compare(offer->available, broken_version, &comparable) > 0))
        {
            memcpy(broken_version, offer->available, sizeof(broken_version));
            memcpy(broken_why, offer->why, sizeof(broken_why));
        }
    }
    clear_release(offer);
    if (best != NULL)
        return read_release(best, best_length, 1, offer);
    if (next != 0)
        return because(offer, SELF_UPDATE_UNKNOWN, "the list of releases can't be read");
    if (broken_version[0] != '\0')
    {
        memcpy(offer->available, broken_version, sizeof(offer->available));
        return because(offer, SELF_UPDATE_NOT_INSTALLABLE, broken_why);
    }
    if (releases == 0)
        return because(offer, SELF_UPDATE_NO_RELEASE, "no release yet");
    return because(offer, SELF_UPDATE_UP_TO_DATE, "no newer release");
}

/* The kept answer: a line "uc2 <channel> <asked> <answered> <etag or ->", then what GitHub
 * answered (nothing: it had no release). */
typedef struct kept_answer
{
    uint64_t asked;    /* when GitHub was last asked, answer or not */
    uint64_t answered; /* when it last answered; 0: never */
    char etag[ETAG_MAX];
    const char *body;
    size_t length;
} kept_answer;

static int whole_answer(int channel, const char *body, size_t length)
{
    return channel == UPDATE_CHANNEL_STABLE ? update_check_json_complete(body, length)
                                            : update_check_json_complete_array(body, length);
}

static void load_kept(const self_update_platform *platform, int channel, char *text,
                      size_t capacity, kept_answer *kept)
{
    size_t size = 0;
    char line[HEADER_MAX];
    char etag[ETAG_MAX];
    const char *end;
    unsigned long long asked = 0;
    unsigned long long answered = 0;
    int of = -1;
    memset(kept, 0, sizeof(*kept));
    if (platform->load_cache == NULL ||
        platform->load_cache(platform->user, channel, text, capacity, &size) != 1 || size > capacity)
        return;
    end = (const char *)memchr(text, '\n', size);
    if (end == NULL || (size_t)(end - text) >= sizeof(line))
        return;
    memcpy(line, text, (size_t)(end - text));
    line[end - text] = '\0';
    if (sscanf(line, "uc2 %d %llu %llu %127s", &of, &asked, &answered, etag) != 4 || of != channel)
        return; /* another channel's answer says nothing about this one */
    kept->asked = asked;
    kept->answered = answered;
    kept->body = end + 1;
    kept->length = size - (size_t)(end + 1 - text);
    /* A file cut short is not read, and not asked about: a 304 would have nothing to go with. */
    if (kept->length != 0 && !whole_answer(channel, kept->body, kept->length))
    {
        kept->answered = 0;
        kept->length = 0;
        return;
    }
    if (strcmp(etag, "-") != 0)
        memcpy(kept->etag, etag, strlen(etag) + 1);
}

/* Writes the header into the room before `body` and keeps both. */
static void save_kept(const self_update_platform *platform, int channel, const kept_answer *kept,
                      char *body)
{
    char line[HEADER_MAX];
    const int count =
        snprintf(line, sizeof(line), "uc2 %d %llu %llu %s\n", channel,
                 (unsigned long long)kept->asked, (unsigned long long)kept->answered,
                 kept->etag[0] != '\0' ? kept->etag : "-");
    if (platform->save_cache == NULL || count <= 0 || (size_t)count >= sizeof(line))
        return;
    memcpy(body - count, line, (size_t)count);
    (void)platform->save_cache(platform->user, channel, body - count,
                               (size_t)count + kept->length);
}

static self_update_check_result evaluate(int channel, const char *body, size_t length,
                                         self_update_offer *offer)
{
    if (length == 0)
        return because(offer, SELF_UPDATE_NO_RELEASE, "no release yet (HTTP 404)");
    return channel == UPDATE_CHANNEL_STABLE ? read_release(body, length, 0, offer)
                                            : read_releases(body, length, offer);
}

/* The request and what follows from its answer. buffer holds HEADER_MAX + RELEASE_MAX bytes,
 * as does the kept answer's text. */
static self_update_check_result ask_github(const self_update_platform *platform, int channel,
                                           kept_answer *kept, char *buffer, uint64_t now,
                                           self_update_offer *offer)
{
    char *body = buffer + HEADER_MAX;
    char etag[ETAG_MAX] = "";
    char why[sizeof(offer->why)];
    size_t length = 0;
    int status = 0;
    const char *problem = NULL;
    const int failed =
        platform->fetch(platform->user,
                        channel == UPDATE_CHANNEL_STABLE ? UPDATE_CHECK_STABLE_URL
                                                         : UPDATE_CHECK_BETA_URL,
                        kept->length != 0 ? kept->etag : "", body, RELEASE_MAX, &length, &status,
                        etag, sizeof(etag)) != 0 ||
        length > RELEASE_MAX;

    kept->asked = now;
    if (failed)
        problem = "no answer (offline, or too long)";
    else if (status == 403 || status == 429)
        problem = "GitHub's request limit (HTTP 403 or 429)";
    else if (status == 200 && !whole_answer(channel, body, length))
        problem = "the answer can't be read";
    else if (status != 200 && status != 404 && !(status == 304 && kept->length != 0))
    {
        (void)snprintf(why, sizeof(why), "HTTP %d", status);
        problem = why;
    }
    if (problem != NULL || status == 304)
    {
        /* The kept body stays; only its times change. */
        if (kept->length != 0)
            memcpy(body, kept->body, kept->length);
    }
    else
    {
        /* An ETag with a space in it could not be read back. */
        const int usable = status == 200 && strchr(etag, ' ') == NULL && strchr(etag, '\n') == NULL;
        memcpy(kept->etag, usable ? etag : "", usable ? strlen(etag) + 1 : 1);
        kept->length = status == 200 ? length : 0;
    }
    if (problem == NULL)
        kept->answered = now;
    save_kept(platform, channel, kept, body);
    offer->checked = kept->answered;
    if (problem != NULL)
        return because(offer, SELF_UPDATE_UNKNOWN, problem);
    return evaluate(channel, body, kept->length, offer);
}

self_update_check_result self_update_check(const self_update_platform *platform, int channel,
                                           int ask, const char *title_id, const char *installed,
                                           self_update_offer *offer)
{
    char *text;
    char *buffer;
    kept_answer kept;
    uint64_t now;
    self_update_check_result result;

    if (offer == NULL)
        return SELF_UPDATE_UNKNOWN;
    memset(offer, 0, sizeof(*offer));
    if (channel != UPDATE_CHANNEL_STABLE)
        channel = UPDATE_CHANNEL_BETA;
    if (platform == NULL || title_id == NULL || strlen(title_id) != 9 || installed == NULL ||
        !update_check_version_parse(installed, NULL))
        return because(offer, SELF_UPDATE_UNKNOWN, "the app's param.json can't be used");
    (void)snprintf(offer->title, sizeof(offer->title), "%s", title_id);
    (void)snprintf(offer->installed, sizeof(offer->installed), "%s", installed);
    (void)snprintf(offer->name, sizeof(offer->name), "%s", UPDATE_CHECK_REPO_NAME);

    /* Only for the time of the check: the app's memory is the games'. */
    text = (char *)malloc(HEADER_MAX + RELEASE_MAX);
    buffer = (char *)malloc(HEADER_MAX + RELEASE_MAX);
    if (text == NULL || buffer == NULL)
    {
        free(text);
        free(buffer);
        return because(offer, SELF_UPDATE_UNKNOWN, "no memory for the answer");
    }
    now = platform->unix_time != NULL ? platform->unix_time(platform->user) : 0;
    load_kept(platform, channel, text, HEADER_MAX + RELEASE_MAX, &kept);
    /* (A clock set back counts as long ago.) */
    if (!ask && kept.asked != 0 && now >= kept.asked &&
        now - kept.asked < SELF_UPDATE_ASK_AGAIN_SECONDS)
    {
        offer->checked = kept.answered;
        result = kept.answered != 0
                     ? evaluate(channel, kept.body, kept.length, offer)
                     : because(offer, SELF_UPDATE_UNKNOWN, "asked a short while ago, no answer");
    }
    else
        result = ask_github(platform, channel, &kept, buffer, now, offer);
    offer->has_release = kept.answered != 0 && kept.length != 0;
    free(text);
    free(buffer);
    return result;
}

/* ---- 2. The job ---------------------------------------------------------------------------- */

static void set_phase(self_update_job *job, self_update_phase phase)
{
    pthread_mutex_lock(&job->lock);
    if (job->phase != SELF_UPDATE_CANCELLED && job->phase != SELF_UPDATE_FAILED)
        job->phase = phase;
    pthread_mutex_unlock(&job->lock);
}

static void set_progress(self_update_job *job, uint64_t done, uint64_t total)
{
    pthread_mutex_lock(&job->lock);
    job->done = done;
    job->total = total;
    pthread_mutex_unlock(&job->lock);
}

static int cancelled(self_update_job *job)
{
    int value;
    pthread_mutex_lock(&job->lock);
    value = job->cancel;
    pthread_mutex_unlock(&job->lock);
    return value;
}

/* Ends the job: cancelled if that was asked, failed with the reason otherwise. Closing the
 * connection before "apply" is what makes the helper undo its work. */
static void stop(self_update_job *job, const char *reason)
{
    pthread_mutex_lock(&job->lock);
    if (job->cancel)
        job->phase = SELF_UPDATE_CANCELLED;
    else
    {
        job->phase = SELF_UPDATE_FAILED;
        (void)snprintf(job->error, sizeof(job->error), "%s", reason);
    }
    if (job->channel_open)
    {
        job->channel_open = 0;
        pthread_mutex_unlock(&job->lock);
        job->channel.close(job->channel.user);
        return;
    }
    pthread_mutex_unlock(&job->lock);
}

static int send_all(self_update_job *job, const void *data, size_t size)
{
    const char *bytes = (const char *)data;
    while (size != 0)
    {
        const long count = job->channel.send(job->channel.user, bytes, size);
        if (count <= 0)
            return 0;
        bytes += count;
        size -= (size_t)count;
    }
    return 1;
}

/* One line from the helper, without its end. 0: the connection ended or the line is too long. */
static int read_line(self_update_job *job, char *line, size_t size)
{
    size_t used = 0;
    for (;;)
    {
        char byte = 0;
        if (job->channel.receive(job->channel.user, &byte, 1) <= 0)
            return 0;
        if (byte == '\n')
        {
            line[used] = '\0';
            return 1;
        }
        if (used + 1 >= size)
            return 0;
        line[used++] = byte;
    }
}

typedef struct download_state
{
    self_update_job *job;
    self_update_sha256 hash;
    uint64_t received;
    int helper_lost;
} download_state;

static int on_download(void *user, const void *data, size_t size)
{
    download_state *state = (download_state *)user;
    const unsigned char *bytes = (const unsigned char *)data;
    if (cancelled(state->job))
        return 0;
    self_update_sha256_add(&state->hash, data, size);
    while (size != 0)
    {
        const size_t piece = size < SELF_UPDATE_PIECE ? size : SELF_UPDATE_PIECE;
        const unsigned char header[4] = {(unsigned char)piece, (unsigned char)(piece >> 8),
                                         (unsigned char)(piece >> 16),
                                         (unsigned char)(piece >> 24)};
        if (!send_all(state->job, header, sizeof(header)) || !send_all(state->job, bytes, piece))
        {
            state->helper_lost = 1;
            return 0;
        }
        bytes += piece;
        size -= piece;
        state->received += piece;
    }
    set_progress(state->job, state->received, state->job->offer.size);
    return 1;
}

static void *run_job(void *argument)
{
    self_update_job *job = (self_update_job *)argument;
    const self_update_offer *offer = &job->offer;
    static const unsigned char end_mark[4] = {0, 0, 0, 0};
    char line[SELF_UPDATE_LINE];
    char request[1024];
    download_state state;
    unsigned char digest[32];
    int length;

    if (job->platform->open_helper(job->platform->user, &job->channel) != 1)
    {
        stop(job, "The update helper couldn't be started. Is the payload loader running?");
        return NULL;
    }
    pthread_mutex_lock(&job->lock);
    job->channel_open = 1;
    pthread_mutex_unlock(&job->lock);

    length = snprintf(request, sizeof(request), "%s\nupdate\n%s\n%s\n%s\n%llu\n%s\n%s\n%s\n",
                      SELF_UPDATE_MAGIC, offer->title, offer->installed, offer->available,
                      (unsigned long long)offer->size, offer->sha256, offer->name, offer->version);
    if (length <= 0 || (size_t)length >= sizeof(request) ||
        !send_all(job, request, (size_t)length) || !read_line(job, line, sizeof(line)))
    {
        stop(job, "The update helper didn't answer");
        return NULL;
    }
    if (strcmp(line, "ready") != 0)
    {
        stop(job, starts_with(line, "fail ") ? line + 5 : "The update helper refused the update");
        return NULL;
    }

    set_phase(job, SELF_UPDATE_DOWNLOADING);
    set_progress(job, 0, offer->size);
    memset(&state, 0, sizeof(state));
    state.job = job;
    self_update_sha256_start(&state.hash);
    if (job->platform->download(job->platform->user, offer->artifact,
                                offer->size != 0 ? offer->size : SELF_UPDATE_MAX_ARCHIVE,
                                on_download, &state) != 0)
    {
        stop(job, state.helper_lost ? "The update helper stopped" : "The download failed");
        return NULL;
    }
    self_update_sha256_finish(&state.hash, digest);
    if ((offer->size != 0 && state.received != offer->size) ||
        !self_update_sha256_matches(digest, offer->sha256))
    {
        stop(job, "The downloaded file is damaged or wrong. Try again.");
        return NULL;
    }
    if (cancelled(job) || !send_all(job, end_mark, sizeof(end_mark)))
    {
        stop(job, "The update helper stopped");
        return NULL;
    }

    set_phase(job, SELF_UPDATE_UNPACKING);
    set_progress(job, 0, 0);
    for (;;)
    {
        /* The helper reports five times a second, so a cancel is seen within that. */
        if (cancelled(job))
        {
            (void)send_all(job, "cancel\n", 7);
            stop(job, "");
            return NULL;
        }
        if (!read_line(job, line, sizeof(line)))
        {
            stop(job, "The update helper stopped");
            return NULL;
        }
        if (line[0] == 'p' && line[1] == ' ')
        {
            unsigned long long done = 0;
            unsigned long long total = 0;
            if (sscanf(line + 2, "%llu %llu", &done, &total) == 2)
                set_progress(job, done, total);
            continue;
        }
        if (strcmp(line, "staged") == 0)
            break;
        stop(job, starts_with(line, "fail ") ? line + 5 : "The update could not be unpacked");
        return NULL;
    }
    if (cancelled(job))
    {
        stop(job, "");
        return NULL;
    }
    set_phase(job, SELF_UPDATE_READY);
    return NULL;
}

int self_update_start(self_update_job *job, const self_update_platform *platform,
                      const self_update_offer *offer)
{
    if (job == NULL || platform == NULL || offer == NULL || job->started)
        return 0;
    memset(job, 0, sizeof(*job));
    job->platform = platform;
    job->offer = *offer;
    job->phase = SELF_UPDATE_STARTING;
    if (pthread_mutex_init(&job->lock, NULL) != 0)
        return 0;
    if (pthread_create(&job->thread, NULL, run_job, job) != 0)
    {
        (void)pthread_mutex_destroy(&job->lock);
        job->phase = SELF_UPDATE_IDLE;
        return 0;
    }
    job->started = 1;
    return 1;
}

void self_update_poll(self_update_job *job, self_update_status *status)
{
    uint64_t now;
    memset(status, 0, sizeof(*status));
    if (job == NULL || !job->started)
        return;
    now = job->platform->now_ms(job->platform->user);
    pthread_mutex_lock(&job->lock);
    /* The speed is measured over half-second steps and smoothed, so the time left settles
     * instead of jumping with every block that arrives. */
    if (job->phase != job->rate_phase || job->done < job->rate_done)
    {
        job->rate_phase = job->phase;
        job->rate = 0.0;
        job->rate_time = now;
        job->rate_done = job->done;
    }
    else if (now - job->rate_time >= 500u)
    {
        const double speed =
            (double)(job->done - job->rate_done) * 1000.0 / (double)(now - job->rate_time);
        job->rate = job->rate > 0.0 ? job->rate * 0.75 + speed * 0.25 : speed;
        job->rate_time = now;
        job->rate_done = job->done;
    }
    status->phase = job->phase;
    status->done = job->done;
    status->total = job->total;
    status->rate = job->rate;
    memcpy(status->error, job->error, sizeof(status->error));
    pthread_mutex_unlock(&job->lock);
    if (status->phase == SELF_UPDATE_DOWNLOADING || status->phase == SELF_UPDATE_UNPACKING)
        self_update_time_left(status->done, status->total, status->rate, status->time_left,
                              sizeof(status->time_left));
}

void self_update_cancel(self_update_job *job)
{
    int close_channel = 0;
    if (job == NULL || !job->started)
        return;
    pthread_mutex_lock(&job->lock);
    if (job->phase != SELF_UPDATE_APPLYING && job->phase != SELF_UPDATE_FAILED)
    {
        job->cancel = 1;
        /* Staged and waiting: nothing is running that would notice, so end it here. */
        if (job->phase == SELF_UPDATE_READY)
        {
            job->phase = SELF_UPDATE_CANCELLED;
            close_channel = job->channel_open;
            job->channel_open = 0;
        }
    }
    pthread_mutex_unlock(&job->lock);
    if (close_channel)
    {
        (void)job->channel.send(job->channel.user, "cancel\n", 7);
        job->channel.close(job->channel.user);
    }
}

int self_update_apply(self_update_job *job)
{
    char line[SELF_UPDATE_LINE];
    int ready;
    if (job == NULL || !job->started)
        return 0;
    pthread_mutex_lock(&job->lock);
    ready = job->phase == SELF_UPDATE_READY && job->channel_open;
    pthread_mutex_unlock(&job->lock);
    if (!ready)
        return 0;
    if (!send_all(job, "apply\n", 6) || !read_line(job, line, sizeof(line)) ||
        strcmp(line, "applying") != 0)
    {
        stop(job, "The update helper stopped");
        return 0;
    }
    /* The connection stays open: the app closing is what the helper waits for next. */
    set_phase(job, SELF_UPDATE_APPLYING);
    return 1;
}

void self_update_finish(self_update_job *job)
{
    if (job == NULL || !job->started)
        return;
    (void)pthread_join(job->thread, NULL);
    pthread_mutex_lock(&job->lock);
    if (job->channel_open && job->phase != SELF_UPDATE_APPLYING)
    {
        job->channel_open = 0;
        pthread_mutex_unlock(&job->lock);
        job->channel.close(job->channel.user);
    }
    else
        pthread_mutex_unlock(&job->lock);
    (void)pthread_mutex_destroy(&job->lock);
    job->started = 0;
}
