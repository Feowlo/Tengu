/* SPDX-License-Identifier: GPL-3.0-or-later
 * EglantinePS5 - One request to a file host; see fetch.h.
 * Copyright (C) 2026 BlackBearReloaded */
#include "fetch.h"
#include "link.h"

#include <curl/curl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>

#ifndef REMOTE_HTTP_HOST
#include "console_curl.h"
#endif

enum
{
    fetch_connect_ms = 15000,
    fetch_stall_seconds = 30,
    fetch_redirects = 8
};

static pthread_once_t fetch_once = PTHREAD_ONCE_INIT;
static CURLcode fetch_started = CURLE_FAILED_INIT;
static void start_curl(void) { fetch_started = curl_global_init(CURL_GLOBAL_DEFAULT); }

typedef struct transfer
{
    const fetch_request *request;
    fetch_answer *answer;
    int begun, stopped, forbidden;
} transfer;

static int public_v4(const unsigned char *a)
{
    return !(a[0] == 0 || a[0] == 10 || a[0] == 127 || a[0] >= 224 || (a[0] == 100 && (a[1] & 0xc0) == 64) ||
             (a[0] == 169 && a[1] == 254) || (a[0] == 172 && (a[1] & 0xf0) == 16) || (a[0] == 192 && a[1] == 168) ||
             (a[0] == 192 && a[1] == 0 && (a[2] == 0 || a[2] == 2)) || (a[0] == 192 && a[1] == 88 && a[2] == 99) ||
             (a[0] == 198 && (a[1] & 0xfe) == 18) || (a[0] == 198 && a[1] == 51 && a[2] == 100) ||
             (a[0] == 203 && a[1] == 0 && a[2] == 113));
}

int fetch_public_address(const unsigned char *a, size_t size)
{
    static const unsigned char nat64[12] = {0, 0x64, 0xff, 0x9b};
    if (size == 4)
        return public_v4(a);
    if (size != 16)
        return 0;
    if (memcmp(a, nat64, sizeof(nat64)) == 0) /* an IPv4 address behind a provider's NAT64 */
        return public_v4(a + 12);
    /* 2000::/3 without Teredo and its neighbours (2001:0-1ff::), examples (2001:db8::) and 6to4. */
    return (a[0] & 0xe0) == 0x20 && !(a[0] == 0x20 && a[1] == 0x01 && (a[2] < 2 || (a[2] == 0x0d && a[3] == 0xb8))) &&
           !(a[0] == 0x20 && a[1] == 0x02);
}

/* Every connection's socket is made here, with the address it goes to: the name was looked up by
 * then, so a public name that stands for an address at home is caught as well. */
static curl_socket_t on_open(void *user, curlsocktype purpose, struct curl_sockaddr *to)
{
    transfer *t = (transfer *)user;
    int open = 0;
    (void)purpose;
    if (to->family == AF_INET)
        open = fetch_public_address((const unsigned char *)&((const struct sockaddr_in *)(const void *)&to->addr)->sin_addr, 4);
    else if (to->family == AF_INET6)
        open = fetch_public_address((const unsigned char *)&((const struct sockaddr_in6 *)(const void *)&to->addr)->sin6_addr, 16);
#ifdef FETCH_TEST
    open = open || getenv("FETCH_TEST_HOME") != NULL;
#endif
    if (!open)
    {
        t->forbidden = 1;
        return CURL_SOCKET_BAD;
    }
    return socket(to->family, to->socktype, to->protocol);
}

static int header_is(const char *line, size_t length, const char *name, char *value, size_t size)
{
    const size_t want = strlen(name);
    if (length <= want || line[want] != ':' || !link_same(line, name, want))
        return 0;
    size_t from = want + 1;
    while (from < length && (line[from] == ' ' || line[from] == '\t'))
        ++from;
    while (length > from && (unsigned char)line[length - 1] <= 32)
        --length;
    const size_t have = length - from < size - 1 ? length - from : size - 1;
    memcpy(value, line + from, have);
    value[have] = '\0';
    return 1;
}

static size_t on_header(char *data, size_t size, size_t count, void *user)
{
    transfer *t = (transfer *)user;
    fetch_answer *a = t->answer;
    const size_t length = size * count;
    char value[1024];
    if (length > 5 && strncmp(data, "HTTP/", 5) == 0)
    {
        /* The next answer (after "100 Continue"): nothing of the one before counts. */
        a->length = a->total = a->from = 0;
        a->type[0] = a->name[0] = a->etag[0] = '\0';
        a->partial = 0;
    }
    else if (header_is(data, length, "content-type", value, sizeof(value)))
    {
        value[strcspn(value, "; ")] = '\0';
        for (char *at = value; *at != '\0'; ++at)
            *at = link_small(*at);
        (void)snprintf(a->type, sizeof(a->type), "%.95s", value);
    }
    else if (header_is(data, length, "content-disposition", value, sizeof(value)))
        (void)link_disposition(value, a->name, sizeof(a->name));
    else if (header_is(data, length, "content-length", value, sizeof(value)) && link_digit(value[0]))
    {
        a->length = strtoull(value, NULL, 10);
    }
    else if (header_is(data, length, "content-range", value, sizeof(value)) && link_same(value, "bytes ", 6))
    {
        char *rest = NULL;
        const unsigned long long from = strtoull(value + 6, &rest, 10);
        const unsigned long long to = *rest == '-' ? strtoull(rest + 1, &rest, 10) : 0;
        if (*rest == '/' && to >= from)
        {
            a->from = from;
            a->partial = 1;
            a->total = link_digit(rest[1]) ? strtoull(rest + 1, NULL, 10) : 0;
        }
    }
    else if (header_is(data, length, "etag", value, sizeof(value)) && strlen(value) < sizeof(a->etag))
        (void)snprintf(a->etag, sizeof(a->etag), "%.127s", value);
    else if (header_is(data, length, "retry-after", value, sizeof(value)))
        a->retry_after = strtol(value, NULL, 10);
    else if (header_is(data, length, "x-mega-time-left", value, sizeof(value)))
        a->limit_left = strtol(value, NULL, 10);
    return length;
}

static int begin(transfer *t, CURL *easy)
{
    long code = 0;
    t->begun = 1;
    (void)curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    t->answer->status = (int)code;
    t->answer->partial = t->answer->partial && code == 206;
    if (code == 200)
        t->answer->total = t->answer->length;
    if (t->request->begin != NULL && !t->request->begin(t->request->user, t->answer))
        t->stopped = 1;
    return !t->stopped;
}

typedef struct sinker
{
    transfer *t;
    CURL *easy;
} sinker;

static size_t on_body(char *data, size_t size, size_t count, void *user)
{
    sinker *s = (sinker *)user;
    long code = 0;
    (void)curl_easy_getinfo(s->easy, CURLINFO_RESPONSE_CODE, &code);
    if (code >= 300 && code < 400)
        return size * count; /* a redirect's own little page */
    if (!s->t->begun && !begin(s->t, s->easy))
        return 0;
    if (s->t->request->sink != NULL && !s->t->request->sink(s->t->request->user, data, size * count))
    {
        s->t->stopped = 1;
        return 0;
    }
    return size * count;
}

static int on_progress(void *user, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    transfer *t = (transfer *)user;
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    if (t->request->stop != NULL && t->request->stop(t->request->user))
        t->stopped = 1;
    return t->stopped;
}

static int allowed(const char *url)
{
    link_parts parts;
    return link_split(url, &parts) && link_public_host(parts.host);
}

int fetch_run(const fetch_request *request, fetch_answer *answer)
{
    char url[LINK_SIZE];
    char range[64];
    int end = FETCH_REDIRECTS;
    memset(answer, 0, sizeof(*answer));
    (void)pthread_once(&fetch_once, start_curl);
    if (strlen(request->url) >= sizeof(url))
        return FETCH_FORBIDDEN;
    (void)snprintf(url, sizeof(url), "%s", request->url);
    CURL *easy = fetch_started == CURLE_OK ? curl_easy_init() : NULL;
    if (easy == NULL)
        return FETCH_NETWORK;
    transfer t = {.request = request, .answer = answer};
    sinker s = {&t, easy};
    struct curl_slist *headers = curl_slist_append(NULL, "Accept: */*");
    if (request->body != NULL)
        headers = curl_slist_append(headers, "Content-Type: application/json");
#ifndef REMOTE_HTTP_HOST
    console_curl_setup(easy); /* the console's certificates and non-blocking sockets */
#endif
    (void)curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    (void)curl_easy_setopt(easy, CURLOPT_USERAGENT, "Tengu/1");
    (void)curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "https");
    (void)curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L); /* followed below, each checked */
    (void)curl_easy_setopt(easy, CURLOPT_PROXY, "");
    (void)curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    (void)curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, (long)fetch_connect_ms);
    (void)curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
    (void)curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, (long)fetch_stall_seconds);
    (void)curl_easy_setopt(easy, CURLOPT_BUFFERSIZE, 256L * 1024L);
    if (request->timeout_ms > 0)
        (void)curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, request->timeout_ms);
    (void)curl_easy_setopt(easy, CURLOPT_OPENSOCKETFUNCTION, on_open);
    (void)curl_easy_setopt(easy, CURLOPT_OPENSOCKETDATA, &t);
    (void)curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    (void)curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, on_header);
    (void)curl_easy_setopt(easy, CURLOPT_HEADERDATA, &t);
    (void)curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, on_body);
    (void)curl_easy_setopt(easy, CURLOPT_WRITEDATA, &s);
    (void)curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    (void)curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, on_progress);
    (void)curl_easy_setopt(easy, CURLOPT_XFERINFODATA, &t);
    if (request->body != NULL)
        (void)curl_easy_setopt(easy, CURLOPT_COPYPOSTFIELDS, request->body);
    if (request->range)
    {
        if (request->to > 0)
            (void)snprintf(range, sizeof(range), "%llu-%llu", (unsigned long long)request->from,
                           (unsigned long long)request->to);
        else
            (void)snprintf(range, sizeof(range), "%llu-", (unsigned long long)request->from);
        (void)curl_easy_setopt(easy, CURLOPT_RANGE, range);
    }
#ifdef FETCH_TEST
    /* tools/check-browser-download.py: every name is its own server, with its own certificate. */
    struct curl_slist *test = curl_slist_append(NULL, getenv("FETCH_TEST_TO") != NULL ? getenv("FETCH_TEST_TO") : "");
    (void)curl_easy_setopt(easy, CURLOPT_CONNECT_TO, test);
    (void)curl_easy_setopt(easy, CURLOPT_CAINFO, getenv("FETCH_TEST_CA"));
#endif
    for (int hop = 0; hop <= fetch_redirects; ++hop)
    {
        if (!allowed(url))
        {
            end = FETCH_FORBIDDEN;
            break;
        }
        link_parts parts;
        (void)link_split(url, &parts);
        (void)snprintf(answer->host, sizeof(answer->host), "%s", parts.host);
        answer->url_name[0] = '\0';
        (void)link_name(url, &parts, answer->url_name, sizeof(answer->url_name));
        (void)curl_easy_setopt(easy, CURLOPT_URL, url);
        const CURLcode done = curl_easy_perform(easy);
        long code = 0;
        const char *next = NULL;
        (void)curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
        (void)curl_easy_getinfo(easy, CURLINFO_REDIRECT_URL, &next);
        if (t.stopped)
        {
            end = FETCH_STOPPED;
            break;
        }
        if (t.forbidden)
        {
            end = FETCH_FORBIDDEN;
            break;
        }
        if (done != CURLE_OK)
        {
            end = done == CURLE_PEER_FAILED_VERIFICATION || done == CURLE_SSL_CONNECT_ERROR ? FETCH_CERTIFICATE : FETCH_NETWORK;
            break;
        }
        if (code >= 300 && code < 400 && next != NULL)
        {
            if (strlen(next) >= sizeof(url))
            {
                end = FETCH_FORBIDDEN;
                break;
            }
            (void)snprintf(url, sizeof(url), "%s", next);
            continue;
        }
        /* An answer without a body. */
        end = !t.begun && !begin(&t, easy) ? FETCH_STOPPED : FETCH_DONE;
        break;
    }
    curl_easy_cleanup(easy);
#ifdef FETCH_TEST
    curl_slist_free_all(test);
#endif
    curl_slist_free_all(headers);
    volatile char *wipe = url;
    for (size_t i = 0; i < sizeof(url); ++i)
        wipe[i] = 0;
    return end;
}
