// Darwin per-thread state and the libplatform / libpthread pieces the open runtime uses, over Linux:
//  * TSD: Darwin keeps per-thread slots at TPIDRRO_EL0 (slot 0 = pthread_self, 3 = the mach thread port, 40.. = the
//    frameworks' reserved keys, pthread_key_create keys from 0x100). Linux leaves TPIDRRO_EL0 at 0 for 64-bit tasks,
//    so each guest thread gets its own block here; the runtime images' `mrs TPIDRRO_EL0` sites were rewritten by the
//    loader to call darwin_tsd_base (tramp.S: dsh_tsd_common). pthread_getspecific/setspecific use the same slots.
//  * os_unfair_lock / os_unfair_recursive_lock and pthread_rwlock on futexes (same word layout as libplatform:
//    the owner's thread port, bit 0 cleared while threads wait).
//  * task_restartable_ranges (objc_msgSend's cache reads): synchronize moves every other guest thread whose pc is in a
//    registered range to its recovery address, with a signal, as the kernel does on iOS.
#define _GNU_SOURCE
#include "runtime.h"
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define TSD_SLOTS 768                 // _INTERNAL_POSIX_THREAD_KEYS_END
#define KEY_FIRST 0x100
#define KEY_LAST 0x1ff
#define SLOT_SELF 0
#define SLOT_ERRNO 1
#define SLOT_MACH_THREAD_SELF 3

static __thread uint64_t *t_tsd;
static pthread_key_t tsd_key;
static pthread_once_t tsd_once = PTHREAD_ONCE_INIT;
static void (*key_dtor[TSD_SLOTS])(void *);
static uint8_t key_used[TSD_SLOTS];
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t port_of_tid(pid_t tid) { return ((uint32_t)tid << 2) | 3; }   // shaped like a mach port name
static inline uint32_t self_port(void) { uint64_t *t = darwin_tsd_base(); return (uint32_t)t[SLOT_MACH_THREAD_SELF]; }

static void run_destructors(uint64_t *t) {
  for (int round = 0; round < 4; round++) {   // PTHREAD_DESTRUCTOR_ITERATIONS
    int any = 0;
    for (int k = 0; k < TSD_SLOTS; k++) {
      void (*d)(void *) = key_dtor[k];
      if (!d || k == SLOT_SELF || k == SLOT_MACH_THREAD_SELF || !t[k]) continue;
      void *v = (void *)(uintptr_t)t[k]; t[k] = 0; d(v); any = 1;
    }
    if (!any) break;
  }
}
// bionic thread exit: the guest destructors already ran in guest_thread_leave (or must not run: exit, crash)
static void tsd_free(void *p) { t_tsd = NULL; munmap(p, TSD_SLOTS * 8); }
static void tsd_once_init(void) { pthread_key_create(&tsd_key, tsd_free); }

uint64_t *darwin_tsd_base(void) {
  uint64_t *t = t_tsd;
  if (__builtin_expect(t != NULL, 1)) return t;
  pthread_once(&tsd_once, tsd_once_init);
  t = mmap(NULL, TSD_SLOTS * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (t == MAP_FAILED) abort();
  t[SLOT_SELF] = (uint64_t)(uintptr_t)pthread_self();
  t[SLOT_MACH_THREAD_SELF] = port_of_tid(gettid());
  t_tsd = t;
  pthread_setspecific(tsd_key, t);
  return t;
}

// ---------------- keys ----------------
static int d_key_create(unsigned long *key, void (*dtor)(void *)) {
  pthread_mutex_lock(&key_lock);
  for (int k = KEY_FIRST; k <= KEY_LAST; k++) if (!key_used[k]) {
    key_used[k] = 1; key_dtor[k] = dtor; *key = (unsigned long)k;
    pthread_mutex_unlock(&key_lock); return 0;
  }
  pthread_mutex_unlock(&key_lock);
  return 35;   // EAGAIN (Darwin)
}
static int d_key_delete(unsigned long k) {
  if (k < KEY_FIRST || k > KEY_LAST) return 22;
  pthread_mutex_lock(&key_lock); key_used[k] = 0; key_dtor[k] = NULL; pthread_mutex_unlock(&key_lock); return 0;
}
static int d_key_init_np(int k, void (*dtor)(void *)) {   // a reserved (static) key of a framework: record its destructor
  if (k < 0 || k >= TSD_SLOTS) return 22;
  pthread_mutex_lock(&key_lock); key_used[k] = 1; key_dtor[k] = dtor; pthread_mutex_unlock(&key_lock); return 0;
}
static void *d_getspecific(unsigned long k) { return k < TSD_SLOTS ? (void *)(uintptr_t)darwin_tsd_base()[k] : NULL; }
static int d_setspecific(unsigned long k, const void *v) {
  if (k >= TSD_SLOTS) return 22;
  darwin_tsd_base()[k] = (uint64_t)(uintptr_t)v; return 0;
}
static int d_pthread_is_threaded_np(void) { return 1; }
static int d_pthread_setname_np(const char *name) {   // Darwin: names the calling thread only
  char b[16]; snprintf(b, sizeof b, "%s", name ? name : ""); return pthread_setname_np(pthread_self(), b) ? 22 : 0;
}
static uint32_t d_pthread_mach_thread_np(pthread_t t) { return port_of_tid(pthread_gettid_np(t)); }
static uint32_t d_mach_thread_self(void) { return self_port(); }

// ---------------- futex locks ----------------
static long futex(_Atomic uint32_t *a, int op, uint32_t v) { return syscall(SYS_futex, a, op | FUTEX_PRIVATE_FLAG, v, NULL, NULL, 0); }
#define NOWAITERS 1u
#define OWNER(v) ((v) | NOWAITERS)

static void unfair_lock(_Atomic uint32_t *l, const char *what) {
  uint32_t me = self_port(), z = 0;
  if (atomic_compare_exchange_strong(l, &z, me)) return;
  if (OWNER(z) == me) guest_fail("%s: this thread already owns the lock at %p (BUG IN CLIENT OF LIBPLATFORM: Trying to recursively lock an os_unfair_lock)", what, (void *)l);
  for (;;) {
    uint32_t v = atomic_load(l);
    if (v == 0) { if (atomic_compare_exchange_strong(l, &v, me & ~NOWAITERS)) return; continue; }   // taken after waiting: others may wait too
    if (v & NOWAITERS) { if (!atomic_compare_exchange_strong(l, &v, v & ~NOWAITERS)) continue; v &= ~NOWAITERS; }
    futex(l, FUTEX_WAIT, v);
  }
}
static void unfair_unlock(_Atomic uint32_t *l, const char *what) {
  uint32_t me = self_port(), v = atomic_load(l);
  if (OWNER(v) != me) guest_fail("%s of a lock at %p this thread does not own (BUG IN CLIENT OF LIBPLATFORM: Unlock of an os_unfair_lock not owned by current thread)", what, (void *)l);
  v = atomic_exchange(l, 0);
  if (!(v & NOWAITERS)) futex(l, FUTEX_WAKE, 1);
}
static void d_unfair_lock(_Atomic uint32_t *l) { unfair_lock(l, "os_unfair_lock_lock"); }
static void d_unfair_lock_opt(_Atomic uint32_t *l, uint32_t opts) { (void)opts; unfair_lock(l, "os_unfair_lock_lock"); }   // options only change how a device waits
static void d_unfair_lock_flags(_Atomic uint32_t *l, uint32_t flags) { (void)flags; unfair_lock(l, "os_unfair_lock_lock"); }   // flags (adaptive spin): likewise
static int d_unfair_trylock(_Atomic uint32_t *l) { uint32_t z = 0; return atomic_compare_exchange_strong(l, &z, self_port()); }
static void d_unfair_unlock(_Atomic uint32_t *l) { unfair_unlock(l, "os_unfair_lock_unlock"); }
static void d_unfair_assert_owner(_Atomic uint32_t *l) { if (OWNER(atomic_load(l)) != self_port()) guest_fail("os_unfair_lock_assert_owner failed for the lock at %p", (void *)l); }
static void d_unfair_assert_not_owner(_Atomic uint32_t *l) { if (OWNER(atomic_load(l)) == self_port()) guest_fail("os_unfair_lock_assert_not_owner failed for the lock at %p", (void *)l); }

typedef struct { _Atomic uint32_t lock; uint32_t count; } unfair_rec;
static void d_rec_lock(unfair_rec *r, uint32_t opts) {
  (void)opts;
  if (OWNER(atomic_load(&r->lock)) == self_port()) { r->count++; return; }
  unfair_lock(&r->lock, "os_unfair_recursive_lock_lock"); r->count = 0;
}
static int d_rec_trylock(unfair_rec *r) {
  uint32_t me = self_port(), z = 0;
  if (atomic_compare_exchange_strong(&r->lock, &z, me)) { r->count = 0; return 1; }
  if (OWNER(z) == me) { r->count++; return 1; }
  return 0;
}
static void d_rec_unlock(unfair_rec *r) { if (r->count) { r->count--; return; } unfair_unlock(&r->lock, "os_unfair_recursive_lock_unlock"); }
static int d_rec_tryunlock4objc(unfair_rec *r) {
  if (OWNER(atomic_load(&r->lock)) != self_port()) return 0;
  d_rec_unlock(r); return 1;
}
static int d_rec_owned(unfair_rec *r) { return OWNER(atomic_load(&r->lock)) == self_port(); }
static void d_rec_unlock_forked_child(unfair_rec *r) { atomic_store(&r->lock, 0); r->count = 0; }

// pthread_rwlock_t: Darwin { long sig; char opaque[192]; }. PTHREAD_RWLOCK_INITIALIZER leaves the opaque bytes zero:
// state word at +8 (readers, or WRITER), writer's port at +12.
#define WRITER 0x80000000u
typedef struct { long sig; _Atomic uint32_t state; uint32_t writer; } drw;
static int d_rw_init(drw *l, const void *attr) { (void)attr; memset(l, 0, 200); l->sig = 0x2DA8B3B4; return 0; }
static int d_rw_destroy(drw *l) { (void)l; return 0; }
static int d_rw_rdlock(drw *l) {
  for (;;) {
    uint32_t v = atomic_load(&l->state);
    if (!(v & WRITER)) { if (atomic_compare_exchange_weak(&l->state, &v, v + 1)) return 0; continue; }
    if (l->writer == self_port()) return 11;   // EDEADLK (Darwin)
    futex(&l->state, FUTEX_WAIT, v);
  }
}
static int d_rw_wrlock(drw *l) {
  for (;;) {
    uint32_t v = atomic_load(&l->state);
    if (v == 0) { if (atomic_compare_exchange_weak(&l->state, &v, WRITER)) { l->writer = self_port(); return 0; } continue; }
    if ((v & WRITER) && l->writer == self_port()) return 11;
    futex(&l->state, FUTEX_WAIT, v);
  }
}
static int d_rw_tryrdlock(drw *l) { uint32_t v = atomic_load(&l->state); return !(v & WRITER) && atomic_compare_exchange_strong(&l->state, &v, v + 1) ? 0 : 16; }
static int d_rw_trywrlock(drw *l) { uint32_t v = 0; if (atomic_compare_exchange_strong(&l->state, &v, WRITER)) { l->writer = self_port(); return 0; } return 16; }
static int d_rw_unlock(drw *l) {
  uint32_t v = atomic_load(&l->state);
  if (v & WRITER) { if (l->writer != self_port()) return 1; l->writer = 0; atomic_store(&l->state, 0); }
  else if (v) atomic_fetch_sub(&l->state, 1);
  else return 1;   // EPERM: not locked
  futex(&l->state, FUTEX_WAKE, 0x7fffffff);
  return 0;
}

// ---------------- guest threads and restartable ranges ----------------
typedef struct { uint64_t location; uint16_t length, recovery_offs; uint32_t flags; } restartable_range;
static restartable_range ranges[64]; static _Atomic int nranges;
static pid_t threads[256]; static int nthreads;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int sync_acks, sync_calls, sync_moved;
int platform_sync_stats(int *moved) { *moved = atomic_load(&sync_moved); return atomic_load(&sync_calls); }
static int sync_sig;

void guest_thread_enter(void) {
  darwin_tsd_base();
  pthread_mutex_lock(&threads_lock);
  if (nthreads < 256) threads[nthreads++] = gettid();
  pthread_mutex_unlock(&threads_lock);
}
// the thread no longer runs guest code (after exit, a crash, or its start routine returned): drop it from the registry
void guest_thread_gone(void) {
  pid_t me = gettid();
  pthread_mutex_lock(&threads_lock);
  for (int i = 0; i < nthreads; i++) if (threads[i] == me) { threads[i] = threads[--nthreads]; break; }
  pthread_mutex_unlock(&threads_lock);
}
// a guest thread's start routine returned: its keys' destructors run now, inside the guest run, so a fault in one
// is reported like any other (exit() does not run them, as on Darwin)
void guest_thread_leave(void) {
  uint64_t *t = t_tsd;
  if (t) run_destructors(t);
  guest_thread_gone();
}

static void sync_handler(int sig, siginfo_t *si, void *uc_) {
  (void)sig; (void)si;
  ucontext_t *uc = uc_;
  uint64_t pc = uc->uc_mcontext.pc;
  int n = atomic_load(&nranges);
  for (int i = 0; i < n; i++)
    if (pc >= ranges[i].location && pc < ranges[i].location + ranges[i].length) { uc->uc_mcontext.pc = ranges[i].location + ranges[i].recovery_offs; atomic_fetch_add(&sync_moved, 1); break; }
  atomic_fetch_add(&sync_acks, 1);
}
static int d_ranges_register(uint32_t task, const restartable_range *r, uint32_t count) {
  (void)task;
  int n = atomic_load(&nranges);
  if (n + (int)count > 64) return 3;   // KERN_NO_SPACE
  for (uint32_t i = 0; i < count; i++) ranges[n + i] = r[i];
  atomic_store(&nranges, n + (int)count);
  return 0;
}
static int d_ranges_synchronize(uint32_t task) {
  (void)task;
  atomic_fetch_add(&sync_calls, 1);
  pid_t me = gettid(), pid = getpid(), list[256]; int n = 0;
  pthread_mutex_lock(&threads_lock);
  for (int i = 0; i < nthreads; i++) if (threads[i] != me) list[n++] = threads[i];
  atomic_store(&sync_acks, 0);
  int sent = 0;
  for (int i = 0; i < n; i++) if (syscall(SYS_tgkill, pid, list[i], sync_sig) == 0) sent++;
  struct timespec ts = { 0, 50000 };
  for (int spins = 0; atomic_load(&sync_acks) < sent && spins < 200000; spins++) nanosleep(&ts, NULL);
  pthread_mutex_unlock(&threads_lock);
  return 0;
}

// ---------------- one process: exit() or a crash on any guest thread ends the whole run ----------------
// The primary run (main's thread) holds the result. A secondary thread that exits or faults records it there and raises
// the stop flag; every guest thread then gets a stop signal. A thread unwinds (siglongjmp to its own run) only where it
// is safe: in the signal handler when its pc is in guest code, or at the runtime's wait points (guest_check_stop), never
// from inside runtime code that may hold a lock.
static guest_run *g_primary_run;
static pid_t g_primary_tid;
static _Atomic int g_stop, g_primary_acked;
static int stop_sig;
static void (*stop_wakers[8])(void); static int nstop_wakers;

void guest_on_stop(void (*wake)(void)) { if (nstop_wakers < 8) stop_wakers[nstop_wakers++] = wake; }
int guest_stopping(void) { return atomic_load(&g_stop); }
int guest_is_main_thread(void) { return g_primary_tid && gettid() == g_primary_tid; }
static pthread_t g_primary_pthread;
pthread_t guest_main_pthread(void) { return g_primary_pthread; }
void guest_primary_begin(guest_run *run) {
  g_primary_pthread = pthread_self();
  g_primary_run = run; g_primary_tid = gettid();
  atomic_store(&g_stop, 0); atomic_store(&g_primary_acked, 0);
}
static _Noreturn void unwind_here(void) {
  guest_run *r = g_current_run;
  if (r == g_primary_run) atomic_store(&g_primary_acked, 1);
  siglongjmp(r->exit_jmp, 3);   // 3: ended by the process stop (the result is already on the primary run)
}
void guest_check_stop(void) { if (atomic_load(&g_stop) && g_current_run) unwind_here(); }
static void stop_handler(int sig, siginfo_t *si, void *uc_) {
  (void)sig; (void)si;
  ucontext_t *uc = uc_;
  if (!atomic_load(&g_stop) || !g_current_run) return;
  if (macho_image_at((void *)(uintptr_t)uc->uc_mcontext.pc)) unwind_here();   // in guest code: no runtime lock is held
}
static void wake_all(void) { for (int i = 0; i < nstop_wakers; i++) stop_wakers[i](); }
static int signal_others_until_gone(int ms, int include_primary) {
  pid_t me = gettid(), pid = getpid();
  for (int t = 0; t < ms; t += 5) {
    pid_t list[256]; int n = 0;
    pthread_mutex_lock(&threads_lock);
    for (int i = 0; i < nthreads; i++) if (threads[i] != me && (include_primary || threads[i] != g_primary_tid)) list[n++] = threads[i];
    pthread_mutex_unlock(&threads_lock);
    if (!n) return 0;
    wake_all();
    for (int i = 0; i < n; i++) syscall(SYS_tgkill, pid, list[i], stop_sig);
    struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL);
  }
  pthread_mutex_lock(&threads_lock); int left = nthreads - 1; pthread_mutex_unlock(&threads_lock);
  return left;
}
// a secondary thread ended the process (exit, or a fault / guest_fail with `from` holding the report)
void guest_process_stop(const guest_run *from) {
  int expected = 0;
  if (!g_primary_run || !atomic_compare_exchange_strong(&g_stop, &expected, 1)) return;   // the first one decides the result
  g_primary_run->exit_code = from->exit_code; g_primary_run->exited = from->exited;
  if (from->exited == 2) snprintf(g_primary_run->reason, sizeof g_primary_run->reason, "secondary thread: %s", from->reason);
  pid_t pid = getpid();
  for (int t = 0; t < 2000 && !atomic_load(&g_primary_acked); t += 5) {   // up to 2 s for main's thread to reach a safe point
    wake_all(); syscall(SYS_tgkill, pid, g_primary_tid, stop_sig);
    struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL);
  }
}
// the run is over (main's thread is back in the runtime): stop the guest threads still alive; answers how many remain
int guest_stop_others(void) {
  atomic_store(&g_stop, 1);
  return signal_others_until_gone(500, 0);
}

void platform_install(void) {
  static int done;
  if (done) return;
  done = 1;
  sync_sig = SIGRTMIN + 7;
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = sync_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART; sigemptyset(&sa.sa_mask);
  sigaction(sync_sig, &sa, NULL);
  stop_sig = SIGRTMIN + 8;
  sa.sa_sigaction = stop_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;   // no SA_RESTART: blocked waits return and reach a check
  sigaction(stop_sig, &sa, NULL);
}

#define E(n, f) { n, (void *)f }
const host_sym platform_table[] = {
  E("_pthread_key_create", d_key_create), E("_pthread_key_delete", d_key_delete), E("_pthread_key_init_np", d_key_init_np),
  E("_pthread_getspecific", d_getspecific), E("_pthread_setspecific", d_setspecific),
  E("_pthread_is_threaded_np", d_pthread_is_threaded_np), E("_pthread_setname_np", d_pthread_setname_np),
  E("_pthread_mach_thread_np", d_pthread_mach_thread_np), E("_mach_thread_self", d_mach_thread_self),
  E("_os_unfair_lock_lock", d_unfair_lock), E("_os_unfair_lock_lock_with_options", d_unfair_lock_opt),
  E("_os_unfair_lock_lock_with_flags", d_unfair_lock_flags),
  E("_os_unfair_lock_trylock", d_unfair_trylock), E("_os_unfair_lock_unlock", d_unfair_unlock),
  E("_os_unfair_lock_assert_owner", d_unfair_assert_owner), E("_os_unfair_lock_assert_not_owner", d_unfair_assert_not_owner),
  E("_os_unfair_recursive_lock_lock_with_options", d_rec_lock), E("_os_unfair_recursive_lock_trylock", d_rec_trylock),
  E("_os_unfair_recursive_lock_unlock", d_rec_unlock), E("_os_unfair_recursive_lock_tryunlock4objc", d_rec_tryunlock4objc),
  E("_os_unfair_recursive_lock_owned", d_rec_owned), E("_os_unfair_recursive_lock_unlock_forked_child", d_rec_unlock_forked_child),
  E("_pthread_rwlock_init", d_rw_init), E("_pthread_rwlock_destroy", d_rw_destroy), E("_pthread_rwlock_rdlock", d_rw_rdlock),
  E("_pthread_rwlock_wrlock", d_rw_wrlock), E("_pthread_rwlock_tryrdlock", d_rw_tryrdlock), E("_pthread_rwlock_trywrlock", d_rw_trywrlock),
  E("_pthread_rwlock_unlock", d_rw_unlock),
  E("_task_restartable_ranges_register", d_ranges_register), E("_task_restartable_ranges_synchronize", d_ranges_synchronize),
  { NULL, NULL }
};
