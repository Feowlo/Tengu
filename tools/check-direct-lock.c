// Host check of the locks in src/direct_memory.c: the hang of run 398c2 (build 398). usage: tools/check-direct-lock.sh
// The console's rule is modelled: three CPUs for four threads, and a running thread gives its CPU up only when it sleeps (nanosleep), never to one of
// its own priority or below because that one waits, nor in sched_yield. The lock's holder loses its CPU inside a system call made with the lock held (the
// walk down from the top, eden_direct_high_take); the three CPUs go to threads that want the lock: an allocation of a 2 MiB piece (vk-replay, vk-scratch)
// and the release of a freed one (vk-after). With waiters that spin the holder never runs again.
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
static sem_t cpus; // free ones of the three
static int check_nanosleep(const struct timespec *t, struct timespec *rest) {
  sem_post(&cpus);
  const int result = nanosleep(t, rest);
  sem_wait(&cpus);
  return result;
}
#define nanosleep check_nanosleep
#include "../src/direct_memory.c"
#undef nanosleep

static const int64_t total = (int64_t)12 << 30;
static sem_t taken_from_holder;
static _Atomic int done, refused;
static __thread int is_holder;
int64_t sceKernelGetDirectMemorySize(void) { return total; }
int sceKernelDirectMemoryQuery(int64_t a, int b, void *c, size_t d) { (void)a, (void)b, (void)c, (void)d; return -1; }
int __real_sceKernelReleaseDirectMemory(int64_t a, size_t b) { (void)a, (void)b; return 0; }
int __real_sceKernelAllocateDirectMemory(int64_t from, int64_t to, size_t size, size_t alignment, int type, int64_t *at) {
  (void)to, (void)size, (void)alignment, (void)type;
  if (is_holder && from != 0) {
    if (atomic_fetch_add(&refused, 1) == 0) { // preempted here: the CPU goes to the others, and is waited for
      sem_post(&cpus);
      for (int i = 0; i < 3; ++i) sem_post(&taken_from_holder);
      usleep(100000);
      sem_wait(&cpus);
    }
    return -1;
  }
  *at = from;
  return 0;
}
static void *holder(void *unused) {
  (void)unused;
  is_holder = 1;
  sem_wait(&cpus);
  int64_t at;
  (void)eden_direct_high(EDEN_DIRECT_SMALL, EDEN_DIRECT_SMALL, 12, &at);
  sem_post(&cpus);
  atomic_fetch_add(&done, 1);
  return NULL;
}
static void *waiter(void *kind) {
  sem_wait(&taken_from_holder);
  sem_wait(&cpus);
  int64_t at = 0;
  if (kind != NULL) (void)__wrap_sceKernelReleaseDirectMemory((int64_t)64 << 20, EDEN_DIRECT_SMALL);
  else (void)__wrap_sceKernelAllocateDirectMemory(0, total, EDEN_DIRECT_SMALL, EDEN_DIRECT_SMALL, 12, &at);
  sem_post(&cpus);
  atomic_fetch_add(&done, 1);
  return NULL;
}
int main(void) {
  sem_init(&cpus, 0, 3);
  sem_init(&taken_from_holder, 0, 0);
  pthread_t threads[4];
  for (int i = 0; i < 3; ++i) pthread_create(&threads[i], NULL, waiter, i == 2 ? &cpus : NULL);
  pthread_create(&threads[3], NULL, holder, NULL);
  for (int i = 0; i < 5000 && atomic_load(&done) < 4; ++i) usleep(1000);
  if (atomic_load(&done) < 4) {
    printf("FAIL: hung: %d of 4 threads through after 5 s, the lock's holder got no CPU (%d calls)\n", atomic_load(&done), atomic_load(&refused));
    fflush(stdout);
    _exit(1);
  }
  for (int i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
  printf("ok: the holder got its CPU back, all through (%d calls with the lock held)\n", atomic_load(&refused));
  return 0;
}
