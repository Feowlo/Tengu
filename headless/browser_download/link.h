// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 - Which addresses may be a file the player wants, and finding them in memory.
//
// Shared by the helper that reads the browser's network process (helper.c), the launcher's side
// (eglantineps5/browser_download.cpp) and the app's own download (fetch.c). Reading a link out of
// memory (link_next_char, link_scan: ASCII and UTF-16, JSON's escapes decoded once, HTML's "&amp;"
// decoded once in the query, expired links passed over) is adapted from browser_match.c of
//   Orbit Store by saawant12 (https://github.com/saawant12/orbit-store-ps5), as carried by
//   PS5 React - created by half144 and PS5 React contributors
//   (https://github.com/half144/ps5-react), additional term: see LICENSE-ATTRIBUTION.
// Its list of hosts and its game rules are not used: what counts here is the file's extension, a
// name given by a signed link's "content-disposition", or one of a few known routes without a name.
//
// Everything here works on whole https addresses only, keeps nothing, and logs nothing.
#ifndef EGLANTINE_BROWSER_LINK_H
#define EGLANTINE_BROWSER_LINK_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LINK_SIZE 4096 /* with its final zero; a OneDrive link carries a token of 1-2 KB */
#define LINK_NAME 256
#define LINK_HOST 254

typedef struct link_parts
{
    char host[LINK_HOST]; /* small letters, without the port */
    size_t path;          /* where the path begins (or the query, or the end) */
    size_t query;         /* the first byte after '?', 0 without one */
    size_t end;           /* the address without its #fragment ends here */
} link_parts;

static inline int link_digit(char c) { return c >= '0' && c <= '9'; }
static inline int link_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static inline char link_small(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }
static inline int link_hex(char c)
{
    if (link_digit(c))
        return c - '0';
    c = link_small(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}
static inline int link_same(const char *a, const char *b, size_t size)
{
    for (size_t i = 0; i < size; ++i)
        if (link_small(a[i]) != link_small(b[i]))
            return 0;
    return 1;
}

/* Takes an https address apart. 0 for anything else: http, a user name in front of the host, a
 * port other than 443, a host that is no DNS name, or a character no address has. */
static inline int link_split(const char *url, link_parts *out)
{
    size_t at = 8;
    size_t used = 0;
    memset(out, 0, sizeof(*out));
    if (strncmp(url, "https://", 8) != 0)
        return 0;
    for (; url[at] != '\0' && url[at] != '/' && url[at] != '?' && url[at] != '#' && url[at] != ':'; ++at)
    {
        const char c = link_small(url[at]);
        if (!(link_digit(c) || link_letter(c) || c == '-' || c == '.') || used + 1 >= sizeof(out->host))
            return 0;
        out->host[used++] = c;
    }
    if (used == 0)
        return 0;
    if (url[at] == ':')
    {
        if (strncmp(url + at, ":443", 4) != 0 || link_digit(url[at + 4]))
            return 0;
        at += 4;
        if (url[at] != '\0' && url[at] != '/' && url[at] != '?' && url[at] != '#')
            return 0;
    }
    out->path = at;
    for (; url[at] != '\0' && url[at] != '#'; ++at)
    {
        if (url[at] < 33 || url[at] > 126 || url[at] == '"' || url[at] == '<' || url[at] == '>' || url[at] == '\\')
            return 0;
        if (url[at] == '?' && out->query == 0)
            out->query = at + 1;
    }
    out->end = at;
    return at < LINK_SIZE;
}

/* Whether `host` is `domain` or a name under it: "a.example.com" is under "example.com",
 * "badexample.com" and "example.com.bad.net" are not. */
static inline int link_under(const char *host, const char *domain)
{
    const size_t have = strlen(host), want = strlen(domain);
    return have >= want && link_same(host + have - want, domain, want) && (have == want || host[have - want - 1] == '.');
}

/* A name on the internet: dots, sound labels, not a number, and none of the endings of home
 * networks. What it stands for is checked again when the app connects (fetch.c). */
static inline int link_public_host(const char *host)
{
    static const char *const at_home[] = {"local", "localhost", "lan", "internal", "home", "corp", "intranet",
                                          "private", "arpa", "invalid", "onion", "router"};
    size_t label = 0;
    int dots = 0;
    const char *last = host;
    for (const char *at = host;; ++at)
    {
        if (*at == '.' || *at == '\0')
        {
            if (label == 0 || label > 63 || at[-1] == '-')
                return 0;
            if (*at == '\0')
                break;
            ++dots;
            label = 0;
            last = at + 1;
            continue;
        }
        if (!(link_digit(*at) || link_letter(*at) || (*at == '-' && label > 0)))
            return 0;
        ++label;
    }
    /* "192.168.1.1", "0x7f.1" and the like end in a number; no top-level name does. */
    if (dots == 0 || strlen(last) < 2 || !link_letter(last[0]))
        return 0;
    for (size_t i = 0; i < sizeof(at_home) / sizeof(at_home[0]); ++i)
        if (link_under(host, at_home[i]))
            return 0;
    return 1;
}

/* The part of a host one owner has: "download1.mediafire.com" -> "mediafire.com", and three parts
 * for "files.example.co.uk". A rule of thumb, only used to say which links came from the page's own
 * site; nothing is trusted for it. */
static inline const char *link_site(const char *host)
{
    const char *part[4] = {host, host, host, host};
    size_t count = 0;
    for (const char *at = host + strlen(host); at > host; --at)
        if (at[-1] == '.' && count < 3)
            part[count++] = at;
    if (count < 2)
        return host;
    if (strlen(part[0]) == 2 && (size_t)(part[0] - part[1]) <= 4)
        return count >= 3 ? part[2] : host;
    return part[1];
}

/* Whether a file on `host` is one the page's site (link_site) gives out itself: from the site, or from
 * the name one of them keeps for its files. */
static inline int link_own_files(const char *site, const char *host)
{
    return strcmp(link_site(host), site) == 0 ||
           (strcmp(site, "nexusmods.com") == 0 && link_under(host, "nexus-cdn.com"));
}

/* %XX decoded once (and '+' as a space in a query). 0 when it does not fit, is broken, or hides a
 * control character. */
static inline int link_decode(const char *in, size_t length, int query, char *out, size_t size)
{
    size_t used = 0;
    for (size_t at = 0; at < length; ++at)
    {
        unsigned char c = (unsigned char)in[at];
        if (c == '%')
        {
            if (length - at < 3 || link_hex(in[at + 1]) < 0 || link_hex(in[at + 2]) < 0)
                return 0;
            c = (unsigned char)(link_hex(in[at + 1]) * 16 + link_hex(in[at + 2]));
            at += 2;
        }
        else if (c == '+' && query)
            c = ' ';
        if (c < 32 || c == 127 || used + 1 >= size)
            return 0;
        out[used++] = (char)c;
    }
    out[used] = '\0';
    return 1;
}

/* A value of the query, still encoded. NULL without it. */
static inline const char *link_value(const char *url, const link_parts *parts, const char *key, size_t *length)
{
    const size_t want = strlen(key);
    for (size_t at = parts->query; at != 0 && at < parts->end;)
    {
        size_t stop = at;
        while (stop < parts->end && url[stop] != '&')
            ++stop;
        if (stop - at > want && url[at + want] == '=' && link_same(url + at, key, want))
        {
            *length = stop - at - want - 1;
            return url + at + want + 1;
        }
        at = stop + 1;
    }
    return NULL;
}

/* The file name in a Content-Disposition value: filename*=UTF-8''..., else filename="...". Never
 * with a folder in it. 0 without one. */
static inline int link_disposition(const char *value, char *name, size_t size)
{
    char found[LINK_NAME * 3];
    int got = 0;
    for (const char *at = value; !got && *at != '\0'; ++at)
        if (link_same(at, "filename*=", 10))
        {
            const char *from = at + 10;
            const char *quote = strchr(from, '\'');
            quote = quote != NULL ? strchr(quote + 1, '\'') : NULL;
            if (quote != NULL)
            {
                const size_t length = strcspn(quote + 1, ";\" ");
                got = link_decode(quote + 1, length, 0, found, sizeof(found)) && found[0] != '\0';
            }
            break;
        }
        else if (strlen(at) < 10)
            break;
    for (const char *at = value; !got && strlen(at) > 9; ++at)
        if (link_same(at, "filename=", 9))
        {
            const char *from = at + 9;
            size_t used = 0;
            const int quoted = *from == '"';
            if (quoted)
                ++from;
            for (; *from != '\0' && (quoted ? *from != '"' : *from != ';') && used + 1 < sizeof(found); ++from)
            {
                if (quoted && *from == '\\' && from[1] != '\0')
                    ++from;
                if ((unsigned char)*from < 32)
                    return 0;
                found[used++] = *from;
            }
            while (!quoted && used > 0 && found[used - 1] == ' ')
                --used;
            found[used] = '\0';
            got = used > 0;
            break;
        }
    if (!got)
        return 0;
    const char *base = found;
    for (const char *at = found; *at != '\0'; ++at)
        if (*at == '/' || *at == '\\')
            base = at + 1;
    if (base[0] == '\0' || strlen(base) >= size)
        return 0;
    memcpy(name, base, strlen(base) + 1);
    return 1;
}

/* Whether a name ends in one of `extensions` ("zip,7z,rar"). *part: 0 for a whole file, else which
 * part of a split one it is (x.part2.rar, x.7z.001, x.zip.003). */
static inline int link_extension(const char *name, const char *extensions, int *part)
{
    size_t length = strlen(name);
    *part = 0;
    if (length > 4 && name[length - 4] == '.' && link_digit(name[length - 3]) && link_digit(name[length - 2]) &&
        link_digit(name[length - 1]))
    {
        *part = atoi(name + length - 3);
        length -= 4;
        if (*part == 0)
            return 0;
    }
    for (const char *at = extensions; *at != '\0';)
    {
        const size_t size = strcspn(at, ",");
        if (size > 0 && length > size + 1 && name[length - size - 1] == '.' && link_same(name + length - size, at, size))
        {
            const size_t stem = length - size - 1;
            size_t digits = 0;
            while (digits < stem && digits < 4 && link_digit(name[stem - 1 - digits]))
                ++digits;
            if (*part == 0 && digits > 0 && stem > digits + 5 && link_same(name + stem - digits - 5, ".part", 5))
                *part = atoi(name + stem - digits);
            return 1;
        }
        at += size;
        if (*at == ',')
            ++at;
    }
    return 0;
}

/* Two spellings of one file's name: sites change spaces, dots, brackets and case. */
static inline int link_same_name(const char *a, const char *b)
{
    int any = 0;
    for (;;)
    {
        while (*a != '\0' && !link_digit(*a) && !link_letter(*a) && (unsigned char)*a < 128)
            ++a;
        while (*b != '\0' && !link_digit(*b) && !link_letter(*b) && (unsigned char)*b < 128)
            ++b;
        if (*a == '\0' || *b == '\0')
            return any && *a == *b;
        if (link_small(*a) != link_small(*b))
            return 0;
        any = 1;
        ++a;
        ++b;
    }
}

/* The name an address gives its file: a signed link's content-disposition, a "filename" value, or
 * the path's last part. 0 when it says none. */
static inline int link_name(const char *url, const link_parts *parts, char *name, size_t size)
{
    static const char *const said[] = {"response-content-disposition", "rscd", "content-disposition", "filename",
                                       "file_name"};
    char value[LINK_NAME * 3];
    size_t length = 0;
    for (size_t i = 0; i < sizeof(said) / sizeof(said[0]); ++i)
    {
        const char *at = link_value(url, parts, said[i], &length);
        if (at == NULL || !link_decode(at, length, 1, value, sizeof(value)))
            continue;
        if (i < 3 ? link_disposition(value, name, size)
                  : value[0] != '\0' && strpbrk(value, "/\\") == NULL && strlen(value) < size)
        {
            if (i >= 3)
                memcpy(name, value, strlen(value) + 1);
            return 1;
        }
    }
    const size_t end = parts->query != 0 ? parts->query - 1 : parts->end;
    size_t from = end;
    while (from > parts->path && url[from - 1] != '/')
        --from;
    if (from == end || !link_decode(url + from, end - from, 0, value, sizeof(value)) || strpbrk(value, "/\\") != NULL ||
        strlen(value) >= size)
        return 0;
    memcpy(name, value, strlen(value) + 1);
    return 1;
}

/* Routes of file hosts whose addresses say no name; what they are is asked before they count. */
static inline int link_nameless(const char *url, const link_parts *parts)
{
    const char *path = url + parts->path;
    const size_t length = (parts->query != 0 ? parts->query - 1 : parts->end) - parts->path;
    size_t value = 0;
    if (strcmp(parts->host, "drive.usercontent.google.com") == 0)
        return length == 9 && strncmp(path, "/download", 9) == 0 && link_value(url, parts, "id", &value) != NULL && value > 8;
    if (link_under(parts->host, "dl.dropboxusercontent.com"))
        return length > 20 && strncmp(path, "/cd/0/", 6) == 0;
    if (link_under(parts->host, "sharepoint.com") || link_under(parts->host, "microsoftpersonalcontent.com"))
        return length > 14 && link_same(path + length - 14, "/download.aspx", 14) &&
               link_value(url, parts, "tempauth", &value) != NULL && value > 16;
    if (strcmp(parts->host, "gamebanana.com") == 0 && length > 4 && strncmp(path, "/dl/", 4) == 0)
    {
        for (size_t at = 4; at < length; ++at)
            if (!link_digit(path[at]))
                return 0;
        return 1;
    }
    return 0;
}

static inline int64_t link_days(int year, int month, int day)
{
    year -= month <= 2;
    const int era = year / 400;
    const int of_era = year - era * 400;
    const int of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    return (int64_t)era * 146097 + of_era * 365 + of_era / 4 - of_era / 100 + of_year - 719468;
}

/* "20261222T101500Z" and "2026-12-22T10:15:00Z" (its colons may be %3A): seconds since 1970, 0 when
 * it is neither. */
static inline int64_t link_when(const char *text, size_t length)
{
    char plain[40];
    int digits[14];
    int count = 0;
    if (!link_decode(text, length, 0, plain, sizeof(plain)))
        return 0;
    for (const char *at = plain; *at != '\0' && count < 14; ++at)
        if (link_digit(*at))
            digits[count++] = *at - '0';
        else if (strchr("-:TZ", *at) == NULL)
            return 0;
    if (count != 14 && count != 8)
        return 0;
    for (; count < 14; ++count)
        digits[count] = 0;
    return link_days(digits[0] * 1000 + digits[1] * 100 + digits[2] * 10 + digits[3], digits[4] * 10 + digits[5],
                     digits[6] * 10 + digits[7]) * 86400 +
           (digits[8] * 10 + digits[9]) * 3600 + (digits[10] * 10 + digits[11]) * 60 + digits[12] * 10 + digits[13];
}

/* Whether the address says itself that its time is over: a signed link left in memory from before. */
static inline int link_expired(const char *url, const link_parts *parts, int64_t now)
{
    static const char *const until[] = {"expires", "expiration", "expiry", "exp", "x-expires"};
    size_t length = 0;
    const char *value;
    for (size_t i = 0; i < sizeof(until) / sizeof(until[0]); ++i)
        if ((value = link_value(url, parts, until[i], &length)) != NULL && length == 10)
        {
            int64_t when = 0;
            size_t at = 0;
            for (; at < length && link_digit(value[at]); ++at)
                when = when * 10 + (value[at] - '0');
            if (at == length && when <= now)
                return 1;
        }
    if ((value = link_value(url, parts, "X-Amz-Date", &length)) != NULL)
    {
        const int64_t began = link_when(value, length);
        value = link_value(url, parts, "X-Amz-Expires", &length);
        if (began != 0 && value != NULL && length > 0 && length < 8 && began + strtol(value, NULL, 10) <= now)
            return 1;
    }
    if ((value = link_value(url, parts, "se", &length)) != NULL && link_value(url, parts, "sig", &length) != NULL)
    {
        const char *stop = strchr(value, '&');
        const int64_t when = link_when(value, stop != NULL ? (size_t)(stop - value) : (size_t)(url + parts->end - value));
        if (when != 0 && when <= now)
            return 1;
    }
    return 0;
}

enum link_kind
{
    LINK_NOT = 0,
    LINK_NAMED = 1,   /* it says a file name with a wanted extension */
    LINK_UNNAMED = 2  /* a known file route; the name has to be asked */
};

static inline int link_kind_of(const char *url, const char *extensions, int64_t now)
{
    link_parts parts;
    char name[LINK_NAME];
    int part = 0;
    if (!link_split(url, &parts) || parts.path == parts.end || !link_public_host(parts.host) ||
        link_expired(url, &parts, now))
        return LINK_NOT;
    if (link_name(url, &parts, name, sizeof(name)) && link_extension(name, extensions, &part))
        return LINK_NAMED;
    return link_nameless(url, &parts) ? LINK_UNNAMED : LINK_NOT;
}

static inline uint64_t link_print(const char *text)
{
    uint64_t hash = 14695981039346656037ULL; /* FNV-1a: what is remembered of a link, never the link */
    for (; *text != '\0'; ++text)
        hash = (hash ^ (unsigned char)*text) * 1099511628211ULL;
    return hash;
}

/* ---- finding links in memory ---------------------------------------------------------------- */

static inline int link_boundary(unsigned char c)
{
    return c <= 32 || c == '"' || c == '\'' || c == '<' || c == '>' || c == '`';
}

/* One character at *at, of ASCII (step 1) or UTF-16LE text (step 2), JSON's "\/" and "\uXXXX"
 * decoded once. 1: a character; 2: the text ends here (an escaped quote); 0: none that an address
 * has, or the bytes end first. */
static inline int link_next_char(const unsigned char *bytes, size_t length, size_t step, size_t *at, unsigned char *out)
{
    if (*at > length || length - *at < step || (step == 2 && bytes[*at + 1] != 0))
        return 0;
    unsigned char c = bytes[*at];
    *at += step;
    if (c == '\\')
    {
        if (length - *at < step || (step == 2 && bytes[*at + 1] != 0))
            return 0;
        const unsigned char next = bytes[*at];
        if (next == '"' || next == '\'' || next == 'n' || next == 'r' || next == 't')
            return 2;
        if (next == '/')
        {
            *at += step;
            c = '/';
        }
        else if (next == 'u')
        {
            unsigned value = 0;
            if (length - *at < 5 * step)
                return 0;
            for (size_t i = 1; i <= 4; ++i)
            {
                const int digit = link_hex((char)bytes[*at + i * step]);
                if (digit < 0 || (step == 2 && bytes[*at + i * step + 1] != 0))
                    return 0;
                value = value * 16 + (unsigned)digit;
            }
            if (value > 126)
                return 0;
            *at += 5 * step;
            c = (unsigned char)value;
        }
        else
            return 0;
    }
    *out = c;
    return 1;
}

/* HTML's "&amp;" of the query decoded once; 0 for one that was escaped twice. */
static inline int link_unescape(char *url)
{
    char *query = strchr(url, '?');
    if (query == NULL)
        return 1;
    char *out = query;
    for (const char *in = query; *in != '\0'; ++in)
    {
        *out++ = *in;
        if (strncmp(in, "&amp;", 5) == 0)
            in += 4;
    }
    *out = '\0';
    return strstr(query, "&amp;") == NULL;
}

/* Told each whole link, and "blob:" alone for each address of something the page built itself;
 * nonzero ends the search. */
typedef int (*link_found)(void *context, const char *url);

static inline int link_after_blob(const unsigned char *bytes, size_t at, size_t step)
{
    static const char scheme[] = "blob:";
    if (at < 5 * step)
        return 0;
    for (size_t i = 0; i < 5; ++i)
        if (bytes[at - (5 - i) * step] != (unsigned char)scheme[i] || (step == 2 && bytes[at - (5 - i) * step + 1] != 0))
            return 0;
    return 1;
}

/* Every whole https address in `bytes`: one with a boundary on both sides. One the bytes cut off is
 * left out; the reader's overlap brings it whole the next time. The caller filters. */
static inline int link_scan(const unsigned char *bytes, size_t length, link_found found, void *context)
{
    static const char scheme[] = "https:";
    char url[LINK_SIZE];
    int stop = 0;
    for (size_t i = 0; !stop && i + 8 <= length; ++i)
    {
        const unsigned char *next = (const unsigned char *)memchr(bytes + i, 'h', length - i);
        if (next == NULL)
            break;
        i = (size_t)(next - bytes);
        if (length - i < 8)
            break;
        const size_t step = bytes[i + 1] == 't' ? 1 : bytes[i + 1] == 0 && bytes[i + 2] == 't' ? 2 : 0;
        /* A string in memory begins right behind its header, whose bytes are no text. */
        if (step != 0 && link_after_blob(bytes, i, step) && length - i >= 8 * step && bytes[i + 7 * step] == '/')
        {
            stop = found(context, "blob:");
            continue;
        }
        if (step == 0 || (i > 0 && bytes[i - 1] <= 126 &&
                          (step == 1 ? !link_boundary(bytes[i - 1]) : i < 2 || bytes[i - 1] != 0 || !link_boundary(bytes[i - 2]))))
            continue;
        size_t at = i;
        size_t used = 0;
        unsigned char c = 0;
        for (;;)
        {
            const int got = link_next_char(bytes, length, step, &at, &c);
            if (got == 0 || (used < 6 && (got != 1 || c != (unsigned char)scheme[used])))
                break;
            if (got == 2 || link_boundary(c))
            {
                url[used] = '\0';
                if (used > 8 && link_unescape(url))
                {
                    char *fragment = strchr(url, '#');
                    if (fragment != NULL)
                        *fragment = '\0';
                    stop = found(context, url);
                }
                break;
            }
            if (c > 126 || used + 1 >= sizeof(url))
                break;
            url[used++] = (char)c;
        }
    }
    volatile char *wipe = url;
    for (size_t i = 0; i < sizeof(url); ++i)
        wipe[i] = 0;
    return stop;
}

#endif
