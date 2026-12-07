// More of libSystem at the symbol boundary: what CoreFoundation and Foundation reach on their way up (device identity,
// users, uuid, OSAtomic, os_log handles, sysctl, Mach-O section lookup, mmap, ...). Values come from the ios-browser-lab's
// one device identity (macho/libsystem/device.js), never from the Android device. What is not here fails by name.
#define _GNU_SOURCE
#include "runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <wchar.h>

#define DEV_UID 501
#define DEV_GID 501
#define DEV_NCPU 4
#define DEV_MEM (4ULL << 30)
#define DEV_PAGE 16384

extern const char *guest_vpath(const char *p, char *buf, size_t n);
extern char *guest_getenv(const char *n);
extern ssize_t guest_write(int fd, const void *p, size_t n);

// ---------------- identity ----------------
static unsigned m_getuid(void) { return DEV_UID; }
static unsigned m_getgid(void) { return DEV_GID; }
static int m_gethostname(char *b, size_t n) { if (n < 10) { guest_set_errno(63); return -1; } strcpy(b, "localhost"); return 0; }   // ENAMETOOLONG (Darwin 63)
extern char *g_progname_var_ptr(void);
static const char *m_getprogname(void) { return g_progname_var_ptr(); }
struct d_utsname { char sysname[256], nodename[256], release[256], version[256], machine[256]; };
static int m_uname(struct d_utsname *u) {
  memset(u, 0, sizeof *u);
  strcpy(u->sysname, "Darwin"); strcpy(u->nodename, "localhost"); strcpy(u->release, "27.2.0");
  strcpy(u->version, "Darwin Kernel Version 27.2.0 (iOS Browser Lab virtual device)"); strcpy(u->machine, "iPhone");
  return 0;
}
// struct passwd (Darwin): the account every App Store app runs under
struct d_passwd { char *pw_name, *pw_passwd; uint32_t pw_uid, pw_gid; long pw_change; char *pw_class, *pw_gecos, *pw_dir, *pw_shell; long pw_expire; };
struct d_group { char *gr_name, *gr_passwd; uint32_t gr_gid; char **gr_mem; };
static struct d_passwd g_pw = { "mobile", "*", DEV_UID, DEV_GID, 0, "", "Mobile User", "/var/mobile", "/bin/sh", 0 };
static char *g_gr_mem[] = { NULL };
static struct d_group g_gr = { "mobile", "*", DEV_GID, g_gr_mem };
static struct d_passwd *m_getpwuid(unsigned uid) { return uid == DEV_UID ? &g_pw : NULL; }
static struct d_passwd *m_getpwnam(const char *n) { return n && !strcmp(n, "mobile") ? &g_pw : NULL; }
static int copy_pw(struct d_passwd *out, char *buf, size_t n, struct d_passwd **res) {
  const char *f[] = { g_pw.pw_name, g_pw.pw_passwd, g_pw.pw_class, g_pw.pw_gecos, g_pw.pw_dir, g_pw.pw_shell };
  char **to[] = { &out->pw_name, &out->pw_passwd, &out->pw_class, &out->pw_gecos, &out->pw_dir, &out->pw_shell };
  *out = g_pw; size_t used = 0;
  for (int i = 0; i < 6; i++) { size_t l = strlen(f[i]) + 1; if (used + l > n) { *res = NULL; return 34; } memcpy(buf + used, f[i], l); *to[i] = buf + used; used += l; }   // ERANGE
  *res = out; return 0;
}
static int m_getpwuid_r(unsigned uid, struct d_passwd *pw, char *buf, size_t n, struct d_passwd **res) { if (uid != DEV_UID) { *res = NULL; return 0; } return copy_pw(pw, buf, n, res); }
static int m_getpwnam_r(const char *nm, struct d_passwd *pw, char *buf, size_t n, struct d_passwd **res) { if (!nm || strcmp(nm, "mobile")) { *res = NULL; return 0; } return copy_pw(pw, buf, n, res); }
static int copy_gr(struct d_group *out, char *buf, size_t n, struct d_group **res) {
  size_t a = strlen(g_gr.gr_name) + 1, b = 2, need = a + b + 16;
  if (n < need) { *res = NULL; return 34; }
  char *p = buf; memcpy(p, g_gr.gr_name, a); out->gr_name = p; p += a; memcpy(p, "*", 2); out->gr_passwd = p; p += 2;
  uintptr_t al = ((uintptr_t)p + 7) & ~(uintptr_t)7; char **mem = (char **)al; mem[0] = NULL; out->gr_mem = mem; out->gr_gid = DEV_GID;
  *res = out; return 0;
}
static int m_getgrgid_r(unsigned gid, struct d_group *g, char *buf, size_t n, struct d_group **res) { if (gid != DEV_GID) { *res = NULL; return 0; } return copy_gr(g, buf, n, res); }
static int m_getgrnam_r(const char *nm, struct d_group *g, char *buf, size_t n, struct d_group **res) { if (!nm || strcmp(nm, "mobile")) { *res = NULL; return 0; } return copy_gr(g, buf, n, res); }
static struct d_group *m_getgrgid(unsigned gid) { return gid == DEV_GID ? &g_gr : NULL; }
static int m_pthread_getugid_np(unsigned *uid, unsigned *gid) { (void)uid; (void)gid; return 3; }   // ESRCH: no per-thread identity (as Darwin)

// confstr: the per-user directories CoreFoundation and NSTemporaryDirectory read
static size_t m_confstr(int name, char *buf, size_t n) {
  const char *v = NULL; char tmp[512];
  if (name == 65537) { const char *t = guest_getenv("TMPDIR"); v = t ? t : "/tmp/"; }   // _CS_DARWIN_USER_TEMP_DIR
  else if (name == 65538) { const char *h = guest_getenv("HOME"); snprintf(tmp, sizeof tmp, "%s/Library/Caches/", h ? h : ""); v = tmp; }   // _CS_DARWIN_USER_CACHE_DIR
  else if (name == 65536) { const char *h = guest_getenv("HOME"); snprintf(tmp, sizeof tmp, "%s/", h ? h : ""); v = tmp; }   // _CS_DARWIN_USER_DIR
  else if (name == 1) v = "/usr/bin:/bin:/usr/sbin:/sbin";   // _CS_PATH
  else guest_fail("confstr(%d): this name is not provided by the runtime", name);
  size_t l = strlen(v) + 1;
  if (buf && n) { snprintf(buf, n, "%s", v); }
  return l;
}

// ---------------- sysctl ----------------
static int put(void *old, size_t *oldlen, const void *v, size_t l) {
  if (!oldlen) return 0;
  if (!old) { *oldlen = l; return 0; }
  if (*oldlen < l) { *oldlen = l; errno = 12; return -1; }   // ENOMEM
  memcpy(old, v, l); *oldlen = l; return 0;
}
static int put_str(void *old, size_t *oldlen, const char *s) { return put(old, oldlen, s, strlen(s) + 1); }
static int put_i32(void *old, size_t *oldlen, int32_t v) { return put(old, oldlen, &v, 4); }
static int put_i64(void *old, size_t *oldlen, int64_t v) { return put(old, oldlen, &v, 8); }
static int sysctl_named(const char *n, void *old, size_t *oldlen, const void *nw, size_t nwl) {
  if (nw && nwl) guest_fail("sysctlbyname(\"%s\") with a new value: setting kernel state is not provided", n);
  if (!strcmp(n, "hw.ncpu") || !strcmp(n, "hw.activecpu") || !strcmp(n, "hw.physicalcpu") || !strcmp(n, "hw.logicalcpu")
      || !strcmp(n, "hw.physicalcpu_max") || !strcmp(n, "hw.logicalcpu_max")) return put_i32(old, oldlen, DEV_NCPU);
  if (!strcmp(n, "hw.memsize")) return put_i64(old, oldlen, (int64_t)DEV_MEM);
  if (!strcmp(n, "hw.pagesize")) return put_i64(old, oldlen, DEV_PAGE);
  if (!strcmp(n, "hw.memsize_usable")) return put_i64(old, oldlen, (int64_t)(DEV_MEM - (256ULL << 20)));
  if (!strcmp(n, "hw.physmem")) return put_i32(old, oldlen, (int32_t)(uint32_t)(DEV_MEM - (256ULL << 20)));   // its low 32 bits
  if (!strcmp(n, "hw.machine") || !strcmp(n, "hw.model")) return put_str(old, oldlen, "iPhone");
  if (!strcmp(n, "kern.osversion")) return put_str(old, oldlen, "24B0LAB");
  if (!strcmp(n, "kern.osrelease")) return put_str(old, oldlen, "27.2.0");
  if (!strcmp(n, "kern.osproductversion")) return put_str(old, oldlen, "27.2");
  if (!strcmp(n, "kern.ostype")) return put_str(old, oldlen, "Darwin");
  if (!strcmp(n, "kern.version")) return put_str(old, oldlen, "Darwin Kernel Version 27.2.0 (iOS Browser Lab virtual device)");
  if (!strcmp(n, "kern.hostname")) return put_str(old, oldlen, "localhost");
  if (!strcmp(n, "kern.maxfilesperproc") || !strcmp(n, "kern.maxfiles")) {   // the device's real descriptor limit (this process's hard RLIMIT_NOFILE)
    struct rlimit rl; int v = getrlimit(RLIMIT_NOFILE, &rl) ? 1024 : (int)(rl.rlim_max > 0x7fffffff ? 0x7fffffff : rl.rlim_max);
    return put(old, oldlen, &v, sizeof v);
  }
  if (!strcmp(n, "hw.tbfrequency")) return put_i64(old, oldlen, 24000000);
  if (!strcmp(n, "hw.cpufrequency")) return put_i64(old, oldlen, 2400000000LL);
  if (!strcmp(n, "kern.boottime")) {
    struct timespec up; clock_gettime(CLOCK_BOOTTIME, &up); struct timeval now; gettimeofday(&now, NULL);
    int64_t tv[2] = { now.tv_sec - up.tv_sec, 0 }; return put(old, oldlen, tv, 16);
  }
  guest_fail("sysctlbyname(\"%s\"): this name is not provided by the runtime", n);
}
static int m_sysctlbyname(const char *n, void *old, size_t *oldlen, const void *nw, size_t nwl) { return sysctl_named(n, old, oldlen, nw, nwl); }
static int m_sysctl(const int *mib, unsigned cnt, void *old, size_t *oldlen, const void *nw, size_t nwl) {
  if (cnt == 2 && mib[0] == 6) {   // CTL_HW
    switch (mib[1]) { case 3: return sysctl_named("hw.ncpu", old, oldlen, nw, nwl); case 1: return sysctl_named("hw.machine", old, oldlen, nw, nwl);
      case 2: return sysctl_named("hw.model", old, oldlen, nw, nwl); case 7: return put_i32(old, oldlen, DEV_PAGE); case 24: return sysctl_named("hw.memsize", old, oldlen, nw, nwl);
      case 25: return sysctl_named("hw.activecpu", old, oldlen, nw, nwl); }
  }
  if (cnt == 2 && mib[0] == 1) {   // CTL_KERN
    switch (mib[1]) { case 1: return sysctl_named("kern.ostype", old, oldlen, nw, nwl); case 2: return sysctl_named("kern.osrelease", old, oldlen, nw, nwl);
      case 4: return sysctl_named("kern.version", old, oldlen, nw, nwl); case 10: return sysctl_named("kern.hostname", old, oldlen, nw, nwl);
      case 21: return sysctl_named("kern.boottime", old, oldlen, nw, nwl); case 7: return sysctl_named("kern.maxfiles", old, oldlen, nw, nwl); case 29: return sysctl_named("kern.maxfilesperproc", old, oldlen, nw, nwl); case 65: return sysctl_named("kern.osversion", old, oldlen, nw, nwl); }
  }
  if (cnt == 4 && mib[0] == 1 && mib[1] == 14 && mib[2] == 1 && mib[3] == getpid()) {   // KERN_PROC / KERN_PROC_PID, this process
    // struct kinfo_proc (648 bytes): this process, running, not traced (no debugger: P_TRACED clear); uid/gid the device user's
    uint8_t k[648]; memset(k, 0, sizeof k);
    int32_t pid = getpid(); memcpy(k + 40, &pid, 4); k[36] = 2;   // kp_proc.p_pid, p_stat SRUN
    uint32_t uid = DEV_UID; memcpy(k + 0x1a8 + 0x58, &uid, 4);   // kp_eproc.e_ucred.cr_uid (informational)
    return put(old, oldlen, k, sizeof k);
  }
  char m[128] = ""; for (unsigned i = 0; i < cnt && i < 8; i++) snprintf(m + strlen(m), sizeof m - strlen(m), "%s%d", i ? "." : "", mib[i]);
  guest_fail("sysctl({%s}): this MIB is not provided by the runtime", m);
}

// gethostuuid: the device identity's fixed host UUID
static int m_gethostuuid(uint8_t *u, const struct timespec *wait) { (void)wait; static const uint8_t h[16] = { 0x4C,0x41,0x42,0x30, 0,0, 0x40,0, 0x80,0, 0,0,0,0,0,1 }; memcpy(u, h, 16); return 0; }
// nl_langinfo: CODESET (0) of the current locale; Darwin's other item numbers fail by name
extern void *host_lookup(const char *name);
static const char *m_nl_langinfo(int item) {
  if (item == 0) { int (*mb)(void) = (int (*)(void))host_lookup("____mb_cur_max"); return mb && mb() == 4 ? "UTF-8" : "US-ASCII"; }
  guest_fail("nl_langinfo(%d): only CODESET is provided by the runtime", item);
}
// extended attributes: Darwin's names live in Linux's user namespace; XATTR_NOFOLLOW (1); ENOATTR is 93 on Darwin
#include <sys/xattr.h>
static const char *xname(const char *n, char *b, size_t l) { snprintf(b, l, "user.%s", n); return b; }
static ssize_t xr(ssize_t r) { if (r < 0 && errno == ENODATA) guest_set_errno(93); return r; }   // ENOATTR (Darwin 93); the rest translate
static ssize_t m_getxattr(const char *p, const char *n, void *v, size_t sz, uint32_t pos, int opt) {
  char b[1024], nb[300]; if (pos) guest_fail("getxattr with a position (resource forks) is not provided");
  const char *hp = guest_vpath(p, b, sizeof b); return xr(opt & 1 ? lgetxattr(hp, xname(n, nb, sizeof nb), v, sz) : getxattr(hp, xname(n, nb, sizeof nb), v, sz));
}
static ssize_t m_fgetxattr(int fd, const char *n, void *v, size_t sz, uint32_t pos, int opt) { (void)opt; char nb[300]; if (pos) guest_fail("fgetxattr with a position is not provided"); return xr(fgetxattr(fd, xname(n, nb, sizeof nb), v, sz)); }
static int xflags(int opt) { return (opt & 2 ? XATTR_CREATE : 0) | (opt & 4 ? XATTR_REPLACE : 0); }   // Darwin XATTR_CREATE 2, XATTR_REPLACE 4
static int m_setxattr(const char *p, const char *n, const void *v, size_t sz, uint32_t pos, int opt) {
  char b[1024], nb[300]; if (pos) guest_fail("setxattr with a position is not provided");
  const char *hp = guest_vpath(p, b, sizeof b); return (int)xr(opt & 1 ? lsetxattr(hp, xname(n, nb, sizeof nb), v, sz, xflags(opt)) : setxattr(hp, xname(n, nb, sizeof nb), v, sz, xflags(opt)));
}
static int m_fsetxattr(int fd, const char *n, const void *v, size_t sz, uint32_t pos, int opt) { char nb[300]; if (pos) guest_fail("fsetxattr with a position is not provided"); return (int)xr(fsetxattr(fd, xname(n, nb, sizeof nb), v, sz, xflags(opt))); }
static int m_removexattr(const char *p, const char *n, int opt) { char b[1024], nb[300]; const char *hp = guest_vpath(p, b, sizeof b); return (int)xr(opt & 1 ? lremovexattr(hp, xname(n, nb, sizeof nb)) : removexattr(hp, xname(n, nb, sizeof nb))); }
static int m_fremovexattr(int fd, const char *n, int opt) { (void)opt; char nb[300]; return (int)xr(fremovexattr(fd, xname(n, nb, sizeof nb))); }
static ssize_t strip_user(char *buf, ssize_t r, size_t sz) {   // "user.a\0user.b\0" -> "a\0b\0" (names outside user. are not the app's)
  if (r <= 0 || !buf) return r > 0 ? r : r;
  char *tmp = malloc((size_t)r); memcpy(tmp, buf, (size_t)r); ssize_t o = 0;
  for (ssize_t i = 0; i < r;) { size_t l = strlen(tmp + i); if (!strncmp(tmp + i, "user.", 5) && strncmp(tmp + i, "user.iosnative.", 15)) { memcpy(buf + o, tmp + i + 5, l - 4); o += (ssize_t)l - 4; } i += (ssize_t)l + 1; }
  free(tmp); (void)sz; return o;
}
static ssize_t m_listxattr(const char *p, char *buf, size_t sz, int opt) {
  char b[1024]; const char *hp = guest_vpath(p, b, sizeof b);
  ssize_t r = xr(opt & 1 ? llistxattr(hp, buf, sz) : listxattr(hp, buf, sz));
  if (r > 0 && !buf) { char *t = malloc((size_t)r); ssize_t r2 = opt & 1 ? llistxattr(hp, t, (size_t)r) : listxattr(hp, t, (size_t)r); r = strip_user(t, r2, (size_t)r); free(t); return r; }
  return strip_user(buf, r, sz);
}
static ssize_t m_flistxattr(int fd, char *buf, size_t sz, int opt) {
  (void)opt; ssize_t r = xr(flistxattr(fd, buf, sz));
  if (r > 0 && !buf) { char *t = malloc((size_t)r); r = strip_user(t, flistxattr(fd, t, (size_t)r), (size_t)r); free(t); return r; }
  return strip_user(buf, r, sz);
}

// ---------------- uuid (libSystem's uuid_*) ----------------
typedef uint8_t uuid_b[16];
static void m_uuid_generate_random(uuid_b u) { arc4random_buf(u, 16); u[6] = (u[6] & 0x0f) | 0x40; u[8] = (u[8] & 0x3f) | 0x80; }
static void m_uuid_clear(uuid_b u) { memset(u, 0, 16); }
static void m_uuid_copy(uuid_b d, const uuid_b s) { memcpy(d, s, 16); }
static int m_uuid_compare(const uuid_b a, const uuid_b b) { return memcmp(a, b, 16); }
static int m_uuid_is_null(const uuid_b u) { for (int i = 0; i < 16; i++) if (u[i]) return 0; return 1; }
static int m_uuid_parse(const char *s, uuid_b u) {
  if (strlen(s) != 36) return -1;
  for (int i = 0, j = 0; i < 36; i++) {
    if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return -1; continue; }
    int hi, lo; char c = s[i], d = s[i + 1];
    hi = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
    lo = d >= '0' && d <= '9' ? d - '0' : (d | 32) >= 'a' && (d | 32) <= 'f' ? (d | 32) - 'a' + 10 : -1;
    if (hi < 0 || lo < 0) return -1;
    u[j++] = (uint8_t)(hi << 4 | lo); i++;
  }
  return 0;
}
static void unparse(const uuid_b u, char *out, int upper) {
  const char *x = upper ? "0123456789ABCDEF" : "0123456789abcdef"; char *p = out;
  for (int i = 0; i < 16; i++) { if (i == 4 || i == 6 || i == 8 || i == 10) *p++ = '-'; *p++ = x[u[i] >> 4]; *p++ = x[u[i] & 15]; }
  *p = 0;
}
static void m_uuid_unparse_lower(const uuid_b u, char *o) { unparse(u, o, 0); }
static void m_uuid_unparse_upper(const uuid_b u, char *o) { unparse(u, o, 1); }

// ---------------- OSAtomic / OSSpinLock (deprecated, still imported) ----------------
static int32_t m_OSAtomicAdd32(int32_t v, volatile int32_t *p) { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
static int32_t m_OSAtomicIncrement32(volatile int32_t *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int32_t m_OSAtomicDecrement32(volatile int32_t *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int64_t m_OSAtomicAdd64(int64_t v, volatile int64_t *p) { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
static int64_t m_OSAtomicIncrement64(volatile int64_t *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int64_t m_OSAtomicDecrement64(volatile int64_t *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int m_OSAtomicCAS32(int32_t o, int32_t n, volatile int32_t *p) { return __atomic_compare_exchange_n(p, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
static int m_OSAtomicCAS64(int64_t o, int64_t n, volatile int64_t *p) { return __atomic_compare_exchange_n(p, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
static int m_OSAtomicCASPtr(void *o, void *n, void *volatile *p) { return __atomic_compare_exchange_n(p, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
static int32_t m_OSAtomicOr32(uint32_t v, volatile uint32_t *p) { return (int32_t)__atomic_or_fetch(p, v, __ATOMIC_SEQ_CST); }
static int32_t m_OSAtomicAnd32(uint32_t v, volatile uint32_t *p) { return (int32_t)__atomic_and_fetch(p, v, __ATOMIC_SEQ_CST); }
static void m_OSMemoryBarrier(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static int m_OSSpinLockTry(volatile int32_t *l) { int32_t z = 0; return __atomic_compare_exchange_n(l, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); }
static void m_OSSpinLockLock(volatile int32_t *l) { while (!m_OSSpinLockTry(l)) sched_yield(); }
static void m_OSSpinLockUnlock(volatile int32_t *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

// ---------------- os_log handles ----------------
// A handle is an Objective-C object of class OS_os_log carrying its subsystem's configuration, as the lab's libsystem/oslog.js: the subsystems the
// device's logging profile turns off (device.js `logging`: com.apple.swift and com.apple.swift.concurrency, levels and signposts off, except the
// concurrency library's PotentialPriorityInversion signposts) answer 0 for every level; elsewhere debug is off and default, info, error and fault are on.
// The disabled handle answers 0 for everything. The messages themselves go to the device's unified log, not to the app's output: this runtime does
// not keep a log, so a message reaching _os_log_impl is dropped (logging never changes what an app computes).
#define OSLOG_MAGIC 0x4c4f4721u   /* 'LOG!' */
typedef struct { uint64_t obj[8]; uint32_t magic; uint8_t levels, signposts; } oslog;
static oslog g_log_default, g_log_disabled;
static void log_config(oslog *l, const char *subsystem, const char *category) {
  l->magic = OSLOG_MAGIC; l->levels = 1; l->signposts = 1;
  if (subsystem && !strcmp(subsystem, "com.apple.swift")) l->levels = l->signposts = 0;
  if (subsystem && !strcmp(subsystem, "com.apple.swift.concurrency")) { l->levels = 0; l->signposts = category && !strcmp(category, "PotentialPriorityInversion"); }
}
static void *log_new(const char *subsystem, const char *category) {
  oslog *l = calloc(1, sizeof *l); if (!l) guest_fail("os_log_create: out of memory");
  log_config(l, subsystem, category); os_object_init(l, "OS_os_log"); return l;
}
static oslog *log_of(void *h) { oslog *l = h; return l && l->magic == OSLOG_MAGIC ? l : NULL; }
static void *m_os_log_create(const char *subsystem, const char *category) { return log_new(subsystem, category); }
static void *m__os_log_create(void *dso, const char *subsystem, const char *category) { (void)dso; return log_new(subsystem, category); }
static int m_os_log_type_enabled(void *log, uint8_t type) { oslog *l = log_of(log); return l && l->levels && type != 2; }   // 2: OS_LOG_TYPE_DEBUG
static int m_os_signpost_enabled(void *log) { oslog *l = log_of(log); return l && l->signposts; }
static void m_os_log_impl(void) { }            // the message goes to the unified log: dropped (above)
static void m_os_signpost_emit(void) { }       // likewise
void os_log_objects_init(void) {
  memset(&g_log_default, 0, sizeof g_log_default); log_config(&g_log_default, "", "");
  memset(&g_log_disabled, 0, sizeof g_log_disabled); g_log_disabled.magic = OSLOG_MAGIC;
  os_object_init(&g_log_default, "OS_os_log"); os_object_init(&g_log_disabled, "OS_os_log");
}

// ---------------- the lab's Security.framework host (security/HOST-CONTRACT.md) ----------------
// security_host_keychain(op, buf, len): op 0 loads the app's keychain store into buf (capacity len) and answers its length
// (0: nothing stored; above len: call again with that capacity); op 1 saves buf[0..len). The bytes are opaque (a binary
// plist the framework writes). The store is kept outside the app's container, as a device keeps the keychain outside the
// sandbox: in the file IOSRUN_KEYCHAIN names (the APK keeps one per install), else in memory for the run (the lab's default).
static uint8_t *kc_mem; static size_t kc_len; static int kc_loaded; static pthread_mutex_t kc_lock = PTHREAD_MUTEX_INITIALIZER;
static void kc_load_file(void) {
  kc_loaded = 1; const char *f = getenv("IOSRUN_KEYCHAIN"); if (!f || !*f) return;
  FILE *fp = fopen(f, "rb"); if (!fp) return;
  fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
  if (n > 0 && (kc_mem = malloc((size_t)n)) && fread(kc_mem, 1, (size_t)n, fp) == (size_t)n) kc_len = (size_t)n; else { free(kc_mem); kc_mem = NULL; kc_len = 0; }
  fclose(fp);
}
static long m_security_host_keychain(long op, uint8_t *buf, long len) {
  pthread_mutex_lock(&kc_lock);
  if (!kc_loaded) kc_load_file();
  long r = 0;
  if (op == 1) {
    uint8_t *c = len > 0 ? malloc((size_t)len) : NULL; if (len > 0 && !c) guest_fail("keychain: out of memory");
    if (len > 0) memcpy(c, buf, (size_t)len);
    free(kc_mem); kc_mem = c; kc_len = len > 0 ? (size_t)len : 0;
    const char *f = getenv("IOSRUN_KEYCHAIN");
    if (f && *f) { char tmp[1024]; snprintf(tmp, sizeof tmp, "%s.new", f); FILE *fp = fopen(tmp, "wb");
      if (!fp || fwrite(kc_mem, 1, kc_len, fp) != kc_len || fclose(fp) || rename(tmp, f)) guest_fail("keychain: the store %s could not be written", f); }
  } else if (op == 0) {
    r = (long)kc_len;
    if (kc_len && buf && (long)kc_len <= len) memcpy(buf, kc_mem, kc_len);
  } else guest_fail("security_host_keychain: operation %ld", op);
  pthread_mutex_unlock(&kc_lock);
  return r;
}
static void m_security_host_unsupported(const char *text, long len) { guest_fail("%.*s (not implemented in the lab's Security.framework)", (int)len, text); }
void keychain_reset(void) { pthread_mutex_lock(&kc_lock); free(kc_mem); kc_mem = NULL; kc_len = 0; kc_loaded = 0; pthread_mutex_unlock(&kc_lock); }

// ---------------- Mach-O lookups over the mapped images ----------------
struct seg64 { uint32_t cmd, cmdsize; char segname[16]; uint64_t vmaddr, vmsize, fileoff, filesize; uint32_t maxprot, initprot, nsects, flags; };
struct sect64 { char sectname[16], segname[16]; uint64_t addr, size; uint32_t offset, align, reloff, nreloc, flags, r1, r2, r3; };
static const struct sect64 *m_getsectbynamefromheader_64(const void *mh, const char *seg, const char *sect) {
  const uint32_t *h = mh; const uint8_t *lc = (const uint8_t *)mh + 32;
  for (uint32_t i = 0; i < h[4]; i++) {
    const struct seg64 *s = (const void *)lc;
    if (s->cmd == 0x19 && !strncmp(s->segname, seg, 16)) {
      const struct sect64 *x = (const void *)(s + 1);
      for (uint32_t j = 0; j < s->nsects; j++) if (!strncmp(x[j].sectname, sect, 16)) return &x[j];
    }
    lc += s->cmdsize;
  }
  return NULL;
}
static const struct seg64 *m_getsegbyname(const char *seg) {
  if (!g_main_image) return NULL;
  const uint32_t *h = (const void *)g_main_image->header; const uint8_t *lc = g_main_image->header + 32;
  for (uint32_t i = 0; i < h[4]; i++) { const struct seg64 *s = (const void *)lc; if (s->cmd == 0x19 && !strncmp(s->segname, seg, 16)) return s; lc += s->cmdsize; }
  return NULL;
}

// ---------------- memory ----------------
static int map_flags(int f) {   // Darwin MAP_*: SHARED 1, PRIVATE 2, FIXED 0x10, ANON 0x1000, NORESERVE 0x40
  int known = 1 | 2 | 0x10 | 0x1000 | 0x40;
  if (f & ~known) guest_fail("mmap flags 0x%x: flags other than SHARED/PRIVATE/FIXED/ANON/NORESERVE are not provided", f);
  return (f & 1 ? MAP_SHARED : 0) | (f & 2 ? MAP_PRIVATE : 0) | (f & 0x10 ? MAP_FIXED : 0) | (f & 0x1000 ? MAP_ANONYMOUS : 0) | (f & 0x40 ? MAP_NORESERVE : 0);
}
static void *m_mmap(void *a, size_t l, int prot, int flags, int fd, off_t off) {
  if ((flags & 0x1000) && fd != -1) fd = -1;   // Darwin: the fd of an anonymous mapping carries VM tags
  return mmap(a, l, prot, map_flags(flags), fd, off);
}
static int m_posix_madvise(void *a, size_t l, int adv) { (void)a; (void)l; (void)adv; return 0; }   // advice only
static uint64_t g_vm_page_size = DEV_PAGE;
static int m_mach_vm_allocate(unsigned task, uint64_t *addr, uint64_t size, int flags) {
  (void)task;
  if (!(flags & 1)) guest_fail("mach_vm_allocate at a fixed address is not provided");   // VM_FLAGS_ANYWHERE
  // whole iOS pages (16 KiB), aligned to them: map one page more and trim
  size = (size + DEV_PAGE - 1) & ~(uint64_t)(DEV_PAGE - 1);
  uint8_t *p = mmap(NULL, size + DEV_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 3;   // KERN_NO_SPACE
  uint8_t *a = (uint8_t *)(((uintptr_t)p + DEV_PAGE - 1) & ~(uintptr_t)(DEV_PAGE - 1));
  if (a > p) munmap(p, (size_t)(a - p));
  if (a + size < p + size + DEV_PAGE) munmap(a + size, (size_t)(p + size + DEV_PAGE - (a + size)));
  *addr = (uint64_t)(uintptr_t)a; return 0;
}
static int m_mach_vm_deallocate(unsigned task, uint64_t addr, uint64_t size) { (void)task; return munmap((void *)(uintptr_t)addr, size) ? 4 : 0; }   // KERN_INVALID_ARGUMENT
static void m_lab_tolerated(const char *t);
// vm_remap / mach_vm_remap: a copy of a range at a new or a given address (libobjc's block trampolines copy their text page
// next to a data page this way). The copy keeps the source's protection, as XNU reports it in *cur_protection. Sharing a
// range (copy = FALSE) is done by copying when neither side is writable (nothing could tell them apart: reported as
// tolerated, as the lab does); a writable share is refused with KERN_INVALID_ARGUMENT, as the lab refuses it.
static int prot_at(uintptr_t a) {   // the mapping's protection, from /proc/self/maps (Darwin's VM_PROT bits are the same: 1 read, 2 write, 4 execute)
  FILE *f = fopen("/proc/self/maps", "r"); if (!f) return 3;
  char line[512]; int prot = -1;
  while (prot < 0 && fgets(line, sizeof line, f)) {
    unsigned long lo, hi; char perm[8];
    if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3 && a >= lo && a < hi) prot = (perm[0] == 'r') | (perm[1] == 'w') << 1 | (perm[2] == 'x') << 2;
  }
  fclose(f); return prot < 0 ? 0 : prot;
}
static int m_mach_vm_remap(unsigned task, uint64_t *addr, uint64_t size, uint64_t mask, int flags, unsigned src_task, uint64_t src,
                           int copy, int *cur, int *max, unsigned inherit) {
  (void)task; (void)mask; (void)src_task; (void)inherit;
  if (!size) return 4;
  int sp = 0; for (uint64_t o = 0; o < size; o += 4096) sp |= prot_at((uintptr_t)(src + o));
  copy &= 0xff;
  if (!copy) {
    int dp = (flags & 1) ? 0 : prot_at((uintptr_t)*addr);
    if ((sp | dp) & 2) { if (g_verbose) console_printf("[runtime] vm_remap: sharing a writable range (%llu bytes at 0x%llx) is refused\n", (unsigned long long)size, (unsigned long long)src); return 4; }
    m_lab_tolerated("vm_remap share read-only (copied)");
  }
  uint8_t *at;
  if (flags & 1) { uint64_t a; int r = m_mach_vm_allocate(0, &a, size, 1); if (r) return r; at = (uint8_t *)(uintptr_t)a; }
  else {
    at = (uint8_t *)(uintptr_t)*addr;
    if (!(flags & 0x4000) && prot_at((uintptr_t)at) == 0) return 3;   // not VM_FLAGS_OVERWRITE onto unmapped space: KERN_NO_SPACE
    if (mmap(at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) return 3;
  }
  memcpy(at, (void *)(uintptr_t)src, size);
  int hp = (sp & 1 ? PROT_READ : 0) | (sp & 2 ? PROT_WRITE : 0) | (sp & 4 ? PROT_EXEC : 0);
  if (mprotect(at, size, hp)) guest_fail("vm_remap: mprotect of the copy failed (errno %d)", errno);
  if (sp & 4) __builtin___clear_cache((char *)at, (char *)at + size);
  *addr = (uint64_t)(uintptr_t)at; if (cur) *cur = sp; if (max) *max = 7;
  return 0;
}

// statfs / fstatfs / getfsstat / getmntinfo: the device's one data volume (the lab's device.js: 64 GiB, half free, 4096-byte
// blocks), type apfs, mounted on /private/var, as the lab's libsystem/container.js answers (struct statfs with 64-bit inodes)
#define STATFS_SIZE 2168
static void write_statfs(uint8_t *at) {
  const uint64_t bs = 4096, total = (64ull << 30) / bs, freeb = (32ull << 30) / bs;
  memset(at, 0, STATFS_SIZE);
  uint32_t u; uint64_t q;
  u = (uint32_t)bs; memcpy(at, &u, 4); u = 1 << 20; memcpy(at + 4, &u, 4);
  q = total; memcpy(at + 8, &q, 8); q = freeb; memcpy(at + 16, &q, 8); memcpy(at + 24, &q, 8);
  q = total; memcpy(at + 32, &q, 8); q = freeb; memcpy(at + 40, &q, 8);
  u = 0x1000004; memcpy(at + 48, &u, 4); u = 0x1a; memcpy(at + 52, &u, 4);   // f_fsid
  u = 0; memcpy(at + 56, &u, 4); u = 0x1a; memcpy(at + 60, &u, 4); u = 0x1480; memcpy(at + 64, &u, 4);   // f_owner root, f_type, f_flags (MNT_LOCAL | MNT_JOURNALED | MNT_DOVOLFS)
  strcpy((char *)at + 72, "apfs"); strcpy((char *)at + 88, "/private/var"); strcpy((char *)at + 1112, "/dev/disk1s2");
}
static int m_statfs(const char *path, void *buf) {
  char b[1024]; struct stat st;
  if (!path) { guest_set_errno(14); return -1; }
  if (strcmp(path, "/") && stat(guest_vpath(path, b, sizeof b), &st)) { guest_set_errno(guest_errno_from_host(errno)); return -1; }
  write_statfs(buf); return 0;
}
static int m_fstatfs(int fd, void *buf) { if (fcntl(fd, F_GETFD) < 0) { guest_set_errno(9); return -1; } write_statfs(buf); return 0; }
static int m_getfsstat(void *buf, int size, int flags) { (void)flags; if (!buf) return 1; if (size < STATFS_SIZE) return 0; write_statfs(buf); return 1; }
static void *g_mntbuf;
static int m_getmntinfo(void **out, int flags) { (void)flags; if (!g_mntbuf) g_mntbuf = gh_calloc(1, STATFS_SIZE); write_statfs(g_mntbuf); *out = g_mntbuf; return 1; }
static int m_getmntinfo_r_np(void **out, int flags) { (void)flags; void *b = gh_calloc(1, STATFS_SIZE); if (!b) { guest_set_errno(12); return 0; } write_statfs(b); *out = b; return 1; }

static void *m_malloc_type_malloc(size_t n, uint64_t t) { (void)t; return gh_malloc(n); }
static void *m_malloc_type_calloc(size_t a, size_t b, uint64_t t) { (void)t; return gh_calloc(a, b); }
extern void *gh_realloc(void *p, size_t n);
static void *m_malloc_type_realloc(void *p, size_t n, uint64_t t) { (void)t; return gh_realloc(p, n); }

// ---------------- misc libc ----------------
static int m_flsl(long v) { return v ? 64 - __builtin_clzl((unsigned long)v) : 0; }
static char *m_strnstr(const char *s, const char *f, size_t n) {
  size_t fl = strlen(f); if (!fl) return (char *)s;
  for (size_t i = 0; i + fl <= n && s[i]; i++) if (!strncmp(s + i, f, fl)) return (char *)s + i;
  return NULL;
}
static size_t m_strlcpy_chk(char *d, const char *s, size_t n, size_t dsz) { if (n > dsz) guest_fail("__strlcpy_chk: size %zu larger than the object (%zu)", n, dsz); return strlcpy(d, s, n); }
static size_t m_strlcat_chk(char *d, const char *s, size_t n, size_t dsz) { if (n > dsz) guest_fail("__strlcat_chk: size %zu larger than the object (%zu)", n, dsz); return strlcat(d, s, n); }
static long m_strtol_l(const char *s, char **e, int b, void *l) { (void)l; return strtol(s, e, b); }
static long long m_strtoll_l(const char *s, char **e, int b, void *l) { (void)l; return strtoll(s, e, b); }
static unsigned long m_strtoul_l(const char *s, char **e, int b, void *l) { (void)l; return strtoul(s, e, b); }
static int m_strncasecmp_l(const char *a, const char *b, size_t n, void *l) { (void)l; return strncasecmp(a, b, n); }
typedef struct { double s, c; } sc_d; typedef struct { float s, c; } sc_f;
static sc_d m_sincos_stret(double x) { sc_d r = { sin(x), cos(x) }; return r; }
static sc_f m_sincosf_stret(float x) { sc_f r = { sinf(x), cosf(x) }; return r; }
static double m_exp10(double x) { return pow(10.0, x); }
static int m_pthread_atfork(void *a, void *b, void *c) { (void)a; (void)b; (void)c; return 0; }   // the process never forks
static int m_pthread_attr_setscope(void *a, int s) { (void)a; return s == 1 ? 0 : 45; }   // PTHREAD_SCOPE_SYSTEM only (ENOTSUP)
static int m_pthread_attr_set_qos_class_np(void *a, unsigned q, int rel) { (void)a; (void)q; (void)rel; return 0; }   // QoS: no scheduler effect here
extern pthread_t guest_main_pthread(void);
static pthread_t m_pthread_main_thread_np(void) { return guest_main_pthread(); }
// mktemp: the template's X's replaced until the name is free in the sandbox (as libc's, without creating the file)
static char *m_mktemp(char *t) {
  size_t l = strlen(t), x = 0; while (x < l && t[l - 1 - x] == 'X') x++;
  static const char cs[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  for (int tries = 0; tries < 1000; tries++) {
    for (size_t i = l - x; i < l; i++) t[i] = cs[arc4random_uniform(sizeof cs - 1)];
    char b[1024]; struct stat st; if (lstat(guest_vpath(t, b, sizeof b), &st)) return t;
  }
  t[0] = 0; errno = 17; return t;   // EEXIST
}
static int m_umask(int m) { return (int)umask((mode_t)m); }
static int m_chmod(const char *p, int m) { char b[1024]; return chmod(guest_vpath(p, b, sizeof b), (mode_t)m); }
static int m_utimes(const char *p, const struct timeval *tv) { char b[1024]; return utimes(guest_vpath(p, b, sizeof b), tv); }
static int m_setenv(const char *n, const char *v, int ow);
static ssize_t m_writev(int fd, const struct iovec *iov, int cnt) {
  ssize_t t = 0;
  for (int i = 0; i < cnt; i++) { ssize_t w = guest_write(fd, iov[i].iov_base, iov[i].iov_len); if (w < 0) return t ? t : -1; t += w; if ((size_t)w < iov[i].iov_len) break; }
  return t;
}
static void m_rewinddir(void **g) { rewinddir((DIR *)g[0]); }   // guest_dir's first field is the host DIR
// rlimits: Darwin numbers RLIMIT_NOFILE 8 (Linux 7), NPROC 7 (Linux 6), AS 5 (Linux 9), MEMLOCK 6 (Linux 8); CPU/FSIZE/DATA/STACK/CORE agree
static int rl_of(int r) { switch (r) { case 0: case 1: case 2: case 3: case 4: return r; case 5: return RLIMIT_AS; case 6: return RLIMIT_MEMLOCK; case 7: return RLIMIT_NPROC; case 8: return RLIMIT_NOFILE; default: return -1; } }
static int m_getrlimit(int r, struct rlimit *l) { int h = rl_of(r); if (h < 0) { errno = 22; return -1; } return getrlimit(h, l); }
static int m_setrlimit(int r, const struct rlimit *l) { int h = rl_of(r); if (h < 0) { errno = 22; return -1; } return setrlimit(h, l); }
static int g_mb_cur_max_var = 1;   // __mb_cur_max (the legacy data form; the C locale's)
static long g_timezone_var = 0; static char *g_tzname_var[2] = { "UTC", "UTC" };   // the device's zone (UTC), as tzset leaves them

// ---------------- lab hooks the lab's libraries call (Foundation, CommonCrypto) ----------------
static void m_lab_api_enter(int api, uint64_t a, uint64_t b, uint64_t c) { (void)api; (void)a; (void)b; (void)c; }   // the lab's cost accounting: none here
static void m_lab_api_leave(int api) { (void)api; }
static void m_lab_api_count(int api, uint64_t a, uint64_t b) { (void)api; (void)a; (void)b; }
static int m_lab_cc_hmac_rounds(int alg, const void *i, const void *o, void *u, void *t, unsigned r) { (void)alg; (void)i; (void)o; (void)u; (void)t; (void)r; return 0; }   // 0: the guest computes them
static char *tolerated[64]; static int ntolerated; static pthread_mutex_t tol_lock = PTHREAD_MUTEX_INITIALIZER;
static void m_lab_tolerated(const char *t) {   // a lab library names an answer of its own it gave in place of a missing service: reported once
  if (!t) return;
  pthread_mutex_lock(&tol_lock);
  int seen = 0; for (int i = 0; i < ntolerated; i++) if (!strcmp(tolerated[i], t)) seen = 1;
  if (!seen && ntolerated < 64) { tolerated[ntolerated++] = strdup(t); if (g_verbose) console_printf("[runtime] tolerated: %s\n", t); }
  pthread_mutex_unlock(&tol_lock);
}

// setenv / unsetenv over the guest's environment (environ is the guest's array; it grows in the guest heap)
extern char **guest_environ;
static pthread_mutex_t env_lock = PTHREAD_MUTEX_INITIALIZER;
static int m_setenv(const char *n, const char *v, int ow) {
  if (!n || !*n || strchr(n, '=')) { errno = 22; return -1; }
  size_t l = strlen(n);
  pthread_mutex_lock(&env_lock);
  int cnt = 0, at = -1;
  for (char **e = guest_environ; *e; e++, cnt++) if (!strncmp(*e, n, l) && (*e)[l] == '=') at = cnt;
  if (at >= 0 && !ow) { pthread_mutex_unlock(&env_lock); return 0; }
  char *kv = gh_malloc(l + strlen(v) + 2); sprintf(kv, "%s=%s", n, v);
  if (at >= 0) guest_environ[at] = kv;
  else {
    char **ne = gh_malloc(sizeof(char *) * (cnt + 2)); memcpy(ne, guest_environ, sizeof(char *) * cnt); ne[cnt] = kv; ne[cnt + 1] = NULL;
    guest_environ = ne;
  }
  pthread_mutex_unlock(&env_lock);
  return 0;
}
static int m_unsetenv(const char *n) {
  size_t l = strlen(n);
  pthread_mutex_lock(&env_lock);
  char **w = guest_environ;
  for (char **e = guest_environ; *e; e++) if (!(!strncmp(*e, n, l) && (*e)[l] == '=')) *w++ = *e;
  *w = NULL;
  pthread_mutex_unlock(&env_lock);
  return 0;
}

#define D(n) { "_" #n, (void *)n }
#define S(n, f) { n, (void *)f }
const host_sym more_table[] = {
  S("_getuid", m_getuid), S("_geteuid", m_getuid), S("_getgid", m_getgid), S("_getegid", m_getgid),
  S("_gethostname", m_gethostname), S("_getprogname", m_getprogname), S("_uname", m_uname),
  S("_getpwuid", m_getpwuid), S("_getpwnam", m_getpwnam), S("_getpwuid_r", m_getpwuid_r), S("_getpwnam_r", m_getpwnam_r),
  S("_getgrgid", m_getgrgid), S("_getgrgid_r", m_getgrgid_r), S("_getgrnam_r", m_getgrnam_r), S("_pthread_getugid_np", m_pthread_getugid_np),
  S("_confstr", m_confstr), S("_gethostuuid", m_gethostuuid), S("_nl_langinfo", m_nl_langinfo),
  S("_getxattr", m_getxattr), S("_fgetxattr", m_fgetxattr), S("_setxattr", m_setxattr), S("_fsetxattr", m_fsetxattr),
  S("_removexattr", m_removexattr), S("_fremovexattr", m_fremovexattr), S("_listxattr", m_listxattr), S("_flistxattr", m_flistxattr), S("_sysctl", m_sysctl), S("_sysctlbyname", m_sysctlbyname),
  S("_uuid_generate", m_uuid_generate_random), S("_uuid_generate_random", m_uuid_generate_random), S("_uuid_generate_time", m_uuid_generate_random),
  S("_uuid_clear", m_uuid_clear), S("_uuid_copy", m_uuid_copy), S("_uuid_compare", m_uuid_compare), S("_uuid_is_null", m_uuid_is_null),
  S("_uuid_parse", m_uuid_parse), S("_uuid_unparse", m_uuid_unparse_lower), S("_uuid_unparse_lower", m_uuid_unparse_lower), S("_uuid_unparse_upper", m_uuid_unparse_upper),
  S("_OSAtomicAdd32", m_OSAtomicAdd32), S("_OSAtomicAdd32Barrier", m_OSAtomicAdd32), S("_OSAtomicIncrement32", m_OSAtomicIncrement32),
  S("_OSAtomicIncrement32Barrier", m_OSAtomicIncrement32), S("_OSAtomicDecrement32", m_OSAtomicDecrement32), S("_OSAtomicDecrement32Barrier", m_OSAtomicDecrement32),
  S("_OSAtomicAdd64", m_OSAtomicAdd64), S("_OSAtomicAdd64Barrier", m_OSAtomicAdd64), S("_OSAtomicIncrement64", m_OSAtomicIncrement64),
  S("_OSAtomicIncrement64Barrier", m_OSAtomicIncrement64), S("_OSAtomicDecrement64", m_OSAtomicDecrement64), S("_OSAtomicDecrement64Barrier", m_OSAtomicDecrement64),
  S("_OSAtomicCompareAndSwap32", m_OSAtomicCAS32), S("_OSAtomicCompareAndSwap32Barrier", m_OSAtomicCAS32), S("_OSAtomicCompareAndSwapInt", m_OSAtomicCAS32),
  S("_OSAtomicCompareAndSwapIntBarrier", m_OSAtomicCAS32), S("_OSAtomicCompareAndSwap64", m_OSAtomicCAS64), S("_OSAtomicCompareAndSwap64Barrier", m_OSAtomicCAS64),
  S("_OSAtomicCompareAndSwapLong", m_OSAtomicCAS64), S("_OSAtomicCompareAndSwapLongBarrier", m_OSAtomicCAS64),
  S("_OSAtomicCompareAndSwapPtr", m_OSAtomicCASPtr), S("_OSAtomicCompareAndSwapPtrBarrier", m_OSAtomicCASPtr),
  S("_OSAtomicOr32", m_OSAtomicOr32), S("_OSAtomicOr32Barrier", m_OSAtomicOr32), S("_OSAtomicAnd32", m_OSAtomicAnd32), S("_OSAtomicAnd32Barrier", m_OSAtomicAnd32),
  S("_OSMemoryBarrier", m_OSMemoryBarrier), S("_OSSpinLockTry", m_OSSpinLockTry), S("_OSSpinLockLock", m_OSSpinLockLock), S("_OSSpinLockUnlock", m_OSSpinLockUnlock),
  S("__os_log_default", &g_log_default), S("__os_log_disabled", &g_log_disabled), S("_os_log_type_enabled", m_os_log_type_enabled),
  S("_os_log_create", m_os_log_create), S("__os_log_create", m__os_log_create), S("_os_signpost_enabled", m_os_signpost_enabled),
  S("__os_signpost_emit_with_name_impl", m_os_signpost_emit),
  S("__os_log_impl", m_os_log_impl), S("__os_log_error_impl", m_os_log_impl), S("__os_log_fault_impl", m_os_log_impl), S("__os_log_debug_impl", m_os_log_impl),
  S("_getsectbynamefromheader_64", m_getsectbynamefromheader_64), S("_getsegbyname", m_getsegbyname),
  S("_mmap", m_mmap), D(munmap), D(mprotect), S("_posix_madvise", m_posix_madvise), S("_madvise", m_posix_madvise), S("_vm_page_size", &g_vm_page_size),
  S("_mach_vm_allocate", m_mach_vm_allocate), S("_mach_vm_deallocate", m_mach_vm_deallocate),
  S("_vm_allocate", m_mach_vm_allocate), S("_vm_deallocate", m_mach_vm_deallocate),
  S("_vm_remap", m_mach_vm_remap), S("_security_host_keychain", m_security_host_keychain), S("_security_host_unsupported", m_security_host_unsupported), S("_mach_vm_remap", m_mach_vm_remap),
  S("_statfs", m_statfs), S("_statfs$INODE64", m_statfs), S("_fstatfs", m_fstatfs), S("_fstatfs$INODE64", m_fstatfs),
  S("_getfsstat", m_getfsstat), S("_getfsstat64", m_getfsstat), S("_getfsstat$INODE64", m_getfsstat),
  S("_getmntinfo", m_getmntinfo), S("_getmntinfo$INODE64", m_getmntinfo), S("_getmntinfo_r_np", m_getmntinfo_r_np),
  S("_malloc_type_malloc", m_malloc_type_malloc), S("_malloc_type_calloc", m_malloc_type_calloc), S("_malloc_type_realloc", m_malloc_type_realloc),
  S("_flsl", m_flsl), S("_strnstr", m_strnstr), S("___strlcpy_chk", m_strlcpy_chk), S("___strlcat_chk", m_strlcat_chk),
  S("_strtol_l", m_strtol_l), S("_strtoll_l", m_strtoll_l), S("_strtoul_l", m_strtoul_l), S("_strncasecmp_l", m_strncasecmp_l),
  S("___sincos_stret", m_sincos_stret), S("___sincosf_stret", m_sincosf_stret), S("___exp10", m_exp10),
  D(atanh), D(asinh), D(acosh), D(erf), D(erfc), D(fdim), D(j0), D(j1), D(y0), D(y1), D(yn), D(logb), D(nextafter), D(tgamma), D(scalbn), D(div),
  D(wcsncmp), D(wcsncpy),
  S("_pthread_atfork", m_pthread_atfork), S("_pthread_attr_setscope", m_pthread_attr_setscope), S("_pthread_attr_set_qos_class_np", m_pthread_attr_set_qos_class_np),
  S("_pthread_main_thread_np", m_pthread_main_thread_np),
  S("_umask", m_umask), S("_mktemp", m_mktemp), S("_chmod", m_chmod), S("_utimes", m_utimes), S("_setenv", m_setenv), S("_unsetenv", m_unsetenv), S("_writev", m_writev),
  S("_rewinddir", m_rewinddir), S("_getrlimit", m_getrlimit), S("_setrlimit", m_setrlimit),
  S("___mb_cur_max", &g_mb_cur_max_var), S("_timezone", &g_timezone_var), S("_tzname", g_tzname_var),
  S("_lab_api_enter", m_lab_api_enter), S("_lab_api_leave", m_lab_api_leave), S("_lab_api_count", m_lab_api_count),
  S("_lab_cc_hmac_rounds", m_lab_cc_hmac_rounds), S("_lab_foundation_tolerated", m_lab_tolerated), S("_lab_tolerated", m_lab_tolerated),
  { NULL, NULL }
};
