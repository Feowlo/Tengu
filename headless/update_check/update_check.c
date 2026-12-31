/*
 * ps5-native-app-boilerplate - What the update check reads: versions, JSON and param.json.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * See update_check.h. This file is C11 and also compiles as C++.
 *
 * What it reads comes from the network, so nothing here trusts it: every
 * length is checked, strings are copied only into buffers that hold them, and
 * nesting is bounded. A value that doesn't fit is an error, unless the caller
 * asked for a long text to be cut.
 */
#include "update_check.h"

#include <string.h>

/* Content versions: NN.NNN.NNN, compared as three numbers. */

int update_check_version_parse(const char *text, unsigned parts[3])
{
    static const char shape[] = "dd.ddd.ddd";
    unsigned values[3] = {0, 0, 0};
    unsigned field = 0;
    size_t i;
    if (text == NULL)
        return 0;
    for (i = 0; shape[i] != '\0'; ++i)
    {
        const char c = text[i];
        if (shape[i] == '.')
        {
            if (c != '.')
                return 0;
            ++field;
        }
        else
        {
            if (c < '0' || c > '9')
                return 0;
            values[field] = values[field] * 10u + (unsigned)(c - '0');
        }
    }
    if (text[i] != '\0')
        return 0;
    if (parts != NULL)
    {
        parts[0] = values[0];
        parts[1] = values[1];
        parts[2] = values[2];
    }
    return 1;
}

int update_check_version_compare(const char *left, const char *right, int *comparable)
{
    unsigned a[3];
    unsigned b[3];
    int i;
    const int ok = update_check_version_parse(left, a) && update_check_version_parse(right, b);
    if (comparable != NULL)
        *comparable = ok;
    if (!ok)
        return 0;
    for (i = 0; i < 3; ++i)
    {
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

/* A release's tag as a content version: "v1.000.060" and "1.000.060" are 01.000.060. */
int update_check_version_from_tag(const char *tag, char out[12])
{
    size_t length;
    if (tag == NULL || out == NULL)
        return 0;
    if (tag[0] == 'v' || tag[0] == 'V')
        ++tag;
    length = strlen(tag);
    if (length == 9)
    {
        out[0] = '0';
        memcpy(out + 1, tag, 10);
    }
    else if (length == 10)
    {
        memcpy(out, tag, 11);
    }
    else
    {
        return 0;
    }
    return update_check_version_parse(out, NULL);
}

/* A reader for one string value of a top-level JSON object. */

typedef struct json_cursor
{
    const char *at;
    const char *end;
} json_cursor;

static void json_skip_space(json_cursor *c)
{
    while (c->at < c->end && (*c->at == ' ' || *c->at == '\t' || *c->at == '\n' || *c->at == '\r'))
        ++c->at;
}

static int json_hex(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Reads a string at the cursor. With `out`, copies it (UTF-8) and fails when it doesn't fit,
 * unless `cut` is given: then it keeps the whole characters that fit and sets *cut. Without
 * `out`, only skips it. Returns 1 on success. */
static int json_read_string(json_cursor *c, char *out, size_t size, int *cut)
{
    size_t used = 0;
    int full = 0;
    if (c->at >= c->end || *c->at != '"')
        return 0;
    ++c->at;
    while (c->at < c->end)
    {
        unsigned code = (unsigned char)*c->at++;
        char encoded[3] = {0, 0, 0};
        size_t count = 1;
        size_t i;
        int escaped_code_point = 0; /* bytes of the text itself are already UTF-8 */
        if (code == '"')
        {
            if (out != NULL)
                out[used] = '\0';
            return 1;
        }
        if (code < 0x20)
            return 0;
        if (code == '\\')
        {
            if (c->at >= c->end)
                return 0;
            code = (unsigned char)*c->at++;
            switch (code)
            {
            case '"':
            case '\\':
            case '/':
                break;
            case 'b':
                code = '\b';
                break;
            case 'f':
                code = '\f';
                break;
            case 'n':
                code = '\n';
                break;
            case 'r':
                code = '\r';
                break;
            case 't':
                code = '\t';
                break;
            case 'u':
                if (c->end - c->at < 4)
                    return 0;
                code = 0;
                for (i = 0; i < 4; ++i)
                {
                    const int digit = json_hex(c->at[i]);
                    if (digit < 0)
                        return 0;
                    code = code * 16u + (unsigned)digit;
                }
                c->at += 4;
                if (code >= 0xD800u && code <= 0xDFFFu)
                    code = '?'; /* surrogate halves: nothing this reader needs */
                escaped_code_point = 1;
                break;
            default:
                return 0;
            }
        }
        if (!escaped_code_point || code < 0x80u)
        {
            encoded[0] = (char)code;
        }
        else if (code < 0x800u)
        {
            encoded[0] = (char)(0xC0u | (code >> 6));
            encoded[1] = (char)(0x80u | (code & 0x3Fu));
            count = 2;
        }
        else
        {
            encoded[0] = (char)(0xE0u | (code >> 12));
            encoded[1] = (char)(0x80u | ((code >> 6) & 0x3Fu));
            encoded[2] = (char)(0x80u | (code & 0x3Fu));
            count = 3;
        }
        if (out != NULL && !full)
        {
            if (used + count < size)
            {
                for (i = 0; i < count; ++i)
                    out[used + i] = encoded[i];
                used += count;
            }
            else if (cut != NULL)
            {
                full = 1;
                *cut = 1;
                /* Not half a character: the text's own bytes arrive one at a time. */
                if (((unsigned char)encoded[0] & 0xC0u) == 0x80u)
                {
                    while (used > 0 && ((unsigned char)out[used - 1] & 0xC0u) == 0x80u)
                        --used;
                    if (used > 0)
                        --used;
                }
            }
            else
            {
                return 0;
            }
        }
    }
    return 0;
}

static int json_string(json_cursor *c, char *out, size_t size)
{
    return json_read_string(c, out, size, NULL);
}

/* Skips one value of any type. Returns 1 on success. */
static int json_skip_value(json_cursor *c)
{
    int depth = 0;
    if (c->at >= c->end)
        return 0;
    if (*c->at == '"')
        return json_string(c, NULL, 0);
    if (*c->at != '{' && *c->at != '[')
    {
        const char *start = c->at;
        while (c->at < c->end && *c->at != ',' && *c->at != '}' && *c->at != ']' && *c->at != ' ' &&
               *c->at != '\t' && *c->at != '\n' && *c->at != '\r')
            ++c->at;
        return c->at > start;
    }
    while (c->at < c->end)
    {
        const char ch = *c->at;
        if (ch == '"')
        {
            if (!json_string(c, NULL, 0))
                return 0;
            continue;
        }
        ++c->at;
        if (ch == '{' || ch == '[')
        {
            if (++depth > 64)
                return 0;
        }
        else if ((ch == '}' || ch == ']') && --depth == 0)
        {
            return 1;
        }
    }
    return 0;
}

int update_check_json_member(const char *json, size_t length, const char *key, const char **value,
                             size_t *value_length)
{
    json_cursor c;
    char name[64];
    if (json == NULL || key == NULL || value == NULL || value_length == NULL)
        return -1;
    c.at = json;
    c.end = json + length;
    json_skip_space(&c);
    if (c.at >= c.end || *c.at != '{')
        return -1;
    ++c.at;
    for (;;)
    {
        const char *start;
        json_cursor probe;
        int matches = 0;
        json_skip_space(&c);
        if (c.at < c.end && *c.at == '}')
            return 0;
        /* A name too long for `name` can't be the one asked for; it is skipped whole. */
        probe = c;
        if (json_string(&probe, name, sizeof(name)))
        {
            c = probe;
            matches = strcmp(name, key) == 0;
        }
        else if (!json_string(&c, NULL, 0))
        {
            return -1;
        }
        json_skip_space(&c);
        if (c.at >= c.end || *c.at != ':')
            return -1;
        ++c.at;
        json_skip_space(&c);
        start = c.at;
        if (!json_skip_value(&c))
            return -1;
        if (matches)
        {
            *value = start;
            *value_length = (size_t)(c.at - start);
            return 1;
        }
        json_skip_space(&c);
        if (c.at < c.end && *c.at == ',')
        {
            ++c.at;
            continue;
        }
        if (c.at < c.end && *c.at == '}')
            return 0;
        return -1;
    }
}

int update_check_json_text(const char *json, size_t length, const char *key, char *out, size_t size,
                           int *cut)
{
    const char *value = NULL;
    size_t value_length = 0;
    json_cursor c;
    int found;
    if (out == NULL || size == 0)
        return -1;
    found = update_check_json_member(json, length, key, &value, &value_length);
    if (found != 1)
        return found;
    if (value_length == 4 && memcmp(value, "null", 4) == 0)
        return 2;
    c.at = value;
    c.end = value + value_length;
    return json_read_string(&c, out, size, cut) ? 1 : -1;
}

int update_check_json_string(const char *json, size_t length, const char *key, char *out,
                             size_t size)
{
    return update_check_json_text(json, length, key, out, size, NULL);
}

int update_check_json_next(const char *array, size_t length, size_t *at, const char **element,
                           size_t *element_length)
{
    json_cursor c;
    const char *start;
    if (array == NULL || at == NULL || element == NULL || element_length == NULL || length < 2 ||
        array[0] != '[' || *at >= length)
        return -1;
    c.at = array + (*at == 0 ? 1 : *at);
    c.end = array + length;
    json_skip_space(&c);
    if (c.at < c.end && *c.at == ']')
        return 0;
    if (*at != 0)
    {
        if (c.at >= c.end || *c.at != ',')
            return -1;
        ++c.at;
        json_skip_space(&c);
    }
    start = c.at;
    if (!json_skip_value(&c))
        return -1;
    *element = start;
    *element_length = (size_t)(c.at - start);
    *at = (size_t)(c.at - array);
    return 1;
}

int update_check_json_complete_array(const char *json, size_t length)
{
    json_cursor c;
    if (json == NULL)
        return 0;
    c.at = json;
    c.end = json + length;
    json_skip_space(&c);
    if (c.at >= c.end || *c.at != '[' || !json_skip_value(&c))
        return 0;
    json_skip_space(&c);
    return c.at == c.end;
}

/* 1 when the text is one whole JSON object and nothing else. An answer cut short in transit
 * can hold complete-looking fields; it is refused as a whole rather than half-trusted. */
int update_check_json_complete(const char *json, size_t length)
{
    json_cursor c;
    if (json == NULL)
        return 0;
    c.at = json;
    c.end = json + length;
    json_skip_space(&c);
    if (c.at >= c.end || *c.at != '{')
        return 0;
    ++c.at;
    json_skip_space(&c);
    if (c.at < c.end && *c.at == '}')
    {
        ++c.at;
    }
    else
    {
        for (;;)
        {
            json_skip_space(&c);
            if (!json_string(&c, NULL, 0))
                return 0;
            json_skip_space(&c);
            if (c.at >= c.end || *c.at != ':')
                return 0;
            ++c.at;
            json_skip_space(&c);
            if (!json_skip_value(&c))
                return 0;
            json_skip_space(&c);
            if (c.at >= c.end)
                return 0;
            if (*c.at == ',')
            {
                ++c.at;
                continue;
            }
            if (*c.at != '}')
                return 0;
            ++c.at;
            break;
        }
    }
    json_skip_space(&c);
    return c.at == c.end;
}

#ifndef UPDATE_CHECK_NO_NETWORK

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif
    int sceKernelOpen(const char *path, int flags, int mode);
    int64_t sceKernelRead(int descriptor, void *buffer, size_t length);
    int sceKernelClose(int descriptor);
#ifdef __cplusplus
}
#endif

int update_check_read_param(const char *path, char title_id[10], char content_version[12])
{
    static char text[16384];
    size_t used = 0;
    const int descriptor = sceKernelOpen(path, 0, 0);
    if (descriptor < 0)
        return 0;
    while (used < sizeof(text))
    {
        const int64_t got = sceKernelRead(descriptor, text + used, sizeof(text) - used);
        if (got <= 0)
            break;
        used += (size_t)got;
    }
    (void)sceKernelClose(descriptor);
    return used < sizeof(text) &&
           update_check_json_string(text, used, "titleId", title_id, 10) == 1 &&
           update_check_json_string(text, used, "contentVersion", content_version, 12) == 1;
}

#endif /* UPDATE_CHECK_NO_NETWORK */
