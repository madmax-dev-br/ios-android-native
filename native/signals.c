// Signals as an app sees them (Darwin numbers and layouts): dispositions (signal, sigaction), each thread's mask
// (sigprocmask, pthread_sigmask, the BSD sigblock family), the set operations, and sending a signal to the process
// itself (raise, kill(getpid()), pthread_kill on the calling thread), as the ios-browser-lab's libsystem/signals.js does:
// the handler runs on the sending thread, synchronously, with the action's mask (and the signal, unless SA_NODEFER)
// blocked while it runs; a blocked signal waits until the mask lets it through. The default action of a signal that
// terminates ends the run by name; the ignored-by-default ones (SIGCHLD, SIGURG, SIGCONT, SIGWINCH, SIGINFO) do nothing.
// A write to a pipe or socket with no reader raises SIGPIPE for the app (unless SO_NOSIGPIPE), the host process never
// takes it. abort() raises SIGABRT first, so an app's handler runs before the run stops.
// Not provided (fail by name): signals to another thread or process, sigaltstack, sigsuspend, pause, sigwait. Faults
// (SIGSEGV, SIGBUS, SIGILL, ...) still stop the run with the fault report (faults.c): an app's handler for them is kept,
// not run.
#include "runtime.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NSIG_D 32
#define D_SIGKILL 9
#define D_SIGSTOP 17
#define D_SIGABRT 6
#define D_SIGPIPE 13
#define SA_ONSTACK_D 0x1
#define SA_RESETHAND_D 0x4
#define SA_NODEFER_D 0x10
#define SA_SIGINFO_D 0x40
#define UNBLOCKABLE ((1u << (D_SIGKILL - 1)) | (1u << (D_SIGSTOP - 1)))

typedef struct { uintptr_t handler; uint32_t mask; int32_t flags; } dsigaction;   // struct sigaction (user side), 16 bytes
static dsigaction actions[NSIG_D + 1];
static uint32_t proc_pending;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t t_mask, t_pending;
static const char *const NAMES[NSIG_D + 1] = { "", "SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGEMT", "SIGFPE", "SIGKILL",
  "SIGBUS", "SIGSEGV", "SIGSYS", "SIGPIPE", "SIGALRM", "SIGTERM", "SIGURG", "SIGSTOP", "SIGTSTP", "SIGCONT", "SIGCHLD", "SIGTTIN", "SIGTTOU",
  "SIGIO", "SIGXCPU", "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGINFO", "SIGUSR1", "SIGUSR2" };

static int valid(int s) { return s >= 1 && s <= NSIG_D; }
static uint32_t bit(int s) { return 1u << (s - 1); }
static void deliver_pending(void);

static void run(int sig) {
  pthread_mutex_lock(&lock); dsigaction a = actions[sig]; if (a.flags & SA_RESETHAND_D && a.handler > 1) actions[sig].handler = 0; pthread_mutex_unlock(&lock);
  if (a.handler == 1) return;   // SIG_IGN
  if (a.handler == 0) {         // SIG_DFL
    if (sig == 16 || sig == 19 || sig == 20 || sig == 28 || sig == 29) return;
    if (sig == 17 || sig == 18 || sig == 21 || sig == 22) guest_fail("%s: stopping the process is not provided", NAMES[sig]);
    guest_fail("terminated by %s (signal %d, the default action)", NAMES[sig], sig);
  }
  uint32_t saved = t_mask;
  t_mask = (t_mask | a.mask | (a.flags & SA_NODEFER_D ? 0 : bit(sig))) & ~UNBLOCKABLE;
  if (a.flags & SA_SIGINFO_D) {
    uint8_t info[104] = { 0 }; int32_t v = sig; memcpy(info, &v, 4); v = (int32_t)getpid(); memcpy(info + 12, &v, 4);   // si_signo, si_pid
    ((void (*)(int, void *, void *))a.handler)(sig, info, NULL);
  } else ((void (*)(int))a.handler)(sig);
  t_mask = saved;
  deliver_pending();
}
static void send_self(int sig) {
  if (t_mask & bit(sig)) { t_pending |= bit(sig); return; }
  run(sig);
}
static void deliver_pending(void) {
  for (;;) {
    uint32_t free_ = ~t_mask, own = t_pending & free_; int sig = 0;
    if (own) { sig = __builtin_ctz(own) + 1; t_pending &= ~bit(sig); }
    else { pthread_mutex_lock(&lock); uint32_t p = proc_pending & free_; if (p) { sig = __builtin_ctz(p) + 1; proc_pending &= ~bit(sig); } pthread_mutex_unlock(&lock); }
    if (!sig) return;
    run(sig);
  }
}
void signals_pipe(void) { send_self(D_SIGPIPE); }
void signals_abort(void) {   // abort(): SIGABRT unblocked and raised; a handler that returns lets the run stop
  t_mask &= ~bit(D_SIGABRT);
  pthread_mutex_lock(&lock); uintptr_t h = actions[D_SIGABRT].handler; pthread_mutex_unlock(&lock);
  if (h > 1) run(D_SIGABRT);
}
void signals_reset(void) {
  memset(actions, 0, sizeof actions); proc_pending = 0; t_mask = 0; t_pending = 0;
  signal(SIGPIPE, SIG_IGN);   // the host never takes SIGPIPE: the app gets its own (signals_pipe)
}

// ---- dispositions
static uintptr_t s_signal(int sig, uintptr_t h) {
  if (!valid(sig) || sig == D_SIGKILL || sig == D_SIGSTOP) { guest_set_errno(22); return (uintptr_t)-1; }   // SIG_ERR
  pthread_mutex_lock(&lock); uintptr_t old = actions[sig].handler; actions[sig] = (dsigaction){ h, 0, 0x2 /* SA_RESTART */ }; pthread_mutex_unlock(&lock);
  return old;
}
static int s_sigaction(int sig, const dsigaction *act, dsigaction *old) {
  if (!valid(sig) || (act && (sig == D_SIGKILL || sig == D_SIGSTOP))) { guest_set_errno(22); return -1; }
  pthread_mutex_lock(&lock);
  dsigaction prev = actions[sig];
  if (act) { actions[sig] = *act; actions[sig].mask &= ~UNBLOCKABLE; }
  pthread_mutex_unlock(&lock);
  if (old) *old = prev;
  return 0;
}
static int s_sigignore(int sig) { return s_signal(sig, 1) == (uintptr_t)-1 ? -1 : 0; }
static int s_siginterrupt(int sig, int flag) {
  if (!valid(sig)) { guest_set_errno(22); return -1; }
  pthread_mutex_lock(&lock); if (flag) actions[sig].flags &= ~0x2; else actions[sig].flags |= 0x2; pthread_mutex_unlock(&lock); return 0;
}
// ---- masks
static int set_mask(int how, const uint32_t *set, uint32_t *old) {
  uint32_t cur = t_mask;
  if (set) {
    if (how != 1 && how != 2 && how != 3) return 22;   // SIG_BLOCK 1, SIG_UNBLOCK 2, SIG_SETMASK 3
    t_mask = (how == 1 ? cur | *set : how == 2 ? cur & ~*set : *set) & ~UNBLOCKABLE;
  }
  if (old) *old = cur;
  deliver_pending();
  return 0;
}
static int s_pthread_sigmask(int how, const uint32_t *set, uint32_t *old) { return set_mask(how, set, old); }
// setjmp's and longjmp's mask (tramp.S): the thread's mask into the jmp_buf, and back
int dsh_jmp_savemask(uint32_t *slot) { set_mask(1, NULL, slot); return 0; }
void dsh_jmp_restoremask(const uint32_t *slot) { set_mask(3, slot, NULL); }
static int s_sigprocmask(int how, const uint32_t *set, uint32_t *old) { int r = set_mask(how, set, old); if (r) { guest_set_errno(r); return -1; } return 0; }
static int bsd_mask(uint32_t m) { uint32_t old = t_mask; t_mask = m & ~UNBLOCKABLE; deliver_pending(); return (int)old; }
static int s_sigblock(uint32_t m) { return bsd_mask(t_mask | m); }
static int s_sigsetmask(uint32_t m) { return bsd_mask(m); }
static int s_sighold(int sig) { if (!valid(sig)) { guest_set_errno(22); return -1; } bsd_mask(t_mask | bit(sig)); return 0; }
static int s_sigrelse(int sig) { if (!valid(sig)) { guest_set_errno(22); return -1; } bsd_mask(t_mask & ~bit(sig)); return 0; }
static int s_sigpending(uint32_t *set) { pthread_mutex_lock(&lock); *set = t_pending | proc_pending; pthread_mutex_unlock(&lock); return 0; }
// ---- set operations (functions as well as <signal.h>'s macros)
static int s_sigemptyset(uint32_t *s) { *s = 0; return 0; }
static int s_sigfillset(uint32_t *s) { *s = 0xffffffffu; return 0; }
static int s_sigaddset(uint32_t *s, int sig) { if (!valid(sig)) { guest_set_errno(22); return -1; } *s |= bit(sig); return 0; }
static int s_sigdelset(uint32_t *s, int sig) { if (!valid(sig)) { guest_set_errno(22); return -1; } *s &= ~bit(sig); return 0; }
static int s_sigismember(const uint32_t *s, int sig) { if (!valid(sig)) { guest_set_errno(22); return -1; } return (*s & bit(sig)) != 0; }
// ---- sending
static int s_raise(int sig) { if (!valid(sig)) { guest_set_errno(22); return -1; } send_self(sig); return 0; }
static int s_kill(int pid, int sig) {
  if (sig && !valid(sig)) { guest_set_errno(22); return -1; }
  if (pid != 0 && pid != (int)getpid()) guest_fail("kill(%d, %d): signals to another process are not provided", pid, sig);
  if (!sig) return 0;
  if (t_mask & bit(sig)) { pthread_mutex_lock(&lock); proc_pending |= bit(sig); pthread_mutex_unlock(&lock); return 0; }
  run(sig); return 0;
}
static int s_pthread_kill(pthread_t t, int sig) {
  if (sig && !valid(sig)) return 22;
  if (!pthread_equal(t, pthread_self())) guest_fail("pthread_kill(%s): signals to another thread are not provided", sig ? NAMES[sig] : "0");
  if (sig) send_self(sig);
  return 0;
}
static const char *s_strsignal(int sig) {
  static __thread char buf[32];
  static const char *const T[NSIG_D + 1] = { "Unknown signal: 0", "Hangup: 1", "Interrupt: 2", "Quit: 3", "Illegal instruction: 4", "Trace/BPT trap: 5", "Abort trap: 6",
    "EMT trap: 7", "Floating point exception: 8", "Killed: 9", "Bus error: 10", "Segmentation fault: 11", "Bad system call: 12", "Broken pipe: 13",
    "Alarm clock: 14", "Terminated: 15", "Urgent I/O condition: 16", "Suspended (signal): 17", "Suspended: 18", "Continued: 19", "Child exited: 20",
    "Stopped (tty input): 21", "Stopped (tty output): 22", "I/O possible: 23", "Cputime limit exceeded: 24", "Filesize limit exceeded: 25",
    "Virtual timer expired: 26", "Profiling timer expired: 27", "Window size changes: 28", "Information request: 29", "User defined signal 1: 30",
    "User defined signal 2: 31" };
  if (sig >= 0 && sig <= NSIG_D) return T[sig];
  snprintf(buf, sizeof buf, "Unknown signal: %d", sig); return buf;
}

#define S(n, f) { n, (void *)f }
const host_sym signal_table[] = {
  S("_signal", s_signal), S("_bsd_signal", s_signal), S("_sigaction", s_sigaction), S("_sigignore", s_sigignore), S("_siginterrupt", s_siginterrupt),
  S("_pthread_sigmask", s_pthread_sigmask), S("_sigprocmask", s_sigprocmask), S("_sigblock", s_sigblock), S("_sigsetmask", s_sigsetmask),
  S("_sighold", s_sighold), S("_sigrelse", s_sigrelse), S("_sigpending", s_sigpending),
  S("_sigemptyset", s_sigemptyset), S("_sigfillset", s_sigfillset), S("_sigaddset", s_sigaddset), S("_sigdelset", s_sigdelset), S("_sigismember", s_sigismember),
  S("_raise", s_raise), S("_kill", s_kill), S("_pthread_kill", s_pthread_kill), S("_strsignal", s_strsignal),
  { NULL, NULL }
};
