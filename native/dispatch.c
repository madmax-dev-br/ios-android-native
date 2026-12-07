// libdispatch at the symbol boundary, over pthreads: what Swift Concurrency's executor and everyday app code use.
// Modeled on the ios-browser-lab's libsystem/dispatch.js (measured on macOS), on real threads here:
//  * queues: the main queue (as libdispatch: dispatch_main parks main's thread and from then on the main queue is a serial
//    queue the pool drains, so pthread_main_np() is 0 in its items, as on macOS), the global (root) queues, one per QoS
//    class in plain, overcommit and cooperative flavors, and queues the app makes (serial: one item at a time, in order;
//    concurrent: several at once, a barrier item alone);
//  * work items run on a pool of guest threads (faults and exit() there are the process's, see platform.c);
//  * dispatch_after and timer sources on one host timer thread (it only enqueues; guest code runs on the pool);
//  * Swift jobs (dispatch_async_swift_job) run as libdispatch runs them: the job's metadata is a DispatchClassMetadata
//    whose VTableInvoke (metadata + 48 with ObjC interop) is called with (job, NULL, 0);
//  * semaphores, groups, dispatch_once, dispatch_sync.
// Objects are never freed (retain/release do nothing), as in the lab. What is not here fails by name: other source types,
// target queues other than the global ones, dispatch I/O, data objects.
#define _GNU_SOURCE
#include "runtime.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DMAGIC 0x64697370u
enum { K_QUEUE = 1, K_SOURCE, K_GROUP, K_SEMA, K_ATTR, K_DATA };
typedef struct { void *isa; uint32_t magic, kind; void *context; void *finalizer; } dhdr;   // isa 0: no ObjC class

typedef struct dsync { int turn, done; } dsync;
typedef struct ditem {
  struct ditem *next;
  void (*fn)(void *); void *ctx;
  int barrier;
  dsync *sync;   // dispatch_sync on a serial queue: the queue's turn handed to the waiting caller
  dsync sync_state;   // owned by the item (freed by the worker), never by the caller's stack: the caller may be gone
} ditem;

typedef struct dq {
  dhdr h;
  char label[96];
  int serial, main, global, qos, overcommit, runloop;
  uint32_t port;   // the run loop's wake-up port (_4CF): the main queue's, or a run-loop queue's
  int running, barrier_running, in_ready, suspended, inactive;
  ditem *head, *tail;
  struct dspec { const void *key; void *ctx; void (*dtor)(void *); } spec[8]; int nspec;
  struct dq *target;   // a queue it drains through (NULL: the global pool)
  int drains;          // drain items of this queue waiting on its target
} dq;

typedef struct dsrc {
  dhdr h;
  dq *q;
  uint64_t start_ns, interval_ns; int one_shot;
  void (*handler)(void *); void *handler_block, *cancel_block; void (*cancel_fn)(void *);
  int active, suspended, cancelled, pending, armed;
  uint64_t data, last_data;
} dsrc;
typedef struct { dhdr h; long count; } dsema;
typedef struct dgnotify { struct dgnotify *next; dq *q; void (*fn)(void *); void *ctx; } dgnotify;
typedef struct { dhdr h; long count; dgnotify *notify; } dgroup;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_cv, main_cv, wait_cv, timer_cv;
static int cv_ready;
static dq **ready; static int nready, cap_ready;
static int nworkers, idle_workers;
// A worker that runs out of work spins for a moment before it sleeps (libdispatch's workers linger too): a job that hops
// between executors (an awaited call that leaves the main actor and comes back) then finds a running thread instead of
// paying a futex wake on each hop. spinning: workers spinning now; spin_claimed: kicks one of them has absorbed.
#define SPIN_NS 50000ull
static int spinning, spin_claimed;
static _Atomic unsigned work_gen;
static int main_detached;   // dispatch_main was called: the pool drains the main queue
#define MAX_WORKERS 64
static __thread dq *t_current;

// the objects the headers name as data symbols
dq g_main_q = { .h = { NULL, DMAGIC, K_QUEUE, NULL, NULL }, .label = "com.apple.main-thread", .serial = 1, .main = 1, .qos = 0x21 };
static uint8_t g_attr_concurrent[64];
// attributes this runtime made: concurrent or not, inactive, QoS (no scheduler effect), autorelease frequency (no effect)
typedef struct { dhdr h; int concurrent, inactive, qos; } dattr;
static int attr_concurrent(const void *a);
static uint8_t g_source_type_timer[64];
static const char *OTHER_TYPES[] = { "data_add", "data_or", "data_replace", "mach_recv", "mach_send", "memorypressure", "proc", "read", "signal", "vnode", "write" };
static uint8_t g_source_types[11][16];
static dq *globals[6][3];
static const int QOS[6] = { 0x21, 0x19, 0x15, 0x11, 0x09, 0x05 };
static const char *QOS_NAME[6] = { "user-interactive", "user-initiated", "default", "utility", "background", "maintenance" };

static void *obj_check(const void *o, uint32_t kind, const char *fn) {
  const dhdr *h = o;
  if (!o) guest_fail("%s with NULL: libdispatch dereferences it (EXC_BAD_ACCESS on a device)", fn);
  if (h->magic != DMAGIC || (kind && h->kind != kind)) guest_fail("%s with %p, which is not a dispatch object this runtime made", fn, o);
  return (void *)o;
}
#define QUEUE(q, fn) ((dq *)obj_check(q, K_QUEUE, fn))

// ---------------- blocks ----------------
static void *(*block_copy)(const void *); static void (*block_release)(const void *);
static void *bcopy_(const void *b) {
  if (!__atomic_load_n(&block_release, __ATOMIC_ACQUIRE)) {   // looked up once; release is stored last, so a thread that sees it sees both
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (!block_release) { block_copy = macho_flat_lookup("__Block_copy"); __atomic_store_n(&block_release, (void (*)(const void *))macho_flat_lookup("__Block_release"), __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&m);
  }
  if (!block_copy || !block_release) guest_fail("dispatch: a block was passed but _Block_copy / _Block_release are not loaded (libsystem_blocks)");
  return block_copy(b);
}
static void invoke_block(void *b) { ((void (*)(void *))*(void **)((uint8_t *)b + 16))(b); }
static void invoke_release_block(void *b) { invoke_block(b); block_release(b); }

// ---------------- scheduling ----------------
static void wake_everything(void) {
  pthread_mutex_lock(&L);
  pthread_cond_broadcast(&work_cv); pthread_cond_broadcast(&main_cv); pthread_cond_broadcast(&wait_cv); pthread_cond_broadcast(&timer_cv);
  pthread_mutex_unlock(&L);
}
static void init_cvs(void) {
  if (cv_ready) return;
  cv_ready = 1;
  pthread_condattr_t ca; pthread_condattr_init(&ca); pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
  pthread_cond_init(&work_cv, NULL); pthread_cond_init(&main_cv, NULL); pthread_cond_init(&wait_cv, &ca); pthread_cond_init(&timer_cv, &ca);
  pthread_condattr_destroy(&ca);
  guest_on_stop(wake_everything);
}
static int can_start(dq *q) {
  if (!q->head || q->suspended || q->inactive) return 0;
  if (q->serial) return q->running == 0;
  if (q->barrier_running) return 0;
  return q->head->barrier ? q->running == 0 : 1;
}
static void schedule_drains_locked(dq *q);
static void make_ready_locked(dq *q) {
  if (q->target) { schedule_drains_locked(q); return; }
  if ((q->main && !main_detached) || q->runloop || q->in_ready || !q->head) return;
  if (nready == cap_ready) { cap_ready = cap_ready ? cap_ready * 2 : 64; ready = realloc(ready, sizeof *ready * cap_ready); }
  ready[nready++] = q; q->in_ready = 1;
}
static ditem *pop_locked(dq *q) {
  ditem *it = q->head; q->head = it->next; if (!q->head) q->tail = NULL;
  q->running++; if (it->barrier) q->barrier_running = 1;
  return it;
}
static ditem *pick_locked(dq **from) {
  for (int i = 0; i < nready; i++) {
    dq *q = ready[i];
    if (!q->head) { ready[i] = ready[--nready]; q->in_ready = 0; i--; continue; }
    if (!can_start(q)) continue;
    ditem *it = pop_locked(q);
    if (q->serial || it->barrier || !q->head) { ready[i] = ready[--nready]; q->in_ready = 0; }
    *from = q; return it;
  }
  return NULL;
}
static void *worker_main(void *arg);
extern uint32_t mp_allocate(int qlimit); extern void mp_poke(uint32_t name);
static void kick_locked(void);
static void enqueue_locked(dq *q, ditem *it) {
  it->next = NULL;
  if (q->tail) q->tail->next = it; else q->head = it;
  q->tail = it;
  if (q->runloop || (q->main && !main_detached)) { if (q->port) mp_poke(q->port); pthread_cond_broadcast(&main_cv); return; }
  make_ready_locked(q);
  kick_locked();
}
static void kick_locked(void) {
  work_gen++;
  if (spinning > spin_claimed) { spin_claimed++; return; }
  if (idle_workers > 0) pthread_cond_signal(&work_cv);
  else if (nworkers < MAX_WORKERS) {
    nworkers++;
    if (guest_spawn_thread(worker_main, NULL, 512 * 1024)) { nworkers--; guest_fail("dispatch: no worker thread could be created"); }
  }
}
static void enqueue(dq *q, void (*fn)(void *), void *ctx, int barrier) {
  ditem *it = calloc(1, sizeof *it); it->fn = fn; it->ctx = ctx; it->barrier = barrier;
  pthread_mutex_lock(&L); enqueue_locked(q, it); pthread_mutex_unlock(&L);
}
static void finish_locked(dq *q, ditem *it) {
  q->running--; if (it->barrier) q->barrier_running = 0;
  if (q->head) { make_ready_locked(q); if (q->in_ready) kick_locked(); }
}
// runs one item on this thread; the sync handshake keeps the queue's turn while the caller runs its function
static void run_item(dq *q, ditem *it) {
  if (it->sync) {
    pthread_mutex_lock(&L);
    it->sync->turn = 1; pthread_cond_broadcast(&wait_cv);
    while (!it->sync->done) { if (guest_stopping()) { pthread_mutex_unlock(&L); guest_check_stop(); } pthread_cond_wait(&wait_cv, &L); }
    pthread_mutex_unlock(&L);
    return;
  }
  dq *prev = t_current; t_current = q;
  it->fn(it->ctx);
  t_current = prev;
}
// A queue with a target queue (dispatch_set_target_queue, dispatch_queue_create_with_target) runs its items through it, as
// libdispatch does: each item becomes a drain item on the target, so a serial target serializes everything that targets it
// (and runs it on the thread the target runs on), while the queue's own order, barriers, suspension and identity hold.
static void drain_target(void *p) {
  dq *q = p;
  pthread_mutex_lock(&L);
  q->drains--;
  if (!can_start(q)) { pthread_mutex_unlock(&L); return; }   // the item that finishes first schedules it again
  ditem *it = pop_locked(q);
  pthread_mutex_unlock(&L);
  run_item(q, it);
  pthread_mutex_lock(&L); finish_locked(q, it); free(it); pthread_mutex_unlock(&L);
}
static void schedule_drains_locked(dq *q) {
  if (!q->head || q->suspended || q->inactive) return;
  int want;
  if (q->serial || q->head->barrier) want = (q->running || q->drains) ? 0 : 1;
  else { int n = 0; for (ditem *i = q->head; i && !i->barrier; i = i->next) n++; want = n - q->drains; }
  while (want-- > 0) { ditem *it = calloc(1, sizeof *it); it->fn = drain_target; it->ctx = q; q->drains++; enqueue_locked(q->target, it); }
}
static void *worker_main(void *arg) {
  (void)arg;
  pthread_mutex_lock(&L);
  for (;;) {
    dq *q; ditem *it;
    int spun = 0;
    while (!(it = pick_locked(&q))) {
      if (guest_stopping()) { pthread_mutex_unlock(&L); guest_check_stop(); pthread_mutex_lock(&L); }
      if (!spun) {
        spun = 1; spinning++; unsigned g = work_gen;
        pthread_mutex_unlock(&L);
        struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0);
        for (unsigned i = 0; work_gen == g; i++) {
          __asm__ volatile("yield");
          if ((i & 63) == 63) { clock_gettime(CLOCK_MONOTONIC, &t); if ((uint64_t)(t.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)(t.tv_nsec - t0.tv_nsec) > SPIN_NS) break; }
        }
        pthread_mutex_lock(&L);
        spinning--; if (spin_claimed > spinning) spin_claimed = spinning;
        continue;
      }
      idle_workers++; pthread_cond_wait(&work_cv, &L); idle_workers--;
    }
    pthread_mutex_unlock(&L);
    run_item(q, it);
    pthread_mutex_lock(&L);
    finish_locked(q, it);
    free(it);
  }
  return NULL;
}

// ---------------- time ----------------
#define T_FOREVER (~0ULL)
#define T_MONO (1ULL << 63)
#define T_WALL (1ULL << 62)
static uint64_t ns_of(clockid_t c) { struct timespec ts; clock_gettime(c, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec; }
static uint64_t ticks_now(void) { return (uint64_t)((unsigned __int128)ns_of(CLOCK_MONOTONIC_RAW) * 3 / 125); }   // mach_absolute_time's 24 MHz
// a dispatch_time_t as a CLOCK_MONOTONIC deadline in ns (T_FOREVER: never)
static uint64_t deadline_of(uint64_t when) {
  if (when == T_FOREVER) return T_FOREVER;
  uint64_t mono = ns_of(CLOCK_MONOTONIC);
  if (when == 0) return mono;
  int64_t delta;
  if ((when & (T_MONO | T_WALL)) == (T_MONO | T_WALL)) delta = (int64_t)((when & (T_WALL - 1)) - ns_of(CLOCK_REALTIME));
  else delta = (int64_t)((unsigned __int128)(when & ~T_MONO) * 125 / 3) - (int64_t)ns_of(CLOCK_MONOTONIC_RAW);
  return delta <= 0 ? mono : mono + (uint64_t)delta;
}
static uint64_t d_dispatch_time(uint64_t when, int64_t delta) {
  if (when == T_FOREVER) return T_FOREVER;
  if ((when & (T_MONO | T_WALL)) == (T_MONO | T_WALL)) return (when + delta) | T_MONO | T_WALL;
  uint64_t base = when == 0 ? ticks_now() : when & ~T_MONO;
  return (base + (uint64_t)(delta * 3 / 125)) | (when & T_MONO);
}
static uint64_t d_dispatch_walltime(const struct timespec *ts, int64_t delta) {
  uint64_t ns = ts ? (uint64_t)ts->tv_sec * 1000000000ull + ts->tv_nsec : ns_of(CLOCK_REALTIME);
  return ((ns + delta) & (T_WALL - 1)) | T_MONO | T_WALL;
}

typedef struct dtimer { struct dtimer *next; uint64_t at; dq *q; void (*fn)(void *); void *ctx; dsrc *src; } dtimer;
static dtimer *timers;
static int timer_thread_started;
static void source_fire(void *s);
static void *timer_main(void *arg) {
  (void)arg;
  pthread_mutex_lock(&L);
  for (;;) {
    uint64_t now = ns_of(CLOCK_MONOTONIC);
    while (timers && timers->at <= now) {
      dtimer *t = timers; timers = t->next;
      if (t->src) {
        dsrc *s = t->src; s->armed = 0;
        if (!s->cancelled && !s->suspended && s->active) {
          s->data++;
          if (!s->pending) { s->pending = 1; ditem *it = calloc(1, sizeof *it); it->fn = source_fire; it->ctx = s; enqueue_locked(s->q, it); }
          if (!s->one_shot) {   // the next period
            t->at += s->interval_ns; if (t->at <= now) t->at = now + s->interval_ns;
            dtimer **pp = &timers; while (*pp && (*pp)->at <= t->at) pp = &(*pp)->next; t->next = *pp; *pp = t; s->armed = 1; continue;
          }
        }
        free(t); continue;
      }
      ditem *it = calloc(1, sizeof *it); it->fn = t->fn; it->ctx = t->ctx; enqueue_locked(t->q, it);
      free(t);
    }
    if (!timers) pthread_cond_wait(&timer_cv, &L);
    else { struct timespec ts = { (time_t)(timers->at / 1000000000ull), (long)(timers->at % 1000000000ull) }; pthread_cond_timedwait(&timer_cv, &L, &ts); }
  }
  return NULL;
}
static void add_timer_locked(dtimer *t) {
  if (!timer_thread_started) { timer_thread_started = 1; pthread_t th; pthread_create(&th, NULL, timer_main, NULL); pthread_detach(th); }
  dtimer **pp = &timers; while (*pp && (*pp)->at <= t->at) pp = &(*pp)->next;
  t->next = *pp; *pp = t;
  pthread_cond_signal(&timer_cv);
}

// ---------------- queues ----------------
static dq *new_queue(const char *label, int serial) {
  dq *q = gh_calloc(1, sizeof *q);
  q->h.magic = DMAGIC; q->h.kind = K_QUEUE; q->serial = serial;
  os_object_init(q, serial ? "OS_dispatch_queue_serial" : "OS_dispatch_queue_concurrent");
  snprintf(q->label, sizeof q->label, "%s", label ? label : "");
  return q;
}
static dq *d_get_global_queue(long id, unsigned long flags) {
  int k = -1;
  for (int i = 0; i < 6; i++) if (QOS[i] == id) k = i;
  if (k < 0) { if (id == 2) k = 1; else if (id == 0) k = 2; else if (id == -2) k = 3; else if (id == -32768) k = 4; }   // the old priorities
  if (k < 0 || (flags & ~6UL) || flags == 6) return NULL;   // DISPATCH_BAD_INPUT, as libdispatch
  int f = flags == 2 ? 1 : flags == 4 ? 2 : 0;
  pthread_mutex_lock(&L);
  if (!globals[k][f]) {
    char name[96]; snprintf(name, sizeof name, "com.apple.root.%s-qos%s", QOS_NAME[k], f == 1 ? ".overcommit" : f == 2 ? ".cooperative" : "");
    dq *q = new_queue(name, 0); os_object_init(q, "OS_dispatch_queue_global"); q->global = 1; q->qos = QOS[k] == 0x15 ? 0 : QOS[k]; q->overcommit = f == 1;
    globals[k][f] = q;
  }
  dq *r = globals[k][f];
  pthread_mutex_unlock(&L);
  return r;
}
static dq *default_queue(void) { return d_get_global_queue(0, 2); }
static dattr *attr_of(const void *a, const char *fn) {
  if (!a || a == g_attr_concurrent) return NULL;
  const dhdr *h = a; if (h->magic != DMAGIC || h->kind != K_ATTR) guest_fail("%s: attribute %p is not one this runtime made", fn, a);
  return (dattr *)a;
}
static int attr_concurrent(const void *a) { if (a == g_attr_concurrent) return 1; dattr *d = attr_of(a, "dispatch_queue_create"); return d && d->concurrent; }
static dattr *attr_derive(const void *a, const char *fn) {
  dattr *n = gh_calloc(1, sizeof *n); n->h.magic = DMAGIC; n->h.kind = K_ATTR; os_object_init(n, "OS_dispatch_queue_attr");
  dattr *o = attr_of(a, fn); if (o) { n->concurrent = o->concurrent; n->inactive = o->inactive; n->qos = o->qos; } else n->concurrent = a == g_attr_concurrent;
  return n;
}
static void *d_attr_make_with_qos_class(const void *a, unsigned qos, int rel) { (void)rel; dattr *n = attr_derive(a, "dispatch_queue_attr_make_with_qos_class"); n->qos = (int)qos; return n; }
static void *d_attr_make_initially_inactive(const void *a) { dattr *n = attr_derive(a, "dispatch_queue_attr_make_initially_inactive"); n->inactive = 1; return n; }
static void *d_attr_make_with_autorelease_frequency(const void *a, unsigned long f) { (void)f; return attr_derive(a, "dispatch_queue_attr_make_with_autorelease_frequency"); }
static dq *d_queue_create(const char *label, const void *attr) {
  dattr *d = attr_of(attr, "dispatch_queue_create");
  dq *q = new_queue(label, !attr_concurrent(attr));
  if (d) { q->inactive = d->inactive; q->qos = d->qos; }
  return q;
}
static void set_target(dq *q, dq *target, const char *fn) {
  if (q->global || q->main) guest_fail("%s on [%s]: the main and global queues cannot be retargeted (BUG IN CLIENT OF LIBDISPATCH)", fn, q->label);
  for (dq *t = target; t; t = t->target) if (t == q) guest_fail("%s: [%s] would target itself through [%s] (BUG IN CLIENT OF LIBDISPATCH)", fn, q->label, target->label);
  pthread_mutex_lock(&L);
  q->target = target && !target->global ? target : NULL;   // a global queue is the pool every queue uses
  if (q->head) { make_ready_locked(q); if (q->in_ready) kick_locked(); }
  pthread_mutex_unlock(&L);
}
static dq *d_queue_create_with_target(const char *label, const void *attr, dq *target) {
  dq *q = d_queue_create(label, attr);
  if (target) set_target(q, QUEUE(target, "dispatch_queue_create_with_target"), "dispatch_queue_create_with_target");
  return q;
}
static void d_set_target_queue(void *obj, dq *target) {
  dhdr *h = obj_check(obj, 0, "dispatch_set_target_queue");
  if (target) QUEUE(target, "dispatch_set_target_queue");
  if (h->kind == K_SOURCE) ((dsrc *)obj)->q = target ? target : default_queue();
  else if (h->kind == K_QUEUE) set_target(obj, target, "dispatch_set_target_queue");
  else guest_fail("dispatch_set_target_queue on a dispatch object of kind %u: not implemented", h->kind);
}
static const char *d_queue_get_label(dq *q) {
  if (!q) { if (t_current) return t_current->label; return guest_is_main_thread() ? g_main_q.label : default_queue()->label; }
  return QUEUE(q, "dispatch_queue_get_label")->label;
}
static dq *d_get_current_queue(void) { return t_current ? t_current : guest_is_main_thread() ? &g_main_q : default_queue(); }
static void d_queue_set_specific(dq *q, const void *key, void *ctx, void (*dtor)(void *)) {
  QUEUE(q, "dispatch_queue_set_specific");
  if (!key) return;
  pthread_mutex_lock(&L);
  for (int i = 0; i < q->nspec; i++) if (q->spec[i].key == key) {
    void *old = q->spec[i].ctx; void (*od)(void *) = q->spec[i].dtor;
    if (ctx) { q->spec[i].ctx = ctx; q->spec[i].dtor = dtor; } else q->spec[i] = q->spec[--q->nspec];
    pthread_mutex_unlock(&L); if (od && old) od(old); return;
  }
  if (ctx) { if (q->nspec == 8) { pthread_mutex_unlock(&L); guest_fail("dispatch_queue_set_specific: more than 8 keys on [%s]", q->label); } q->spec[q->nspec].key = key; q->spec[q->nspec].ctx = ctx; q->spec[q->nspec].dtor = dtor; q->nspec++; }
  pthread_mutex_unlock(&L);
}
static void *spec_of(dq *q, const void *key) {
  void *r = NULL; pthread_mutex_lock(&L);
  for (int i = 0; i < q->nspec; i++) if (q->spec[i].key == key) r = q->spec[i].ctx;
  pthread_mutex_unlock(&L); return r;
}
static void *d_queue_get_specific(dq *q, const void *key) { return spec_of(QUEUE(q, "dispatch_queue_get_specific"), key); }
static void *d_get_specific(const void *key) {   // the current queue's, then its target's (the global queues have none here)
  dq *q = t_current ? t_current : (guest_is_main_thread() && !main_detached) ? &g_main_q : NULL;
  for (; q; q = q->target) { void *r = spec_of(q, key); if (r) return r; }
  return NULL;
}
static unsigned d_queue_get_qos_class(dq *q, int *rel) { QUEUE(q, "dispatch_queue_get_qos_class"); if (rel) *rel = 0; return (unsigned)q->qos; }
static void d_set_context(void *o, void *c) { ((dhdr *)obj_check(o, 0, "dispatch_set_context"))->context = c; }
static void *d_get_context(void *o) { return ((dhdr *)obj_check(o, 0, "dispatch_get_context"))->context; }
static void d_set_finalizer_f(void *o, void *f) { ((dhdr *)obj_check(o, 0, "dispatch_set_finalizer_f"))->finalizer = f; }   // never called: objects are never freed
static void *d_retain(void *o) { return o; }
static void d_release(void *o) { (void)o; }   // objects live for the whole run (as in the lab)

// ---------------- work ----------------
static void d_async_f(dq *q, void *ctx, void (*fn)(void *)) { enqueue(QUEUE(q, "dispatch_async_f"), fn, ctx, 0); }
static void d_async(dq *q, void *block) { QUEUE(q, "dispatch_async"); enqueue(q, invoke_release_block, bcopy_(block), 0); }
static void d_barrier_async_f(dq *q, void *ctx, void (*fn)(void *)) { QUEUE(q, "dispatch_barrier_async_f"); enqueue(q, fn, ctx, !q->global); }
static void d_barrier_async(dq *q, void *block) { QUEUE(q, "dispatch_barrier_async"); enqueue(q, invoke_release_block, bcopy_(block), !q->global); }
static void swift_job_run(void *job) {
  void *meta = *(void **)job;
  void (*invoke)(void *, void *, unsigned long) = *(void **)((uint8_t *)meta + 48);
  invoke(job, NULL, 0);
}
static void d_async_swift_job(dq *q, void *job, unsigned qos) { (void)qos; enqueue(QUEUE(q, "dispatch_async_swift_job"), swift_job_run, job, 0); }
static void sync_on(dq *q, void *ctx, void (*fn)(void *), int barrier, const char *what) {
  QUEUE(q, what);
  if (q == t_current && (q->serial || barrier)) guest_fail("%s on the queue [%s] it is already running on: deadlock (BUG IN CLIENT OF LIBDISPATCH)", what, q->label);
  if (q->main && guest_is_main_thread()) guest_fail("%s on the main queue from main's thread: deadlock (BUG IN CLIENT OF LIBDISPATCH)", what);
  if (q->global || (!q->serial && !barrier && !q->main)) {   // a concurrent queue: inline on the caller's thread
    dq *prev = t_current; t_current = q; fn(ctx); t_current = prev; return;
  }
  ditem *it = calloc(1, sizeof *it); it->sync = &it->sync_state; it->barrier = barrier;
  dsync *sp = it->sync;
  pthread_mutex_lock(&L);
  enqueue_locked(q, it);
  while (!sp->turn) { if (guest_stopping()) { pthread_mutex_unlock(&L); guest_check_stop(); } pthread_cond_wait(&wait_cv, &L); }
  pthread_mutex_unlock(&L);
  dq *prev = t_current; t_current = q; fn(ctx); t_current = prev;
  pthread_mutex_lock(&L); sp->done = 1; pthread_cond_broadcast(&wait_cv); pthread_mutex_unlock(&L);   // the worker frees the item
}
static void d_sync_f(dq *q, void *ctx, void (*fn)(void *)) { sync_on(q, ctx, fn, 0, "dispatch_sync_f"); }
static void d_async_and_wait_f(dq *q, void *ctx, void (*fn)(void *)) { sync_on(q, ctx, fn, 0, "dispatch_async_and_wait_f"); }
static void d_async_and_wait(dq *q, void *block) { sync_on(q, block, invoke_block, 0, "dispatch_async_and_wait"); }
static void d_sync(dq *q, void *block) { sync_on(q, block, invoke_block, 0, "dispatch_sync"); }
static void d_barrier_sync_f(dq *q, void *ctx, void (*fn)(void *)) { sync_on(q, ctx, fn, 1, "dispatch_barrier_sync_f"); }
static void d_barrier_sync(dq *q, void *block) { sync_on(q, block, invoke_block, 1, "dispatch_barrier_sync"); }
static void d_after_f(uint64_t when, dq *q, void *ctx, void (*fn)(void *)) {
  QUEUE(q, "dispatch_after_f");
  uint64_t at = deadline_of(when); if (at == T_FOREVER) return;   // never fires, as libdispatch
  dtimer *t = calloc(1, sizeof *t); t->at = at; t->q = q; t->fn = fn; t->ctx = ctx;
  pthread_mutex_lock(&L); add_timer_locked(t); pthread_mutex_unlock(&L);
}
static void d_after(uint64_t when, dq *q, void *block) { d_after_f(when, q, bcopy_(block), invoke_release_block); }
extern void dsh_dispatch_once_f(long *pred, void *ctx, void (*fn)(void *));
static void d_once(long *pred, void *block) { dsh_dispatch_once_f(pred, block, invoke_block); }
static void d_apply_f(size_t n, dq *q, void *ctx, void (*fn)(void *, size_t)) {   // iterations on this thread, in order (a valid schedule)
  (void)q; for (size_t i = 0; i < n; i++) fn(ctx, i);
}
static void d_apply(size_t n, dq *q, void *block) {
  (void)q; void (*inv)(void *, size_t) = *(void **)((uint8_t *)block + 16);
  for (size_t i = 0; i < n; i++) inv(block, i);
}
static void d_main(void) {
  if (!guest_is_main_thread()) guest_fail("dispatch_main called off main's thread");
  pthread_mutex_lock(&L);
  main_detached = 1;   // libdispatch parks (pthread_exit) main's thread; the main queue is now the pool's
  make_ready_locked(&g_main_q); if (g_main_q.in_ready) kick_locked();
  for (;;) {   // parked: only a process stop (exit or a fault on another thread) ends it
    if (guest_stopping()) { pthread_mutex_unlock(&L); guest_check_stop(); pthread_mutex_lock(&L); }
    pthread_cond_wait(&main_cv, &L);
  }
}
static int on_queue(dq *q) {
  for (dq *c = t_current; c; c = c->target) if (c == q) return 1;   // running on a queue that targets it counts (libdispatch)
  return t_current == q || (q->main && !main_detached && guest_is_main_thread() && (!t_current || t_current->main)); }
static void d_assert_queue(dq *q) { QUEUE(q, "dispatch_assert_queue"); if (!on_queue(q)) guest_fail("dispatch_assert_queue: BUG IN CLIENT OF LIBDISPATCH: Block was expected to execute on queue [%s] (it runs on %s)", q->label, t_current ? t_current->label : "no queue"); }
static void d_assert_queue_not(dq *q) { QUEUE(q, "dispatch_assert_queue_not"); if (on_queue(q)) guest_fail("dispatch_assert_queue_not: BUG IN CLIENT OF LIBDISPATCH: Block was expected not to execute on queue [%s]", q->label); }
static void d_suspend(void *o) {
  dhdr *h = obj_check(o, 0, "dispatch_suspend");
  pthread_mutex_lock(&L);
  if (h->kind == K_SOURCE) ((dsrc *)o)->suspended++; else if (h->kind == K_QUEUE) ((dq *)o)->suspended++;
  pthread_mutex_unlock(&L);
}
static void arm_source_locked(dsrc *s);
static void d_resume(void *o) {
  dhdr *h = obj_check(o, 0, "dispatch_resume");
  pthread_mutex_lock(&L);
  if (h->kind == K_SOURCE) {
    dsrc *s = o;
    if (!s->active) { s->active = 1; arm_source_locked(s); }
    else if (!s->suspended) { pthread_mutex_unlock(&L); guest_fail("dispatch_resume of a source that is not suspended: over-resume (BUG IN CLIENT OF LIBDISPATCH)"); }
    else if (--s->suspended == 0) arm_source_locked(s);
  } else if (h->kind == K_QUEUE) {
    dq *q = o;
    if (!q->suspended) { pthread_mutex_unlock(&L); guest_fail("dispatch_resume of [%s], which is not suspended: over-resume (BUG IN CLIENT OF LIBDISPATCH)", q->label); }
    if (--q->suspended == 0) { if (q->main && !main_detached) pthread_cond_broadcast(&main_cv); else { make_ready_locked(q); if (q->in_ready) kick_locked(); } }
  }
  pthread_mutex_unlock(&L);
}
static void d_activate(void *o) {
  dhdr *h = obj_check(o, 0, "dispatch_activate");
  pthread_mutex_lock(&L);
  if (h->kind == K_SOURCE) { dsrc *s = o; if (!s->active) { s->active = 1; arm_source_locked(s); } }
  else if (h->kind == K_QUEUE) { dq *q = o; if (q->inactive) { q->inactive = 0; make_ready_locked(q); if (q->in_ready) kick_locked(); } }
  pthread_mutex_unlock(&L);
}

// ---------------- timer sources ----------------
static dsrc *d_source_create(const void *type, uintptr_t handle, unsigned long mask, dq *q) {
  (void)handle; (void)mask;
  if (type != g_source_type_timer) {
    for (int i = 0; i < 11; i++) if (type == g_source_types[i]) guest_fail("dispatch_source_create: DISPATCH_SOURCE_TYPE_%s is not implemented (only TIMER so far)", OTHER_TYPES[i]);
    guest_fail("dispatch_source_create: source type %p is not one this runtime made", type);
  }
  dsrc *s = gh_calloc(1, sizeof *s); s->h.magic = DMAGIC; s->h.kind = K_SOURCE; os_object_init(s, "OS_dispatch_source");
  s->q = q ? QUEUE(q, "dispatch_source_create") : default_queue();
  s->start_ns = T_FOREVER; s->one_shot = 1;
  return s;
}
static void disarm_locked(dsrc *s) {
  for (dtimer **pp = &timers; *pp; pp = &(*pp)->next) if ((*pp)->src == s) { dtimer *t = *pp; *pp = t->next; free(t); break; }
  s->armed = 0;
}
static void arm_source_locked(dsrc *s) {
  disarm_locked(s);
  if (!s->active || s->suspended || s->cancelled || s->start_ns == T_FOREVER) return;
  dtimer *t = calloc(1, sizeof *t); t->at = s->start_ns; t->src = s; s->armed = 1;
  add_timer_locked(t);
}
static void d_source_set_timer(dsrc *s, uint64_t start, uint64_t interval, uint64_t leeway) {
  (void)leeway; obj_check(s, K_SOURCE, "dispatch_source_set_timer");
  pthread_mutex_lock(&L);
  s->start_ns = deadline_of(start);
  s->one_shot = interval == T_FOREVER || interval == 0;   // DISPATCH_TIME_FOREVER: fires once
  s->interval_ns = s->one_shot ? 0 : interval;
  arm_source_locked(s);
  pthread_mutex_unlock(&L);
}
static void d_source_set_event_handler_f(dsrc *s, void (*fn)(void *)) { obj_check(s, K_SOURCE, "dispatch_source_set_event_handler_f"); s->handler = fn; s->handler_block = NULL; }
static void d_source_set_event_handler(dsrc *s, void *block) { obj_check(s, K_SOURCE, "dispatch_source_set_event_handler"); s->handler_block = block ? bcopy_(block) : NULL; s->handler = NULL; }
static void d_source_set_cancel_handler_f(dsrc *s, void (*fn)(void *)) { obj_check(s, K_SOURCE, "dispatch_source_set_cancel_handler_f"); s->cancel_fn = fn; }
static void d_source_set_cancel_handler(dsrc *s, void *block) { obj_check(s, K_SOURCE, "dispatch_source_set_cancel_handler"); s->cancel_block = block ? bcopy_(block) : NULL; }
static void source_fire(void *p) {
  dsrc *s = p;
  pthread_mutex_lock(&L); s->pending = 0; s->last_data = s->data; s->data = 0; int c = s->cancelled; pthread_mutex_unlock(&L);
  if (c) return;
  if (s->handler) s->handler(s->h.context);
  else if (s->handler_block) invoke_block(s->handler_block);
}
static void source_cancelled(void *p) { dsrc *s = p; if (s->cancel_fn) s->cancel_fn(s->h.context); else if (s->cancel_block) invoke_block(s->cancel_block); }
static void d_source_cancel(dsrc *s) {
  obj_check(s, K_SOURCE, "dispatch_source_cancel");
  pthread_mutex_lock(&L);
  int was = s->cancelled; s->cancelled = 1; disarm_locked(s);
  if (!was && (s->cancel_fn || s->cancel_block)) { ditem *it = calloc(1, sizeof *it); it->fn = source_cancelled; it->ctx = s; enqueue_locked(s->q, it); }
  pthread_mutex_unlock(&L);
}
static long d_source_testcancel(dsrc *s) { return ((dsrc *)obj_check(s, K_SOURCE, "dispatch_source_testcancel"))->cancelled; }
static unsigned long d_source_get_data(dsrc *s) { return ((dsrc *)obj_check(s, K_SOURCE, "dispatch_source_get_data"))->last_data; }

// ---------------- semaphores and groups ----------------
static int timed_wait_locked(uint64_t deadline) {   // 0 woken, 1 timed out
  if (guest_stopping()) { pthread_mutex_unlock(&L); guest_check_stop(); pthread_mutex_lock(&L); }
  if (deadline == T_FOREVER) { pthread_cond_wait(&wait_cv, &L); return 0; }
  struct timespec ts = { (time_t)(deadline / 1000000000ull), (long)(deadline % 1000000000ull) };
  return pthread_cond_timedwait(&wait_cv, &L, &ts) == ETIMEDOUT;
}
static dsema *d_semaphore_create(long v) {
  if (v < 0) return NULL;
  dsema *s = gh_calloc(1, sizeof *s); s->h.magic = DMAGIC; s->h.kind = K_SEMA; os_object_init(s, "OS_dispatch_semaphore"); s->count = v; return s;
}
static long d_semaphore_signal(dsema *s) {
  obj_check(s, K_SEMA, "dispatch_semaphore_signal");
  pthread_mutex_lock(&L); long woke = s->count < 0; s->count++; pthread_cond_broadcast(&wait_cv); pthread_mutex_unlock(&L);
  return woke;
}
static long d_semaphore_wait(dsema *s, uint64_t timeout) {
  obj_check(s, K_SEMA, "dispatch_semaphore_wait");
  uint64_t dl = deadline_of(timeout);
  pthread_mutex_lock(&L);
  s->count--;
  while (s->count < 0) {
    // a waiter holds a negative count; it leaves when a signal brings the count back up to where it owns a unit
    long before = s->count;
    if (timed_wait_locked(dl) && s->count <= before) { s->count++; pthread_mutex_unlock(&L); return 49; }   // KERN_OPERATION_TIMED_OUT
    if (s->count > before) break;
  }
  pthread_mutex_unlock(&L);
  return 0;
}
static dgroup *d_group_create(void) { dgroup *g = gh_calloc(1, sizeof *g); g->h.magic = DMAGIC; g->h.kind = K_GROUP; os_object_init(g, "OS_dispatch_group"); return g; }
static void d_group_enter(dgroup *g) { obj_check(g, K_GROUP, "dispatch_group_enter"); pthread_mutex_lock(&L); g->count++; pthread_mutex_unlock(&L); }
static void d_group_leave(dgroup *g) {
  obj_check(g, K_GROUP, "dispatch_group_leave");
  pthread_mutex_lock(&L);
  if (--g->count < 0) { pthread_mutex_unlock(&L); guest_fail("dispatch_group_leave: unbalanced call (BUG IN CLIENT OF LIBDISPATCH)"); }
  if (g->count == 0) {
    dgnotify *n = g->notify; g->notify = NULL;
    while (n) { dgnotify *next = n->next; ditem *it = calloc(1, sizeof *it); it->fn = n->fn; it->ctx = n->ctx; enqueue_locked(n->q, it); free(n); n = next; }
    pthread_cond_broadcast(&wait_cv);
  }
  pthread_mutex_unlock(&L);
}
static long d_group_wait(dgroup *g, uint64_t timeout) {
  obj_check(g, K_GROUP, "dispatch_group_wait");
  uint64_t dl = deadline_of(timeout);
  pthread_mutex_lock(&L);
  while (g->count > 0) if (timed_wait_locked(dl) && g->count > 0) { pthread_mutex_unlock(&L); return 49; }
  pthread_mutex_unlock(&L);
  return 0;
}
static void d_group_notify_f(dgroup *g, dq *q, void *ctx, void (*fn)(void *)) {
  obj_check(g, K_GROUP, "dispatch_group_notify_f"); QUEUE(q, "dispatch_group_notify_f");
  pthread_mutex_lock(&L);
  if (g->count == 0) { ditem *it = calloc(1, sizeof *it); it->fn = fn; it->ctx = ctx; enqueue_locked(q, it); }
  else { dgnotify *n = calloc(1, sizeof *n); n->q = q; n->fn = fn; n->ctx = ctx; n->next = g->notify; g->notify = n; }
  pthread_mutex_unlock(&L);
}
static void d_group_notify(dgroup *g, dq *q, void *block) { d_group_notify_f(g, q, bcopy_(block), invoke_release_block); }
typedef struct { dgroup *g; void (*fn)(void *); void *ctx; } gwork;
static void group_item(void *p) { gwork w = *(gwork *)p; free(p); w.fn(w.ctx); d_group_leave(w.g); }
static void d_group_async_f(dgroup *g, dq *q, void *ctx, void (*fn)(void *)) {
  d_group_enter(g); gwork *w = malloc(sizeof *w); w->g = g; w->fn = fn; w->ctx = ctx; enqueue(QUEUE(q, "dispatch_group_async_f"), group_item, w, 0);
}
static void d_group_async(dgroup *g, dq *q, void *block) { d_group_async_f(g, q, bcopy_(block), invoke_release_block); }

// ---------------- QoS and vouchers ----------------
static unsigned d_qos_class_self(void) { if (t_current && t_current->global && t_current->qos) return (unsigned)t_current->qos; return guest_is_main_thread() ? 0x21 : 0x15; }
static unsigned d_qos_class_main(void) { return 0x21; }
static void *d_voucher_copy(void) { return NULL; }   // no vouchers exist in this process (as the lab)
static void *d_voucher_adopt(void *v) { (void)v; return NULL; }
static int d_pthread_main_np(void) { return guest_is_main_thread(); }

// ---------------- CoreFoundation's run loop integration (libdispatch's _4CF SPI) ----------------
// The main queue (while dispatch_main is not running) and run-loop queues announce work with a message on a port of queue
// limit 1 the run loop waits on (mach_msg); the run loop then drains them on its thread.
static uint32_t port_for(dq *q) {
  pthread_mutex_lock(&L);
  if (!q->port) q->port = mp_allocate(1);
  uint32_t p = q->port; int pending = q->head != NULL;
  pthread_mutex_unlock(&L);
  if (pending) mp_poke(p);
  return p;
}
static uint32_t d_get_main_queue_port_4CF(void) { return port_for(&g_main_q); }
static void d_main_queue_callback_4CF(void *msg) {   // drains what the main queue holds now; items enqueued meanwhile poke the port again
  (void)msg;
  pthread_mutex_lock(&L);
  int n = 0; for (ditem *i = g_main_q.head; i; i = i->next) n++;
  while (n-- > 0 && g_main_q.head && !g_main_q.suspended && !g_main_q.running) {
    ditem *it = pop_locked(&g_main_q);
    pthread_mutex_unlock(&L);
    run_item(&g_main_q, it);
    pthread_mutex_lock(&L);
    finish_locked(&g_main_q, it); free(it);
  }
  int more = g_main_q.head != NULL; uint32_t p = g_main_q.port;
  pthread_mutex_unlock(&L);
  if (more && p) mp_poke(p);
}
static dq *d_runloop_root_queue_create_4CF(const char *label, unsigned long flags) {
  (void)flags; dq *q = new_queue(label ? label : "runloop-queue", 1); q->runloop = 1; port_for(q); return q;
}
static uint32_t d_runloop_root_queue_get_port_4CF(dq *q) { return port_for(QUEUE(q, "_dispatch_runloop_root_queue_get_port_4CF")); }
static void d_runloop_root_queue_wakeup_4CF(dq *q) { mp_poke(port_for(QUEUE(q, "_dispatch_runloop_root_queue_wakeup_4CF"))); }
static int d_runloop_root_queue_perform_4CF(dq *q) {   // runs one item on the calling thread; 1 if more wait
  QUEUE(q, "_dispatch_runloop_root_queue_perform_4CF");
  pthread_mutex_lock(&L);
  if (!q->head || q->running) { pthread_mutex_unlock(&L); return 0; }
  ditem *it = pop_locked(q);
  pthread_mutex_unlock(&L);
  run_item(q, it);
  pthread_mutex_lock(&L); finish_locked(q, it); free(it); int more = q->head != NULL; pthread_mutex_unlock(&L);
  return more;
}

// ---------------- dispatch blocks (dispatch_block_create ...: Swift's DispatchWorkItem) ----------------
// As the lab's dispatch.js: a heap block (__NSMallocBlock__) whose refcount is latched at its maximum, so Block_copy hands
// it back and Block_release never frees it (it lives as long as the process, as this runtime's dispatch objects do). Its
// invoke runs the caller's block unless it was cancelled first, then marks it done the first time, wakes
// dispatch_block_wait and submits the dispatch_block_notify blocks. Flags and QoS change nothing here (no QoS scheduling).
#define DBLOCK_MAGIC 0x64626c6bu
typedef struct dbnotify { struct dbnotify *next; dq *q; void *block; } dbnotify;
typedef struct dblock {
  void *isa; int32_t flags, reserved; void (*invoke)(struct dblock *); void *descriptor;   // the block layout
  void *inner; uint32_t magic; int done, canceled; dbnotify *notify;
} dblock;
static struct { uint64_t reserved, size; } dblock_desc = { 0, sizeof(dblock) };
static void dblock_invoke(dblock *b) {
  if (!b->canceled) invoke_block(b->inner);   // each invocation runs it (perform twice runs twice); wait and notify see the first
  pthread_mutex_lock(&L);
  int first = !b->done; b->done = 1;
  dbnotify *n = first ? b->notify : NULL; if (first) b->notify = NULL;
  pthread_cond_broadcast(&wait_cv);
  while (n) { dbnotify *next = n->next; ditem *it = calloc(1, sizeof *it); it->fn = invoke_release_block; it->ctx = n->block; enqueue_locked(n->q, it); free(n); n = next; }
  pthread_mutex_unlock(&L);
}
static dblock *dblock_create(void *inner) {
  void *isa = macho_flat_lookup("__NSConcreteMallocBlock");
  if (!isa) guest_fail("dispatch_block_create: _NSConcreteMallocBlock is not loaded (libsystem_blocks)");
  dblock *b = gh_calloc(1, sizeof *b);
  b->isa = isa; b->flags = (1 << 24) | 0xfffe;   // BLOCK_NEEDS_FREE, refcount latched
  b->invoke = dblock_invoke; b->descriptor = &dblock_desc;
  b->inner = bcopy_(inner); b->magic = DBLOCK_MAGIC;
  return b;
}
static dblock *dblock_of(void *p, const char *fn) {
  dblock *b = p;
  if (!b || b->magic != DBLOCK_MAGIC || b->invoke != dblock_invoke) guest_fail("%s on %p, which dispatch_block_create did not make (undefined behavior on a device)", fn, p);
  return b;
}
static void *d_block_create(unsigned long flags, void *block) { (void)flags; return dblock_create(block); }
static void *d_block_create_with_qos_class(unsigned long flags, unsigned qos, int rel, void *block) { (void)flags; (void)qos; (void)rel; return dblock_create(block); }
static void d_block_perform(unsigned long flags, void *block) { (void)flags; invoke_block(block); }
static void d_block_cancel(void *b) { dblock_of(b, "dispatch_block_cancel")->canceled = 1; }
static long d_block_testcancel(void *b) { return dblock_of(b, "dispatch_block_testcancel")->canceled; }
static void d_block_notify(void *b, dq *q, void *nb) {
  dblock *d = dblock_of(b, "dispatch_block_notify"); QUEUE(q, "dispatch_block_notify");
  void *copy = bcopy_(nb);
  pthread_mutex_lock(&L);
  if (d->done) { ditem *it = calloc(1, sizeof *it); it->fn = invoke_release_block; it->ctx = copy; enqueue_locked(q, it); }
  else { dbnotify *n = calloc(1, sizeof *n); n->q = q; n->block = copy; n->next = d->notify; d->notify = n; }
  pthread_mutex_unlock(&L);
}
static long d_block_wait(void *b, uint64_t timeout) {   // 0 once it has run, non-zero at the deadline
  dblock *d = dblock_of(b, "dispatch_block_wait");
  uint64_t dl = deadline_of(timeout);
  pthread_mutex_lock(&L);
  while (!d->done) if (timed_wait_locked(dl) && !d->done) { pthread_mutex_unlock(&L); return 49; }
  pthread_mutex_unlock(&L);
  return 0;
}

// ---------------- dispatch data ----------------
// As the lab's dispatch.js: an immutable list of leaves, each a contiguous region (a leaf is itself a data object, the
// "region" apply and copy_region hand out). DISPATCH_DATA_DESTRUCTOR_DEFAULT copies the bytes; FREE, MUNMAP, NONE and a
// block take the buffer as it is. Objects live for the whole process (as every dispatch object here), so a destructor never
// runs. The empty object is one shared object. With Foundation loaded the class is _NSDispatchData's subclass (NSData).
typedef struct ddata { dhdr h; size_t size; const uint8_t *ptr; int nleaves; struct ddata **leaves; } ddata;
static ddata g_data_empty;
typedef struct { void *isa; int32_t flags, reserved; void (*invoke)(void *); void *descriptor; } gblock;
static void destructor_marker_called(void *b);
static struct { uint64_t reserved, size; } marker_desc = { 0, sizeof(gblock) };
static gblock g_markers[5];   // FREE, MUNMAP, NONE, VM_DEALLOCATE, INLINE: global blocks that only name the kind
static const char *MARKER_NAME[5] = { "FREE", "MUNMAP", "NONE", "VM_DEALLOCATE", "INLINE" };
static void *g_marker_ptr[5] = { &g_markers[0], &g_markers[1], &g_markers[2], &g_markers[3], &g_markers[4] };
static void destructor_marker_called(void *b) {
  for (int i = 0; i < 5; i++) if (b == &g_markers[i]) guest_fail("DISPATCH_DATA_DESTRUCTOR_%s was called as a block: it only names a destructor (libdispatch crashes the same way)", MARKER_NAME[i]);
  guest_fail("a dispatch data destructor marker was called as a block");
}
static ddata *data_new(size_t size, const uint8_t *ptr) {
  ddata *d = gh_calloc(1, sizeof *d); d->h.magic = DMAGIC; d->h.kind = K_DATA; os_object_init(d, "OS_dispatch_data");
  d->size = size; d->ptr = ptr;
  if (ptr) { d->nleaves = 1; d->leaves = gh_calloc(1, sizeof *d->leaves); d->leaves[0] = d; }
  return d;
}
static ddata *data_of(void *p, const char *fn) {
  if (p == &g_data_empty) return &g_data_empty;
  return obj_check(p, K_DATA, fn);
}
static ddata *d_data_create(const void *buf, size_t size, dq *q, void *destructor) {
  (void)q;
  if (!g_markers[0].isa) { void *gisa = macho_flat_lookup("__NSConcreteGlobalBlock"); for (int i = 0; i < 5; i++) g_markers[i].isa = gisa; }   // libsystem_blocks loads after dispatch_reset
  int marker = -1; for (int i = 0; i < 5; i++) if (destructor == &g_markers[i]) marker = i;
  if (marker == 0 && !size && buf) free((void *)buf);
  if (!size) return &g_data_empty;
  if (!destructor) { uint8_t *c = gh_malloc(size); memcpy(c, buf, size); return data_new(size, c); }   // DEFAULT: copied
  if (marker < 0) bcopy_(destructor);   // kept with the data: it would run when the data is released, which never happens here
  return data_new(size, buf);
}
static size_t d_data_get_size(void *d) { return data_of(d, "dispatch_data_get_size")->size; }
static ddata *d_data_create_concat(void *a_, void *b_) {
  ddata *a = data_of(a_, "dispatch_data_create_concat"), *b = data_of(b_, "dispatch_data_create_concat");
  if (!b->size) return a; if (!a->size) return b;
  ddata *d = data_new(a->size + b->size, NULL);
  d->nleaves = a->nleaves + b->nleaves; d->leaves = gh_calloc((size_t)d->nleaves, sizeof *d->leaves);
  memcpy(d->leaves, a->leaves, sizeof *d->leaves * (size_t)a->nleaves); memcpy(d->leaves + a->nleaves, b->leaves, sizeof *d->leaves * (size_t)b->nleaves);
  return d;
}
static ddata *d_data_create_subrange(void *src, size_t off, size_t len) {
  ddata *d = data_of(src, "dispatch_data_create_subrange");
  if (off > d->size) off = d->size; if (len > d->size - off) len = d->size - off;
  if (!len) return &g_data_empty;
  if (off == 0 && len == d->size) return d;
  ddata **out = gh_calloc((size_t)d->nleaves, sizeof *out); int n = 0; size_t o = 0;
  for (int i = 0; i < d->nleaves; i++) {
    ddata *l = d->leaves[i]; size_t lo = off > o ? off : o, hi = off + len < o + l->size ? off + len : o + l->size;
    if (lo < hi) out[n++] = (lo == o && hi == o + l->size) ? l : data_new(hi - lo, l->ptr + (lo - o));
    o += l->size;
  }
  if (n == 1) { ddata *r = out[0]; gh_free(out); return r; }
  ddata *r = data_new(len, NULL); r->nleaves = n; r->leaves = out; return r;
}
static ddata *d_data_create_map(void *src, const void **ptr, size_t *size) {
  ddata *d = data_of(src, "dispatch_data_create_map"), *r = d; const uint8_t *p = NULL;
  if (d->nleaves == 1) p = d->leaves[0]->ptr;
  else if (d->size) {
    uint8_t *c = gh_malloc(d->size); size_t o = 0;
    for (int i = 0; i < d->nleaves; i++) { memcpy(c + o, d->leaves[i]->ptr, d->leaves[i]->size); o += d->leaves[i]->size; }
    r = data_new(d->size, c); p = c;
  }
  if (ptr) *ptr = p; if (size) *size = d->size;
  return r;
}
static ddata *d_data_copy_region(void *src, size_t loc, size_t *offset) {
  ddata *d = data_of(src, "dispatch_data_copy_region"); size_t o = 0;
  for (int i = 0; i < d->nleaves; i++) { ddata *l = d->leaves[i]; if (loc < o + l->size) { if (offset) *offset = o; return l; } o += l->size; }
  guest_fail("dispatch_data_copy_region at %zu, past the end of a %zu-byte object (BUG IN CLIENT OF LIBDISPATCH)", loc, d->size);
}
static int d_data_apply(void *src, void *block) {   // the block runs for each region in order: (region, offset, buffer, size) -> bool
  ddata *d = data_of(src, "dispatch_data_apply"); size_t o = 0;
  _Bool (*inv)(void *, void *, size_t, const void *, size_t) = *(void **)((uint8_t *)block + 16);
  for (int i = 0; i < d->nleaves; i++) { ddata *l = d->leaves[i]; if (!inv(block, l, o, l->ptr, l->size)) return 0; o += l->size; }
  return 1;
}
static int d_data_apply_f(void *src, void *ctx, _Bool (*fn)(void *, void *, size_t, const void *, size_t)) {
  ddata *d = data_of(src, "dispatch_data_apply_f"); size_t o = 0;
  for (int i = 0; i < d->nleaves; i++) { ddata *l = d->leaves[i]; if (!fn(ctx, l, o, l->ptr, l->size)) return 0; o += l->size; }
  return 1;
}
static void data_objects_init(void) {
  memset(&g_data_empty, 0, sizeof g_data_empty); g_data_empty.h.magic = DMAGIC; g_data_empty.h.kind = K_DATA;
  os_object_init(&g_data_empty, "OS_dispatch_data_empty");
  void *gisa = macho_flat_lookup("__NSConcreteGlobalBlock");
  for (int i = 0; i < 5; i++) { g_markers[i].isa = gisa; g_markers[i].flags = 1 << 28; g_markers[i].invoke = destructor_marker_called; g_markers[i].descriptor = &marker_desc; }   // BLOCK_IS_GLOBAL
}

void dispatch_reset(void) {
  init_cvs();
  pthread_mutex_lock(&L);
  nready = 0; nworkers = 0; idle_workers = 0; spinning = 0; spin_claimed = 0; main_detached = 0;   // the previous run's workers were stopped with it
  while (timers) { dtimer *t = timers; timers = t->next; free(t); }
  g_main_q.port = 0; g_main_q.head = g_main_q.tail = NULL; g_main_q.in_ready = 0; g_main_q.running = 0; g_main_q.suspended = 0; g_main_q.barrier_running = 0;
  memset(globals, 0, sizeof globals);
  pthread_mutex_unlock(&L);
  extern void os_log_objects_init(void); os_log_objects_init();
  os_object_init(&g_main_q, "OS_dispatch_queue_main"); os_object_init(g_attr_concurrent, "OS_dispatch_queue_attr");
  data_objects_init();
}

#define E(n, f) { n, (void *)f }
const host_sym dispatch_table[] = {
  E("__dispatch_main_q", &g_main_q), E("__dispatch_queue_attr_concurrent", g_attr_concurrent),
  E("__dispatch_source_type_timer", g_source_type_timer),
  E("__dispatch_source_type_data_add", g_source_types[0]), E("__dispatch_source_type_data_or", g_source_types[1]), E("__dispatch_source_type_data_replace", g_source_types[2]),
  E("__dispatch_source_type_mach_recv", g_source_types[3]), E("__dispatch_source_type_mach_send", g_source_types[4]), E("__dispatch_source_type_memorypressure", g_source_types[5]),
  E("__dispatch_source_type_proc", g_source_types[6]), E("__dispatch_source_type_read", g_source_types[7]), E("__dispatch_source_type_signal", g_source_types[8]),
  E("__dispatch_source_type_vnode", g_source_types[9]), E("__dispatch_source_type_write", g_source_types[10]),
  E("_dispatch_queue_attr_make_with_qos_class", d_attr_make_with_qos_class), E("_dispatch_queue_attr_make_initially_inactive", d_attr_make_initially_inactive),
  E("_dispatch_queue_attr_make_with_autorelease_frequency", d_attr_make_with_autorelease_frequency),
  E("_dispatch_queue_set_specific", d_queue_set_specific), E("_dispatch_queue_get_specific", d_queue_get_specific), E("_dispatch_get_specific", d_get_specific),
  E("_dispatch_queue_get_qos_class", d_queue_get_qos_class), E("_dispatch_async_and_wait", d_async_and_wait), E("_dispatch_async_and_wait_f", d_async_and_wait_f),
  E("_dispatch_get_global_queue", d_get_global_queue), E("_dispatch_queue_create", d_queue_create),
  E("_dispatch_queue_create_with_target$V2", d_queue_create_with_target), E("_dispatch_set_target_queue", d_set_target_queue),
  E("_dispatch_queue_get_label", d_queue_get_label), E("_dispatch_get_current_queue", d_get_current_queue),
  E("_dispatch_set_context", d_set_context), E("_dispatch_get_context", d_get_context), E("_dispatch_set_finalizer_f", d_set_finalizer_f),
  E("_dispatch_retain", d_retain), E("_dispatch_release", d_release), E("_os_retain", d_retain), E("_os_release", d_release),
  E("_dispatch_async_f", d_async_f), E("_dispatch_async", d_async), E("_dispatch_barrier_async_f", d_barrier_async_f),
  E("_dispatch_barrier_async", d_barrier_async), E("_dispatch_async_swift_job", d_async_swift_job),
  E("_dispatch_sync_f", d_sync_f), E("_dispatch_sync", d_sync), E("_dispatch_barrier_sync_f", d_barrier_sync_f), E("_dispatch_barrier_sync", d_barrier_sync),
  E("_dispatch_after_f", d_after_f), E("_dispatch_after", d_after), E("_dispatch_once", d_once), E("_dispatch_apply_f", d_apply_f), E("_dispatch_apply", d_apply),
  E("_dispatch_main", d_main), E("_dispatch_time", d_dispatch_time), E("_dispatch_walltime", d_dispatch_walltime),
  E("_dispatch_assert_queue$V2", d_assert_queue), E("_dispatch_assert_queue", d_assert_queue),
  E("_dispatch_assert_queue_not$V2", d_assert_queue_not), E("_dispatch_assert_queue_not", d_assert_queue_not),
  E("_dispatch_suspend", d_suspend), E("_dispatch_resume", d_resume), E("_dispatch_activate", d_activate),
  E("_dispatch_source_create", d_source_create), E("_dispatch_source_set_timer", d_source_set_timer),
  E("_dispatch_source_set_event_handler_f", d_source_set_event_handler_f), E("_dispatch_source_set_event_handler", d_source_set_event_handler),
  E("_dispatch_source_set_cancel_handler_f", d_source_set_cancel_handler_f), E("_dispatch_source_set_cancel_handler", d_source_set_cancel_handler),
  E("_dispatch_source_cancel", d_source_cancel), E("_dispatch_source_testcancel", d_source_testcancel), E("_dispatch_source_get_data", d_source_get_data),
  E("_dispatch_semaphore_create", d_semaphore_create), E("_dispatch_semaphore_signal", d_semaphore_signal), E("_dispatch_semaphore_wait", d_semaphore_wait),
  E("_dispatch_group_create", d_group_create), E("_dispatch_group_enter", d_group_enter), E("_dispatch_group_leave", d_group_leave),
  E("_dispatch_group_wait", d_group_wait), E("_dispatch_group_notify_f", d_group_notify_f), E("_dispatch_group_notify", d_group_notify),
  E("_dispatch_group_async_f", d_group_async_f), E("_dispatch_group_async", d_group_async),
  E("_qos_class_self", d_qos_class_self), E("_qos_class_main", d_qos_class_main),
  E("_voucher_copy", d_voucher_copy), E("_voucher_copy_without_importance", d_voucher_copy), E("_voucher_adopt", d_voucher_adopt),
  E("_pthread_main_np", d_pthread_main_np),
  E("_dispatch_block_create", d_block_create), E("_dispatch_block_create_with_qos_class", d_block_create_with_qos_class),
  E("_dispatch_block_perform", d_block_perform), E("_dispatch_block_cancel", d_block_cancel), E("_dispatch_block_testcancel", d_block_testcancel),
  E("_dispatch_block_notify", d_block_notify), E("_dispatch_block_wait", d_block_wait),
  E("__dispatch_data_empty", &g_data_empty),
  E("__dispatch_data_destructor_free", &g_marker_ptr[0]), E("__dispatch_data_destructor_munmap", &g_marker_ptr[1]), E("__dispatch_data_destructor_none", &g_marker_ptr[2]),
  E("__dispatch_data_destructor_vm_deallocate", &g_marker_ptr[3]), E("__dispatch_data_destructor_inline", &g_marker_ptr[4]),
  E("_dispatch_data_create", d_data_create), E("_dispatch_data_get_size", d_data_get_size), E("_dispatch_data_create_concat", d_data_create_concat),
  E("_dispatch_data_create_subrange", d_data_create_subrange), E("_dispatch_data_create_map", d_data_create_map), E("_dispatch_data_copy_region", d_data_copy_region),
  E("_dispatch_data_apply", d_data_apply), E("_dispatch_data_apply_f", d_data_apply_f),
  E("__dispatch_get_main_queue_port_4CF", d_get_main_queue_port_4CF), E("__dispatch_main_queue_callback_4CF", d_main_queue_callback_4CF),
  E("__dispatch_runloop_root_queue_create_4CF", d_runloop_root_queue_create_4CF), E("__dispatch_runloop_root_queue_get_port_4CF", d_runloop_root_queue_get_port_4CF),
  E("__dispatch_runloop_root_queue_wakeup_4CF", d_runloop_root_queue_wakeup_4CF), E("__dispatch_runloop_root_queue_perform_4CF", d_runloop_root_queue_perform_4CF),
  { NULL, NULL }
};
