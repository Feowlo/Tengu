/* SPDX-License-Identifier: GPL-3.0-or-later
 * EglantinePS5 - One request to a file host on the internet, for downloads the player confirmed.
 * Copyright (C) 2026 BlackBearReloaded
 *
 * Apart from ../remote/http.c, which also talks to servers at home: this one takes https only, goes
 * along with a redirect only to another https address, and never connects to an address that is not
 * on the public internet, whatever its name says. It sends no cookie, no referrer and no sign-in.
 * Linked into the update check's object with its libcurl, as http.c is. */
#ifndef EGLANTINE_BROWSER_FETCH_H
#define EGLANTINE_BROWSER_FETCH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    typedef struct fetch_answer
    {
        int status;            /* 0: no answer came */
        uint64_t length;       /* of what follows; 0: not said */
        uint64_t total;        /* the whole file's size, also of a part's answer; 0: not said */
        uint64_t from;         /* where a part (206) begins */
        int partial;           /* a sound 206 */
        char type[96];         /* small letters, without its parameters */
        char name[256];        /* Content-Disposition's file name */
        char host[254];        /* that gave the answer, after the redirects */
        char etag[128];
        long retry_after;      /* seconds */
        long limit_left;       /* X-MEGA-Time-Left: seconds */
        char url_name[256];    /* the file name the last address says */
    } fetch_answer;

    typedef struct fetch_request
    {
        const char *url;
        const char *body;      /* a JSON body makes it a POST */
        uint64_t from, to;     /* bytes asked for, `to` included; both 0: the whole file */
        int range;             /* ask for them */
        long timeout_ms;       /* 0: only a stalled transfer ends */
        /* Told once, before the first byte of a final answer; 0 stops. */
        int (*begin)(void *user, const fetch_answer *answer);
        int (*sink)(void *user, const void *data, size_t size); /* 0 stops */
        int (*stop)(void *user);                                /* asked now and then; nonzero stops */
        void *user;
    } fetch_request;

    enum fetch_end
    {
        FETCH_DONE = 0,     /* the whole answer arrived, whatever its status */
        FETCH_STOPPED,      /* begin, sink or stop ended it */
        FETCH_FORBIDDEN,    /* an address that is not https or not on the public internet */
        FETCH_NETWORK,      /* no connection, or it broke */
        FETCH_CERTIFICATE,
        FETCH_REDIRECTS     /* too many */
    };

    int fetch_run(const fetch_request *request, fetch_answer *answer);

    /* Whether an IPv4 (4 bytes) or IPv6 (16) address is one of the public internet. */
    int fetch_public_address(const unsigned char *address, size_t size);

#ifdef __cplusplus
}
#endif

#endif
