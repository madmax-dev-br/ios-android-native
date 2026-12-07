// libSystem for iOS guests, implemented over Android's bionic. Three kinds of entries:
//  * direct: same C semantics, same AAPCS register ABI, same data layout -> bionic's own function;
//  * shim:   Darwin and Linux differ (variadics, flag values, struct layouts, clock ids, FILE*) -> translated here;
//  * data:   Darwin data symbols (___stdoutp, ___stack_chk_guard, __DefaultRuneLocale) -> objects owned here.
// Anything not in the table is unresolved and fails by name at its first use (see loader.c).
#define _GNU_SOURCE
#include "runtime.h"
#include <linux/futex.h>
#include <sys/syscall.h>
#include <wchar.h>
#include <limits.h>
#include "version_sets.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/xattr.h>
#include <linux/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

// ======================= console =======================
static pthread_mutex_t con_lock = PTHREAD_MUTEX_INITIALIZER;
static char *con_buf; static size_t con_len, con_cap;
int console_echo_stdout;

static void console_write_fd(int fd, const char *s, size_t n);
void console_write(const char *s, size_t n) { console_write_fd(1, s, n); }
// the guest's stdout and stderr both go to the app's console; the command-line runner keeps them apart (host stdout / stderr)
static void console_write_fd(int fd, const char *s, size_t n) {
  pthread_mutex_lock(&con_lock);
  if (con_len + n + 1 > con_cap) {
    size_t nc = con_cap ? con_cap : 4096; while (nc < con_len + n + 1) nc *= 2;
    con_buf = realloc(con_buf, nc); con_cap = nc;
  }
  memcpy(con_buf + con_len, s, n); con_len += n; con_buf[con_len] = 0;
  pthread_mutex_unlock(&con_lock);
  if (console_echo_stdout) { FILE *f = fd == 2 ? stderr : stdout; fwrite(s, 1, n, f); fflush(f); }
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, "iosguest", "%.*s", (int)n, s);
#endif
}
void console_printf(const char *fmt, ...) {
  char *s; va_list ap; va_start(ap, fmt); int n = vasprintf(&s, fmt, ap); va_end(ap);
  if (n > 0) { console_write(s, n); free(s); }
}
size_t console_take(char *out, size_t cap) {
  pthread_mutex_lock(&con_lock);
  size_t n = con_len < cap - 1 ? con_len : cap - 1;
  memcpy(out, con_buf, n); out[n] = 0;
  memmove(con_buf, con_buf + n, con_len - n); con_len -= n;
  pthread_mutex_unlock(&con_lock);
  return n;
}
void console_reset(void) { pthread_mutex_lock(&con_lock); con_len = 0; pthread_mutex_unlock(&con_lock); }

// ======================= guest exit / failure =======================
__thread guest_run *g_current_run;
static void (*atexit_fns[64])(void *); static void *atexit_args[64]; static int natexit;
static pthread_mutex_t atexit_lock = PTHREAD_MUTEX_INITIALIZER;

static int dsh_cxa_atexit(void (*fn)(void *), void *arg, void *dso) {
  (void)dso; pthread_mutex_lock(&atexit_lock);
  int ok = natexit < 64; if (ok) { atexit_fns[natexit] = fn; atexit_args[natexit++] = arg; }
  pthread_mutex_unlock(&atexit_lock); return ok ? 0 : -1;
}
static int dsh_atexit(void (*fn)(void)) { return dsh_cxa_atexit((void (*)(void *))fn, NULL, NULL); }
void guest_run_atexit(void) {
  for (;;) {
    pthread_mutex_lock(&atexit_lock);
    if (!natexit) { pthread_mutex_unlock(&atexit_lock); break; }
    natexit--; void (*fn)(void *) = atexit_fns[natexit]; void *arg = atexit_args[natexit];
    pthread_mutex_unlock(&atexit_lock);
    fn(arg);
  }
}
static void flush_guest_files(void);
_Noreturn void guest_exit(int code) {
  guest_run *r = g_current_run;
  guest_run_atexit();
  flush_guest_files();
  if (!r) { console_printf("[runtime] exit(%d) outside a guest thread\n", code); pthread_exit(NULL); }
  r->exit_code = code; r->exited = 1;
  siglongjmp(r->exit_jmp, 1);
}
_Noreturn void guest_fail(const char *fmt, ...) {
  guest_run *r = g_current_run;
  char buf[512]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  console_printf("\n[runtime] %s\n", buf);
  if (!r) pthread_exit(NULL);
  snprintf(r->reason, sizeof r->reason, "%s", buf);
  r->exit_code = 134; r->exited = 2;
  siglongjmp(r->exit_jmp, 2);
}
static void dsh_exit(int c) { guest_exit(c); }
static void dsh__exit(int c) {
  guest_run *r = g_current_run; flush_guest_files();
  if (!r) pthread_exit(NULL);
  r->exit_code = c; r->exited = 1; siglongjmp(r->exit_jmp, 1);
}
static void dsh_abort(void) { signals_abort(); guest_fail("abort() called by the app"); }   // SIGABRT's handler runs first (signals.c)
static void dsh_abort_with_reason(uint32_t ns, uint64_t code, const char *reason, uint64_t flags) {
  (void)flags; guest_fail("abort_with_reason(namespace %u, code 0x%llx): %s", ns, (unsigned long long)code, reason ? reason : "");
}
static void dsh_abort_with_payload(uint32_t ns, uint64_t code, void *pl, uint32_t pls, const char *reason, uint64_t flags) {
  (void)pl; (void)pls; dsh_abort_with_reason(ns, code, reason, flags);
}
static int dsh_os_fault_with_payload(uint32_t ns, uint64_t code, void *pl, uint32_t pls, const char *reason, uint64_t flags) {
  (void)pl; (void)pls; (void)flags;   // a fault report, not a crash: the process goes on
  console_printf("[runtime] os_fault (namespace %u, code 0x%llx): %s\n", ns, (unsigned long long)code, reason ? reason : "");
  return 0;
}
static int dsh_os_variant_false(const char *subsystem) { (void)subsystem; return 0; }   // a release (customer) device
static int dsh_issetugid(void) { return 0; }
static const char *dsh_mach_error_string(int kr) { return kr == 0 ? "(os/kern) successful" : "(os/kern) failure"; }
static uint32_t g_mach_task_self = 0x103;
static int dsh_vm_allocate(uint32_t task, uint64_t *addr, uint64_t size, int flags) {
  (void)task;
  if (!(flags & 1)) return 4;   // fixed placement (no VM_FLAGS_ANYWHERE): KERN_INVALID_ARGUMENT here
  void *p = guest_map_image(0, (size + 0x3fff) & ~(uint64_t)0x3fff);
  if (!p) return 3;   // KERN_NO_SPACE
  *addr = (uint64_t)(uintptr_t)p; return 0;
}
static int dsh_vm_deallocate(uint32_t task, uint64_t addr, uint64_t size) { (void)task; return munmap((void *)(uintptr_t)addr, size) ? 4 : 0; }
// frame-pointer walk of the calling thread (Darwin code always keeps frame records)
static int dsh_backtrace(void **out, int max) {
  uintptr_t *fp = __builtin_frame_address(0); int n = 0;
  while (fp && n < max) {
    uintptr_t next = fp[0], lr = fp[1];
    if (!lr) break;
    out[n++] = (void *)lr;
    if (next <= (uintptr_t)fp || (next & 7) || next - (uintptr_t)fp > (1u << 24)) break;
    fp = (uintptr_t *)next;
  }
  return n;
}
static void bt_line(char *b, size_t cap, int i, void *a) {
  macho_image *img = macho_image_at(a);
  if (img) snprintf(b, cap, "%-3d %-35s 0x%016lx %s + %lu", i, img->short_name, (unsigned long)(uintptr_t)a, img->short_name, (unsigned long)((uint8_t *)a - img->header));
  else snprintf(b, cap, "%-3d %-35s 0x%016lx", i, "???", (unsigned long)(uintptr_t)a);
}
static char **dsh_backtrace_symbols(void *const *a, int n) {
  char line[256]; size_t total = sizeof(char *) * (size_t)n;
  for (int i = 0; i < n; i++) { bt_line(line, sizeof line, i, a[i]); total += strlen(line) + 1; }
  char **r = gh_malloc(total); char *s = (char *)(r + n);
  for (int i = 0; i < n; i++) { bt_line(line, sizeof line, i, a[i]); size_t l = strlen(line) + 1; memcpy(s, line, l); r[i] = s; s += l; }
  return r;
}
static void dsh_backtrace_symbols_fd(void *const *a, int n, int fd) {
  char line[256];
  for (int i = 0; i < n; i++) { bt_line(line, sizeof line, i, a[i]); strcat(line, "\n"); if (fd == 1 || fd == 2) console_write(line, strlen(line)); else write(fd, line, strlen(line)); }
}
static void dsh_stack_chk_fail(void) { guest_fail("stack buffer overflow detected (___stack_chk_fail)"); }
static void dsh_assert_rtn(const char *fn, const char *file, int line, const char *expr) {
  guest_fail("assertion failed: %s, function %s, file %s, line %d", expr, fn ? fn : "?", file, line);
}
static void dsh_dyld_stub_binder(void) { guest_fail("dyld_stub_binder called (lazy binding is resolved at load; should not happen)"); }

// ======================= sandbox paths =======================
static char g_root[512];   // host directory that stands for the guest's "/"
static char g_exe_vpath[512];
// A guest path as the host path that holds it: the system's read-only trees (/System, /usr) are the sysroot's, as a device
// shows its system volume to an app (CFBundle finds the frameworks' bundles there); everything else is the app's container.
static int system_tree(const char *p) {
  return (!strncmp(p, "/System", 7) && (p[7] == '/' || !p[7])) || (!strncmp(p, "/usr", 4) && (p[4] == '/' || !p[4]));
}
static const char *vpath(const char *p, char *buf, size_t n) {
  if (!p) return p;
  if (p[0] == '/' && g_sysroot[0] && system_tree(p)) { snprintf(buf, n, "%s%s", g_sysroot, p); return buf; }
  if (p[0] == '/' && g_root[0]) { snprintf(buf, n, "%s%s", g_root, p); return buf; }
  return p;
}
static const char *guest_of_host(const char *h) {   // the inverse, for the paths the host answers (realpath, getcwd)
  size_t sl = strlen(g_sysroot), rl = strlen(g_root);
  if (sl && !strncmp(h, g_sysroot, sl) && h[sl] == '/' && system_tree(h + sl)) return h + sl;
  if (rl && !strncmp(h, g_root, rl) && (h[rl] == '/' || !h[rl])) return h[rl] ? h + rl : "/";
  return h;
}

// ======================= FILE* =======================
// Guest stdin/stdout/stderr are three objects owned here; every other FILE* the guest holds is a bionic FILE*.
static char fake_files[3][16];
static void *g_stdinp = fake_files[0], *g_stdoutp = fake_files[1], *g_stderrp = fake_files[2];
static int fake_index(void *f) { for (int i = 0; i < 3; i++) if (f == fake_files[i]) return i; return -1; }
static void flush_guest_files(void) { fflush(NULL); }

static int out_bytes(void *f, const char *s, size_t n) {
  int k = fake_index(f);
  if (k == 1 || k == 2) { console_write_fd(k, s, n); return (int)n; }
  if (k == 0) return -1;
  return (int)fwrite(s, 1, n, (FILE *)f);
}

// ======================= Darwin variadics -> bionic va_list =======================
// AAPCS64 va_list with both register-save offsets at 0 reads every argument from __stack, in 8-byte slots, which is
// exactly how Darwin laid them out. Darwin's va_list is itself just that pointer, so the v* functions use it too.
typedef struct { void *stack, *gr_top, *vr_top; int gr_offs, vr_offs; } aapcs_va;
#define MAKE_VA(ap, ptr) va_list ap; { aapcs_va _t = { (void *)(ptr), 0, 0, 0, 0 }; memcpy(&ap, &_t, sizeof _t); }

// Darwin's long double is a double: drop 'L' so bionic reads 8 bytes; 'q' is 'll'; %n is refused.
static const char *darwin_fmt(const char *fmt, char *buf, size_t cap) {
  if (!strchr(fmt, 'L') && !strchr(fmt, 'q') && !strstr(fmt, "%n") && !strchr(fmt, '%')) return fmt;
  size_t o = 0; const char *p = fmt; int changed = 0;
  char *out = buf;
  while (*p) {
    if (o + 4 >= cap) return fmt;
    if (*p != '%') { out[o++] = *p++; continue; }
    out[o++] = *p++;
    if (*p == '%') { out[o++] = *p++; continue; }
    while (*p && strchr("-+ #0'123456789.*$", *p)) out[o++] = *p++;
    while (*p && strchr("hlLqjzt", *p)) {
      if (*p == 'L') { p++; changed = 1; continue; }
      if (*p == 'q') { out[o++] = 'l'; out[o++] = 'l'; p++; changed = 1; continue; }
      out[o++] = *p++;
    }
    if (*p == 'n') guest_fail("printf %%n conversion refused (not supported by the host libc)");
    if (*p) out[o++] = *p++;
  }
  out[o] = 0;
  return changed ? buf : fmt;
}

static int vformat_alloc(char **out, const char *fmt, const uint64_t *va) {
  char fb[1024]; fmt = darwin_fmt(fmt, fb, sizeof fb);
  MAKE_VA(ap, va);
  return vasprintf(out, fmt, ap);
}
// asprintf/vasprintf: the string goes to the guest, which frees it with its own free(): guest heap
static int vformat_alloc_guest(char **out, const char *fmt, const uint64_t *va) {
  char *h; int n = vformat_alloc(&h, fmt, va);
  if (n < 0) { *out = NULL; return n; }
  *out = gh_adopt(h, (size_t)n); return n;
}
int dsh_printf(const char *fmt, const uint64_t *va) {
  char *s; int n = vformat_alloc(&s, fmt, va); if (n >= 0) { console_write(s, n); free(s); } return n;
}
int dsh_fprintf(void *f, const char *fmt, const uint64_t *va) {
  char *s; int n = vformat_alloc(&s, fmt, va); if (n >= 0) { out_bytes(f, s, n); free(s); } return n;
}
int dsh_dprintf(int fd, const char *fmt, const uint64_t *va) {
  char *s; int n = vformat_alloc(&s, fmt, va);
  if (n >= 0) { if (fd == 1 || fd == 2) console_write(s, n); else n = (int)write(fd, s, n); free(s); }
  return n;
}
int dsh_sprintf(char *buf, const char *fmt, const uint64_t *va) {
  char fb[1024]; fmt = darwin_fmt(fmt, fb, sizeof fb); MAKE_VA(ap, va); return vsprintf(buf, fmt, ap);
}
int dsh_snprintf(char *buf, size_t n, const char *fmt, const uint64_t *va) {
  char fb[1024]; fmt = darwin_fmt(fmt, fb, sizeof fb); MAKE_VA(ap, va); return vsnprintf(buf, n, fmt, ap);
}
int dsh_asprintf(char **ret, const char *fmt, const uint64_t *va) { return vformat_alloc_guest(ret, fmt, va); }
int dsh_sprintf_chk(char *buf, int flag, size_t sz, const char *fmt, const uint64_t *va) {
  (void)flag; char *s; int n = vformat_alloc(&s, fmt, va);
  if (n < 0) return n;
  if ((size_t)n >= sz) { free(s); guest_fail("__sprintf_chk: buffer overflow (%d bytes into %zu)", n, sz); }
  memcpy(buf, s, n + 1); free(s); return n;
}
int dsh_snprintf_chk(char *buf, size_t maxlen, int flag, size_t sz, const char *fmt, const uint64_t *va) {
  (void)flag; if (maxlen > sz) guest_fail("__snprintf_chk: maxlen %zu larger than the object (%zu)", maxlen, sz);
  return dsh_snprintf(buf, maxlen, fmt, va);
}
// v* family: Darwin va_list is the slot pointer, passed in a register -> plain C entries
static int dsh_vprintf(const char *fmt, const uint64_t *va) { return dsh_printf(fmt, va); }
static int dsh_vfprintf(void *f, const char *fmt, const uint64_t *va) { return dsh_fprintf(f, fmt, va); }
static int dsh_vsprintf(char *b, const char *fmt, const uint64_t *va) { return dsh_sprintf(b, fmt, va); }
static int dsh_vsnprintf(char *b, size_t n, const char *fmt, const uint64_t *va) { return dsh_snprintf(b, n, fmt, va); }
static int dsh_vasprintf(char **r, const char *fmt, const uint64_t *va) { return vformat_alloc_guest(r, fmt, va); }
static int dsh_vsnprintf_chk(char *b, size_t m, int fl, size_t sz, const char *fmt, const uint64_t *va) { return dsh_snprintf_chk(b, m, fl, sz, fmt, va); }
// scanf family: every variadic argument is a pointer
int dsh_sscanf(const char *s, const char *fmt, const uint64_t *va) { MAKE_VA(ap, va); return vsscanf(s, fmt, ap); }
int dsh_scanf(const char *fmt, const uint64_t *va) { (void)fmt; (void)va; return EOF; }   // no stdin attached
int dsh_fscanf(void *f, const char *fmt, const uint64_t *va) {
  if (fake_index(f) >= 0) return EOF; MAKE_VA(ap, va); return vfscanf((FILE *)f, fmt, ap);
}
int dsh_syslog(int pri, const char *fmt, const uint64_t *va) {
  char *s; int n = vformat_alloc(&s, fmt, va);
  if (n >= 0) { console_printf("[syslog %d] %s\n", pri, s); free(s); } return 0;
}
// stdio without format
static int dsh_puts(const char *s) { console_write(s, strlen(s)); console_write("\n", 1); return 1; }
static int dsh_putchar(int c) { char ch = (char)c; console_write(&ch, 1); return (unsigned char)c; }
static int dsh_fputs(const char *s, void *f) { return out_bytes(f, s, strlen(s)) < 0 ? EOF : 1; }
static int dsh_fputc(int c, void *f) { char ch = (char)c; return out_bytes(f, &ch, 1) < 0 ? EOF : (unsigned char)c; }
static size_t dsh_fwrite(const void *p, size_t sz, size_t n, void *f) {
  int k = fake_index(f); if (k >= 0) { out_bytes(f, p, sz * n); return n; } return fwrite(p, sz, n, (FILE *)f);
}
static int dsh_fflush(void *f) { if (!f || fake_index(f) >= 0) return 0; return fflush((FILE *)f); }
static void *dsh_fopen(const char *path, const char *mode) { char b[1024]; return fopen(vpath(path, b, sizeof b), mode); }
static int dsh_fclose(void *f) { return fake_index(f) >= 0 ? 0 : fclose((FILE *)f); }
static size_t dsh_fread(void *p, size_t sz, size_t n, void *f) { return fake_index(f) >= 0 ? 0 : fread(p, sz, n, (FILE *)f); }
static char *dsh_fgets(char *s, int n, void *f) { return fake_index(f) >= 0 ? NULL : fgets(s, n, (FILE *)f); }
static int dsh_fgetc(void *f) { return fake_index(f) >= 0 ? EOF : fgetc((FILE *)f); }
static int dsh_getchar(void) { return EOF; }
static int dsh_fseek(void *f, long o, int w) { return fake_index(f) >= 0 ? -1 : fseek((FILE *)f, o, w); }
static long dsh_ftell(void *f) { return fake_index(f) >= 0 ? -1 : ftell((FILE *)f); }
static void dsh_rewind(void *f) { if (fake_index(f) < 0) rewind((FILE *)f); }
static int dsh_feof(void *f) { return fake_index(f) >= 0 ? 0 : feof((FILE *)f); }
static int dsh_ferror(void *f) { return fake_index(f) >= 0 ? 0 : ferror((FILE *)f); }
static int dsh_fileno(void *f) { int k = fake_index(f); return k >= 0 ? k : fileno((FILE *)f); }
static char *dsh_strerror(int e);
static int *dsh_error(void);
static void dsh_perror(const char *s) { console_printf("%s%s%s\n", s ? s : "", s && *s ? ": " : "", dsh_strerror(*dsh_error())); }
static int dsh_setvbuf(void *f, char *b, int m, size_t s) { (void)b; (void)m; (void)s; (void)f; return 0; }
static int dsh_remove(const char *p) { char b[1024]; return remove(vpath(p, b, sizeof b)); }
static int dsh_rename(const char *a, const char *c) { char b1[1024], b2[1024]; return rename(vpath(a, b1, sizeof b1), vpath(c, b2, sizeof b2)); }

// ======================= files: flag translation =======================
#define D_O_NONBLOCK 0x4
#define D_O_APPEND 0x8
#define D_O_CREAT 0x200
#define D_O_TRUNC 0x400
#define D_O_EXCL 0x800
#define D_O_NOFOLLOW 0x100
#define D_O_DIRECTORY 0x100000
#define D_O_CLOEXEC 0x1000000
static int oflags(int d) {
  int f = d & 3;
  if (d & D_O_NONBLOCK) f |= O_NONBLOCK; if (d & D_O_APPEND) f |= O_APPEND; if (d & D_O_CREAT) f |= O_CREAT;
  if (d & D_O_TRUNC) f |= O_TRUNC; if (d & D_O_EXCL) f |= O_EXCL; if (d & D_O_NOFOLLOW) f |= O_NOFOLLOW;
  if (d & D_O_DIRECTORY) f |= O_DIRECTORY; if (d & D_O_CLOEXEC) f |= O_CLOEXEC;
  return f;
}
int dsh_open(const char *path, int flags, const uint64_t *va) {
  char b[1024]; int mode = (flags & D_O_CREAT) ? (int)va[0] : 0;
  return open(vpath(path, b, sizeof b), oflags(flags), mode);
}
int dsh_openat(int dfd, const char *path, int flags, const uint64_t *va) {
  char b[1024]; int mode = (flags & D_O_CREAT) ? (int)va[0] : 0;
  if (dfd == -2) dfd = AT_FDCWD;   // Darwin AT_FDCWD is -2
  return openat(dfd, vpath(path, b, sizeof b), oflags(flags), mode);
}
int dsh_fcntl(int fd, int cmd, const uint64_t *va) {
  switch (cmd) {   // Darwin F_DUPFD 0, F_GETFD 1, F_SETFD 2, F_GETFL 3, F_SETFL 4: same numbers on Linux
    case 0: case 1: case 2: return fcntl(fd, cmd, (long)va[0]);
    case 3: {   // F_GETFL: the access mode and the status flags in Darwin's numbering
      int f = fcntl(fd, F_GETFL); if (f < 0) return f;
      int d = f & 3; if (f & O_NONBLOCK) d |= D_O_NONBLOCK; if (f & O_APPEND) d |= D_O_APPEND;
      return d;
    }
    case 4: return fcntl(fd, F_SETFL, oflags((int)va[0]));
    case 67: return fcntl(fd, F_DUPFD_CLOEXEC, (long)va[0]);
    default: errno = EINVAL; return -1;
  }
}
static ssize_t dsh_write(int fd, const void *p, size_t n) {
  if (fd == 1 || fd == 2) { console_write_fd(fd, p, n); return (ssize_t)n; }
  if (sock_nosigpipe(fd)) return send(fd, p, n, MSG_NOSIGNAL);   // SO_NOSIGPIPE: EPIPE, no signal
  ssize_t r = write(fd, p, n);
  if (r < 0 && errno == EPIPE) { int e = errno; signals_pipe(); errno = e; }   // no reader: the app's SIGPIPE (signals.c)
  return r;
}
ssize_t guest_write(int fd, const void *p, size_t n) { return dsh_write(fd, p, n); }
static int dsh_access(const char *p, int m) { char b[1024]; return access(vpath(p, b, sizeof b), m); }
static int dsh_unlink(const char *p) { char b[1024]; return unlink(vpath(p, b, sizeof b)); }
static int dsh_mkdir(const char *p, mode_t m) { char b[1024]; return mkdir(vpath(p, b, sizeof b), m); }
static int dsh_rmdir(const char *p) { char b[1024]; return rmdir(vpath(p, b, sizeof b)); }
static int dsh_chdir(const char *p) { char b[1024]; return chdir(vpath(p, b, sizeof b)); }
static int dsh_isatty(int fd) { return fd <= 2 ? 0 : isatty(fd); }

// struct stat (Darwin arm64, 64-bit inodes): 144 bytes
struct darwin_stat {
  int32_t st_dev; uint16_t st_mode, st_nlink; uint64_t st_ino; uint32_t st_uid, st_gid; int32_t st_rdev, pad;
  struct timespec st_atim, st_mtim, st_ctim, st_birthtim;
  int64_t st_size, st_blocks; int32_t st_blksize; uint32_t st_flags, st_gen; int32_t st_lspare; int64_t st_qspare[2];
};
_Static_assert(sizeof(struct darwin_stat) == 144, "darwin stat layout");
static void to_dstat(const struct stat *s, struct darwin_stat *d) {
  memset(d, 0, sizeof *d);
  d->st_dev = (int32_t)s->st_dev; d->st_mode = (uint16_t)s->st_mode; d->st_nlink = (uint16_t)s->st_nlink; d->st_ino = s->st_ino;
  d->st_uid = 501; d->st_gid = 501; d->st_rdev = (int32_t)s->st_rdev;
  d->st_atim = s->st_atim; d->st_mtim = s->st_mtim; d->st_ctim = s->st_ctim; d->st_birthtim = s->st_ctim;
  d->st_size = s->st_size; d->st_blocks = s->st_blocks; d->st_blksize = (int32_t)s->st_blksize;
}
// Creation time (st_birthtime, ATTR_CMN_CRTIME): the one the app set (setattrlist), kept in a private xattr that listxattr
// hides; else the file system's own (statx btime); else ctime. As on APFS, an mtime set earlier than it moves it back.
#define BIRTH_XATTR "user.iosnative.crtime"
static void birth_of(int dfd, const char *hp, int fd, int nofollow, const struct stat *s, struct timespec *out) {
  struct timespec t; int have = 0;
  if (!S_ISLNK(s->st_mode)) {
    ssize_t r = fd >= 0 ? fgetxattr(fd, BIRTH_XATTR, &t, sizeof t) : dfd == AT_FDCWD ? getxattr(hp, BIRTH_XATTR, &t, sizeof t) : -1;
    if (r == (ssize_t)sizeof t) have = 1;
  }
  if (!have) {
    struct statx x;
    int r = fd >= 0 ? (int)syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_BTIME, &x)
                    : (int)syscall(SYS_statx, dfd, hp, nofollow ? AT_SYMLINK_NOFOLLOW : 0, STATX_BTIME, &x);
    if (!r && (x.stx_mask & STATX_BTIME)) { t.tv_sec = x.stx_btime.tv_sec; t.tv_nsec = x.stx_btime.tv_nsec; have = 1; }
  }
  if (!have) t = s->st_ctim;
  if (s->st_mtim.tv_sec < t.tv_sec || (s->st_mtim.tv_sec == t.tv_sec && s->st_mtim.tv_nsec < t.tv_nsec)) t = s->st_mtim;
  *out = t;
}
static int dsh_stat(const char *p, struct darwin_stat *d) { char b[1024]; struct stat s; const char *h = vpath(p, b, sizeof b); int r = stat(h, &s); if (!r) { to_dstat(&s, d); birth_of(AT_FDCWD, h, -1, 0, &s, &d->st_birthtim); } return r; }
static int dsh_lstat(const char *p, struct darwin_stat *d) { char b[1024]; struct stat s; const char *h = vpath(p, b, sizeof b); int r = lstat(h, &s); if (!r) { to_dstat(&s, d); birth_of(AT_FDCWD, h, -1, 1, &s, &d->st_birthtim); } return r; }
static int dsh_fstat(int fd, struct darwin_stat *d) {
  struct stat s; int r;
  if (fd <= 2) { memset(&s, 0, sizeof s); s.st_mode = S_IFCHR | 0620; r = 0; } else r = fstat(fd, &s);
  if (!r) { to_dstat(&s, d); if (fd > 2) birth_of(AT_FDCWD, NULL, fd, 0, &s, &d->st_birthtim); } return r;
}
// struct dirent (Darwin, 64-bit inodes)
struct darwin_dirent { uint64_t d_ino, d_seekoff; uint16_t d_reclen, d_namlen; uint8_t d_type; char d_name[1024]; };
typedef struct { DIR *d; struct darwin_dirent ent; } guest_dir;
const char *guest_vpath(const char *p, char *buf, size_t n) { return vpath(p, buf, n); }
char *guest_getenv(const char *n);
static void *dsh_opendir(const char *p) {
  char b[1024]; DIR *d = opendir(vpath(p, b, sizeof b)); if (!d) return NULL;
  guest_dir *g = calloc(1, sizeof *g); g->d = d; return g;
}
static struct darwin_dirent *dsh_readdir(guest_dir *g) {
  struct dirent *e = readdir(g->d); if (!e) return NULL;
  g->ent.d_ino = e->d_ino; g->ent.d_seekoff = (uint64_t)e->d_off; g->ent.d_type = e->d_type;
  g->ent.d_namlen = (uint16_t)strnlen(e->d_name, 1023);
  memcpy(g->ent.d_name, e->d_name, g->ent.d_namlen); g->ent.d_name[g->ent.d_namlen] = 0;
  g->ent.d_reclen = (uint16_t)((offsetof(struct darwin_dirent, d_name) + g->ent.d_namlen + 8) & ~7);
  return &g->ent;
}
static int dsh_closedir(guest_dir *g) { int r = closedir(g->d); free(g); return r; }

// ======================= time =======================
static int clock_from_darwin(int c) {
  switch (c) {
    case 0: return CLOCK_REALTIME; case 6: return CLOCK_MONOTONIC; case 4: return CLOCK_MONOTONIC_RAW;
    case 5: return CLOCK_MONOTONIC_RAW; case 8: return CLOCK_MONOTONIC_RAW; case 7: return CLOCK_MONOTONIC;
    case 12: return CLOCK_PROCESS_CPUTIME_ID; case 16: return CLOCK_THREAD_CPUTIME_ID; default: return -1;
  }
}
static int dsh_clock_gettime(int c, struct timespec *ts) { int h = clock_from_darwin(c); if (h < 0) { errno = EINVAL; return -1; } return clock_gettime(h, ts); }
static int dsh_clock_getres(int c, struct timespec *ts) { int h = clock_from_darwin(c); if (h < 0) { errno = EINVAL; return -1; } return clock_getres(h, ts); }
static uint64_t dsh_clock_gettime_nsec_np(int c) {
  struct timespec ts; if (dsh_clock_gettime(c, &ts)) return 0; return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
// device identity: 24 MHz timebase (numer 125, denom 3), as the browser lab's device.js
uint64_t guest_mach_absolute_time(void);
static uint64_t dsh_mach_absolute_time(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  unsigned __int128 ns = (unsigned __int128)ts.tv_sec * 1000000000ull + ts.tv_nsec; return (uint64_t)(ns * 3 / 125);
}
static int dsh_mach_timebase_info(uint32_t *tb) { tb[0] = 125; tb[1] = 3; return 0; }

// ======================= sysconf / identity =======================
static long dsh_sysconf(int name) {
  switch (name) {
    case 29: return 16384;                        // _SC_PAGESIZE (iOS pages are 16 KiB)
    case 57: case 58: return 4;                   // _SC_NPROCESSORS_CONF / _ONLN (device identity: 4)
    case 3: return 100;                           // _SC_CLK_TCK
    case 5: return 256;                           // _SC_OPEN_MAX
    default: errno = EINVAL; return -1;
  }
}
static int dsh_getpagesize(void) { return 16384; }
// the guest's environment, as an iOS app process gets it (paths are inside the sandbox root, see vpath)
static char g_env_home[600] = "HOME=/private/var/mobile/Containers/Data/Application/app", g_env_tmp[600] = "TMPDIR=/private/var/mobile/Containers/Data/Application/app/tmp/",
  g_env_cfhome[600] = "CFFIXED_USER_HOME=/private/var/mobile/Containers/Data/Application/app";
static char *g_env_store[] = { g_env_home, g_env_tmp, g_env_cfhome, "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "USER=mobile", "LOGNAME=mobile", "SHELL=/bin/sh", NULL };
static char *g_env_initial[8];
char **guest_environ = g_env_store;
char *guest_getenv(const char *n) {
  extern char **guest_environ; size_t l = strlen(n);
  for (char **e = guest_environ; *e; e++) if (!strncmp(*e, n, l) && (*e)[l] == '=') return *e + l + 1;
  return NULL;
}
static uint32_t dsh_arc4random(void) { uint32_t v; arc4random_buf(&v, sizeof v); return v; }
// ---- allocation: every block the guest gets comes from the guest heap (below the iOS address limit, guestheap.c) ----
static void *dsh_malloc(size_t n) { return gh_malloc(n); }
static void *dsh_calloc(size_t a, size_t b) { return gh_calloc(a, b); }
static void dsh_free(void *p) { if (!p) return; if (gh_contains(p)) gh_free(p); else free(p); }
static void *dsh_realloc(void *p, size_t n) {
  if (p && !gh_contains(p)) {   // a host block (rare): move it into the guest heap
    size_t old = malloc_usable_size(p); void *q = gh_malloc(n); if (!q) return NULL;
    memcpy(q, p, old < n ? old : n); free(p); return q;
  }
  return gh_realloc(p, n);
}
static void *dsh_reallocf(void *p, size_t n) { void *q = dsh_realloc(p, n); if (!q && n) dsh_free(p); return q; }
static int dsh_posix_memalign(void **out, size_t align, size_t n) {
  if (align < 8 || (align & (align - 1))) return 22;
  void *p = gh_memalign(align, n); if (!p) return 12; *out = p; return 0;
}
static void *dsh_aligned_alloc(size_t align, size_t n) { return gh_memalign(align, n); }
static void *dsh_valloc(size_t n) { return gh_memalign(16384, n); }
static void *dsh_malloc_zone_malloc_with_options(void *zone, size_t align, size_t n, uint64_t opts) {
  (void)zone;
  void *p = align > 16 ? gh_memalign(align, n) : gh_malloc(n);
  if (p && (opts & 1)) memset(p, 0, n);   // MALLOC_ZONE_MALLOC_OPTION_CLEAR
  return p;
}
static char *dsh_strdup(const char *s) { return gh_strdup(s); }
static char *dsh_strndup(const char *s, size_t n) { return gh_strndup(s, n); }
static void dsh_bzero(void *p, size_t n) { memset(p, 0, n); }
static void dsh_bcopy(const void *s, void *d, size_t n) { memmove(d, s, n); }
static size_t dsh_malloc_size(const void *p) { return !p ? 0 : gh_contains(p) ? gh_size(p) : malloc_usable_size((void *)p); }
static void dsh_memset_pattern(void *b, const void *pat, size_t len, size_t pl) {
  uint8_t *d = b; for (size_t i = 0; i < len; i++) d[i] = ((const uint8_t *)pat)[i % pl];
}
static void dsh_memset_pattern4(void *b, const void *p, size_t l) { dsh_memset_pattern(b, p, l, 4); }
static void dsh_memset_pattern8(void *b, const void *p, size_t l) { dsh_memset_pattern(b, p, l, 8); }
static void dsh_memset_pattern16(void *b, const void *p, size_t l) { dsh_memset_pattern(b, p, l, 16); }
// ---- errno: the guest sees Darwin's numbering. ___error() hands it a per-thread Darwin errno; whatever bionic set since
// the last call is translated into it (and bionic's errno cleared), so a value the guest wrote itself stays until a call
// fails again. Host code that means a Darwin value sets it with guest_set_errno. Messages: the lab's Darwin strings
// (libsystem/libc.js ERRNO_TEXT, from the BSD libc).
static __thread int g_derr;
static int l2d(int e) {
  if (e == 11) return 35;   // EAGAIN
  if (e <= 34) return e;
  switch (e) {
  case 35: return 11; case 36: return 63; case 37: return 77; case 38: return 78; case 39: return 66; case 40: return 62;
  case 42: return 91; case 43: return 90; case 60: return 99; case 61: return 96; case 62: return 101; case 63: return 98;
  case 67: return 97; case 71: return 100; case 72: return 95; case 74: return 94; case 75: return 84; case 84: return 92;
  case 87: return 68; case 88: return 38; case 89: return 39; case 90: return 40; case 91: return 41; case 92: return 42;
  case 93: return 43; case 94: return 44; case 95: return 45; case 96: return 46; case 97: return 47; case 98: return 48;
  case 99: return 49; case 100: return 50; case 101: return 51; case 102: return 52; case 103: return 53; case 104: return 54;
  case 105: return 55; case 106: return 56; case 107: return 57; case 108: return 58; case 109: return 59; case 110: return 60;
  case 111: return 61; case 112: return 64; case 113: return 65; case 114: return 37; case 115: return 36; case 116: return 70;
  case 122: return 69; case 125: return 89; case 130: return 105; case 131: return 104;
  }
  return e;   // no Darwin equivalent: strerror says "Unknown error: n"
}
int guest_errno_from_host(int e) { return l2d(e); }
static int *dsh_error(void) { if (errno) { g_derr = l2d(errno); errno = 0; } return &g_derr; }
void guest_set_errno(int darwin) { errno = 0; g_derr = darwin; }
int guest_errno(void) { return *dsh_error(); }
static const char *const DERR_TEXT[] = {
  "Undefined error: 0", "Operation not permitted", "No such file or directory", "No such process", "Interrupted system call", "Input/output error",
  "Device not configured", "Argument list too long", "Exec format error", "Bad file descriptor", "No child processes", "Resource deadlock avoided",
  "Cannot allocate memory", "Permission denied", "Bad address", "Block device required", "Resource busy", "File exists",
  "Cross-device link", "Operation not supported by device", "Not a directory", "Is a directory", "Invalid argument", "Too many open files in system",
  "Too many open files", "Inappropriate ioctl for device", "Text file busy", "File too large", "No space left on device", "Illegal seek",
  "Read-only file system", "Too many links", "Broken pipe", "Numerical argument out of domain", "Result too large", "Resource temporarily unavailable",
  "Operation now in progress", "Operation already in progress", "Socket operation on non-socket", "Destination address required", "Message too long", "Protocol wrong type for socket",
  "Protocol not available", "Protocol not supported", "Socket type not supported", "Operation not supported", "Protocol family not supported", "Address family not supported by protocol family",
  "Address already in use", "Can't assign requested address", "Network is down", "Network is unreachable", "Network dropped connection on reset", "Software caused connection abort",
  "Connection reset by peer", "No buffer space available", "Socket is already connected", "Socket is not connected", "Can't send after socket shutdown", "Too many references: can't splice",
  "Operation timed out", "Connection refused", "Too many levels of symbolic links", "File name too long", "Host is down", "No route to host",
  "Directory not empty", "Too many processes", "Too many users", "Disc quota exceeded", "Stale NFS file handle", "Too many levels of remote in path",
  "RPC struct is bad", "RPC version wrong", "RPC prog. not avail", "Program version wrong", "Bad procedure for program", "No locks available",
  "Function not implemented", "Inappropriate file type or format", "Authentication error", "Need authenticator", "Device power is off", "Device error",
  "Value too large to be stored in data type", "Bad executable (or shared library)", "Bad CPU type in executable", "Shared library version mismatch", "Malformed Mach-o file", "Operation canceled",
  "Identifier removed", "No message of desired type", "Illegal byte sequence", "Attribute not found", "Bad message", "EMULTIHOP (Reserved)",
  "No message available on STREAM", "ENOLINK (Reserved)", "No STREAM resources", "Not a STREAM", "Protocol error", "STREAM ioctl timeout",
  "Operation not supported on socket", "Policy not found", "State not recoverable", "Previous owner died", "Interface output queue is full", "Capabilities insufficient"
};
static const char *derr_text(int e, char *buf, size_t n) {
  if (e >= 0 && e < (int)(sizeof DERR_TEXT / sizeof DERR_TEXT[0])) return DERR_TEXT[e];
  snprintf(buf, n, "Unknown error: %d", e); return buf;
}
static __thread char g_strerror_buf[64];
static char *dsh_strerror(int e) { return (char *)derr_text(e, g_strerror_buf, sizeof g_strerror_buf); }
static int dsh_strerror_r(int e, char *buf, size_t n) {
  char t[64]; const char *s = derr_text(e, t, sizeof t); int bad = !(e >= 0 && e < (int)(sizeof DERR_TEXT / sizeof DERR_TEXT[0]));
  if (!n) return 34;
  snprintf(buf, n, "%s", s);
  return strlen(s) >= n ? 34 : bad ? 22 : 0;   // ERANGE, EINVAL
}
static int dsh_pthread_join(pthread_t t, void **r) { int e = pthread_join(t, r); return e ? l2d(e) : 0; }
static void *g_stack_chk_guard;
static int dsh_NSGetExecutablePath(char *buf, uint32_t *size) {
  size_t n = strlen(g_exe_vpath) + 1; if (n > *size) { *size = (uint32_t)n; return -1; } memcpy(buf, g_exe_vpath, n); return 0;
}

// ctype: Darwin's <ctype.h> inlines isalpha & co. as reads of _DefaultRuneLocale.__runetype[c] (c < 256) and calls
// ___maskrune / ___tolower / ___toupper for the rest.
#define D_CTYPE_A 0x100
#define D_CTYPE_C 0x200
#define D_CTYPE_D 0x400
#define D_CTYPE_G 0x800
#define D_CTYPE_L 0x1000
#define D_CTYPE_P 0x2000
#define D_CTYPE_S 0x4000
#define D_CTYPE_U 0x8000
#define D_CTYPE_X 0x10000
#define D_CTYPE_B 0x20000
#define D_CTYPE_R 0x40000
static uint8_t g_rune_locale[60 + 256 * 4 * 3 + 64];
static uint32_t rune_mask(int c) {
  if (c < 0 || c > 127) return 0;
  uint32_t m = 0;
  if (isalpha(c)) m |= D_CTYPE_A; if (iscntrl(c)) m |= D_CTYPE_C; if (isdigit(c)) m |= D_CTYPE_D | (uint32_t)(c - '0');
  if (isgraph(c)) m |= D_CTYPE_G; if (islower(c)) m |= D_CTYPE_L; if (ispunct(c)) m |= D_CTYPE_P;
  if (isspace(c)) m |= D_CTYPE_S; if (isupper(c)) m |= D_CTYPE_U; if (isxdigit(c)) m |= D_CTYPE_X;
  if (c == ' ' || c == '\t') m |= D_CTYPE_B; if (isprint(c)) m |= D_CTYPE_R;
  return m;
}
static void rune_init(void) {
  memcpy(g_rune_locale, "RuneMagA", 8); memcpy(g_rune_locale + 8, "NONE", 4);
  int32_t inv = 0xfffd; memcpy(g_rune_locale + 56, &inv, 4);
  for (int c = 0; c < 256; c++) {
    uint32_t m = rune_mask(c); int32_t lo = c < 128 ? tolower(c) : c, up = c < 128 ? toupper(c) : c;
    memcpy(g_rune_locale + 60 + 4 * c, &m, 4);
    memcpy(g_rune_locale + 60 + 1024 + 4 * c, &lo, 4);
    memcpy(g_rune_locale + 60 + 2048 + 4 * c, &up, 4);
  }
}
static int dsh_maskrune(int c, unsigned long f) { return (int)(rune_mask(c) & f); }
static int dsh_tolower_r(int c) { return c >= 0 && c < 128 ? tolower(c) : c; }
static int dsh_toupper_r(int c) { return c >= 0 && c < 128 ? toupper(c) : c; }

// ======================= pthreads =======================
// Darwin keeps a signature in the first word of mutex/cond/once objects; the bionic object lives in our own heap
// and the guest object stores a pointer to it.
#define D_MUTEX_SIG_INIT 0x32AAABA7L
#define D_COND_SIG_INIT 0x3CB0B1BBL
#define HOST_SIG 0x4e41544956454e44L   // "DNEVITAN": object initialized here
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { long sig; void *host; } dobj;
static pthread_mutex_t *host_mutex(dobj *m) {
  if (m->sig == HOST_SIG) return m->host;
  pthread_mutex_lock(&init_lock);
  if (m->sig != HOST_SIG) {
    pthread_mutex_t *h = malloc(sizeof *h); pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    if (m->sig == 0x32AAABA1L) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);  // PTHREAD_RECURSIVE_MUTEX_INITIALIZER
    pthread_mutex_init(h, &a); m->host = h; __atomic_store_n(&m->sig, HOST_SIG, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&init_lock);
  return m->host;
}
static int dsh_mutex_init(dobj *m, const long *attr) {
  pthread_mutex_t *h = malloc(sizeof *h); pthread_mutexattr_t a; pthread_mutexattr_init(&a);
  if (attr && attr[0] == 0x4D555458L && ((const int *)attr)[3] == 2) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(h, &a); m->host = h; m->sig = HOST_SIG; return 0;
}
static int dsh_mutex_lock(dobj *m) { return pthread_mutex_lock(host_mutex(m)); }
static int dsh_mutex_trylock(dobj *m) { return pthread_mutex_trylock(host_mutex(m)) == EBUSY ? 16 : 0; }
static int dsh_mutex_unlock(dobj *m) { return pthread_mutex_unlock(host_mutex(m)); }
static int dsh_mutex_destroy(dobj *m) { if (m->sig == HOST_SIG) { pthread_mutex_destroy(m->host); free(m->host); } m->sig = 0; return 0; }
// mutexattr: Darwin pthread_mutexattr_t is 16 bytes {sig, opaque[8]}; keep the type in it
static int dsh_mutexattr_init(long *a) { a[0] = 0x4D555458L; a[1] = 0; return 0; }
static int dsh_mutexattr_settype(long *a, int t) { ((int *)a)[3] = t; return 0; }
static int dsh_mutexattr_destroy(long *a) { (void)a; return 0; }
static pthread_cond_t *host_cond(dobj *c) {
  if (c->sig == HOST_SIG) return c->host;
  pthread_mutex_lock(&init_lock);
  if (c->sig != HOST_SIG) { pthread_cond_t *h = malloc(sizeof *h); pthread_cond_init(h, NULL); c->host = h; __atomic_store_n(&c->sig, HOST_SIG, __ATOMIC_RELEASE); }
  pthread_mutex_unlock(&init_lock);
  return c->host;
}
static int dsh_cond_init(dobj *c, void *a) { (void)a; c->sig = 0; host_cond(c); return 0; }
// a wait point: a thread blocked here when the process stops (exit or a crash on another thread) unwinds after the wake-up
static int dsh_cond_wait(dobj *c, dobj *m) { guest_check_stop(); int r = pthread_cond_wait(host_cond(c), host_mutex(m)); guest_check_stop(); return r; }
static int dsh_cond_timedwait(dobj *c, dobj *m, const struct timespec *t) {
  guest_check_stop();
  int r = pthread_cond_timedwait(host_cond(c), host_mutex(m), t);
  guest_check_stop();
  return r == ETIMEDOUT ? 60 : r;   // Darwin ETIMEDOUT 60
}
static int dsh_cond_signal(dobj *c) { return pthread_cond_signal(host_cond(c)); }
static int dsh_cond_broadcast(dobj *c) { return pthread_cond_broadcast(host_cond(c)); }
static int dsh_cond_destroy(dobj *c) { if (c->sig == HOST_SIG) { pthread_cond_destroy(c->host); free(c->host); } c->sig = 0; return 0; }
static int dsh_once(dobj *o, void (*fn)(void)) {
  // Darwin pthread_once_t {sig 0x30B1BCBA, opaque}: run once, under a global lock (simple and correct)
  static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;
  if (__atomic_load_n(&o->sig, __ATOMIC_ACQUIRE) == HOST_SIG) return 0;
  pthread_mutex_lock(&once_lock);
  if (o->sig != HOST_SIG) { fn(); __atomic_store_n(&o->sig, HOST_SIG, __ATOMIC_RELEASE); }
  pthread_mutex_unlock(&once_lock);
  return 0;
}
// attr: Darwin pthread_attr_t is 64 bytes; we keep detach state and stack size in it
typedef struct { long sig; long detached; size_t stack; } dattr;
static int dsh_attr_init(dattr *a) { a->sig = 0x54484441L; a->detached = 0; a->stack = 512 * 1024; return 0; }
static int dsh_attr_destroy(dattr *a) { (void)a; return 0; }
static int dsh_attr_setdetachstate(dattr *a, int s) { a->detached = s == 2; return 0; }   // Darwin DETACHED = 2
static int dsh_attr_setstacksize(dattr *a, size_t s) { a->stack = s; return 0; }
static int dsh_attr_getstacksize(dattr *a, size_t *s) { *s = a->stack; return 0; }

struct thread_start { void *(*fn)(void *); void *arg; guest_run *parent; };
static void *guest_thread_main(void *p) {
  struct thread_start ts = *(struct thread_start *)p; free(p);
  guest_run local = { 0 };
  g_current_run = &local;
  guest_thread_enter();
  stack_t ss = { .ss_sp = malloc(64 * 1024), .ss_size = 64 * 1024, .ss_flags = 0 };
  sigaltstack(&ss, NULL);
  void *ret = NULL;
  if (sigsetjmp(local.exit_jmp, 0) == 0) { ret = ts.fn(ts.arg); guest_thread_leave(); }
  guest_thread_gone();
  if (local.exited == 1 || local.exited == 2) guest_process_stop(&local);   // exit() or a crash here ends the process, as on iOS
  g_current_run = NULL;
  return ret;
}
// a thread of the runtime itself that runs guest code (libdispatch's workers): a guest thread like pthread_create's
int guest_spawn_thread(void *(*fn)(void *), void *arg, size_t stack) {
  struct thread_start *ts = malloc(sizeof *ts); ts->fn = fn; ts->arg = arg; ts->parent = g_current_run;
  pthread_attr_t at; pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, stack ? stack : 512 * 1024);
  pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  pthread_t t; int r = pthread_create(&t, &at, guest_thread_main, ts);
  pthread_attr_destroy(&at);
  if (r) free(ts);
  return r;
}
static int dsh_pthread_create(pthread_t *t, dattr *a, void *(*fn)(void *), void *arg) {
  struct thread_start *ts = malloc(sizeof *ts); ts->fn = fn; ts->arg = arg; ts->parent = g_current_run;
  pthread_attr_t at; pthread_attr_init(&at);
  size_t stack = a && a->sig == 0x54484441L ? a->stack : 512 * 1024;   // Darwin default secondary stack: 512 KiB
  if (stack < 128 * 1024) stack = 128 * 1024;
  pthread_attr_setstacksize(&at, stack);
  if (a && a->detached) pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  int r = pthread_create(t, &at, guest_thread_main, ts);
  pthread_attr_destroy(&at);
  if (r) { free(ts); return r == EAGAIN ? 35 : r; }
  return 0;
}
static int dsh_pthread_threadid_np(pthread_t t, uint64_t *id) { (void)t; *id = (uint64_t)gettid(); return 0; }
static int dsh_sched_yield(void) { return sched_yield(); }

// ======================= thread-local variables (dyld's tlv) =======================
extern void dsh_tlv_thunk(void);
typedef struct { void *thunk; unsigned long key; unsigned long offset; } tlv_desc;
typedef struct { pthread_key_t key; uint8_t *tmpl; size_t size; } tlv_image;
static tlv_image g_tlv[16]; static int g_ntlv;
void tlv_register_image(macho_image *img) {
  if (!img->tlv_vars || !img->tlv_vars_size) return;
  if (g_ntlv == 16) return;
  tlv_image *t = &g_tlv[g_ntlv];
  pthread_key_create(&t->key, free);
  t->tmpl = malloc(img->tlv_total_size ? img->tlv_total_size : 1);
  memcpy(t->tmpl, img->tlv_template, img->tlv_total_size);   // the initial values, before the app changes anything
  t->size = img->tlv_total_size;
  tlv_desc *d = (tlv_desc *)img->tlv_vars;
  for (size_t i = 0; i < img->tlv_vars_size / sizeof *d; i++) { d[i].thunk = (void *)dsh_tlv_thunk; d[i].key = (unsigned long)g_ntlv; }
  g_ntlv++;
}
void *tlv_get_addr_c(void *dp) {
  tlv_desc *d = dp; tlv_image *t = &g_tlv[d->key];
  uint8_t *b = pthread_getspecific(t->key);
  if (!b) { b = malloc(t->size ? t->size : 1); memcpy(b, t->tmpl, t->size); pthread_setspecific(t->key, b); }
  return b + d->offset;
}

// ======================= math: Darwin long double == double =======================
static double dsh_sqrtl(double x) { return sqrt(x); }
static double dsh_powl(double x, double y) { return pow(x, y); }
static double dsh_fabsl(double x) { return fabs(x); }
static double dsh_strtold(const char *s, char **e) { return strtod(s, e); }


// ======================= more of libSystem (what libswiftCore and libc++ link) =======================
int dsh_ctype_maskrune(int c, unsigned long m) { return dsh_maskrune(c, m); }
int dsh_ctype_tolower(int c) { return dsh_tolower_r(c); }
int dsh_ctype_toupper(int c) { return dsh_toupper_r(c); }
// 128-bit division: compiler-rt's own routines (same AAPCS64 register ABI on Darwin)
extern __int128 __divti3(__int128, __int128), __modti3(__int128, __int128);
extern unsigned __int128 __udivti3(unsigned __int128, unsigned __int128), __umodti3(unsigned __int128, unsigned __int128);
static char *g_progname_var = "app";   // ___progname (char *__progname)
char *g_progname_var_ptr(void) { return g_progname_var; }
// files and paths
static int dsh_fseeko(void *f, off_t o, int w) { return fake_index(f) >= 0 ? -1 : fseeko((FILE *)f, o, w); }
static off_t dsh_ftello(void *f) { return fake_index(f) >= 0 ? -1 : ftello((FILE *)f); }
static void dsh_setbuf(void *f, char *b) { if (fake_index(f) < 0) setbuf((FILE *)f, b); }
static int dsh_ungetc(int c, void *f) { return fake_index(f) >= 0 ? EOF : ungetc(c, (FILE *)f); }
static void dsh_flockfile(void *f) { if (fake_index(f) < 0) flockfile((FILE *)f); }
static void dsh_funlockfile(void *f) { if (fake_index(f) < 0) funlockfile((FILE *)f); }
static ssize_t dsh_getline(char **line, size_t *cap, void *f) {   // the buffer is the guest's (its heap)
  if (fake_index(f) >= 0) return -1;   // stdin is empty here
  size_t n = 0; int c;
  while ((c = fgetc((FILE *)f)) != EOF) {
    if (!*line || n + 2 > *cap) { size_t nc = *cap < 64 ? 128 : *cap * 2; char *b = dsh_realloc(*line, nc); if (!b) return -1; *line = b; *cap = nc; }
    (*line)[n++] = (char)c; if (c == '\n') break;
  }
  if (!n) return -1;
  (*line)[n] = 0; return (ssize_t)n;
}
static int dsh_link(const char *a, const char *b) { char x[1024], y[1024]; return link(vpath(a, x, sizeof x), vpath(b, y, sizeof y)); }
static int dsh_symlink(const char *a, const char *b) { char y[1024]; return symlink(a, vpath(b, y, sizeof y)); }   // the target is stored as the guest wrote it
static ssize_t dsh_readlink(const char *p, char *buf, size_t n) { char x[1024]; return readlink(vpath(p, x, sizeof x), buf, n); }
static int dsh_truncate(const char *p, off_t l) { char x[1024]; return truncate(vpath(p, x, sizeof x), l); }
static int dat_flags(int f) { int r = 0; if (f & 0x20) r |= AT_SYMLINK_NOFOLLOW; if (f & 0x80) r |= AT_REMOVEDIR; if (f & 0x40) r |= AT_SYMLINK_FOLLOW; return r; }
static int dat_fd(int fd) { return fd == -2 ? AT_FDCWD : fd; }   // Darwin AT_FDCWD is -2
static int dsh_fstatat(int fd, const char *p, struct darwin_stat *d, int f) {
  char x[1024]; struct stat s; const char *h = vpath(p, x, sizeof x); int r = fstatat(dat_fd(fd), h, &s, dat_flags(f));
  if (!r) { to_dstat(&s, d); birth_of(h[0] == '/' ? AT_FDCWD : dat_fd(fd), h, -1, f & 0x20, &s, &d->st_birthtim); }
  return r;
}

// ---- getattrlist family (ported from the lab's libsystem/system-misc.js): the common attributes NAME, OBJTYPE, CRTIME,
// MODTIME, FILEID, FULLPATH, DATA_PROTECT_FLAGS and RETURNED_ATTRS; any other attribute fails by name. setattrlist: CRTIME
// and MODTIME. The data protection class is C (3), the one iOS gives an app's files; nothing is encrypted.
struct attrlist_d { uint16_t bitmapcount, reserved; uint32_t common, vol, dir, file, fork; };
enum { CMN_NAME = 0x1, CMN_OBJTYPE = 0x8, CMN_CRTIME = 0x200, CMN_MODTIME = 0x400, CMN_FILEID = 0x2000000, CMN_FULLPATH = 0x8000000,
       CMN_PROTECT = 0x40000000, CMN_RETURNED = 0x80000000u };
#define CMN_GET (CMN_NAME | CMN_OBJTYPE | CMN_CRTIME | CMN_MODTIME | CMN_FILEID | CMN_FULLPATH | CMN_PROTECT | CMN_RETURNED)
static char *dsh_realpath(const char *p, char *out);
static void attr_check(const char *fn, const struct attrlist_d *a, uint32_t ok) {
  if ((a->common & ~ok) || a->vol || a->dir || a->file || a->fork)
    guest_fail("%s: attributes common 0x%x vol 0x%x dir 0x%x file 0x%x fork 0x%x are not implemented", fn, a->common & ~ok, a->vol, a->dir, a->file, a->fork);
}
// the guest's canonical path of p (symlinks resolved; with nofollow, all but the last component)
static int canonical(const char *p, int follow, char *out, size_t n) {
  char g[1024];
  if (follow) { if (!dsh_realpath(p, g)) return -1; snprintf(out, n, "%s", g); return 0; }
  char abs[1024];
  if (p[0] == '/') snprintf(abs, sizeof abs, "%s", p); else { char cwd[1024]; if (!dsh_realpath(".", cwd)) return -1; snprintf(abs, sizeof abs, "%s/%s", cwd, p); }
  size_t l = strlen(abs); while (l > 1 && abs[l - 1] == '/') abs[--l] = 0;
  char *sl = strrchr(abs, '/'); const char *name = sl + 1; *sl = 0;
  if (!dsh_realpath(abs[0] ? abs : "/", g)) return -1;
  snprintf(out, n, "%s%s%s", g, strcmp(g, "/") ? "/" : "", name);
  return 0;
}
static int getattrs(const char *fn, const char *gpath, int fd, int follow, const struct attrlist_d *a, void *buf, size_t size) {
  if (a->bitmapcount != 5) { errno = EINVAL; return -1; }
  attr_check(fn, a, CMN_GET);
  struct stat s; char hb[1024]; const char *hp = gpath ? vpath(gpath, hb, sizeof hb) : NULL;
  if (fd >= 0 ? fstat(fd, &s) : follow ? stat(hp, &s) : lstat(hp, &s)) return -1;
  char canon[1024];
  if (fd >= 0) { char l[64], h[PATH_MAX]; snprintf(l, sizeof l, "/proc/self/fd/%d", fd); ssize_t k = readlink(l, h, sizeof h - 1); if (k < 0) return -1; h[k] = 0;
    snprintf(canon, sizeof canon, "%s", guest_of_host(h)); }
  else if (canonical(gpath, follow, canon, sizeof canon)) return -1;
  const char *name = !strcmp(canon, "/") ? "/" : strrchr(canon, '/') + 1;
  uint8_t out[4096]; uint32_t fixed = 4, c = a->common;
  // fixed part first, then the variable data (names) after it; every item 4-byte aligned
  uint32_t fsz = (c & CMN_RETURNED ? 20 : 0) + (c & CMN_NAME ? 8 : 0) + (c & CMN_OBJTYPE ? 4 : 0) + (c & CMN_CRTIME ? 16 : 0) + (c & CMN_MODTIME ? 16 : 0)
               + (c & CMN_FILEID ? 8 : 0) + (c & CMN_FULLPATH ? 8 : 0) + (c & CMN_PROTECT ? 4 : 0);
  uint32_t var = 4 + fsz;
  memset(out, 0, sizeof out);
#define PUT(v, n) do { memcpy(out + fixed, &(v), n); fixed += n; } while (0)
#define REF(str) do { size_t sl_ = strlen(str) + 1; int32_t o_ = (int32_t)(var - fixed); uint32_t l_ = (uint32_t)sl_; \
    if (var + sl_ > sizeof out) { errno = ENAMETOOLONG; return -1; } memcpy(out + var, str, sl_); var += (uint32_t)((sl_ + 3) & ~3u); PUT(o_, 4); PUT(l_, 4); } while (0)
  if (c & CMN_RETURNED) { uint32_t r[5] = { c, 0, 0, 0, 0 }; PUT(r, 20); }
  if (c & CMN_NAME) REF(name);
  if (c & CMN_OBJTYPE) { uint32_t t = S_ISDIR(s.st_mode) ? 2 : S_ISLNK(s.st_mode) ? 5 : S_ISREG(s.st_mode) ? 1 : 0; PUT(t, 4); }
  if (c & CMN_CRTIME) { struct timespec b; birth_of(AT_FDCWD, hp, fd, !follow, &s, &b); int64_t v[2] = { b.tv_sec, b.tv_nsec }; PUT(v, 16); }
  if (c & CMN_MODTIME) { int64_t v[2] = { s.st_mtim.tv_sec, s.st_mtim.tv_nsec }; PUT(v, 16); }
  if (c & CMN_FILEID) { uint64_t v = s.st_ino; PUT(v, 8); }
  if (c & CMN_FULLPATH) REF(canon);
  if (c & CMN_PROTECT) { uint32_t v = 3; PUT(v, 4); }
#undef PUT
#undef REF
  memcpy(out, &var, 4);   // the length word is the full size
  memcpy(buf, out, var < size ? var : size);
  return 0;
}
static int setattrs(const char *fn, const char *gpath, int fd, int follow, const struct attrlist_d *a, const void *buf, size_t size) {
  if (a->bitmapcount != 5) { errno = EINVAL; return -1; }
  attr_check(fn, a, CMN_CRTIME | CMN_MODTIME);
  size_t need = (a->common & CMN_CRTIME ? 16 : 0) + (a->common & CMN_MODTIME ? 16 : 0);
  if (size < need) { errno = EINVAL; return -1; }
  const int64_t *v = buf; char hb[1024]; const char *hp = gpath ? vpath(gpath, hb, sizeof hb) : NULL;
  if (a->common & CMN_CRTIME) {
    struct timespec t = { (time_t)v[0], (long)v[1] }; v += 2;
    int r = fd >= 0 ? fsetxattr(fd, BIRTH_XATTR, &t, sizeof t, 0) : follow ? setxattr(hp, BIRTH_XATTR, &t, sizeof t, 0) : lsetxattr(hp, BIRTH_XATTR, &t, sizeof t, 0);
    if (r) return -1;
  }
  if (a->common & CMN_MODTIME) {
    struct timespec ts[2] = { { 0, UTIME_OMIT }, { (time_t)v[0], (long)v[1] } };
    if (fd >= 0 ? futimens(fd, ts) : utimensat(AT_FDCWD, hp, ts, follow ? 0 : AT_SYMLINK_NOFOLLOW)) return -1;
  }
  return 0;
}
static char *at_path(int dfd, const char *p, char *out, size_t n) {   // a guest path for (dirfd, path)
  if (p[0] == '/' || dfd == -2) { snprintf(out, n, "%s", p); return out; }
  char l[64], h[PATH_MAX]; snprintf(l, sizeof l, "/proc/self/fd/%d", dfd); ssize_t k = readlink(l, h, sizeof h - 1); if (k < 0) return NULL; h[k] = 0;
  size_t rl = strlen(g_root);
  snprintf(out, n, "%s/%s", g_root[0] && !strncmp(h, g_root, rl) ? h + rl : h, p);
  return out;
}
static int dsh_getattrlist(const char *p, struct attrlist_d *a, void *b, size_t n, uint32_t o) { return getattrs("getattrlist", p, -1, !(o & 1), a, b, n); }
static int dsh_fgetattrlist(int fd, struct attrlist_d *a, void *b, size_t n, uint32_t o) { (void)o; return getattrs("fgetattrlist", NULL, fd, 1, a, b, n); }
static int dsh_getattrlistat(int d, const char *p, struct attrlist_d *a, void *b, size_t n, unsigned long o) { char g[1024]; if (!at_path(d, p, g, sizeof g)) return -1; return getattrs("getattrlistat", g, -1, !(o & 1), a, b, n); }
static int dsh_setattrlist(const char *p, struct attrlist_d *a, void *b, size_t n, uint32_t o) { return setattrs("setattrlist", p, -1, !(o & 1), a, b, n); }
static int dsh_fsetattrlist(int fd, struct attrlist_d *a, void *b, size_t n, uint32_t o) { (void)o; return setattrs("fsetattrlist", NULL, fd, 1, a, b, n); }
static int dsh_setattrlistat(int d, const char *p, struct attrlist_d *a, void *b, size_t n, uint32_t o) { char g[1024]; if (!at_path(d, p, g, sizeof g)) return -1; return setattrs("setattrlistat", g, -1, !(o & 1), a, b, n); }
static int dsh_unlinkat(int fd, const char *p, int f) { char x[1024]; return unlinkat(dat_fd(fd), vpath(p, x, sizeof x), dat_flags(f)); }
// the *at family and Darwin's rename extensions (RENAME_SWAP 0x2 / RENAME_EXCL 0x4 map to Linux renameat2's EXCHANGE / NOREPLACE)
static int dsh_renameatx_np(int fa, const char *a, int fb, const char *b, unsigned fl) {
  char x[1024], y[1024]; const char *ha = vpath(a, x, sizeof x), *hb = vpath(b, y, sizeof y);
  if (fl & ~6u) { errno = EINVAL; return -1; }
  if (!fl) return renameat(dat_fd(fa), ha, dat_fd(fb), hb);
  return (int)syscall(SYS_renameat2, dat_fd(fa), ha, dat_fd(fb), hb, (fl & 2 ? 2 : 0) | (fl & 4 ? 1 : 0));
}
static int dsh_renameat(int fa, const char *a, int fb, const char *b) { return dsh_renameatx_np(fa, a, fb, b, 0); }
static int dsh_renamex_np(const char *a, const char *b, unsigned fl) { return dsh_renameatx_np(-2, a, -2, b, fl); }
static int dsh_mkdirat(int fd, const char *p, mode_t m) { char x[1024]; return mkdirat(dat_fd(fd), vpath(p, x, sizeof x), m); }
static int dsh_linkat(int fa, const char *a, int fb, const char *b, int f) { char x[1024], y[1024]; return linkat(dat_fd(fa), vpath(a, x, sizeof x), dat_fd(fb), vpath(b, y, sizeof y), dat_flags(f)); }
static int dsh_symlinkat(const char *t, int fd, const char *p) { char y[1024]; return symlinkat(t, dat_fd(fd), vpath(p, y, sizeof y)); }
static ssize_t dsh_readlinkat(int fd, const char *p, char *buf, size_t n) { char x[1024]; return readlinkat(dat_fd(fd), vpath(p, x, sizeof x), buf, n); }
static int dsh_faccessat(int fd, const char *p, int m, int f) { char x[1024]; return faccessat(dat_fd(fd), vpath(p, x, sizeof x), m, (f & 0x10) ? AT_EACCESS : 0); }
static int dsh_fchownat(int fd, const char *p, uid_t u, gid_t g, int f) { char x[1024]; return fchownat(dat_fd(fd), vpath(p, x, sizeof x), u, g, dat_flags(f)); }
static int dsh_fchmodat(int fd, const char *p, mode_t m, int f) { char x[1024]; return fchmodat(dat_fd(fd), vpath(p, x, sizeof x), m, dat_flags(f)); }
static int dsh_utimensat(int fd, const char *p, const struct timespec t[2], int f) {
  char x[1024]; struct timespec h[2];
  if (t) for (int i = 0; i < 2; i++) { h[i] = t[i]; if (t[i].tv_nsec == -1) h[i].tv_nsec = UTIME_NOW; else if (t[i].tv_nsec == -2) h[i].tv_nsec = UTIME_OMIT; }
  return utimensat(dat_fd(fd), vpath(p, x, sizeof x), t ? h : NULL, dat_flags(f));
}
static void *dsh_fdopendir(int fd) { DIR *d = fdopendir(fd); if (!d) return NULL; guest_dir *g = calloc(1, sizeof *g); g->d = d; return g; }
static char *dsh_realpath(const char *p, char *out) {   // resolved inside the sandbox, answered as a guest path
  char x[1024], h[PATH_MAX];
  if (!realpath(vpath(p, x, sizeof x), h)) return NULL;
  const char *g = guest_of_host(h);
  if (!out) return gh_strdup(g);
  snprintf(out, 1024, "%s", g); return out;
}
static char *dsh_getcwd(char *buf, size_t size) {   // the working directory as a guest path (inside the sandbox)
  char h[PATH_MAX]; if (!getcwd(h, sizeof h)) return NULL;
  const char *g = guest_of_host(h);
  if (!buf) return gh_strdup(g);
  if (size == 0) { guest_set_errno(22); return NULL; }
  if (strlen(g) + 1 > size) { guest_set_errno(34); return NULL; }
  memcpy(buf, g, strlen(g) + 1); return buf;
}
// threads
static void *dsh_pthread_get_stackaddr_np(pthread_t t) {   // Darwin: the stack's highest address
  pthread_attr_t a; void *base = NULL; size_t sz = 0;
  if (pthread_getattr_np(t, &a)) return NULL;
  pthread_attr_getstack(&a, &base, &sz); pthread_attr_destroy(&a); return (char *)base + sz;
}
static size_t dsh_pthread_get_stacksize_np(pthread_t t) {
  pthread_attr_t a; void *base = NULL; size_t sz = 0;
  if (pthread_getattr_np(t, &a)) return 0;
  pthread_attr_getstack(&a, &base, &sz); pthread_attr_destroy(&a); return sz;
}
// dispatch_once_f: the predicate is 0, then ~0 once the function returned (callers test ~0 inline)
void dsh_dispatch_once_f(long *pred, void *ctx, void (*fn)(void *)) {
  long v = 0;
  if (__atomic_load_n(pred, __ATOMIC_ACQUIRE) == ~0L) return;
  if (__atomic_compare_exchange_n(pred, &v, (long)gettid(), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    fn(ctx); __atomic_store_n(pred, ~0L, __ATOMIC_RELEASE); return;
  }
  if (v == (long)gettid()) guest_fail("dispatch_once_f: called again from inside its own initializer (deadlock on the device)");
  while (__atomic_load_n(pred, __ATOMIC_ACQUIRE) != ~0L) sched_yield();
}
// __ulock_wait / __ulock_wake: the kernel's address wait (libc++'s atomic wait). Futex on the low 32 bits.
static int dsh_ulock_wait(uint32_t op, void *addr, uint64_t value, uint32_t timeout_us) {
  struct timespec ts = { timeout_us / 1000000, (timeout_us % 1000000) * 1000 };
  uint32_t cur; memcpy(&cur, addr, 4);
  if (cur != (uint32_t)value) return 0;
  syscall(SYS_futex, addr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, (uint32_t)value, timeout_us ? &ts : NULL, NULL, 0);
  (void)op; return 0;
}
static int dsh_ulock_wake(uint32_t op, void *addr, uint64_t wake_value) {
  (void)wake_value; syscall(SYS_futex, addr, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, (op & 0x100) ? 0x7fffffff : 1, NULL, NULL, 0); return 0;
}
// the default malloc zone: a real malloc_zone_t (<malloc/malloc.h>, version 10) whose entries are the guest heap
static size_t z_size(void *z, const void *p) { (void)z; return gh_contains(p) ? gh_size(p) : 0; }
static void *z_malloc(void *z, size_t n) { (void)z; return gh_malloc(n); }
static void *z_calloc(void *z, size_t a, size_t b) { (void)z; return gh_calloc(a, b); }
static void *z_valloc(void *z, size_t n) { (void)z; return gh_memalign(16384, n); }
static void z_free(void *z, void *p) { (void)z; dsh_free(p); }
static void *z_realloc(void *z, void *p, size_t n) { (void)z; return dsh_realloc(p, n); }
static void z_destroy(void *z) { (void)z; guest_fail("malloc_destroy_zone of the default zone"); }
static void *z_memalign(void *z, size_t a, size_t n) { (void)z; return gh_memalign(a < 16 ? 16 : a, n); }
static void z_free_definite(void *z, void *p, size_t n) { (void)z; (void)n; dsh_free(p); }
static size_t z_pressure(void *z, size_t g) { (void)z; (void)g; return 0; }
static int z_claimed(void *z, void *p) { (void)z; return gh_contains(p); }
static size_t dsh_malloc_good_size(size_t n) { return n < 16 ? 16 : (n + 15) & ~(size_t)15; }
static size_t z_good_size(void *z, size_t n) { (void)z; return dsh_malloc_good_size(n); }
static void *g_introspect[17] = { NULL, (void *)z_good_size };
static void *g_default_zone[25] = {
  NULL, NULL, (void *)z_size, (void *)z_malloc, (void *)z_calloc, (void *)z_valloc, (void *)z_free, (void *)z_realloc, (void *)z_destroy,
  "DefaultMallocZone", NULL, NULL, g_introspect, (void *)10, (void *)z_memalign, (void *)z_free_definite, (void *)z_pressure, (void *)z_claimed };
static void *dsh_malloc_default_zone(void) { return g_default_zone; }
// zones an app creates: copies of the default zone (the guest heap) under their own name; destroying one is a no-op
static void z_destroy_created(void *z) { (void)z; }
static void *dsh_malloc_create_zone(size_t start, unsigned flags) {
  (void)start; (void)flags; void **z = gh_calloc(1, sizeof g_default_zone); memcpy(z, g_default_zone, sizeof g_default_zone);
  z[8] = (void *)z_destroy_created; z[9] = NULL; return z;
}
static void dsh_malloc_destroy_zone(void **z) { if (z == g_default_zone) guest_fail("malloc_destroy_zone of the default zone"); }
static const char *dsh_malloc_get_zone_name(void **z) { return z ? z[9] : NULL; }
static void dsh_malloc_set_zone_name(void **z, const char *n) { if (z && z != g_default_zone) { char *c = gh_malloc(strlen(n ? n : "") + 1); strcpy(c, n ? n : ""); z[9] = c; } }
static void *dsh_malloc_zone_from_ptr(const void *p) { return gh_contains(p) ? g_default_zone : NULL; }
static void *dsh_malloc_zone_malloc(void *z, size_t n) { return z_malloc(z, n); }
static void *dsh_malloc_zone_calloc(void *z, size_t a, size_t b) { return z_calloc(z, a, b); }
static void *dsh_malloc_zone_realloc(void *z, void *p, size_t n) { return z_realloc(z, p, n); }
static void dsh_malloc_zone_free(void *z, void *p) { z_free(z, p); }
static void *dsh_malloc_zone_memalign(void *z, size_t a, size_t n) { return z_memalign(z, a, n); }
// signpost ids (the handles and enablement: libsystem_more.c)
static uint64_t dsh_os_signpost_id_generate(void *log) { (void)log; static _Atomic uint64_t next = 1; return next++; }
static uint64_t dsh_os_signpost_id_make_with_pointer(void *log, const void *ptr) { (void)log; return (uint64_t)(uintptr_t)ptr; }   // as libtrace
static int dsh_memset_s(void *s, size_t smax, int c, size_t n) {   // C11 Annex K: 22 EINVAL / 84 EOVERFLOW (Darwin numbers)
  if (!s) return 22;
  if (n > smax) { memset(s, c, smax); return 84; }
  volatile unsigned char *p = s; while (n--) *p++ = (unsigned char)c; return 0;
}
// the OS version (as the lab's device: iOS 27.2)
#define DEVICE_OS 0x1b0200u
static int dsh_availability_version_check(uint32_t count, const uint32_t *v) {
  for (uint32_t i = 0; i < count; i++) {
    uint32_t platform = v[2 * i], version = v[2 * i + 1];
    if (platform == 0xffffffffu) {
      int found = 0; uint32_t ios = 0;
      for (size_t k = 0; k < sizeof VERSION_SETS / sizeof VERSION_SETS[0]; k++) if (VERSION_SETS[k].set == version) { ios = VERSION_SETS[k].ios; found = 1; break; }
      if (!found) guest_fail("_availability_version_check: version set 0x%08x is not in the runtime's table (native/version_sets.h)", version);
      if (ios > DEVICE_OS) return 0;
    } else if ((platform == 2 || platform == 7) && version > DEVICE_OS) return 0;
  }
  return 1;
}
static int dsh_os_system_version(uint32_t *out) { out[0] = DEVICE_OS >> 16; out[1] = (DEVICE_OS >> 8) & 0xff; out[2] = DEVICE_OS & 0xff; return 0; }
static double dsh_wcstold(const wchar_t *s, wchar_t **e) { return wcstod(s, e); }   // Darwin long double == double

// ======================= table =======================
extern void dv_printf(void), dv_fprintf(void), dv_sprintf(void), dv_snprintf(void), dv_asprintf(void), dv_dprintf(void),
  dv_sprintf_chk(void), dv_snprintf_chk(void), dv_scanf(void), dv_sscanf(void), dv_fscanf(void), dv_open(void),
  dv_openat(void), dv_fcntl(void), dv_syslog(void), dsh_chkstk_darwin(void),
  dsh_setjmp(void), dsh__setjmp(void), dsh_sigsetjmp(void), dsh_longjmp(void), dsh__longjmp(void);
// bionic's fortify entry points have the same signatures as Darwin's
extern void *__memcpy_chk(void *, const void *, size_t, size_t);
extern void *__memmove_chk(void *, const void *, size_t, size_t);
extern void *__memset_chk(void *, int, size_t, size_t);
extern char *__strcpy_chk(char *, const char *, size_t);
extern char *__strcat_chk(char *, const char *, size_t);
extern char *__strncpy_chk(char *, const char *, size_t, size_t);
extern char *__strncat_chk(char *, const char *, size_t, size_t);
extern char *__stpcpy_chk(char *, const char *, size_t);

#define D(n) { "_" #n, (void *)n }
#define S(n, f) { n, (void *)f }
static const host_sym table[] = {
  // stdio (formatted: Darwin-variadic trampolines)
  S("_printf", dv_printf), S("_fprintf", dv_fprintf), S("_sprintf", dv_sprintf), S("_snprintf", dv_snprintf),
  S("_asprintf", dv_asprintf), S("_dprintf", dv_dprintf), S("___sprintf_chk", dv_sprintf_chk), S("___snprintf_chk", dv_snprintf_chk),
  S("_vprintf", dsh_vprintf), S("_vfprintf", dsh_vfprintf), S("_vsprintf", dsh_vsprintf), S("_vsnprintf", dsh_vsnprintf),
  S("_vasprintf", dsh_vasprintf), S("___vsnprintf_chk", dsh_vsnprintf_chk),
  S("_scanf", dv_scanf), S("_sscanf", dv_sscanf), S("_fscanf", dv_fscanf), S("_syslog", dv_syslog),
  S("_puts", dsh_puts), S("_putchar", dsh_putchar), S("_fputs", dsh_fputs), S("_fputc", dsh_fputc), S("_putc", dsh_fputc),
  S("_fwrite", dsh_fwrite), S("_fflush", dsh_fflush), S("_fopen", dsh_fopen), S("_fclose", dsh_fclose), S("_fread", dsh_fread),
  S("_fgets", dsh_fgets), S("_fgetc", dsh_fgetc), S("_getc", dsh_fgetc), S("_getchar", dsh_getchar), S("_fseek", dsh_fseek),
  S("_ftell", dsh_ftell), S("_rewind", dsh_rewind), S("_feof", dsh_feof), S("_ferror", dsh_ferror), S("_fileno", dsh_fileno),
  S("_perror", dsh_perror), S("_setvbuf", dsh_setvbuf), S("_remove", dsh_remove), S("_rename", dsh_rename),
  S("___stdinp", &g_stdinp), S("___stdoutp", &g_stdoutp), S("___stderrp", &g_stderrp),
  // files
  S("_open", dv_open), S("_openat", dv_openat), S("_fcntl", dv_fcntl), D(close), D(read), S("_write", dsh_write), D(lseek),
  D(pread), D(pwrite), D(fsync), D(dup), D(dup2), D(pipe), D(ftruncate), S("_getcwd", dsh_getcwd),
  S("_access", dsh_access), S("_unlink", dsh_unlink), S("_mkdir", dsh_mkdir), S("_rmdir", dsh_rmdir), S("_chdir", dsh_chdir),
  S("_isatty", dsh_isatty), S("_stat", dsh_stat), S("_lstat", dsh_lstat), S("_fstat", dsh_fstat),
  S("_opendir", dsh_opendir), S("_readdir", dsh_readdir), S("_closedir", dsh_closedir),
  // memory and strings
  S("_malloc", dsh_malloc), S("_calloc", dsh_calloc), S("_realloc", dsh_realloc), S("_free", dsh_free), S("_reallocf", dsh_reallocf),
  S("_posix_memalign", dsh_posix_memalign), S("_aligned_alloc", dsh_aligned_alloc), S("_valloc", dsh_valloc), S("_malloc_size", dsh_malloc_size),
  S("_malloc_zone_malloc_with_options", dsh_malloc_zone_malloc_with_options),
  D(memcpy), D(memmove), D(memset), D(memcmp), D(memchr), S("_bzero", dsh_bzero), S("___bzero", dsh_bzero), S("_bcmp", memcmp), S("_bcopy", dsh_bcopy),
  S("_memset_pattern4", dsh_memset_pattern4), S("_memset_pattern8", dsh_memset_pattern8), S("_memset_pattern16", dsh_memset_pattern16),
  D(strlen), D(strnlen), D(strcmp), D(strncmp), D(strcpy), D(strncpy), D(stpcpy), D(strcat), D(strncat), D(strchr), D(strrchr),
  D(strstr), S("_strdup", dsh_strdup), S("_strndup", dsh_strndup), D(strtok), D(strtok_r), D(strspn), D(strcspn), D(strpbrk), D(strcasecmp), D(strncasecmp),
  S("_strerror", dsh_strerror), S("_strerror_r", dsh_strerror_r), D(strlcpy), D(strlcat), D(strsep), D(strcoll), D(strxfrm),
  S("___memcpy_chk", __memcpy_chk), S("___memmove_chk", __memmove_chk), S("___memset_chk", __memset_chk),
  S("___strcpy_chk", __strcpy_chk), S("___strcat_chk", __strcat_chk), S("___strncpy_chk", __strncpy_chk),
  S("___strncat_chk", __strncat_chk), S("___stpcpy_chk", __stpcpy_chk),
  D(atoi), D(atol), D(atoll), D(atof), D(strtol), D(strtoul), D(strtoll), D(strtoull), D(strtod), D(strtof),
  S("_strtold", dsh_strtold), D(abs), D(labs), D(llabs), D(qsort), D(bsearch), D(rand), D(srand), D(random), D(srandom), D(rand_r),
  S("_arc4random", dsh_arc4random), D(arc4random_uniform), D(arc4random_buf),
  D(isalpha), D(isdigit), D(isspace), D(isupper), D(islower), D(isalnum), D(isxdigit), D(ispunct), D(isprint), D(tolower), D(toupper),
  S("___maskrune", dsh_maskrune), S("___tolower", dsh_tolower_r), S("___toupper", dsh_toupper_r), S("__DefaultRuneLocale", g_rune_locale),
  // math (non-variadic, same ABI)
  D(sin), D(cos), D(tan), D(asin), D(acos), D(atan), D(atan2), D(sinh), D(cosh), D(tanh), D(exp), D(exp2), D(log), D(log2), D(log10),
  D(pow), D(sqrt), D(cbrt), D(hypot), D(floor), D(ceil), D(round), D(trunc), D(fmod), D(fabs), D(fmin), D(fmax), D(lround), D(llround),
  D(acosf), D(acoshf), D(asinf), D(asinhf), D(atanf), D(atanhf), D(cbrtf), D(coshf), D(erfcf), D(erff), D(expm1f), D(fdimf),
  D(hypotf), D(jn), D(lgamma_r), D(lgammaf_r), D(log1pf), D(logbf), D(nanf), D(nextafterf), D(remquo), D(remquof), D(sinhf),
  D(tanhf), D(tgammaf),
  D(sinf), D(cosf), D(tanf), D(atan2f), D(sqrtf), D(powf), D(expf), D(logf), D(floorf), D(ceilf), D(roundf), D(fabsf), D(fmodf),
  D(fminf), D(fmaxf), D(modf), D(frexp), D(ldexp), D(nan), D(rint), D(nearbyint), D(remainder), D(copysign), D(expm1), D(log1p),
  S("_sqrtl", dsh_sqrtl), S("_powl", dsh_powl), S("_fabsl", dsh_fabsl),
  // time
  D(time), D(clock), S("_clock_gettime", dsh_clock_gettime), S("_clock_getres", dsh_clock_getres),
  S("_clock_gettime_nsec_np", dsh_clock_gettime_nsec_np), D(gettimeofday), D(localtime_r), D(gmtime_r), D(localtime), D(gmtime),
  D(mktime), D(timegm), D(strftime), D(difftime), D(nanosleep), D(usleep), D(sleep), D(tzset),
  S("_mach_absolute_time", dsh_mach_absolute_time), S("_mach_continuous_time", dsh_mach_absolute_time),
  S("_mach_timebase_info", dsh_mach_timebase_info),
  // process
  S("_exit", dsh_exit), S("__exit", dsh__exit), S("__Exit", dsh__exit),
  S("_abort_with_reason", dsh_abort_with_reason), S("_abort_with_payload", dsh_abort_with_payload),
  S("_os_fault_with_payload", dsh_os_fault_with_payload), S("_issetugid", dsh_issetugid),
  S("_os_variant_has_internal_diagnostics", dsh_os_variant_false), S("_os_variant_allows_internal_security_policies", dsh_os_variant_false),
  S("_os_variant_has_internal_content", dsh_os_variant_false), S("_os_variant_has_internal_ui", dsh_os_variant_false),
  S("_backtrace", dsh_backtrace), S("_backtrace_symbols", dsh_backtrace_symbols), S("_backtrace_symbols_fd", dsh_backtrace_symbols_fd),
  S("_mach_error_string", dsh_mach_error_string), S("_mach_task_self_", &g_mach_task_self),
  S("_vm_allocate", dsh_vm_allocate),
  S("___divti3", __divti3), S("___modti3", __modti3), S("___udivti3", __udivti3), S("___umodti3", __umodti3),
  S("_environ", &guest_environ), S("___progname", &g_progname_var),
  S("_fseeko", dsh_fseeko), S("_ftello", dsh_ftello), S("_setbuf", dsh_setbuf), S("_ungetc", dsh_ungetc), S("_getline", dsh_getline),
  S("_flockfile", dsh_flockfile), S("_funlockfile", dsh_funlockfile),
  S("_link", dsh_link), S("_symlink", dsh_symlink), S("_readlink", dsh_readlink), S("_truncate", dsh_truncate), D(fchmod),
  S("_unlinkat", dsh_unlinkat), S("_renameat", dsh_renameat), S("_renamex_np", dsh_renamex_np), S("_renameatx_np", dsh_renameatx_np), S("_mkdirat", dsh_mkdirat), S("_linkat", dsh_linkat), S("_symlinkat", dsh_symlinkat), S("_readlinkat", dsh_readlinkat), S("_faccessat", dsh_faccessat), S("_fchownat", dsh_fchownat), S("_fstatat", dsh_fstatat), S("_getattrlist", dsh_getattrlist), S("_fgetattrlist", dsh_fgetattrlist), S("_getattrlistat", dsh_getattrlistat), S("_setattrlist", dsh_setattrlist), S("_fsetattrlist", dsh_fsetattrlist), S("_setattrlistat", dsh_setattrlistat), S("_fchmodat", dsh_fchmodat), S("_utimensat", dsh_utimensat), S("_fdopendir", dsh_fdopendir),
  S("_realpath", dsh_realpath), S("_realpath$DARWIN_EXTSN", dsh_realpath),
  S("_pthread_get_stackaddr_np", dsh_pthread_get_stackaddr_np), S("_pthread_get_stacksize_np", dsh_pthread_get_stacksize_np),
  S("_dispatch_once_f", dsh_dispatch_once_f), S("___ulock_wait", dsh_ulock_wait), S("___ulock_wake", dsh_ulock_wake),
  S("_malloc_default_zone", dsh_malloc_default_zone), S("_malloc_zone_from_ptr", dsh_malloc_zone_from_ptr), S("_malloc_good_size", dsh_malloc_good_size),
  S("_malloc_zone_malloc", dsh_malloc_zone_malloc), S("_malloc_zone_calloc", dsh_malloc_zone_calloc), S("_malloc_zone_realloc", dsh_malloc_zone_realloc),
  S("_malloc_zone_free", dsh_malloc_zone_free), S("_malloc_zone_memalign", dsh_malloc_zone_memalign),
  S("_malloc_create_zone", dsh_malloc_create_zone), S("_malloc_destroy_zone", dsh_malloc_destroy_zone), S("_malloc_get_zone_name", dsh_malloc_get_zone_name), S("_malloc_set_zone_name", dsh_malloc_set_zone_name), S("_os_signpost_id_make_with_pointer", dsh_os_signpost_id_make_with_pointer), S("_memset_s", dsh_memset_s), S("_os_signpost_id_generate", dsh_os_signpost_id_generate),

  S("__availability_version_check", dsh_availability_version_check), S("_os_system_version_get_current_version", dsh_os_system_version),
  D(exp2f), D(log10f), D(log2f), D(remainderf),
  D(wcslen), D(wmemchr), D(wmemcmp), D(wcstol), D(wcstoll), D(wcstoul), D(wcstoull), D(wcstod), D(wcstof), S("_wcstold", dsh_wcstold), S("_vm_deallocate", dsh_vm_deallocate), S("_abort", dsh_abort), S("_atexit", dsh_atexit), S("___cxa_atexit", dsh_cxa_atexit),
  S("___stack_chk_fail", dsh_stack_chk_fail), S("___stack_chk_guard", &g_stack_chk_guard), S("___assert_rtn", dsh_assert_rtn),
  S("_setjmp", dsh_setjmp), S("__setjmp", dsh__setjmp), S("_sigsetjmp", dsh_sigsetjmp),
  S("_longjmp", dsh_longjmp), S("__longjmp", dsh__longjmp), S("_siglongjmp", dsh_longjmp),
  S("___chkstk_darwin", dsh_chkstk_darwin), S("_dyld_stub_binder", dsh_dyld_stub_binder), S("__tlv_bootstrap", dsh_tlv_thunk),
  S("_getenv", guest_getenv), D(getpid), D(getppid), S("_sysconf", dsh_sysconf), S("_getpagesize", dsh_getpagesize),
  S("___error", dsh_error), S("__NSGetExecutablePath", dsh_NSGetExecutablePath),
  // pthreads
  S("_pthread_create", dsh_pthread_create), S("_pthread_join", dsh_pthread_join), D(pthread_detach), D(pthread_self), D(pthread_equal), D(pthread_exit),
  S("_pthread_mutex_init", dsh_mutex_init), S("_pthread_mutex_lock", dsh_mutex_lock), S("_pthread_mutex_trylock", dsh_mutex_trylock),
  S("_pthread_mutex_unlock", dsh_mutex_unlock), S("_pthread_mutex_destroy", dsh_mutex_destroy),
  S("_pthread_mutexattr_init", dsh_mutexattr_init), S("_pthread_mutexattr_settype", dsh_mutexattr_settype),
  S("_pthread_mutexattr_destroy", dsh_mutexattr_destroy),
  S("_pthread_cond_init", dsh_cond_init), S("_pthread_cond_wait", dsh_cond_wait), S("_pthread_cond_timedwait", dsh_cond_timedwait),
  S("_pthread_cond_signal", dsh_cond_signal), S("_pthread_cond_broadcast", dsh_cond_broadcast), S("_pthread_cond_destroy", dsh_cond_destroy),
  S("_pthread_once", dsh_once), S("_pthread_attr_init", dsh_attr_init), S("_pthread_attr_destroy", dsh_attr_destroy),
  S("_pthread_attr_setdetachstate", dsh_attr_setdetachstate), S("_pthread_attr_setstacksize", dsh_attr_setstacksize),
  S("_pthread_attr_getstacksize", dsh_attr_getstacksize),
  S("_pthread_threadid_np", dsh_pthread_threadid_np),
  S("_sched_yield", dsh_sched_yield),
};

size_t host_symbol_count(void) {
  extern const host_sym dyld_table[], platform_table[], locale_table[], dispatch_table[];
  size_t n = sizeof table / sizeof table[0];
  for (const host_sym *t = dispatch_table; t->name; t++) n++;
  extern const host_sym more_table[], mach_table[], socket_table[]; for (const host_sym *t = more_table; t->name; t++) n++;
  for (const host_sym *t = socket_table; t->name; t++) n++;
  { extern const host_sym simd_table[], signal_table[], swiftui_table[]; for (const host_sym *t = simd_table; t->name; t++) n++; for (const host_sym *t = signal_table; t->name; t++) n++; for (const host_sym *t = swiftui_table; t->name; t++) n++; extern const host_sym uikit_table[]; for (const host_sym *t = uikit_table; t->name; t++) n++; }
  for (const host_sym *t = mach_table; t->name; t++) n++;
  for (const host_sym *t = locale_table; t->name; t++) n++;
  for (const host_sym *t = dyld_table; t->name; t++) n++;
  for (const host_sym *t = platform_table; t->name; t++) n++;
  return n;
}
extern const host_sym dyld_table[], platform_table[], locale_table[], dispatch_table[], more_table[], mach_table[], socket_table[], simd_table[], signal_table[], swiftui_table[];
const char *guest_root_dir(void) { return g_root; }
void *host_lookup(const char *name) {
  for (const host_sym *t = mach_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (const host_sym *t = more_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (const host_sym *t = socket_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (const host_sym *t = simd_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (const host_sym *t = signal_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  if (!strncmp(name, "_swiftui_host_", 14)) for (const host_sym *t = swiftui_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  if (!strncmp(name, "_uikit_host_", 12)) { extern const host_sym uikit_table[]; for (const host_sym *t = uikit_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr; }
  if (name[1] == 'O') { void *c = os_class_symbol(name); if (c) return c; }   // _OBJC_CLASS_$_OS_*: os_objects.c
  for (const host_sym *t = dispatch_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (const host_sym *t = locale_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) if (!strcmp(table[i].name, name)) return table[i].addr;
  for (const host_sym *t = dyld_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  for (const host_sym *t = platform_table; t->name; t++) if (!strcmp(t->name, name)) return t->addr;
  return NULL;
}
// The app's container, as iOS lays it out (and the ios-browser-lab's runner): a data container whose path is HOME
// (/private/var/mobile/Containers/Data/Application/<uuid>: Documents, Library/Caches, Library/Preferences, tmp = TMPDIR) and the
// bundle (/private/var/containers/Bundle/Application/<uuid>/<Name>.app/<Name>, the executable's path and argv[0]). /var is a
// link to /private/var, as on the device. The uuids are fixed per app name, so the container persists between runs.
static void mkdirs(const char *p) {
  char b[1024]; snprintf(b, sizeof b, "%s", p);
  for (char *s = b + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(b, 0755); *s = '/'; }
  mkdir(b, 0755);
}
static void uuid_for(const char *name, const char *salt, char *out) {
  uint64_t h1 = 1469598103934665603ull, h2 = 1099511628211ull ^ 0x9e3779b97f4a7c15ull;
  for (const char *s = salt; *s; s++) { h1 = (h1 ^ (uint8_t)*s) * 1099511628211ull; h2 = (h2 ^ (uint8_t)*s) * 0x100000001b3ull; }
  for (const char *s = name; *s; s++) { h1 = (h1 ^ (uint8_t)*s) * 1099511628211ull; h2 = (h2 ^ (uint8_t)*s) * 0x100000001b3ull + 7; }
  snprintf(out, 37, "%08X-%04X-4%03X-%04X-%012llX", (unsigned)(h1 >> 32), (unsigned)(h1 >> 16) & 0xffff, (unsigned)h1 & 0xfff,
           0x8000 | ((unsigned)(h2 >> 48) & 0x3fff), (unsigned long long)(h2 & 0xffffffffffffull));
}
const char *g_bundle_src;
static void copy_tree(const char *from, const char *to) {   // files, directories and links, as the bundle holds them
  struct stat st; if (lstat(from, &st)) return;
  if (S_ISLNK(st.st_mode)) { char t[1024]; ssize_t l = readlink(from, t, sizeof t - 1); if (l > 0) { t[l] = 0; unlink(to); symlink(t, to); } return; }
  if (S_ISDIR(st.st_mode)) {
    mkdirs(to); DIR *d = opendir(from); if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      char a[1024], c[1024]; snprintf(a, sizeof a, "%s/%s", from, e->d_name); snprintf(c, sizeof c, "%s/%s", to, e->d_name); copy_tree(a, c);
    }
    closedir(d); return;
  }
  FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL; char buf[65536]; size_t n;
  if (out) { while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out); fclose(out); chmod(to, st.st_mode & 0777); }
  if (in) fclose(in);
}
const char *guest_container_prepare(const char *app, const uint8_t *exe, size_t len) {
  static char vp[600];
  char du[40], bu[40], b[1024]; uuid_for(app, "data", du); uuid_for(app, "bundle", bu);
  char home[300]; snprintf(home, sizeof home, "/private/var/mobile/Containers/Data/Application/%s", du);
  snprintf(g_env_home, sizeof g_env_home, "HOME=%s", home); snprintf(g_env_tmp, sizeof g_env_tmp, "TMPDIR=%s/tmp/", home);
  snprintf(g_env_cfhome, sizeof g_env_cfhome, "CFFIXED_USER_HOME=%s", home);
  snprintf(vp, sizeof vp, "/private/var/containers/Bundle/Application/%s/%s.app/%s", bu, app, app);
  if (!g_root[0]) return vp;
  const char *sub[] = { "Documents", "Library/Caches", "Library/Preferences", "tmp" };
  for (int i = 0; i < 4; i++) { char p[600]; snprintf(p, sizeof p, "%s/%s", home, sub[i]); mkdirs(vpath(p, b, sizeof b)); }
  snprintf(b, sizeof b, "%s/var", g_root); symlink("private/var", b);   // /var -> /private/var
  snprintf(b, sizeof b, "%s/private/tmp", g_root); mkdirs(b);
  snprintf(b, sizeof b, "%s/tmp", g_root); symlink("private/tmp", b);   // /tmp -> /private/tmp
  char d[600]; snprintf(d, sizeof d, "%s", vp); *strrchr(d, '/') = 0; mkdirs(vpath(d, b, sizeof b));
  if (g_bundle_src) { char appdir[600]; snprintf(appdir, sizeof appdir, "%s", vp); *strrchr(appdir, '/') = 0; copy_tree(g_bundle_src, vpath(appdir, b, sizeof b)); }
  FILE *f = fopen(vpath(vp, b, sizeof b), "wb"); if (f) { fwrite(exe, 1, len, f); fclose(f); chmod(b, 0755); }   // the executable, readable at its own path
  snprintf(g_exe_vpath, sizeof g_exe_vpath, "%s", vp);
  g_progname_var = (char *)strrchr(vp, '/') + 1;
  return vp;
}
void libsystem_init(const char *sandbox_root, const char *exe_vpath) {
  if (!g_env_initial[0]) memcpy(g_env_initial, g_env_store, sizeof g_env_initial);
  memcpy(g_env_store, g_env_initial, sizeof g_env_initial); guest_environ = g_env_store;   // a run starts from the device's environment
  setenv("TZ", "UTC", 1); tzset();
  umask(022);   // the file-creation mask an iOS app starts with   // the device's time zone (device identity: UTC, no /etc/localtime), never the Android host's
  snprintf(g_root, sizeof g_root, "%s", sandbox_root ? sandbox_root : "");
  snprintf(g_exe_vpath, sizeof g_exe_vpath, "%s", exe_vpath ? exe_vpath : "/var/containers/Bundle/Application/app/app");
  if (!g_stack_chk_guard) arc4random_buf(&g_stack_chk_guard, sizeof g_stack_chk_guard);
  rune_init();
  extern void locale_init(void); locale_init();
  if (exe_vpath) { const char *sl = strrchr(exe_vpath, '/'); g_progname_var = (char *)(sl ? sl + 1 : exe_vpath); }
  natexit = 0;
}

uint64_t guest_mach_absolute_time(void) { return dsh_mach_absolute_time(); }
