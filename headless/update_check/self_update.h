/*
 * ps5-native-app-boilerplate - Self-update from the app's GitHub releases.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Lets the app replace itself with its newest release:
 *
 *   1. self_update_check_self()  asks GitHub for the newest release of the
 *                                repository of update_check.h, and fills an
 *                                offer when it is newer and installable;
 *   2. the app asks its user;
 *   3. self_update_start()       downloads the release and hands it to the
 *                                helper, which checks and unpacks it;
 *   4. self_update_apply()       tells the helper to go ahead; the app then
 *                                closes itself, and the helper replaces the
 *                                app's files and posts a notification.
 *
 * The app stays in its sandbox and does the network transfer. The helper
 * (examples/self-update-helper, built as self-updater.elf and shipped in the
 * app's folder) is sent
 * to the console's payload loader and does the file work outside the sandbox.
 * With no loader listening, self_update_start() fails cleanly.
 *
 * C11; also compiles as C++. Needs update_check.{h,c}, console_curl.{h,c},
 * self_update_sha256.{h,c}, self_update_protocol.h and, on the console,
 * self_update_ps5.c.
 */
#ifndef PS5_BOILERPLATE_SELF_UPDATE_H
#define PS5_BOILERPLATE_SELF_UPDATE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* GitHub's redirect to its release file host carries a signed query of about a thousand
 * characters. */
#define SELF_UPDATE_MAX_URL 4096u

    /* ---- What the console provides (and what tests replace) ------------------------------ */

    /* A connection to a helper that has just been started. send and receive return the bytes
     * moved, or 0 or less when the connection ended or timed out. */
    typedef struct self_update_channel
    {
        long (*send)(void *user, const void *data, size_t size);
        long (*receive)(void *user, void *data, size_t size);
        void (*close)(void *user);
        void *user;
    } self_update_channel;

    /* Receives a download in order. Returns 1 to go on, 0 to stop the transfer. */
    typedef int (*self_update_sink)(void *user, const void *data, size_t size);

    typedef struct self_update_platform
    {
        /* GET a small file into body, asking GitHub for JSON; with a non-empty etag only if it
         * changed (If-None-Match: status 304). new_etag gets the answer's ETag, or "".
         * 0: an answer arrived (see *status); negative: failed. */
        int (*fetch)(void *user, const char *url, const char *etag, char *body, size_t capacity,
                     size_t *length, int *status, char *new_etag, size_t new_etag_size);
        /* GET a large file into sink, refusing more than limit bytes. Redirects are followed
         * only where self_update_url_allowed() says so. 0: complete with status 200. */
        int (*download)(void *user, const char *url, uint64_t limit, self_update_sink sink,
                        void *sink_user);
        /* Sends the helper to the payload loader. 1: channel is open. */
        int (*open_helper)(void *user, self_update_channel *channel);
        /* Each channel's last answer with its ETag and times, kept across launches.
         * 1: read/saved. */
        int (*load_cache)(void *user, int channel, char *data, size_t capacity, size_t *length);
        int (*save_cache)(void *user, int channel, const char *data, size_t length);
        /* Seconds since 1970, for when GitHub was last asked. */
        uint64_t (*unix_time)(void *user);
        /* Milliseconds from any fixed start, never going back. */
        uint64_t (*now_ms)(void *user);
        void *user;
    } self_update_platform;

    /* The console's own: libcurl, the payload loader on loopback port 9021, and /download0 for
     * the kept answer. Defined in self_update_ps5.c. */
    const self_update_platform *self_update_console(void);

    /* ---- 1. Is there an update? ------------------------------------------------------------ */

    typedef enum self_update_check_result
    {
        SELF_UPDATE_AVAILABLE = 0,      /* the offer is filled */
        SELF_UPDATE_UP_TO_DATE = 1,     /* no newer release, or none at all */
        SELF_UPDATE_UNKNOWN = 2,        /* no usable answer: show nothing */
        SELF_UPDATE_NOT_INSTALLABLE = 3, /* a release that can't be offered; see why */
        SELF_UPDATE_NO_RELEASE = 4       /* the channel has no release at all yet */
    } self_update_check_result;

    typedef struct self_update_offer
    {
        char title[10];
        char installed[12]; /* the running app's content version */
        char available[12]; /* the release's content version, from its tag */
        char version[40];   /* the tag, for display, e.g. "v1.000.060" */
        char artifact[512]; /* the release ZIP on GitHub */
        char sha256[65];    /* its SHA-256, the asset's digest */
        uint64_t size;      /* its size in bytes */
        char name[64];      /* the app's name, for the helper's notification */
        /* EglantinePS5: what was written on the release, as plain text (lines split by \n, list
           items starting "- ", at most 4,000 characters); empty when the release has none.
           notes_truncated: cut, the rest is on the release's page. */
        char notes[16384];
        int notes_truncated;
        char why[96];     /* why nothing is offered, for the log; empty with an offer */
        uint64_t checked; /* when GitHub last answered for this channel (unix seconds), 0 never */
        int has_release;  /* that answer had a release */
    } self_update_offer;

    /* Without `ask`, GitHub is asked only when it was not asked about this channel for this
     * long; else the kept answer is read. */
#define SELF_UPDATE_ASK_AGAIN_SECONDS (3u * 60u * 60u)

    /* Blocking; call it from a worker thread, one call at a time. channel: UPDATE_CHANNEL_*.
     * ask: the app just opened, the channel changed or the player asked. */
    self_update_check_result self_update_check(const self_update_platform *platform, int channel,
                                               int ask, const char *title_id,
                                               const char *installed, self_update_offer *offer);

    /* The same for the running app, read from /app0/sce_sys/param.json (self_update_ps5.c). */
    self_update_check_result self_update_check_self(int channel, int ask,
                                                    self_update_offer *offer);

    /* 1 when a download may be made from url. redirected: 0 for the address the release lists
     * (github.com only), 1 for where GitHub sends it (its release file host as well). */
    int self_update_url_allowed(const char *url, int redirected);

    /* ---- 2. The update itself --------------------------------------------------------------- */

    typedef enum self_update_phase
    {
        SELF_UPDATE_IDLE = 0,
        SELF_UPDATE_STARTING,    /* starting the helper */
        SELF_UPDATE_DOWNLOADING, /* done/total are bytes of the archive */
        SELF_UPDATE_UNPACKING,   /* done/total are bytes unpacked */
        SELF_UPDATE_READY,       /* staged: call self_update_apply() or self_update_cancel() */
        SELF_UPDATE_APPLYING,    /* the helper has the go-ahead: close the app now */
        SELF_UPDATE_CANCELLED,
        SELF_UPDATE_FAILED /* error says why; nothing was changed */
    } self_update_phase;

    typedef struct self_update_status
    {
        self_update_phase phase;
        uint64_t done;
        uint64_t total;     /* 0 while it isn't known */
        double rate;        /* bytes per second, smoothed; 0 until it is known */
        char time_left[32]; /* "about 20 s left"; empty until it is known */
        char error[160];
    } self_update_status;

    typedef struct self_update_job
    {
        /* Private. Zero it once (a static or `= {0}`) before self_update_start(). */
        const self_update_platform *platform;
        self_update_offer offer;
        self_update_channel channel;
        pthread_mutex_t lock;
        pthread_t thread;
        int started;
        int channel_open;
        int cancel;
        self_update_phase phase;
        uint64_t done;
        uint64_t total;
        char error[160];
        uint64_t rate_time;
        uint64_t rate_done;
        double rate;
        self_update_phase rate_phase;
    } self_update_job;

    /* Starts the download and staging on a thread of its own. 1: started. */
    int self_update_start(self_update_job *job, const self_update_platform *platform,
                          const self_update_offer *offer);

    /* Where the job is; cheap, for every frame. */
    void self_update_poll(self_update_job *job, self_update_status *status);

    /* Stops the job. Until self_update_apply() has returned 1, this leaves the app untouched. */
    void self_update_cancel(self_update_job *job);

    /* In phase READY: gives the helper the go-ahead. 1: the helper is waiting for the app to
     * close; end the app now (on the console: sceSystemServiceLoadExec("exit", NULL)). The
     * helper replaces the files once the app is gone and posts a notification. */
    int self_update_apply(self_update_job *job);

    /* Waits for the job's thread; call it after cancel or failure before reusing the job. */
    void self_update_finish(self_update_job *job);

    /* "about 20 s left" from bytes left and a speed; empty when it can't be said. */
    void self_update_time_left(uint64_t done, uint64_t total, double rate, char *out, size_t size);

#ifdef __cplusplus
}
#endif

#endif
