// BSD sockets as an iOS app sees them, over the device's real sockets (Linux). What differs from Linux is translated:
// sockaddr (Darwin has sa_len and AF_INET6 30), SOL_SOCKET/option numbers, message flags, struct msghdr and select's
// struct timeval, getaddrinfo's struct addrinfo (canonname and addr swapped) and its flags, ifaddrs flags.
// Names, as the lab's libsystem/sockets.js answers them: numeric hosts and localhost (::1 then 127.0.0.1, the iOS
// hosts file) here; any other name goes to the device's resolver (real network). Ancillary data (sendmsg/recvmsg
// control) and options without a Linux equivalent fail by name.
#include "runtime.h"
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define D_AF_INET6 30
const char *guest_vpath(const char *p, char *buf, size_t n);
const char *guest_root_dir(void);

// ---- SO_NOSIGPIPE descriptors (writes to them use MSG_NOSIGNAL)
static uint8_t nosig[65536 / 8];
int sock_nosigpipe(int fd) { return fd >= 0 && fd < 65536 && (nosig[fd >> 3] >> (fd & 7)) & 1; }
static void set_nosig(int fd, int on) { if (fd < 0 || fd >= 65536) return; if (on) nosig[fd >> 3] |= 1 << (fd & 7); else nosig[fd >> 3] &= ~(1 << (fd & 7)); }

// IOSRUN_SOCKTRACE=1: every socket call on stderr (a diagnostic of this runtime, off by default)
static int trace_on = -1;
#define TR(...) do { if (trace_on < 0) { const char *e_ = getenv("IOSRUN_SOCKTRACE"); trace_on = e_ && *e_ == '1'; } if (trace_on) { int se_ = errno; fprintf(stderr, "[sock] " __VA_ARGS__); fputc('\n', stderr); errno = se_; } } while (0)
static int fam_l(int d) { return d == D_AF_INET6 ? AF_INET6 : d; }
static int fam_d(int l) { return l == AF_INET6 ? D_AF_INET6 : l; }

// guest sockaddr -> host
static int sa_in(const void *dsa, socklen_t dl, struct sockaddr_storage *l, socklen_t *ll) {
  const uint8_t *d = dsa; memset(l, 0, sizeof *l);
  if (!d || dl < 2) { errno = EINVAL; return -1; }
  int fam = fam_l(d[1]);
  if (fam == AF_UNIX) {
    struct sockaddr_un *u = (void *)l; u->sun_family = AF_UNIX;
    char g[256]; size_t n = dl - 2 < sizeof g - 1 ? dl - 2 : sizeof g - 1; memcpy(g, d + 2, n); g[n] = 0;
    char hb[1024]; const char *h = g[0] ? guest_vpath(g, hb, sizeof hb) : g;
    if (strlen(h) >= sizeof u->sun_path) { errno = ENAMETOOLONG; return -1; }
    strcpy(u->sun_path, h); *ll = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(h) + 1); return 0;
  }
  if (dl > sizeof *l) dl = sizeof *l;
  memcpy((uint8_t *)l + 2, d + 2, dl - 2); l->ss_family = (sa_family_t)fam; *ll = dl;
  return 0;
}
// host sockaddr -> guest buffer of *dl bytes (*dl gets the full length)
static void sa_out(const struct sockaddr_storage *l, socklen_t ll, void *dsa, socklen_t *dl) {
  if (!dsa || !dl) return;
  uint8_t t[sizeof(struct sockaddr_storage)]; memset(t, 0, sizeof t); socklen_t n;
  if (l->ss_family == AF_UNIX) {
    const struct sockaddr_un *u = (const void *)l; const char *p = ll > offsetof(struct sockaddr_un, sun_path) ? u->sun_path : "";
    const char *root = guest_root_dir(); size_t rl = strlen(root);
    if (rl && !strncmp(p, root, rl) && p[rl] == '/') p += rl;
    size_t pl = strnlen(p, 103); memcpy(t + 2, p, pl); n = (socklen_t)(2 + pl + 1);
  } else { n = ll; if (n > sizeof t) n = sizeof t; memcpy(t + 2, (const uint8_t *)l + 2, n > 2 ? n - 2 : 0); }
  t[0] = (uint8_t)n; t[1] = (uint8_t)fam_d(l->ss_family);
  memcpy(dsa, t, n < *dl ? n : *dl); *dl = n;
}

static int s_socket(int dom, int type, int proto) { int r = socket(fam_l(dom), type, proto); TR("socket(%d, %d, %d) = %d", dom, type, proto, r); return r; }
static int s_socketpair(int dom, int type, int proto, int sv[2]) { return socketpair(fam_l(dom), type, proto, sv); }
static int s_bind(int fd, const void *a, socklen_t l) { struct sockaddr_storage h; socklen_t hl; if (sa_in(a, l, &h, &hl)) return -1; return bind(fd, (void *)&h, hl); }
// On Darwin a connect to a loopback address completes inside the call, non-blocking or not (XNU's loopback: an accepted
// connection or ECONNREFUSED at once); Linux answers EINPROGRESS. The loopback result is awaited here so the app sees
// Darwin's (its next address is tried at once, as CFNetwork and the lab's socket streams do on a refusal).
static int is_loopback(const struct sockaddr_storage *h) {
  if (h->ss_family == AF_INET) return (ntohl(((const struct sockaddr_in *)h)->sin_addr.s_addr) >> 24) == 127;
  if (h->ss_family == AF_INET6) return IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)h)->sin6_addr);
  return 0;
}
static int s_connect(int fd, const void *a, socklen_t l) {
  struct sockaddr_storage h; socklen_t hl; if (sa_in(a, l, &h, &hl)) return -1;
  int r = connect(fd, (void *)&h, hl);
  if (r < 0 && errno == EINPROGRESS && is_loopback(&h)) {
    struct pollfd pf = { fd, POLLOUT, 0 }; int k;
    do k = poll(&pf, 1, 1000); while (k < 0 && errno == EINTR);
    if (k == 1) { int err = 0; socklen_t el = sizeof err; getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el); r = err ? -1 : 0; errno = err; }
    else errno = EINPROGRESS;
  }
  TR("connect(%d, family %d) = %d errno %d", fd, h.ss_family, r, r ? errno : 0);
  return r;
}
static int s_listen(int fd, int b) { return listen(fd, b); }
static int s_accept(int fd, void *a, socklen_t *l) {
  struct sockaddr_storage h; socklen_t hl = sizeof h; int r = accept(fd, (void *)&h, &hl);
  if (r >= 0) { set_nosig(r, 0); if (a) sa_out(&h, hl, a, l); }
  return r;
}
static int s_getsockname(int fd, void *a, socklen_t *l) { struct sockaddr_storage h; socklen_t hl = sizeof h; int r = getsockname(fd, (void *)&h, &hl); if (!r) sa_out(&h, hl, a, l); return r; }
static int s_getpeername(int fd, void *a, socklen_t *l) { struct sockaddr_storage h; socklen_t hl = sizeof h; int r = getpeername(fd, (void *)&h, &hl); if (!r) sa_out(&h, hl, a, l); return r; }
static int s_shutdown(int fd, int how) { return shutdown(fd, how); }

// message flags: Darwin OOB 1, PEEK 2, DONTROUTE 4, EOR 8, TRUNC 0x10, CTRUNC 0x20, WAITALL 0x40, DONTWAIT 0x80, NOSIGNAL 0x80000
static int mflags(int fd, int d) {
  int f = d & 7;
  if (d & 0x8) f |= MSG_EOR; if (d & 0x40) f |= MSG_WAITALL; if (d & 0x80) f |= MSG_DONTWAIT;
  f |= MSG_NOSIGNAL;   // the host never takes SIGPIPE; the app's is raised below unless SO_NOSIGPIPE
  if (d & ~(0x7 | 0x8 | 0x40 | 0x80 | 0x80000)) guest_fail("send/recv flags 0x%x are not provided by the runtime", d & ~(0x7 | 0x8 | 0x40 | 0x80 | 0x80000));
  return f;
}
static int mflags_out(int l) { int d = l & 7; if (l & MSG_EOR) d |= 0x8; if (l & MSG_TRUNC) d |= 0x10; if (l & MSG_CTRUNC) d |= 0x20; return d; }
static ssize_t piped(int fd, int f, ssize_t r) { if (r < 0 && errno == EPIPE && !(f & 0x80000) && !sock_nosigpipe(fd)) { int e = errno; signals_pipe(); errno = e; } return r; }
static ssize_t s_send(int fd, const void *b, size_t n, int f) { return piped(fd, f, send(fd, b, n, mflags(fd, f))); }
static ssize_t s_recv(int fd, void *b, size_t n, int f) { return recv(fd, b, n, mflags(fd, f) & ~MSG_NOSIGNAL); }
static ssize_t s_sendto(int fd, const void *b, size_t n, int f, const void *a, socklen_t l) {
  if (!a) return piped(fd, f, send(fd, b, n, mflags(fd, f)));
  struct sockaddr_storage h; socklen_t hl; if (sa_in(a, l, &h, &hl)) return -1; return piped(fd, f, sendto(fd, b, n, mflags(fd, f), (void *)&h, hl));
}
static ssize_t s_recvfrom(int fd, void *b, size_t n, int f, void *a, socklen_t *l) {
  struct sockaddr_storage h; socklen_t hl = sizeof h; ssize_t r = recvfrom(fd, b, n, mflags(fd, f) & ~MSG_NOSIGNAL, a ? (void *)&h : NULL, a ? &hl : NULL);
  if (r >= 0 && a && l) { if (hl) sa_out(&h, hl, a, l); else *l = 0; }
  return r;
}
// Darwin struct msghdr: name 0, namelen 8 (u32), iov 16, iovlen 24 (int), control 32, controllen 40 (u32), flags 44
typedef struct { void *name; uint32_t namelen; void *iov; int iovlen; void *control; uint32_t controllen; int flags; } dmsghdr;
static ssize_t s_sendmsg(int fd, const dmsghdr *m, int f) {
  if (m->control && m->controllen) guest_fail("sendmsg with ancillary data (control) is not provided by the runtime");
  struct sockaddr_storage h; socklen_t hl = 0;
  if (m->name && sa_in(m->name, m->namelen, &h, &hl)) return -1;
  struct msghdr x = { m->name ? &h : NULL, hl, m->iov, (size_t)m->iovlen, NULL, 0, 0 };
  return piped(fd, f, sendmsg(fd, &x, mflags(fd, f)));
}
static ssize_t s_recvmsg(int fd, dmsghdr *m, int f) {
  if (m->control && m->controllen) guest_fail("recvmsg with ancillary data (control) is not provided by the runtime");
  struct sockaddr_storage h; struct msghdr x = { m->name ? &h : NULL, m->name ? sizeof h : 0, m->iov, (size_t)m->iovlen, NULL, 0, 0 };
  ssize_t r = recvmsg(fd, &x, mflags(fd, f) & ~MSG_NOSIGNAL);
  if (r >= 0) { if (m->name) { socklen_t dl = m->namelen; if (x.msg_namelen) sa_out(&h, x.msg_namelen, m->name, &dl); else dl = 0; m->namelen = dl; } m->controllen = 0; m->flags = mflags_out(x.msg_flags); }
  return r;
}

// ---- options
typedef struct { int dl, dn, ll, ln; const char *name; } sopt;
static const sopt OPTS[] = {
  { 0xffff, 0x1, SOL_SOCKET, SO_DEBUG, "SO_DEBUG" }, { 0xffff, 0x2, SOL_SOCKET, SO_ACCEPTCONN, "SO_ACCEPTCONN" },
  { 0xffff, 0x4, SOL_SOCKET, SO_REUSEADDR, "SO_REUSEADDR" }, { 0xffff, 0x8, SOL_SOCKET, SO_KEEPALIVE, "SO_KEEPALIVE" },
  { 0xffff, 0x10, SOL_SOCKET, SO_DONTROUTE, "SO_DONTROUTE" }, { 0xffff, 0x20, SOL_SOCKET, SO_BROADCAST, "SO_BROADCAST" },
  { 0xffff, 0x80, SOL_SOCKET, SO_LINGER, "SO_LINGER" }, { 0xffff, 0x1080, SOL_SOCKET, SO_LINGER, "SO_LINGER_SEC" },
  { 0xffff, 0x100, SOL_SOCKET, SO_OOBINLINE, "SO_OOBINLINE" }, { 0xffff, 0x200, SOL_SOCKET, SO_REUSEPORT, "SO_REUSEPORT" },
  { 0xffff, 0x1001, SOL_SOCKET, SO_SNDBUF, "SO_SNDBUF" }, { 0xffff, 0x1002, SOL_SOCKET, SO_RCVBUF, "SO_RCVBUF" },
  { 0xffff, 0x1003, SOL_SOCKET, SO_SNDLOWAT, "SO_SNDLOWAT" }, { 0xffff, 0x1004, SOL_SOCKET, SO_RCVLOWAT, "SO_RCVLOWAT" },
  { 0xffff, 0x1005, SOL_SOCKET, SO_SNDTIMEO, "SO_SNDTIMEO" }, { 0xffff, 0x1006, SOL_SOCKET, SO_RCVTIMEO, "SO_RCVTIMEO" },
  { 0xffff, 0x1007, SOL_SOCKET, SO_ERROR, "SO_ERROR" }, { 0xffff, 0x1008, SOL_SOCKET, SO_TYPE, "SO_TYPE" },
  { IPPROTO_TCP, 0x1, IPPROTO_TCP, TCP_NODELAY, "TCP_NODELAY" }, { IPPROTO_TCP, 0x2, IPPROTO_TCP, TCP_MAXSEG, "TCP_MAXSEG" },
  { IPPROTO_TCP, 0x10, IPPROTO_TCP, TCP_KEEPIDLE, "TCP_KEEPALIVE" }, { IPPROTO_TCP, 0x101, IPPROTO_TCP, TCP_KEEPINTVL, "TCP_KEEPINTVL" },
  { IPPROTO_TCP, 0x102, IPPROTO_TCP, TCP_KEEPCNT, "TCP_KEEPCNT" }, { IPPROTO_TCP, 0x201, IPPROTO_TCP, TCP_NOTSENT_LOWAT, "TCP_NOTSENT_LOWAT" },
  { IPPROTO_IP, 3, IPPROTO_IP, IP_TOS, "IP_TOS" }, { IPPROTO_IP, 4, IPPROTO_IP, IP_TTL, "IP_TTL" },
  { IPPROTO_IPV6, 27, IPPROTO_IPV6, IPV6_V6ONLY, "IPV6_V6ONLY" }, { IPPROTO_IPV6, 4, IPPROTO_IPV6, IPV6_UNICAST_HOPS, "IPV6_UNICAST_HOPS" },
};
static const sopt *opt_of(int level, int name, const char *fn) {
  for (size_t i = 0; i < sizeof OPTS / sizeof OPTS[0]; i++) if (OPTS[i].dl == level && OPTS[i].dn == name) return &OPTS[i];
  guest_fail("%s(level 0x%x, option 0x%x): this socket option is not provided by the runtime", fn, level, name);
}
static int is_tv(const sopt *o) { return o->ll == SOL_SOCKET && (o->ln == SO_SNDTIMEO || o->ln == SO_RCVTIMEO); }
static int s_setsockopt(int fd, int level, int name, const void *v, socklen_t l) {
  if (level == 0xffff && name == 0x1022) {   // SO_NOSIGPIPE
    if (!v || l < sizeof(int)) { errno = EINVAL; return -1; }
    set_nosig(fd, *(const int *)v != 0); return 0;
  }
  const sopt *o = opt_of(level, name, "setsockopt");
  if (is_tv(o)) {   // Darwin struct timeval: tv_sec long, tv_usec int
    if (!v || l < 12) { errno = EINVAL; return -1; }
    struct timeval t = { *(const long *)v, *(const int32_t *)((const char *)v + 8) };
    return setsockopt(fd, o->ll, o->ln, &t, sizeof t);
  }
  return setsockopt(fd, o->ll, o->ln, v, l);
}
static int s_getsockopt(int fd, int level, int name, void *v, socklen_t *l) {
  if (level == 0xffff && name == 0x1022) { if (!v || *l < sizeof(int)) { errno = EINVAL; return -1; } *(int *)v = sock_nosigpipe(fd); *l = sizeof(int); return 0; }
  if (level == 0xffff && name == 0x1020) { int k = 0; if (ioctl(fd, FIONREAD, &k)) return -1; *(int *)v = k; *l = sizeof(int); return 0; }   // SO_NREAD
  if (level == 0xffff && name == 0x1024) { int k = 0; if (ioctl(fd, TIOCOUTQ, &k)) return -1; *(int *)v = k; *l = sizeof(int); return 0; }  // SO_NWRITE
  const sopt *o = opt_of(level, name, "getsockopt");
  if (is_tv(o)) {
    struct timeval t; socklen_t tl = sizeof t; int r = getsockopt(fd, o->ll, o->ln, &t, &tl); if (r) return r;
    if (*l < 16) { errno = EINVAL; return -1; }
    memset(v, 0, 16); *(long *)v = t.tv_sec; *(int32_t *)((char *)v + 8) = (int32_t)t.tv_usec; *l = 16; return 0;
  }
  int r = getsockopt(fd, o->ll, o->ln, v, l); TR("getsockopt(%d, %s) = %d value %d", fd, o->name, r, r ? 0 : *(int *)v);
  if (!r && o->ll == SOL_SOCKET && o->ln == SO_ERROR && *l >= sizeof(int)) *(int *)v = guest_errno_from_host(*(int *)v);
  if (!r && o->ll == SOL_SOCKET && o->ln == SO_LINGER) {}   // struct linger { int, int }: the same
  return r;
}

// ---- readiness. fd_set is the same bit array on both; Darwin's timeval differs.
static int s_select(int n, fd_set *r, fd_set *w, fd_set *e, void *dtv) {
  struct timeval t, *tp = NULL;
  if (dtv) { t.tv_sec = *(long *)dtv; t.tv_usec = *(int32_t *)((char *)dtv + 8); tp = &t; }
  int k = select(n, r, w, e, tp); TR("select(%d, %s%s%s, %s) = %d errno %d", n, r ? "r" : "", w ? "w" : "", e ? "e" : "", tp ? "timeout" : "forever", k, k < 0 ? errno : 0); return k;
}
static int s_check_fd_set_overflow(int fd, const void *set, int unlimited) { (void)set; return unlimited || (fd >= 0 && fd < FD_SETSIZE); }
static int s_poll(struct pollfd *f, nfds_t n, int ms) { int r = poll(f, n, ms); TR("poll(%d fds, %d ms) = %d", (int)n, ms, r); return r; }   // the same struct and event bits

// ioctl: FIONREAD and FIONBIO (Darwin _IOR/_IOW('f', 127/126, int)); anything else fails by name
int s_ioctl_va(int fd, unsigned long req, const uint64_t *va) {   // variadic on Darwin: the argument is on the stack (tramp.S)
  void *arg = (void *)(uintptr_t)va[0];
  if (req == 0x4004667fUL) return ioctl(fd, FIONREAD, arg);
  if (req == 0x8004667eUL) return ioctl(fd, FIONBIO, arg);
  guest_fail("ioctl(0x%lx): this request is not provided by the runtime", req);
}

// ---- inet_pton / inet_ntop (Darwin AF_INET6 30)
static int s_inet_pton(int af, const char *src, void *dst) { return inet_pton(fam_l(af), src, dst); }
static const char *s_inet_ntop(int af, const void *src, char *dst, socklen_t n) { return inet_ntop(fam_l(af), src, dst, n); }

// ---- getaddrinfo. Darwin struct addrinfo: flags 0, family 4, socktype 8, protocol 12, addrlen 16, canonname 24, addr 32, next 40
typedef struct daddrinfo { int flags, family, socktype, protocol; uint32_t addrlen; char *canonname; void *addr; struct daddrinfo *next; } daddrinfo;
enum { D_AI_PASSIVE = 1, D_AI_CANONNAME = 2, D_AI_NUMERICHOST = 4, D_AI_NUMERICSERV = 0x1000 };
enum { EAI_D_FAMILY = 5, EAI_D_NONAME = 8, EAI_D_SERVICE = 9, EAI_D_SOCKTYPE = 10, EAI_D_MEMORY = 6 };
typedef struct { int family; uint8_t ip[16]; } addr_t;
static int add_addr(addr_t *a, int n, int fam, const void *ip) {
  int len = fam == AF_INET ? 4 : 16;
  for (int i = 0; i < n; i++) if (a[i].family == fam && !memcmp(a[i].ip, ip, len)) return n;
  if (n < 32) { a[n].family = fam; memset(a[n].ip, 0, 16); memcpy(a[n].ip, ip, len); n++; }
  return n;
}
static int s_getaddrinfo(const char *node, const char *service, const daddrinfo *hints, daddrinfo **res) {
  daddrinfo h = { 0 }; if (hints) h = *hints;
  if (!node && !service) return EAI_D_NONAME;
  if (h.family && h.family != AF_INET && h.family != D_AF_INET6) return EAI_D_FAMILY;
  if (h.socktype && h.socktype != SOCK_STREAM && h.socktype != SOCK_DGRAM && h.socktype != SOCK_RAW) return EAI_D_SOCKTYPE;
  int port = 0;
  if (service) {
    char *end; long v = strtol(service, &end, 10);
    if (*service && !*end) { if (v < 0 || v > 65535) return EAI_D_SERVICE; port = (int)v; }
    else if (h.flags & D_AI_NUMERICSERV) return EAI_D_NONAME;
    else { struct servent *se = getservbyname(service, h.socktype == SOCK_DGRAM ? "udp" : "tcp"); if (!se) return EAI_D_NONAME; port = ntohs((uint16_t)se->s_port); }
  }
  static const uint8_t any6[16] = { 0 }, lo6[16] = { [15] = 1 }, any4[4] = { 0 }, lo4[4] = { 127, 0, 0, 1 };
  addr_t a[32]; int n = 0; uint8_t buf[16];
  if (!node) {
    int passive = h.flags & D_AI_PASSIVE;
    n = add_addr(a, n, AF_INET6, passive ? any6 : lo6); n = add_addr(a, n, AF_INET, passive ? any4 : lo4);
  } else if (inet_pton(AF_INET, node, buf) == 1) n = add_addr(a, n, AF_INET, buf);
  else if (inet_pton(AF_INET6, node, buf) == 1) n = add_addr(a, n, AF_INET6, buf);
  else if (h.flags & D_AI_NUMERICHOST) return EAI_D_NONAME;
  else if (!strcasecmp(node, "localhost")) { n = add_addr(a, n, AF_INET6, lo6); n = add_addr(a, n, AF_INET, lo4); }   // the iOS hosts file
  else {   // the device's resolver
    struct addrinfo lh = { 0 }, *lr = NULL; lh.ai_family = fam_l(h.family);
    int e = getaddrinfo(node, NULL, &lh, &lr);
    if (e) return e == EAI_SYSTEM ? (errno = errno, 11) : e;   // bionic uses the same EAI_* numbers as Darwin
    for (struct addrinfo *p = lr; p; p = p->ai_next) {
      if (p->ai_family == AF_INET) n = add_addr(a, n, AF_INET, &((struct sockaddr_in *)p->ai_addr)->sin_addr);
      else if (p->ai_family == AF_INET6) n = add_addr(a, n, AF_INET6, &((struct sockaddr_in6 *)p->ai_addr)->sin6_addr);
    }
    freeaddrinfo(lr);
  }
  int types[2], nt = 0;
  if (h.socktype) types[nt++] = h.socktype; else { types[nt++] = SOCK_DGRAM; types[nt++] = SOCK_STREAM; }
  daddrinfo *first = NULL, **tail = &first;
  for (int i = 0; i < n; i++) {
    if (h.family && fam_l(h.family) != a[i].family) continue;
    for (int k = 0; k < nt; k++) {
      size_t cl = (!first && (h.flags & D_AI_CANONNAME) && node) ? strlen(node) + 1 : 0;
      daddrinfo *ai = gh_calloc(1, sizeof *ai + 28 + cl); if (!ai) return EAI_D_MEMORY;
      uint8_t *sa = (uint8_t *)(ai + 1);
      ai->flags = h.flags & (D_AI_PASSIVE | D_AI_CANONNAME | D_AI_NUMERICHOST | D_AI_NUMERICSERV);
      ai->socktype = types[k]; ai->protocol = types[k] == SOCK_STREAM ? IPPROTO_TCP : types[k] == SOCK_DGRAM ? IPPROTO_UDP : 0;
      if (a[i].family == AF_INET) { ai->family = AF_INET; ai->addrlen = 16; sa[0] = 16; sa[1] = AF_INET; sa[2] = (uint8_t)(port >> 8); sa[3] = (uint8_t)port; memcpy(sa + 4, a[i].ip, 4); }
      else { ai->family = D_AF_INET6; ai->addrlen = 28; sa[0] = 28; sa[1] = D_AF_INET6; sa[2] = (uint8_t)(port >> 8); sa[3] = (uint8_t)port; memcpy(sa + 8, a[i].ip, 16); }
      ai->addr = sa;
      if (cl) { ai->canonname = (char *)sa + 28; memcpy(ai->canonname, node, cl); }
      *tail = ai; tail = &ai->next;
    }
  }
  if (!first) return EAI_D_NONAME;
  *res = first; return 0;
}
static void s_freeaddrinfo(daddrinfo *ai) { while (ai) { daddrinfo *n = ai->next; gh_free(ai); ai = n; } }
static const char *s_gai_strerror(int e) {
  static const char *const T[] = { "Unknown error", "Address family for hostname not supported", "Temporary failure in name resolution",
    "Invalid value for ai_flags", "Non-recoverable failure in name resolution", "ai_family not supported", "Memory allocation failure",
    "No address associated with hostname", "nodename nor servname provided, or not known", "servname not supported for ai_socktype",
    "ai_socktype not supported", "System error returned in errno", "Invalid value for hints", "Resolved protocol is unknown", "Argument buffer overflow" };
  return e > 0 && e < (int)(sizeof T / sizeof T[0]) ? T[e] : "Unknown error";
}
// getnameinfo: loopback is "localhost" (the iOS hosts file) unless NI_NUMERICHOST; others go to the device's resolver
static int s_getnameinfo(const void *dsa, socklen_t dl, char *host, socklen_t hl, char *serv, socklen_t sl, int flags) {
  struct sockaddr_storage h; socklen_t l;
  if (sa_in(dsa, dl, &h, &l)) return EAI_D_FAMILY;
  if (h.ss_family != AF_INET && h.ss_family != AF_INET6) return EAI_D_FAMILY;
  int loop = h.ss_family == AF_INET ? ((struct sockaddr_in *)&h)->sin_addr.s_addr == htonl(INADDR_LOOPBACK) : IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *)&h)->sin6_addr);
  if (loop && !(flags & 2) && host && hl) {
    if (hl < 10) return 14;
    strcpy(host, "localhost");
    if (serv && sl) { int p = ntohs(((struct sockaddr_in *)&h)->sin_port); if (snprintf(serv, sl, "%d", p) >= (int)sl) return 14; }
    return 0;
  }
  return getnameinfo((void *)&h, l, host, hl, serv, sl, flags & 0x1f);   // NI_* have the BSD values on bionic too
}

// ---- interfaces: lo0 and the device's network as en0 (Wi-Fi, Ethernet) or pdp_ip0 (cellular).
// struct ifaddrs { next 0, name 8, flags 16, addr 24, netmask 32, dstaddr 40, data 48 }: the same layout; IFF_MULTICAST
// is 0x8000 on Darwin (0x1000 on Linux).
typedef struct difaddrs { struct difaddrs *next; char *name; unsigned flags; void *addr, *netmask, *dstaddr, *data; } difaddrs;
static const char *ios_ifname(const char *l) {
  if (!strncmp(l, "lo", 2)) return "lo0";
  if (!strncmp(l, "wlan", 4) || !strncmp(l, "eth", 3)) return "en0";
  if (!strncmp(l, "rmnet", 5) || !strncmp(l, "ccmni", 5) || !strncmp(l, "radio", 5)) return "pdp_ip0";
  return NULL;
}
static int s_getifaddrs(difaddrs **out) {
  struct ifaddrs *l; if (getifaddrs(&l)) return -1;
  difaddrs *first = NULL, **tail = &first;
  for (struct ifaddrs *p = l; p; p = p->ifa_next) {
    if (!p->ifa_addr || (p->ifa_addr->sa_family != AF_INET && p->ifa_addr->sa_family != AF_INET6)) continue;
    const char *nm = ios_ifname(p->ifa_name); if (!nm) continue;
    difaddrs *e = gh_calloc(1, sizeof *e + 3 * 28 + 16);
    uint8_t *b = (uint8_t *)(e + 1); char *name = (char *)b + 84; strcpy(name, nm);
    socklen_t sl = p->ifa_addr->sa_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6), dl = 28;
    sa_out((void *)p->ifa_addr, sl, b, &dl); e->addr = b;
    if (p->ifa_netmask) { dl = 28; struct sockaddr_storage m; memset(&m, 0, sizeof m); memcpy(&m, p->ifa_netmask, sl); m.ss_family = p->ifa_addr->sa_family; sa_out(&m, sl, b + 28, &dl); e->netmask = b + 28; }
    unsigned f = p->ifa_flags & 0xfff; if (p->ifa_flags & IFF_MULTICAST) f |= 0x8000; e->flags = f;
    e->name = name; *tail = e; tail = &e->next;
  }
  freeifaddrs(l);
  *out = first; return 0;
}
static void s_freeifaddrs(difaddrs *e) { while (e) { difaddrs *n = e->next; gh_free(e); e = n; } }
static unsigned s_if_nametoindex(const char *n) {
  struct ifaddrs *l; unsigned r = 0; if (getifaddrs(&l)) return 0;
  for (struct ifaddrs *p = l; p && !r; p = p->ifa_next) { const char *m = ios_ifname(p->ifa_name); if (m && !strcmp(m, n)) r = if_nametoindex(p->ifa_name); }
  freeifaddrs(l); return r;
}

extern void dv_ioctl(void);
#define S(n, f) { n, (void *)f }
const host_sym socket_table[] = {
  S("_socket", s_socket), S("_socketpair", s_socketpair), S("_bind", s_bind), S("_connect", s_connect), S("_listen", s_listen),
  S("_accept", s_accept), S("_getsockname", s_getsockname), S("_getpeername", s_getpeername), S("_shutdown", s_shutdown),
  S("_send", s_send), S("_recv", s_recv), S("_sendto", s_sendto), S("_recvfrom", s_recvfrom), S("_sendmsg", s_sendmsg), S("_recvmsg", s_recvmsg),
  S("_setsockopt", s_setsockopt), S("_getsockopt", s_getsockopt),
  S("_select", s_select), S("_select$DARWIN_EXTSN", s_select), S("___darwin_check_fd_set_overflow", s_check_fd_set_overflow), S("_poll", s_poll),
  S("_ioctl", dv_ioctl), S("_inet_pton", s_inet_pton), S("_inet_ntop", s_inet_ntop), S("_inet_addr", inet_addr), S("_inet_aton", inet_aton), S("_inet_ntoa", inet_ntoa),
  S("_getaddrinfo", s_getaddrinfo), S("_freeaddrinfo", s_freeaddrinfo), S("_gai_strerror", s_gai_strerror), S("_getnameinfo", s_getnameinfo),
  S("_getifaddrs", s_getifaddrs), S("_freeifaddrs", s_freeifaddrs), S("_if_nametoindex", s_if_nametoindex),
  { NULL, NULL }
};
void sockets_reset(void) { memset(nosig, 0, sizeof nosig); }
