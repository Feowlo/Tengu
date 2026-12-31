// SPDX-License-Identifier: GPL-3.0-or-later
/* memcpy, memmove and memset on the 64-bit window, for the whole PS5 executable (EglantinePS5).
 *
 * Host code that touches a guest page the window cannot show has that one instruction made through
 * the backing (headless/window_redo.h), which reads the instruction from the app's own program
 * file. The executable imports these three from the console's libSceLibcInternal, whose code no
 * file of ours holds, and the NVN direct renderer copies the game's memory with them. So a call
 * with an address in the window is done here, in code of the app; every other call goes on to the
 * library, two compares later (tools/link-headless-native.sh: --wrap; memcmp is the app's own
 * already, src/fast_memcmp.c).
 *
 * headless/window_redo_check.cpp checks them, on pages apart in the backing too. */
#include <stddef.h>
#include <stdint.h>

#include <immintrin.h>

/* The compiler must not turn the loops below into calls of what they stand for. */
#if defined(__has_attribute) && __has_attribute(no_builtin)
#define EDEN_NO_BUILTIN __attribute__((no_builtin))
#else
#define EDEN_NO_BUILTIN
#endif
#define EDEN_WINDOW_CODE EDEN_NO_BUILTIN __attribute__((noinline, used, target("avx2")))

void *__real_memcpy(void *to, const void *from, size_t size);
void *__real_memmove(void *to, const void *from, size_t size);
void *__real_memset(void *to, int value, size_t size);
void *__wrap_memcpy(void *to, const void *from, size_t size);
void *__wrap_memmove(void *to, const void *from, size_t size);
void *__wrap_memset(void *to, int value, size_t size);
void eden_window_memory_range(uintptr_t base, size_t size);
void *eden_window_copy(void *to, const void *from, size_t size);
void *eden_window_fill(void *to, int value, size_t size);

typedef uint64_t __attribute__((may_alias, aligned(1))) eden_window_u64;

/* The window; no size, so no address in it, until there is one (src/host_memory.cpp). */
static uintptr_t window_base;
static size_t window_size;

void eden_window_memory_range(uintptr_t base, size_t size)
{
    __atomic_store_n(&window_size, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&window_base, base, __ATOMIC_RELEASE);
    __atomic_store_n(&window_size, size, __ATOMIC_RELEASE);
}

static inline __attribute__((always_inline)) int in_window(const void *address)
{
    return __builtin_expect((uintptr_t)address - window_base < window_size, 0);
}

/* Any overlap: backwards when `to` lies in [from, from + size). */
EDEN_WINDOW_CODE void *eden_window_copy(void *to, const void *from, size_t size)
{
    unsigned char *const d = (unsigned char *)to;
    const unsigned char *const s = (const unsigned char *)from;
    if ((uintptr_t)d - (uintptr_t)s >= size) {
        size_t at = 0;
        for (; at + 128 <= size; at += 128) {
            const __m256i a = _mm256_loadu_si256((const __m256i *)(s + at));
            const __m256i b = _mm256_loadu_si256((const __m256i *)(s + at + 32));
            const __m256i c = _mm256_loadu_si256((const __m256i *)(s + at + 64));
            const __m256i e = _mm256_loadu_si256((const __m256i *)(s + at + 96));
            _mm256_storeu_si256((__m256i *)(d + at), a);
            _mm256_storeu_si256((__m256i *)(d + at + 32), b);
            _mm256_storeu_si256((__m256i *)(d + at + 64), c);
            _mm256_storeu_si256((__m256i *)(d + at + 96), e);
        }
        for (; at + 32 <= size; at += 32)
            _mm256_storeu_si256((__m256i *)(d + at), _mm256_loadu_si256((const __m256i *)(s + at)));
        for (; at + 8 <= size; at += 8)
            *(eden_window_u64 *)(d + at) = *(const eden_window_u64 *)(s + at);
        for (; at < size; ++at)
            d[at] = s[at];
        return to;
    }
    size_t left = size;
    for (; left >= 32; left -= 32)
        _mm256_storeu_si256((__m256i *)(d + left - 32), _mm256_loadu_si256((const __m256i *)(s + left - 32)));
    for (; left >= 8; left -= 8)
        *(eden_window_u64 *)(d + left - 8) = *(const eden_window_u64 *)(s + left - 8);
    for (; left; --left)
        d[left - 1] = s[left - 1];
    return to;
}

EDEN_WINDOW_CODE void *eden_window_fill(void *to, int value, size_t size)
{
    unsigned char *const d = (unsigned char *)to;
    const __m256i wide = _mm256_set1_epi8((char)value);
    size_t at = 0;
    for (; at + 32 <= size; at += 32)
        _mm256_storeu_si256((__m256i *)(d + at), wide);
    for (; at + 8 <= size; at += 8)
        *(eden_window_u64 *)(d + at) = 0x0101010101010101ull * (unsigned char)value;
    for (; at < size; ++at)
        d[at] = (unsigned char)value;
    return to;
}

EDEN_NO_BUILTIN __attribute__((used)) void *__wrap_memcpy(void *to, const void *from, size_t size)
{
    if (in_window(to) || in_window(from))
        return eden_window_copy(to, from, size);
    return __real_memcpy(to, from, size);
}
EDEN_NO_BUILTIN __attribute__((used)) void *__wrap_memmove(void *to, const void *from, size_t size)
{
    if (in_window(to) || in_window(from))
        return eden_window_copy(to, from, size);
    return __real_memmove(to, from, size);
}
EDEN_NO_BUILTIN __attribute__((used)) void *__wrap_memset(void *to, int value, size_t size)
{
    if (in_window(to))
        return eden_window_fill(to, value, size);
    return __real_memset(to, value, size);
}
