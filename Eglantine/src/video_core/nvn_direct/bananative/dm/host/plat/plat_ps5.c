// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Platform layer, PS5 side (EglantinePS5): the services plat.h names on the console's FreeBSD-like C library (libkernel's pthreads, no /proc, no Linux system calls), in the place
// of plat_android.c, whose structure and portable parts (thread slots, work queues, the save swap's journal: Banana Native, MIT, see LICENSE in bananative) this file keeps.
// The NVN direct renderer itself uses the tables, the clocks, the safe memory reads, the address waits and this thread's system time; the rest of plat.h is here so the
// library is whole. What the console cannot answer (another thread's state, the process's mappings, extended attributes) logs a [RED] line once and fails the way plat.h
// says the call fails, so a caller's fallback runs.
#include "../dm.h"
#include <dirent.h>
#include <fcntl.h>
#include <malloc_np.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#if !defined(ENODATA)   // (FreeBSD's name for it: plat.h's PLAT_ENOATTR is Linux's)
#define ENODATA ENOATTR
#endif
int pthread_attr_get_np(pthread_t, pthread_attr_t *);   // <pthread_np.h> (not included: bananative/shim/ps5/posix.h says why)
void nvn_direct_ps5_thread_name(const char *name);      // nvn_direct_log.cpp: the emulator names and places the thread

#define RED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) LOG("[RED] " __VA_ARGS__); } while (0)
#define NS 1000000000ull
// For the process's life, as nvn_reset.c's own variables: out of the sections nvn_direct_reset returns to their initial values (a pipe's descriptors would leak there,
// and so would the C library's objects behind a mutex or a condition variable, which libkernel allocates at their first use)
#define KEPT __attribute__((section("nvn_direct_kept")))

// ---- Object file conventions ----
// The tables are ELF sections; the linker bounds each by __start_<name> / __stop_<name>. Weak: an image without the section has none
#define TABLE(n) extern const char __start_##n[] __attribute__((weak, visibility("hidden"))), __stop_##n[] __attribute__((weak, visibility("hidden")));
TABLE(swhle) TABLE(swforce) TABLE(swnvn)
const void *plat_table(const char *name, unsigned long *size) {
    const char *b = NULL, *e = NULL;
    if (!strcmp(name, "swhle")) { b = __start_swhle; e = __stop_swhle; }
    else if (!strcmp(name, "swforce")) { b = __start_swforce; e = __stop_swforce; }
    else if (!strcmp(name, "swnvn")) { b = __start_swnvn; e = __stop_swnvn; }
    *size = b && e > b ? (unsigned long)(e - b) : 0;
    return *size ? b : NULL;
}

// ---- Time ----
uint64_t plat_clock_ns(clockid_t c) { struct timespec ts = {0, 0}; clock_gettime(c, &ts); return (uint64_t)ts.tv_sec * NS + (uint64_t)ts.tv_nsec; }   // (0 for a clock the console refuses)
uint64_t plat_abs_time(void) { return plat_clock_ns(CLOCK_MONOTONIC); }
void plat_timebase(plat_timebase_t *tb) { tb->numer = tb->denom = 1; }
void plat_wait_until(uint64_t abs) {   // relative sleeps until the clock is there (an interrupted or early one sleeps again)
    for (uint64_t now; (now = plat_abs_time()) < abs;) {
        struct timespec ts = {(time_t)((abs - now) / NS), (long)((abs - now) % NS)};
        nanosleep(&ts, NULL);
    }
}
int64_t plat_process_age_ns(void) { return -1; }   // (no /proc: unknown)
static struct timespec deadline(clockid_t c, uint64_t ns) { uint64_t dl = plat_clock_ns(c) + ns; return (struct timespec){(time_t)(dl / NS), (long)(dl % NS)}; }

// ---- Memory ----
// Copies through the kernel, which fails with EFAULT on a page that is not mapped (readable / writable) where a memcpy would fault: the bytes go through a pipe, written
// from their source and read into their destination, a piece at a time that the pipe's buffer always holds (a write to an empty pipe never waits for its reader). The
// console has no process_vm_readv. One copy at a time on a pipe; a pipe a failed copy may have left bytes in is closed (the next copy opens another).
// EglantinePS5 (DM_PS5_COPY_PIPES, read once; default 8, 1 = one pipe as before): COPY_PIPES pipes, each with its own lock. With one, every guest read of the
// process waited for the one before: the replay's per-draw handle reads (vka_draw.c), the frame path's translations and its checks of the shader-ahead jobs (each
// logged read made again), the shader-ahead workers' translations (bench-cp-1p: 2669 reads in 169 ms, 63 us each, in a 214 ms frame). Those workers run at the
// lowest priority (767): one preempted while it held the lock held up every read of the frame path (a priority inversion no raise reached). A copy now takes
// the first free pipe from its thread's own, a held one only when all are busy
enum { COPY_PIECE = 4096, COPY_PIPES = 8 };
static struct { pthread_mutex_t mu; int fd[2]; } g_copy[COPY_PIPES] KEPT = {[0 ... COPY_PIPES - 1] = {PTHREAD_MUTEX_INITIALIZER, {-1, -1}}};
static _Atomic unsigned g_copy_next KEPT;
static int copy_pipes(void) {
    static int n KEPT;
    if (!n) { const char *e = getenv("DM_PS5_COPY_PIPES"); int v = e && *e ? atoi(e) : COPY_PIPES; n = v < 1 ? 1 : v > COPY_PIPES ? COPY_PIPES : v; }
    return n;
}
static void copy_pipe_close(int i) { if (g_copy[i].fd[0] >= 0) { close(g_copy[i].fd[0]); close(g_copy[i].fd[1]); } g_copy[i].fd[0] = g_copy[i].fd[1] = -1; }
static int vm_copy(uint64_t addr, void *local, size_t len, int wr) {
    if (!len) return 0;
    int r = 0;
    static __thread int own = -1;   // this thread's first choice (spread over the pipes as threads come)
    const int np = copy_pipes();
    if (own < 0 || own >= np) own = (int)(atomic_fetch_add_explicit(&g_copy_next, 1, memory_order_relaxed) % (unsigned)np);
    int i = -1;
    for (int k = 0; k < np && i < 0; k++) { const int c = (own + k) % np; if (!pthread_mutex_trylock(&g_copy[c].mu)) i = c; }
    if (i < 0) { i = own; pthread_mutex_lock(&g_copy[i].mu); }
    int *const fd = g_copy[i].fd;
    for (size_t done = 0; done < len;) {
        size_t k = len - done > COPY_PIECE ? COPY_PIECE : len - done, got = 0;
        const uint8_t *from = wr ? (const uint8_t *)local + done : (const uint8_t *)(uintptr_t)addr + done;
        uint8_t *to = wr ? (uint8_t *)(uintptr_t)addr + done : (uint8_t *)local + done;
        if (fd[0] < 0 && pipe(fd)) { fd[0] = fd[1] = -1; r = -1; break; }
        ssize_t w; do w = write(fd[1], from, k); while (w < 0 && errno == EINTR);
        while (w == (ssize_t)k && got < k) {
            ssize_t n = read(fd[0], to + got, k - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (got != k) { copy_pipe_close(i); r = -1; break; }
        done += k;
    }
    pthread_mutex_unlock(&g_copy[i].mu);
    return r;
}
int plat_mem_read(uint64_t addr, void *out, size_t len) { return vm_copy(addr, out, len, 0); }
int plat_mem_write(uint64_t addr, const void *src, size_t len) { return vm_copy(addr, (void *)src, len, 1); }
int plat_mem_region(uint64_t addr, uint64_t *start, uint64_t *size, int *prot) {
    (void)addr; (void)start; (void)size; (void)prot; RED_ONCE("the process's mappings cannot be read on the PS5 (no /proc/self/maps): plat_mem_region answers not mapped"); return -1;
}
void *plat_mem_alias(void *addr, size_t len) { (void)addr; (void)len; RED_ONCE("a writable alias of guest pages is not on the PS5 (the guest's memory is the emulator's)"); return NULL; }
void plat_icache_invalidate(void *p, size_t len) { __builtin___clear_cache((char *)p, (char *)p + len); }
size_t plat_page_size(void) { return (size_t)getpagesize(); }
// The guest address block is the emulator's (its fastmem arena): this host reserves none
void *plat_mem_reserve(size_t size) { (void)size; RED_ONCE("no guest address block is reserved on the PS5 (the guest's memory is the emulator's)"); return NULL; }
int64_t plat_footprint_bytes(void) { return -1; }   // (no /proc: unknown)

struct plat_zone { char unused; };
static struct plat_zone g_zone;
plat_zone_t *plat_zone_create(const char *name) { (void)name; return &g_zone; }   // the process heap (the port's allocator behind malloc)
void *plat_zone_malloc(plat_zone_t *z, size_t n) { (void)z; return malloc(n); }
void *plat_zone_memalign(plat_zone_t *z, size_t align, size_t n) { (void)z; void *p = NULL; return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, n) ? NULL : p; }
void *plat_zone_realloc(plat_zone_t *z, void *p, size_t n) { (void)z; return realloc(p, n); }
void plat_zone_free(plat_zone_t *z, void *p) { (void)z; free(p); }
size_t plat_malloc_size(const void *p) { return malloc_usable_size(p); }
size_t plat_malloc_good_size(size_t n) { return n; }

// ---- Guest thread slots ----
// As on the x86-64 Linux port: a thread-local block stands in for Bionic's TCB slots (the rewritten guest code that reads them is arm64's, never run here)
#define TLS_SLOT_APP 2
#define SLOTS_MAGIC 0x4e58534c4f545321ull   // "NXSLOTS!"
typedef struct { plat_slots_t s; uint64_t magic; } slots_block;
static pthread_key_t g_slots_key; static pthread_once_t g_slots_once = PTHREAD_ONCE_INIT;
__thread plat_slots_t *plat_slots_x86;
static __thread void *g_tcb_x86[4];
static void **tcb(void) { return g_tcb_x86; }
static void slots_free(void *p) { void **tp = tcb(); if (tp[TLS_SLOT_APP] == p) tp[TLS_SLOT_APP] = NULL; free(p); }
static void slots_key_init(void) { if (pthread_key_create(&g_slots_key, slots_free)) die("cannot create the thread slot key"); }
plat_slots_t *plat_slots_own(void) {
    void **tp = tcb();
    slots_block *b = tp[TLS_SLOT_APP];
    if (b) { if (b->magic != SLOTS_MAGIC) die("[RED] the thread slot block holds %p, not this host's thread slots", (void *)b); return &b->s; }
    pthread_once(&g_slots_once, slots_key_init);
    if (!(b = calloc(1, sizeof *b))) die("thread slot allocation failed");
    b->magic = SLOTS_MAGIC; tp[TLS_SLOT_APP] = b; pthread_setspecific(g_slots_key, b);
    plat_slots_x86 = &b->s;
    return &b->s;
}
void plat_slots_init(void) { plat_slots_own(); }
uint64_t plat_slot_key_entry(unsigned slot) { return (uint64_t)slot * 8; }
void plat_slot_check(uint64_t off) {
    dm_slot_set(18, (void *)0x1234);
    uint8_t *base = tcb()[TLS_SLOT_APP];
    if (!base || *(uint64_t *)(base + off) != 0x1234) die("thread slot layout mismatch (key page entry %#llx)", (unsigned long long)off);
    dm_slot_set(18, 0);
}

// ---- Threads ----
// A thread's kernel ID is known to the thread itself only (pthread_getthreadid_np; gettid in bananative/shim/ps5/posix.h): another thread's is -1, as on glibc before 2.42
plat_thread_t plat_thread_of(pthread_t t) { (void)t; return (plat_thread_t)-1; }
plat_thread_t plat_thread_self(void) { return (plat_thread_t)gettid(); }
void plat_thread_self_release(plat_thread_t t) { (void)t; }
void plat_thread_set_name(const char *name) { nvn_direct_ps5_thread_name(name); }
void plat_thread_stack(uint64_t *top, uint64_t *size) {
    pthread_attr_t a; void *lo = NULL; size_t n = 0;
    if (!pthread_attr_init(&a)) { if (!pthread_attr_get_np(pthread_self(), &a)) pthread_attr_getstack(&a, &lo, &n); pthread_attr_destroy(&a); }
    *top = (uint64_t)(uintptr_t)lo + n; *size = n;
}
// Stopping another thread where it is: Linux signals it by its kernel ID (tgkill) and parks it on a futex in the handler. The console's pthread_kill takes a pthread_t,
// which a kernel ID does not give, and the emulator has its own signal handlers and crash reports: no thread is ever suspended here
int plat_thread_suspend(plat_thread_t t) { (void)t; RED_ONCE("threads are not suspended on the PS5 (no dump of another thread's registers)"); return -1; }
int plat_thread_get_regs(plat_thread_t t, plat_regs_t *r) { (void)t; (void)r; return -1; }
void plat_thread_resume(plat_thread_t t) { (void)t; }
int plat_thread_run_state(plat_thread_t t) { (void)t; return -1; }   // (no /proc/self/task: unknown)
int64_t plat_thread_cpu_us(plat_thread_t t) {   // this thread's from its CPU-time clock; another thread's is unknown
    struct timespec ts;
    if (t != plat_thread_self() || clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) return -1;
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
int64_t plat_thread_self_system_ns(void) {
    struct rusage ru; if (getrusage(RUSAGE_THREAD, &ru)) return 0;
    return (int64_t)ru.ru_stime.tv_sec * 1000000000ll + (int64_t)ru.ru_stime.tv_usec * 1000ll;
}
int plat_threads(plat_thread_t **list, unsigned *n) { (void)list; (void)n; return -1; }   // (no /proc/self/task: the list is not known)
void plat_threads_release(plat_thread_t *list, unsigned n) { (void)n; free(list); }
// Classes: the port gives its threads their CPUs and priorities by name (plat_thread_set_name); a class changes nothing
int plat_qos_set_self(plat_qos_t q) { (void)q; return -1; }
plat_qos_t plat_qos_of(pthread_t t) { (void)t; return PLAT_QOS_UNSPECIFIED; }
void *plat_qos_override_start(pthread_t t, plat_qos_t q) { (void)t; (void)q; return NULL; }
void plat_qos_override_end(void *ov) { (void)ov; }

// A counting semaphore: a mutex and a condition variable on the monotonic clock (libkernel's sem_t has no wait on that clock)
struct plat_sem { pthread_mutex_t mu; pthread_cond_t cv; long n; };
static int cond_init_monotonic(pthread_cond_t *cv) {
    pthread_condattr_t ca; if (pthread_condattr_init(&ca)) return -1;
    int r = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) || pthread_cond_init(cv, &ca);
    pthread_condattr_destroy(&ca); return r ? -1 : 0;
}
plat_sem_t *plat_sem_create(long value) {
    plat_sem_t *s = malloc(sizeof *s); if (!s) return NULL;
    if (pthread_mutex_init(&s->mu, NULL)) { free(s); return NULL; }
    if (cond_init_monotonic(&s->cv)) { pthread_mutex_destroy(&s->mu); free(s); return NULL; }
    s->n = value; return s;
}
void plat_sem_signal(plat_sem_t *s) { pthread_mutex_lock(&s->mu); s->n++; pthread_cond_signal(&s->cv); pthread_mutex_unlock(&s->mu); }
int plat_sem_wait_ns(plat_sem_t *s, int64_t ns) {
    struct timespec dl = deadline(CLOCK_MONOTONIC, ns < 0 ? 0 : (uint64_t)ns); int r = 0;
    pthread_mutex_lock(&s->mu);
    while (s->n <= 0 && r != ETIMEDOUT) r = ns < 0 ? pthread_cond_wait(&s->cv, &s->mu) : pthread_cond_timedwait(&s->cv, &s->mu, &dl);
    int ok = s->n > 0; if (ok) s->n--;
    pthread_mutex_unlock(&s->mu);
    if (!ok) errno = ETIMEDOUT;
    return ok ? 0 : -1;
}
void plat_sem_destroy(plat_sem_t *s) { if (s) { pthread_cond_destroy(&s->cv); pthread_mutex_destroy(&s->mu); free(s); } }
// (the caller's condition variable: made without attributes, as the code makes them, it waits on the realtime clock)
int plat_cond_timedwait_rel(pthread_cond_t *cv, pthread_mutex_t *mu, const struct timespec *rel) {
    struct timespec dl = deadline(CLOCK_REALTIME, (uint64_t)rel->tv_sec * NS + (uint64_t)rel->tv_nsec);
    return pthread_cond_timedwait(cv, mu, &dl);
}

// ---- Address waits ----
// What the futex does on Linux (vka_enc.c; plat.h plat_addr_wait): a waiter sleeps while *a is v. Each address hashes to one of a few mutex and condition variable
// pairs. The waiter reads *a with the pair's mutex held and sleeps on its condition variable, which releases the mutex in the same step; the waker changes *a first
// (the callers do) and then broadcasts with the mutex held. So the waiter either reads the new value and does not sleep, or it is asleep (or will be before the waker
// gets the mutex) when the broadcast comes: no wake is lost. All the pair's waiters wake, also those of another address that shares it, as a futex wait may return
// with no wake at all: the callers look at their condition again. The condition variables are statically initialized, so the timeout is on the realtime clock
enum { ADDR_PAIRS = 64 };
static struct { pthread_mutex_t mu; pthread_cond_t cv; } g_addr[ADDR_PAIRS] KEPT = {[0 ... ADDR_PAIRS - 1] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER}};
static unsigned addr_pair(const void *a) { uint64_t x = (uint64_t)(uintptr_t)a >> 2; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (unsigned)(x & (ADDR_PAIRS - 1)); }
int plat_addr_wait(_Atomic uint32_t *a, uint32_t v, uint32_t ms) {
    unsigned i = addr_pair(a); int r;
    struct timespec dl = deadline(CLOCK_REALTIME, (uint64_t)ms * 1000000ull);
    pthread_mutex_lock(&g_addr[i].mu);
    r = atomic_load(a) != v ? EAGAIN : pthread_cond_timedwait(&g_addr[i].cv, &g_addr[i].mu, &dl);
    pthread_mutex_unlock(&g_addr[i].mu);
    if (!r) return 0;
    errno = r; return -1;   // ETIMEDOUT, or EAGAIN: *a was not v any more (the futex's results)
}
void plat_addr_wake_one(_Atomic uint32_t *a) {
    unsigned i = addr_pair(a);
    pthread_mutex_lock(&g_addr[i].mu); pthread_cond_broadcast(&g_addr[i].cv); pthread_mutex_unlock(&g_addr[i].mu);
}

typedef struct qjob { void (*fn)(void *); void *ctx; struct qjob *next; } qjob;
struct plat_queue { pthread_mutex_t mu; pthread_cond_t cv; qjob *head, *tail; char name[32]; };
static void *queue_run(void *p) {
    plat_queue_t *q = p; plat_thread_set_name(q->name);
    for (;;) {
        pthread_mutex_lock(&q->mu);
        while (!q->head) pthread_cond_wait(&q->cv, &q->mu);
        qjob *j = q->head; q->head = j->next; if (!q->head) q->tail = NULL;
        pthread_mutex_unlock(&q->mu);
        j->fn(j->ctx); free(j);
    }
    return NULL;
}
plat_queue_t *plat_queue_create(const char *name) {
    plat_queue_t *q = calloc(1, sizeof *q); if (!q) die("work queue allocation failed");
    pthread_mutex_init(&q->mu, NULL); pthread_cond_init(&q->cv, NULL); snprintf(q->name, sizeof q->name, "%s", name);
    pthread_t t; if (pthread_create(&t, NULL, queue_run, q)) die("work queue %s: cannot start its thread", name);
    pthread_detach(t); return q;
}
void plat_queue_async(plat_queue_t *q, void (*fn)(void *), void *ctx) {
    qjob *j = malloc(sizeof *j); if (!j) die("work queue job allocation failed");
    *j = (qjob){fn, ctx, NULL};
    pthread_mutex_lock(&q->mu); if (q->tail) q->tail->next = j; else q->head = j; q->tail = j; pthread_cond_signal(&q->cv); pthread_mutex_unlock(&q->mu);
}
static void drain_mark(void *s) { plat_sem_signal(s); }
void plat_queue_drain(plat_queue_t *q) {
    plat_sem_t *s = plat_sem_create(0); if (!s) die("work queue drain: no semaphore");
    plat_queue_async(q, drain_mark, s); plat_sem_wait_ns(s, -1); plat_sem_destroy(s);
}
typedef struct { uint64_t ns; void (*fn)(void *); void *ctx; } after_job;
static void *after_run(void *p) { after_job j = *(after_job *)p; free(p); plat_wait_until(plat_abs_time() + j.ns); j.fn(j.ctx); return NULL; }
void plat_after_ns(uint64_t ns, void (*fn)(void *), void *ctx) {
    after_job *j = malloc(sizeof *j); pthread_t t; if (!j) return;
    *j = (after_job){ns, fn, ctx};
    if (pthread_create(&t, NULL, after_run, j)) { free(j); return; }
    pthread_detach(t);
}
// A signal's handler only writes its number to a pipe; a host thread reads it and runs fn, where any call is allowed
static struct { int sig; void (*fn)(void *); void *ctx; } g_sigs[8]; static _Atomic int g_nsigs; static int g_sigpipe[2] KEPT = {-1, -1};
static void on_sig_pipe(int sig) { int e = errno; uint8_t b = (uint8_t)sig; if (write(g_sigpipe[1], &b, 1)) {} errno = e; }
static void *sig_run(void *p) {
    (void)p; plat_thread_set_name("dm signals");
    for (uint8_t b; read(g_sigpipe[0], &b, 1) == 1 || errno == EINTR;)
        for (int i = 0; i < atomic_load(&g_nsigs); i++) if (g_sigs[i].sig == b) g_sigs[i].fn(g_sigs[i].ctx);
    return NULL;
}
void plat_on_signal(int sig, void (*fn)(void *), void *ctx) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; pthread_mutex_lock(&mu);
    if (g_sigpipe[0] < 0) { pthread_t t; if (pipe(g_sigpipe) || pthread_create(&t, NULL, sig_run, NULL)) die("signal thread: cannot start"); pthread_detach(t); }
    int n = atomic_load(&g_nsigs); if (n == 8) die("too many signal handlers");
    g_sigs[n].sig = sig; g_sigs[n].fn = fn; g_sigs[n].ctx = ctx; atomic_store(&g_nsigs, n + 1);
    struct sigaction sa = {.sa_handler = on_sig_pipe, .sa_flags = SA_RESTART | SA_ONSTACK}; sigemptyset(&sa.sa_mask); sigaction(sig, &sa, NULL);
    pthread_mutex_unlock(&mu);
}

// ---- Files ----
int plat_fd_path(int fd, char *out, size_t n) { (void)fd; (void)out; (void)n; return -1; }   // (no /proc/self/fd: not found)
// A full copy of the tree, with its times (no copy-on-write clone, no extended attributes). The target must not exist, as for clonefile
static void tv_of(const struct stat *st, struct timeval t[2]) {
    t[0] = (struct timeval){st->st_atim.tv_sec, (suseconds_t)(st->st_atim.tv_nsec / 1000)}; t[1] = (struct timeval){st->st_mtim.tv_sec, (suseconds_t)(st->st_mtim.tv_nsec / 1000)};
}
static int copy_file(const char *from, const char *to, const struct stat *st) {
    int in = open(from, O_RDONLY | O_CLOEXEC); if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st->st_mode & 07777); if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    static uint8_t b[65536]; static pthread_mutex_t bmu = PTHREAD_MUTEX_INITIALIZER; ssize_t k; int r = 0;   // (not on the stack: the emulator's threads have small ones)
    pthread_mutex_lock(&bmu);
    while ((k = read(in, b, sizeof b)) != 0) {
        if (k < 0) { if (errno == EINTR) continue; r = -1; break; }
        for (ssize_t o = 0; o < k;) { ssize_t w = write(out, b + o, (size_t)(k - o)); if (w < 0) { if (errno == EINTR) continue; r = -1; break; } o += w; }
        if (r) break;
    }
    pthread_mutex_unlock(&bmu);
    struct timeval t[2]; tv_of(st, t); futimes(out, t);
    int e = errno; close(in); if (close(out)) r = -1; errno = e; return r;
}
int plat_clone_tree(const char *from, const char *to) {
    struct stat st; if (lstat(from, &st)) return -1;
    if (S_ISLNK(st.st_mode)) { char l[1024]; ssize_t k = readlink(from, l, sizeof l - 1); if (k < 0) return -1; l[k] = 0; return symlink(l, to); }
    if (!S_ISDIR(st.st_mode)) return copy_file(from, to, &st);
    if (mkdir(to, st.st_mode & 07777)) return -1;
    DIR *d = opendir(from); if (!d) return -1;
    int r = 0; char *a = malloc(2 * 4096), *b = a ? a + 4096 : NULL;
    if (!a) { closedir(d); errno = ENOMEM; return -1; }
    for (struct dirent *e; !r && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(a, 4096, "%s/%s", from, e->d_name) >= 4096 || snprintf(b, 4096, "%s/%s", to, e->d_name) >= 4096) { errno = ENAMETOOLONG; r = -1; break; }
        r = plat_clone_tree(a, b);
    }
    int e = errno; free(a); closedir(d);
    struct timeval t[2]; tv_of(&st, t); utimes(to, t);
    errno = e; return r;
}
static int swap_rm_tree(const char *p) {   // p and everything below it
    struct stat st; if (lstat(p, &st)) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(p);
    DIR *d = opendir(p); if (!d) return -1;
    int r = 0; char *c = malloc(4096); if (!c) { closedir(d); errno = ENOMEM; return -1; }
    for (struct dirent *e; !r && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(c, 4096, "%s/%s", p, e->d_name) >= 4096) { errno = ENAMETOOLONG; r = -1; break; }
        r = swap_rm_tree(c);
    }
    int er = errno; free(c); closedir(d); errno = er;
    return r ? r : rmdir(p);
}
// There is no atomic exchange of two paths here (Linux's RENAME_EXCHANGE), so every swap is plat_android.c's roll-forward journal, with its markers and rules: b is brought
// to a's content by file operations; marker b.pend1 (holds a's path) is written once a is complete; stage 1 deletes what b has and a lacks; b.pend2 replaces b.pend1;
// stage 2 renames a's files over b's (each rename atomic), and the markers go. A stop after the marker is finished at the next mount (plat_swap_recover), a stop before it
// leaves b untouched, so b ends as the old version or the new one, never a mix. a is left empty (the callers delete it)
static int swap_stage1(const char *a, const char *b) {   // remove from b what a does not have
    DIR *d = opendir(b); if (!d) return errno == ENOENT ? 0 : -1;
    int r = 0; char *pa = malloc(2 * 4096), *pb = pa ? pa + 4096 : NULL;
    if (!pa) { closedir(d); errno = ENOMEM; return -1; }
    for (struct dirent *e; !r && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(pa, 4096, "%s/%s", a, e->d_name) >= 4096 || snprintf(pb, 4096, "%s/%s", b, e->d_name) >= 4096) { r = -1; errno = ENAMETOOLONG; break; }
        struct stat sa, sb;
        if (lstat(pb, &sb)) continue;
        if (lstat(pa, &sa)) r = swap_rm_tree(pb);
        else if (S_ISDIR(sb.st_mode) && S_ISDIR(sa.st_mode)) r = swap_stage1(pa, pb);
        else if (S_ISDIR(sb.st_mode) != S_ISDIR(sa.st_mode)) r = swap_rm_tree(pb);   // a file where a directory is or the reverse
    }
    int er = errno; free(pa); closedir(d); errno = er; return r;
}
static int swap_stage2(const char *a, const char *b) {   // move a's files over b's
    DIR *d = opendir(a); if (!d) return errno == ENOENT ? 0 : -1;
    int r = 0; char *pa = malloc(2 * 4096), *pb = pa ? pa + 4096 : NULL;
    if (!pa) { closedir(d); errno = ENOMEM; return -1; }
    for (struct dirent *e; !r && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(pa, 4096, "%s/%s", a, e->d_name) >= 4096 || snprintf(pb, 4096, "%s/%s", b, e->d_name) >= 4096) { r = -1; errno = ENAMETOOLONG; break; }
        struct stat sa; if (lstat(pa, &sa)) continue;
        if (S_ISDIR(sa.st_mode)) { if (mkdir(pb, sa.st_mode & 07777) && errno != EEXIST) r = -1; else if (!(r = swap_stage2(pa, pb))) rmdir(pa); }
        else r = rename(pa, pb);
    }
    int er = errno; free(pa); closedir(d); errno = er; return r;
}
static int swap_marker(const char *m, const char *a) {
    int fd = open(m, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); if (fd < 0) return -1;
    size_t n = strlen(a); int r = write(fd, a, n) == (ssize_t)n ? fsync(fd) : -1; int e = errno; close(fd); errno = e; return r;
}
// The folder holding b synced: a marker's unlink is on the storage before the stage it guards runs
static void swap_dir_sync(const char *b) {
    char d[4200]; snprintf(d, sizeof d, "%s", b); char *s = strrchr(d, '/'); if (s) { if (s == d) s[1] = 0; else *s = 0; } else strcpy(d, ".");
    int fd = open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (fd >= 0) { fsync(fd); close(fd); }
}
// Whether a folder holds a file anywhere below it (folders alone do not count): stage 2 leaves a as empty folders
static int swap_has_files(const char *a) {
    DIR *d = opendir(a); if (!d) return 0;
    int r = 0; char *p = malloc(4096); if (!p) { closedir(d); return 1; }   // cannot tell: count it as a file
    for (struct dirent *e; !r && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        if (snprintf(p, 4096, "%s/%s", a, e->d_name) >= 4096 || lstat(p, &st)) { r = 1; break; }   // cannot tell: count it as a file
        r = S_ISDIR(st.st_mode) ? swap_has_files(p) : 1;
    }
    free(p); closedir(d); return r;
}
// Stage 2 runs only with .pend1 gone from the storage: a .pend1 left beside a stage 2 that has emptied a would run stage 1 against the empty a at the next recovery and delete
// everything in b. So .pend2 is written, .pend1 unlinked and the folder synced, then stage 2
static int swap_apply(const char *a, const char *b, int stage1) {
    char m1[4200], m2[4200]; snprintf(m1, sizeof m1, "%s.pend1", b); snprintf(m2, sizeof m2, "%s.pend2", b);
    if (stage1) {
        if (swap_stage1(a, b)) return -1;
        if (swap_marker(m2, a) || unlink(m1)) return -1;
    } else if (unlink(m1) && errno != ENOENT) return -1;   // recovery from .pend2: a .pend1 beside it (a stop between writing .pend2 and unlinking .pend1) goes first
    swap_dir_sync(b);
    if (swap_stage2(a, b)) return -1;
    unlink(m2); return 0;
}
int plat_rename_swap(const char *a, const char *b) {
    char m1[4200]; if (snprintf(m1, sizeof m1, "%s.pend1", b) >= (int)sizeof m1) { errno = ENAMETOOLONG; return -1; }
    if (swap_marker(m1, a)) return -1;                                  // from here on the commit is rolled forward, also after a stop
    return swap_apply(a, b, 1);
}
// The folder a marker of b may name: only b's own siblings b.new (a commit), b.re (a work directory's reclone) and b.restore. Anything else is refused: the swap deletes
// from b what a lacks and then deletes a, so a marker naming another folder (damaged, or written by hand) must never run. Compared by name and by the real path of the two parents
static int swap_marker_ok(const char *a, const char *b) {
    const char *sa = strrchr(a, '/'), *sb = strrchr(b, '/');
    const char *na = sa ? sa + 1 : a, *nb = sb ? sb + 1 : b;
    size_t lb = strlen(nb);
    if (strncmp(na, nb, lb) || (strcmp(na + lb, ".new") && strcmp(na + lb, ".re") && strcmp(na + lb, ".restore"))) return 0;
    char *pa = malloc(4 * 4096); if (!pa) return 0;
    char *pb = pa + 4096, *ra = pa + 2 * 4096, *rb = pa + 3 * 4096;   // (realpath writes at most PATH_MAX, 1024 here)
    snprintf(pa, 4096, "%.*s", sa ? (int)(sa - a) : 1, sa ? a : ".");
    snprintf(pb, 4096, "%.*s", sb ? (int)(sb - b) : 1, sb ? b : ".");
    if (!pa[0]) strcpy(pa, "/");
    if (!pb[0]) strcpy(pb, "/");
    int ok = realpath(pa, ra) && realpath(pb, rb) && !strcmp(ra, rb);
    free(pa); return ok;
}
// At mount, before the save folder b is used: finishes a swap a stop interrupted, by plat_android.c's rules: an empty marker is dropped and the next one looked at; a marker
// naming anything but b.new / b.re / b.restore is refused; .pend1 (stage 1 to come) with its folder gone is refused (stage 1 would delete everything in b); both leave b
// and the marker as they are, with a [RED] line
void plat_swap_recover(const char *b) {
    char m[4200], a[4096];
    for (int k = 2; k >= 1; k--) {
        snprintf(m, sizeof m, "%s.pend%d", b, k);
        int fd = open(m, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
        ssize_t n = read(fd, a, sizeof a - 1); close(fd);
        if (n <= 0) { unlink(m); continue; }   // written but empty: that stage had not started; the other marker may still hold the swap
        a[n] = 0;
        while (n > 0 && (a[n - 1] == '\n' || a[n - 1] == '\r' || a[n - 1] == ' ')) a[--n] = 0;
        struct stat st;
        if (!swap_marker_ok(a, b)) { LOG("[RED] save swap journal %s names %s, not %s.new / .re / .restore: refused, the save is left as it is", m, a, b); return; }
        if (k == 1 && (lstat(a, &st) || !S_ISDIR(st.st_mode))) { LOG("[RED] save swap journal %s names %s, which is gone: stage 1 refused (it would empty the save), the save is left as it is", m, a); return; }
        if (k == 1 && !swap_has_files(a) && swap_has_files(b)) {   // a .pend1 left by an older recovery after its stage 2 emptied a: the swap was done, b is the new version
            LOG("[RED] save swap journal %s names %s, which holds no files while %s does: stage 1 refused (it would empty the save); the marker and the empty folder go, the save stays", m, a, b);
            unlink(m); swap_dir_sync(b); swap_rm_tree(a); return;
        }
        if (!swap_apply(a, b, k == 1)) swap_rm_tree(a);
        return;
    }
}
// Extended attributes: the console's file systems keep none for an application. None can be present, so reading or removing one reports it absent (PLAT_ENOATTR), as
// plat_android.c does on Android's shared storage; setting one fails
ssize_t plat_getxattr(const char *path, const char *name, void *buf, size_t n) { (void)path; (void)name; (void)buf; (void)n; errno = PLAT_ENOATTR; return -1; }
int plat_setxattr(const char *path, const char *name, const void *buf, size_t n) { (void)path; (void)name; (void)buf; (void)n; errno = ENOTSUP; return -1; }
int plat_removexattr(const char *path, const char *name) { (void)path; (void)name; errno = PLAT_ENOATTR; return -1; }

// ---- Device ----
void plat_device_model(char *out, size_t n) { snprintf(out, n, "PlayStation 5"); }
void plat_build_commit(char *out, size_t n) { const char *c = getenv("DM_BUILD_COMMIT"); if (c && *c) snprintf(out, n, "%s", c); }
