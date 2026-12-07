// Mach ports of the process, the subset CoreFoundation's run loop uses (xnu semantics, osfmk/ipc), ported from the
// ios-browser-lab's libsystem/mach-ports.js: one task-wide name space of receive rights, send rights and port sets;
// mach_msg send and receive of simple messages (header + inline bytes, a trailer appended on receive), queue limits,
// timeouts; mk_timer (a port that receives one message when its deadline passes). Complex messages (port or out-of-line
// descriptors), notifications and other tasks' ports fail by name. On real threads: one lock, one condition every
// receiver waits on (woken by any send, by the next timer deadline, and by a process stop).
#define _GNU_SOURCE
#include "runtime.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { K_FREE, K_PORT, K_SET, K_DEAD, K_ONCE };
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_INVALID_NAME 15
#define KERN_INVALID_RIGHT 17
#define KERN_INVALID_VALUE 18
#define MSG_SEND_INVALID_DEST 0x10000003
#define MSG_SEND_TIMED_OUT 0x10000004
#define MSG_SEND_INVALID_HEADER 0x10000010
#define MSG_RCV_INVALID_NAME 0x10004002
#define MSG_RCV_TIMED_OUT 0x10004003
#define MSG_RCV_TOO_LARGE 0x10004004
#define QLIMIT_DEFAULT 5
#define TRAILER 8
#define MAXSETS 8

typedef struct msg { struct msg *next; uint32_t len; uint8_t bytes[]; } msg;
typedef struct {
  int kind, receive, sends, qlimit, qlen, timer, nsets, once_port;
  uint32_t mscount, seqno;
  msg *head, *tail;
  uint32_t sets[MAXSETS];
  uint64_t timer_at;   // CLOCK_MONOTONIC ns, 0 = not armed
} entry;

#define BASE 0x203
static entry *ents; static int nents, cap;
static pthread_mutex_t PL = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t PCV;
static int inited;

static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static void wake_all(void) { pthread_mutex_lock(&PL); pthread_cond_broadcast(&PCV); pthread_mutex_unlock(&PL); }
static void init_once(void) {
  if (inited) return;
  inited = 1;
  pthread_condattr_t a; pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC); pthread_cond_init(&PCV, &a);
  guest_on_stop(wake_all);
}
static entry *get(uint32_t name) {
  if (name < BASE || (name - BASE) % 4) return NULL;
  uint32_t i = (name - BASE) / 4; if ((int)i >= nents || ents[i].kind == K_FREE) return NULL;
  return &ents[i];
}
static uint32_t fresh(int kind) {
  int i = 0; while (i < nents && ents[i].kind != K_FREE) i++;
  if (i == nents) { if (nents == cap) { cap = cap ? 2 * cap : 64; ents = realloc(ents, sizeof *ents * cap); } nents++; }
  memset(&ents[i], 0, sizeof ents[i]); ents[i].kind = kind; ents[i].qlimit = QLIMIT_DEFAULT;
  if (kind == K_PORT) ents[i].receive = 1;
  return BASE + 4 * (uint32_t)i;
}
static void drop_msgs(entry *e) { while (e->head) { msg *m = e->head; e->head = m->next; free(m); } e->tail = NULL; e->qlen = 0; }
static void destroy(uint32_t name) {
  entry *e = get(name); if (!e) return;
  if (e->kind == K_PORT) {
    for (int s = 0; s < e->nsets; s++) { (void)s; }
    drop_msgs(e);
  } else if (e->kind == K_SET) {
    for (int i = 0; i < nents; i++) if (ents[i].kind == K_PORT) for (int s = 0; s < ents[i].nsets; s++) if (ents[i].sets[s] == name) { ents[i].sets[s] = ents[i].sets[--ents[i].nsets]; s--; }
  }
  e->kind = K_FREE;
}
static void push(entry *e, const void *b, uint32_t len) {
  msg *m = malloc(sizeof *m + len); m->next = NULL; m->len = len; memcpy(m->bytes, b, len);
  if (e->tail) e->tail->next = m; else e->head = m;
  e->tail = m; e->qlen++;
  pthread_cond_broadcast(&PCV);
}

// ---- for dispatch.c: a port with queue limit 1 that gets a header-only message when work waits (dropped if one is pending)
uint32_t mp_allocate(int qlimit) {
  pthread_mutex_lock(&PL); init_once(); uint32_t n = fresh(K_PORT); get(n)->qlimit = qlimit; pthread_mutex_unlock(&PL); return n;
}
void mp_poke(uint32_t name) {
  pthread_mutex_lock(&PL);
  entry *e = get(name);
  if (e && e->kind == K_PORT && e->qlen < e->qlimit) {
    uint32_t h[6] = { 0x14, 24, 0, name, 0, 0 };   // bits MACH_MSG_TYPE_COPY_SEND... as libdispatch's wakeup; local = the port
    push(e, h, 24);
  }
  pthread_mutex_unlock(&PL);
}

// ---- the name space
static int m_allocate(uint32_t task, uint32_t right, uint32_t *out) {
  (void)task; pthread_mutex_lock(&PL); init_once();
  int r = KERN_SUCCESS;
  if (right == 1) *out = fresh(K_PORT); else if (right == 3) *out = fresh(K_SET); else if (right == 4) *out = fresh(K_DEAD); else r = KERN_INVALID_VALUE;
  pthread_mutex_unlock(&PL); return r;
}
// mach_port_options_t { uint32_t flags; uint32_t mpl_qlimit; ... }: MPO_CONTEXT_AS_GUARD 0x1, MPO_QLIMIT 0x2, MPO_INSERT_SEND_RIGHT 0x10, MPO_STRICT 0x20
static int m_construct(uint32_t task, const uint32_t *opts, uint64_t context, uint32_t *out) {
  (void)task; (void)context;
  uint32_t flags = opts ? opts[0] : 0;
  if (flags & ~0x33u) guest_fail("mach_port_construct flags 0x%x: options other than guard/qlimit/send right are not provided", flags);
  pthread_mutex_lock(&PL); init_once();
  uint32_t n = fresh(K_PORT); entry *e = get(n);
  if (flags & 2) e->qlimit = opts[1] ? (int)opts[1] : QLIMIT_DEFAULT;
  if (flags & 0x10) { e->sends = 1; e->mscount = 1; }
  *out = n;
  pthread_mutex_unlock(&PL); return KERN_SUCCESS;
}
static int m_destruct(uint32_t task, uint32_t name, int srdelta, uint64_t guard) {
  (void)task; (void)srdelta; (void)guard;
  pthread_mutex_lock(&PL); int r = get(name) ? (destroy(name), KERN_SUCCESS) : KERN_INVALID_NAME; pthread_mutex_unlock(&PL); return r;
}
static int m_destroy(uint32_t task, uint32_t name) { return m_destruct(task, name, 0, 0); }
static int m_insert_right(uint32_t task, uint32_t name, uint32_t poly, uint32_t type) {
  (void)task;
  if (name != poly) guest_fail("mach_port_insert_right under another name is not supported");
  pthread_mutex_lock(&PL); entry *e = get(name); int r = KERN_INVALID_NAME;
  if (e) { e->sends++; if (type == 20) e->mscount++; r = KERN_SUCCESS; }
  pthread_mutex_unlock(&PL); return r;
}
static int m_mod_refs(uint32_t task, uint32_t name, uint32_t right, int delta) {
  (void)task; pthread_mutex_lock(&PL); entry *e = get(name); int r = KERN_SUCCESS;
  if (!e) r = KERN_INVALID_NAME;
  else if (right == 1 || right == 3) { if (delta < 0) destroy(name); }
  else if (right == 0) { e->sends += delta; if (e->sends < 0) e->sends = 0; if (!e->receive && !e->sends && e->kind == K_PORT) destroy(name); }
  else if (right == 4) { if (e->kind == K_DEAD && delta < 0) destroy(name); }
  else r = KERN_INVALID_RIGHT;
  pthread_mutex_unlock(&PL); return r;
}
static int m_deallocate(uint32_t task, uint32_t name) {
  (void)task; pthread_mutex_lock(&PL); entry *e = get(name); int r = KERN_SUCCESS;
  if (!e) r = (name == 0x103 || name == 0) ? KERN_SUCCESS : KERN_INVALID_NAME;
  else if (e->kind == K_PORT && e->sends) e->sends--;
  else if (e->kind == K_DEAD || e->kind == K_ONCE) destroy(name);
  pthread_mutex_unlock(&PL); return r;
}
static int m_type(uint32_t task, uint32_t name, uint32_t *t) {
  (void)task; pthread_mutex_lock(&PL); entry *e = get(name); int r = KERN_INVALID_NAME;
  if (e) { *t = e->kind == K_SET ? 0x80000 : e->kind == K_DEAD ? 0x100000 : e->kind == K_ONCE ? 0x40000 : (e->receive ? 0x20000 : 0) | (e->sends ? 0x10000 : 0); r = KERN_SUCCESS; }
  pthread_mutex_unlock(&PL); return r;
}
static int m_insert_member(uint32_t task, uint32_t name, uint32_t set) {
  (void)task; pthread_mutex_lock(&PL); entry *e = get(name), *s = get(set); int r = KERN_SUCCESS;
  if (!e || !s) r = KERN_INVALID_NAME;
  else if (s->kind != K_SET || e->kind != K_PORT) r = KERN_INVALID_RIGHT;
  else {
    for (int i = 0; i < e->nsets; i++) if (e->sets[i] == set) r = 11;   // KERN_ALREADY_IN_SET
    if (!r) { if (e->nsets == MAXSETS) { pthread_mutex_unlock(&PL); guest_fail("mach_port_insert_member: a port in more than %d port sets", MAXSETS); } e->sets[e->nsets++] = set; }
  }
  pthread_mutex_unlock(&PL); return r;
}
static int m_extract_member(uint32_t task, uint32_t name, uint32_t set) {
  (void)task; pthread_mutex_lock(&PL); entry *e = get(name); int r = 12;   // KERN_NOT_IN_SET
  if (!e || !get(set)) r = KERN_INVALID_NAME;
  else for (int i = 0; i < e->nsets; i++) if (e->sets[i] == set) { e->sets[i] = e->sets[--e->nsets]; r = KERN_SUCCESS; break; }
  pthread_mutex_unlock(&PL); return r;
}
static int m_set_attributes(uint32_t task, uint32_t name, int flavor, const uint32_t *info, uint32_t cnt) {
  (void)task; (void)cnt; pthread_mutex_lock(&PL); entry *e = get(name); int r = e ? KERN_SUCCESS : KERN_INVALID_NAME;
  if (e && flavor == 1) e->qlimit = info[0] ? (int)info[0] : QLIMIT_DEFAULT;   // MACH_PORT_LIMITS_INFO
  pthread_mutex_unlock(&PL); return r;
}
static int m_get_attributes(uint32_t task, uint32_t name, int flavor, uint32_t *info, uint32_t *cnt) {
  (void)task; pthread_mutex_lock(&PL); entry *e = get(name); int r = KERN_SUCCESS;
  if (!e) r = KERN_INVALID_NAME;
  else if (!(e->kind == K_PORT && e->receive)) r = KERN_INVALID_RIGHT;
  else if (flavor == 1) { if (*cnt < 1) r = 5; else { info[0] = (uint32_t)e->qlimit; *cnt = 1; } }
  else if (flavor == 2 || flavor == 7) {   // MACH_PORT_RECEIVE_STATUS / MACH_PORT_INFO_EXT
    uint32_t w[17] = { e->nsets ? 1 : 0, e->seqno, e->mscount, (uint32_t)e->qlimit, (uint32_t)e->qlen, 0, e->sends ? 1 : 0, 0, 0, 0 };
    uint32_t n = flavor == 2 ? 10 : 17; if (*cnt < n) r = 5; else { memcpy(info, w, 4 * n); *cnt = n; }
  } else if (flavor == 3) { if (*cnt < 1) r = 5; else { info[0] = 0; *cnt = 1; } }
  else r = flavor == 9 ? 20 : KERN_INVALID_ARGUMENT;
  pthread_mutex_unlock(&PL); return r;
}
static int m_set_mscount(uint32_t task, uint32_t name, uint32_t c) { (void)task; pthread_mutex_lock(&PL); entry *e = get(name); if (e) e->mscount = c; pthread_mutex_unlock(&PL); return e ? KERN_SUCCESS : KERN_INVALID_NAME; }
static int m_guard(uint32_t task, uint32_t name, uint64_t g, int strict) { (void)task; (void)g; (void)strict; pthread_mutex_lock(&PL); entry *e = get(name); pthread_mutex_unlock(&PL); return e ? KERN_SUCCESS : KERN_INVALID_NAME; }
static int m_unguard(uint32_t task, uint32_t name, uint64_t g) { (void)task; (void)g; pthread_mutex_lock(&PL); entry *e = get(name); pthread_mutex_unlock(&PL); return e ? KERN_SUCCESS : KERN_INVALID_NAME; }
static int m_request_notification(void) { guest_fail("mach_port_request_notification: Mach notifications are not sent by this runtime"); }

// ---- mk_timer: a receive right that gets mk_timer_expire_msg { header, uint64_t unused[3] } (48 bytes) when its deadline passes
static uint64_t ns_of_ticks(uint64_t t) { return (uint64_t)((unsigned __int128)t * 125 / 3); }
extern uint64_t guest_mach_absolute_time(void);
static uint64_t mono_of_deadline(uint64_t ticks) {   // a mach_absolute_time deadline as a CLOCK_MONOTONIC one
  uint64_t now_t = guest_mach_absolute_time(), now = mono_ns();
  return ticks <= now_t ? now : now + ns_of_ticks(ticks - now_t);
}
static void due_timers_locked(void) {
  uint64_t now = mono_ns();
  for (int i = 0; i < nents; i++) {
    entry *e = &ents[i];
    if (e->kind == K_PORT && e->timer && e->timer_at && e->timer_at <= now) {
      e->timer_at = 0;
      uint8_t b[48] = { 0 }; uint32_t h[6] = { 0x12, 48, 0, BASE + 4 * (uint32_t)i, 0, 0 }; memcpy(b, h, 24);
      push(e, b, 48);
    }
  }
}
static uint64_t next_timer_locked(void) { uint64_t m = 0; for (int i = 0; i < nents; i++) if (ents[i].kind == K_PORT && ents[i].timer && ents[i].timer_at && (!m || ents[i].timer_at < m)) m = ents[i].timer_at; return m; }
static uint32_t m_timer_create(void) { pthread_mutex_lock(&PL); init_once(); uint32_t n = fresh(K_PORT); get(n)->timer = 1; pthread_mutex_unlock(&PL); return n; }
static int m_timer_destroy(uint32_t name) { pthread_mutex_lock(&PL); destroy(name); pthread_mutex_unlock(&PL); return KERN_SUCCESS; }
static int m_timer_arm(uint32_t name, uint64_t when) {
  pthread_mutex_lock(&PL); entry *e = get(name); int r = KERN_INVALID_ARGUMENT;
  if (e && e->timer) { e->timer_at = mono_of_deadline(when); if (!e->timer_at) e->timer_at = 1; pthread_cond_broadcast(&PCV); r = KERN_SUCCESS; }
  pthread_mutex_unlock(&PL); return r;
}
static int m_timer_arm_leeway(uint32_t name, uint64_t flags, uint64_t when, uint64_t leeway) { (void)flags; (void)leeway; return m_timer_arm(name, when); }
static int m_timer_cancel(uint32_t name, uint64_t *was) {
  pthread_mutex_lock(&PL); entry *e = get(name);
  if (was) { uint64_t at = e ? e->timer_at : 0; uint64_t now = mono_ns(), now_t = guest_mach_absolute_time(); *was = !at ? 0 : at <= now ? now_t : now_t + (uint64_t)((unsigned __int128)(at - now) * 3 / 125); }
  if (e) e->timer_at = 0;
  pthread_mutex_unlock(&PL); return KERN_SUCCESS;
}

// ---- mach_msg (simple messages only)
static entry *receivable(uint32_t name, uint32_t *from) {
  entry *e = get(name); if (!e) return NULL;
  if (e->kind == K_SET) {
    for (int i = 0; i < nents; i++) if (ents[i].kind == K_PORT && ents[i].head) for (int s = 0; s < ents[i].nsets; s++) if (ents[i].sets[s] == name) { *from = BASE + 4 * (uint32_t)i; return &ents[i]; }
    return NULL;
  }
  if (e->head) { *from = name; return e; }
  return NULL;
}
static uint32_t conv(uint32_t t) { return t == 19 || t == 20 ? 17 : t == 21 ? 18 : t; }
static int m_msg(uint32_t *m, int option, uint32_t send_size, uint32_t rcv_size, uint32_t rcv_name, uint32_t timeout, uint32_t notify) {
  (void)notify;
  pthread_mutex_lock(&PL); init_once();
  if (option & 1) {   // MACH_SEND_MSG
    uint32_t bits = m[0], size = m[1], remote = m[2];
    if (bits & 0x80000000u) { pthread_mutex_unlock(&PL); guest_fail("mach_msg: complex messages (port or out-of-line descriptors) are not supported"); }
    if (size > send_size || size < 24) { pthread_mutex_unlock(&PL); return MSG_SEND_INVALID_HEADER; }
    entry *e = get(remote); uint32_t once = 0;
    if (e && e->kind == K_ONCE) { once = remote; remote = (uint32_t)e->once_port; e = get(remote); }
    if (!e || e->kind != K_PORT) { pthread_mutex_unlock(&PL); return MSG_SEND_INVALID_DEST; }
    if (e->qlen >= e->qlimit) {
      if ((option & 0x10) && timeout == 0) { pthread_mutex_unlock(&PL); return MSG_SEND_TIMED_OUT; }
      pthread_mutex_unlock(&PL); guest_fail("mach_msg: a send that waits for room on a full queue (port 0x%x) is not implemented", remote);
    }
    uint8_t *b = malloc(size); memcpy(b, m, size);
    uint32_t *h = (uint32_t *)b;
    uint32_t local = m[3], local_type = conv((bits >> 8) & 0x1f);
    if (local_type == 18 && local) { entry *le = get(local); uint32_t target = le && le->kind == K_ONCE ? (uint32_t)le->once_port : local; local = fresh(K_ONCE); get(local)->once_port = (int)target; e = get(remote); }
    h[2] = local; h[3] = remote; h[0] = (bits & ~0xffffu) | local_type | (conv(bits & 0x1f) << 8);
    if (once) destroy(once);
    push(e, b, size); free(b);
  }
  int r = KERN_SUCCESS;
  if (option & 2) {   // MACH_RCV_MSG
    uint64_t deadline = (option & 0x100) ? mono_ns() + (uint64_t)timeout * 1000000ull : 0;
    uint32_t from = 0; entry *e;
    for (;;) {
      due_timers_locked();
      if ((e = receivable(rcv_name, &from))) break;
      if (!get(rcv_name)) { pthread_mutex_unlock(&PL); return MSG_RCV_INVALID_NAME; }
      if (deadline && mono_ns() >= deadline) { pthread_mutex_unlock(&PL); return MSG_RCV_TIMED_OUT; }
      if (guest_stopping()) { pthread_mutex_unlock(&PL); guest_check_stop(); pthread_mutex_lock(&PL); }
      uint64_t wake = deadline, nt = next_timer_locked();
      if (nt && (!wake || nt < wake)) wake = nt;
      if (!wake) pthread_cond_wait(&PCV, &PL);
      else { struct timespec ts = { (time_t)(wake / 1000000000ull), (long)(wake % 1000000000ull) }; pthread_cond_timedwait(&PCV, &PL, &ts); }
    }
    msg *q = e->head;
    if (q->len + TRAILER > rcv_size) {
      if (rcv_size >= 24) memcpy(m, q->bytes, 24);
      m[1] = q->len + TRAILER;
      if (!(option & 4)) { e->head = q->next; if (!e->head) e->tail = NULL; e->qlen--; free(q); }   // MACH_RCV_LARGE keeps it
      r = MSG_RCV_TOO_LARGE;
    } else {
      e->head = q->next; if (!e->head) e->tail = NULL; e->qlen--; e->seqno++;
      memcpy(m, q->bytes, q->len); m[1] = q->len;
      uint32_t tr[2] = { 0, TRAILER }; memcpy((uint8_t *)m + q->len, tr, 8);   // mach_msg_trailer_t { type 0, size 8 }
      free(q);
    }
  }
  pthread_mutex_unlock(&PL);
  return r;
}
static void m_msg_destroy(void *m) { (void)m; }   // simple messages own no rights or memory
static void *m_voucher_mach_msg_adopt(void *m) { (void)m; return NULL; }   // no vouchers in this process
static void m_voucher_mach_msg_revert(void *v) { (void)v; }

void mach_ports_reset(void) {
  pthread_mutex_lock(&PL);
  for (int i = 0; i < nents; i++) if (ents[i].kind != K_FREE) { drop_msgs(&ents[i]); ents[i].kind = K_FREE; }
  nents = 0;
  pthread_mutex_unlock(&PL);
}

#define S(n, f) { n, (void *)f }
const host_sym mach_table[] = {
  S("_mach_port_allocate", m_allocate), S("_mach_port_construct", m_construct), S("_mach_port_destruct", m_destruct), S("_mach_port_destroy", m_destroy),
  S("_mach_port_insert_right", m_insert_right), S("_mach_port_mod_refs", m_mod_refs), S("_mach_port_deallocate", m_deallocate), S("_mach_port_type", m_type),
  S("_mach_port_insert_member", m_insert_member), S("_mach_port_extract_member", m_extract_member),
  S("_mach_port_set_attributes", m_set_attributes), S("_mach_port_get_attributes", m_get_attributes), S("_mach_port_set_mscount", m_set_mscount),
  S("_mach_port_guard", m_guard), S("_mach_port_unguard", m_unguard), S("_mach_port_request_notification", m_request_notification),
  S("_mk_timer_create", m_timer_create), S("_mk_timer_destroy", m_timer_destroy), S("_mk_timer_arm", m_timer_arm), S("_mk_timer_arm_leeway", m_timer_arm_leeway),
  S("_mk_timer_cancel", m_timer_cancel),
  S("_mach_msg", m_msg), S("_mach_msg_overwrite", m_msg), S("_mach_msg_destroy", m_msg_destroy),
  S("_voucher_mach_msg_adopt", m_voucher_mach_msg_adopt), S("_voucher_mach_msg_revert", m_voucher_mach_msg_revert),
  { NULL, NULL }
};
