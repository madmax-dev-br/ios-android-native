// Locales and multibyte characters for the guest, as the ios-browser-lab's libsystem/locale.js models them (measured on
// macOS): only the C (POSIX) locale's tables exist. Darwin's C locale has the "NONE" encoding (one byte per character,
// MB_CUR_MAX 1, byte b <-> wchar_t b for all 256 values); LC_CTYPE also accepts UTF-8 names (MB_CUR_MAX 4, strict UTF-8:
// no overlong forms, no surrogates, nothing above U+10FFFF). A regional name for any other category is refused (NULL /
// ENOENT), as on a device that lacks the locale. A locale_t is a handle made here; uselocale gives a thread its own.
// Darwin's numbering differs from Linux's: LC_ALL 0, COLLATE 1, CTYPE 2, MONETARY 3, NUMERIC 4, TIME 5, MESSAGES 6;
// masks COLLATE 1, CTYPE 2, MESSAGES 4, MONETARY 8, NUMERIC 16, TIME 32. The *_l functions behave as the C locale
// except for the encoding.
#define _GNU_SOURCE
#include "runtime.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#define D_EILSEQ 92
#define D_ENOENT 2
#define D_EINVAL 22
#define LOC_MAGIC 0x4c6f6361u
typedef struct { uint32_t magic; char names[7][48]; } dloc;   // names[1..6] by category

static const int MASK_CAT[6][2] = { { 1, 1 }, { 2, 2 }, { 4, 6 }, { 8, 3 }, { 16, 4 }, { 32, 5 } };
static const char *CATS[7] = { "LC_ALL", "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME", "LC_MESSAGES" };
static dloc g_global = { LOC_MAGIC, { "C", "C", "C", "C", "C", "C", "C" } };
static const dloc g_c = { LOC_MAGIC, { "C", "C", "C", "C", "C", "C", "C" } };
static dloc *g_c_handle;                 // _c_locale's handle
static __thread dloc *t_loc;             // uselocale's; NULL: the global locale
static pthread_mutex_t loc_lock = PTHREAD_MUTEX_INITIALIZER;
#define LC_GLOBAL ((void *)-1)

static void set_errno(int e) { guest_set_errno(e); }   // Darwin numbering, as the guest reads it through ___error

static const char *valid(int cat, const char *name) {
  if (!strcmp(name, "C") || !strcmp(name, "POSIX")) return "C";
  if (!strcmp(name, "C.UTF-8")) return "C.UTF-8";
  if (cat == 2) {   // LC_CTYPE: the encoding only. Any <region>.UTF-8 name is taken (the lab accepts the names macOS lists)
    size_t l = strlen(name);
    if (!strcmp(name, "UTF-8") || (l > 6 && (!strcmp(name + l - 6, ".UTF-8") || !strcmp(name + l - 5, ".utf8")))) return name;
  }
  return NULL;
}
static const char *from_env(int cat) {
  const char *v;
  extern char **guest_environ;
  const char *keys[3] = { "LC_ALL", CATS[cat], "LANG" };
  for (int k = 0; k < 3; k++) {
    size_t l = strlen(keys[k]);
    for (char **e = guest_environ; *e; e++) if (!strncmp(*e, keys[k], l) && (*e)[l] == '=' && (*e)[l + 1]) { v = *e + l + 1; return v; }
  }
  return "C";
}
// is_l: the locale argument of an *_l function (NULL there means C); otherwise the thread's current locale
static const dloc *names_of(const void *loc, int is_l) {
  if (!is_l) return t_loc ? t_loc : &g_global;
  if (loc == LC_GLOBAL) return &g_global;
  if (!loc) return &g_c;
  const dloc *d = loc;
  if (d->magic != LOC_MAGIC) guest_fail("locale: %p is not a locale_t this runtime made", loc);
  return d;
}
static int utf8(const void *loc, int is_l) { return strcmp(names_of(loc, is_l)->names[2], "C") != 0; }

static char g_query[7][300];
static const char *query_all(const dloc *d, char *buf) {
  int same = 1; for (int k = 2; k <= 6; k++) if (strcmp(d->names[k], d->names[1])) same = 0;
  if (same) { snprintf(buf, 300, "%s", d->names[1]); return buf; }
  snprintf(buf, 300, "%s/%s/%s/%s/%s/%s", d->names[1], d->names[2], d->names[3], d->names[4], d->names[5], d->names[6]);
  return buf;
}
static char *d_setlocale(int cat, const char *want) {
  if (cat < 0 || cat > 6) { set_errno(D_EINVAL); return NULL; }
  pthread_mutex_lock(&loc_lock);
  char *r = NULL;
  if (!want) { r = (char *)(cat == 0 ? query_all(&g_global, g_query[0]) : strcpy(g_query[cat], g_global.names[cat])); goto out; }
  dloc next = g_global; int ok = 1;
  if (cat == 0) {
    if (strchr(want, '/')) {
      char tmp[300]; snprintf(tmp, sizeof tmp, "%s", want); char *save = NULL; int k = 1;
      for (char *p = strtok_r(tmp, "/", &save); p && ok; p = strtok_r(NULL, "/", &save), k++) {
        const char *v = k <= 6 ? valid(k, p) : NULL; if (!v) ok = 0; else snprintf(next.names[k], 48, "%s", v);
      }
      if (k != 7) ok = 0;
    } else if (!strcmp(want, "UTF-8")) ok = 0;   // an LC_CTYPE name only (LC_ALL refuses it, as macOS)
    else for (int k = 1; k <= 6 && ok; k++) { const char *v = valid(k, *want ? want : from_env(k)); if (!v) ok = 0; else snprintf(next.names[k], 48, "%s", v); }
  } else { const char *v = valid(cat, *want ? want : from_env(cat)); if (!v) ok = 0; else snprintf(next.names[cat], 48, "%s", v); }
  if (!ok) { console_printf("[runtime] setlocale(%s, \"%s\"): refused (only C, POSIX, C.UTF-8, and UTF-8 names for LC_CTYPE exist here)\n", CATS[cat], want); goto out; }
  g_global = next;
  r = (char *)(cat == 0 ? query_all(&g_global, g_query[0]) : strcpy(g_query[cat], g_global.names[cat]));
out:
  pthread_mutex_unlock(&loc_lock);
  return r;
}
static void *d_newlocale(int mask, const char *want, void *base) {
  dloc d = *(base ? names_of(base, 1) : &g_c);
  if (!want) want = "C";
  for (int i = 0; i < 6; i++) if (mask & MASK_CAT[i][0]) {
    int k = MASK_CAT[i][1]; const char *v = valid(k, *want ? want : from_env(k));
    if (!v) { console_printf("[runtime] newlocale(0x%x, \"%s\"): refused (only C, POSIX, C.UTF-8, and UTF-8 names for LC_CTYPE exist here)\n", mask, want); set_errno(D_ENOENT); return NULL; }
    snprintf(d.names[k], 48, "%s", v);
  }
  dloc *h = gh_malloc(sizeof *h); *h = d; h->magic = LOC_MAGIC;
  if (base && base != LC_GLOBAL && base != g_c_handle) { ((dloc *)base)->magic = 0; gh_free(base); }   // POSIX: base is consumed
  return h;
}
static void *d_duplocale(void *loc) { dloc *h = gh_malloc(sizeof *h); *h = *(loc ? names_of(loc, 1) : names_of(NULL, 0)); h->magic = LOC_MAGIC; return h; }
static int d_freelocale(void *loc) { if (loc && loc != LC_GLOBAL && loc != g_c_handle) { names_of(loc, 1); ((dloc *)loc)->magic = 0; gh_free(loc); } return 0; }
static void *d_uselocale(void *loc) {
  void *prev = t_loc ? (void *)t_loc : LC_GLOBAL;
  if (loc == LC_GLOBAL) t_loc = NULL;
  else if (loc) { names_of(loc, 1); t_loc = loc; }
  return prev;
}
static const char *d_querylocale(int mask, void *loc) {
  const dloc *d = names_of(loc, 1); int k = 2;
  for (int i = 0; i < 6; i++) if (mask & MASK_CAT[i][0]) { k = MASK_CAT[i][1]; break; }
  return d->names[k];
}
// struct lconv of the C locale (Darwin layout: 10 char* then the char fields)
static struct { char *s[10]; char c[18]; } g_lconv;
static void *d_localeconv(void) {
  if (!g_lconv.s[0]) { g_lconv.s[0] = "."; for (int i = 1; i < 10; i++) g_lconv.s[i] = ""; memset(g_lconv.c, 127, sizeof g_lconv.c); }
  return &g_lconv;
}
static void *d_localeconv_l(void *loc) { (void)loc; return d_localeconv(); }
static int d_mb_cur_max(void) { return utf8(NULL, 0) ? 4 : 1; }
static int d_mb_cur_max_l(void *loc) { return utf8(loc, 1) ? 4 : 1; }

// ---- UTF-8. An mbstate_t (128 bytes on Darwin) keeps a partial character: byte 0 = bytes held, bytes 1..3 = them.
static int need(uint8_t b) { return b < 0x80 ? 1 : b >= 0xc2 && b <= 0xdf ? 2 : b >= 0xe0 && b <= 0xef ? 3 : b >= 0xf0 && b <= 0xf4 ? 4 : 0; }
static int cont_ok(uint8_t b0, int i, uint8_t b) {
  if (b < 0x80 || b > 0xbf) return 0;
  if (i != 1) return 1;
  if (b0 == 0xe0) return b >= 0xa0; if (b0 == 0xed) return b <= 0x9f; if (b0 == 0xf0) return b >= 0x90; if (b0 == 0xf4) return b <= 0x8f;
  return 1;
}
static uint8_t st_mbrtowc[128], st_mbrlen[128], st_mbtowc[128], st_mblen[128], st_wcrtomb[128], st_mbsrtowcs[128];
// returns bytes of s used (0 for NUL), (size_t)-1 or (size_t)-2
static size_t mbrtowc_u(int32_t *pwc, const uint8_t *s, size_t len, uint8_t *ps, int u8) {
  if (!s) { memset(ps, 0, 8); return 0; }
  if (!len) return (size_t)-2;
  if (!u8) { if (pwc) *pwc = s[0]; return s[0] ? 1 : 0; }
  uint8_t bytes[4]; int k = ps[0]; memcpy(bytes, ps + 1, 3);
  size_t used = 0;
  for (;;) {
    if (k && !need(bytes[0])) { memset(ps, 0, 8); set_errno(D_EILSEQ); return (size_t)-1; }
    if (k >= 1 && k == need(bytes[0])) break;
    if (used >= len) { ps[0] = (uint8_t)k; memcpy(ps + 1, bytes, 3); return (size_t)-2; }
    uint8_t b = s[used++];
    if (k && !cont_ok(bytes[0], k, b)) { memset(ps, 0, 8); set_errno(D_EILSEQ); return (size_t)-1; }
    bytes[k++] = b;
  }
  memset(ps, 0, 8);
  int32_t w = k == 1 ? bytes[0] : k == 2 ? ((bytes[0] & 0x1f) << 6) | (bytes[1] & 0x3f)
    : k == 3 ? ((bytes[0] & 0x0f) << 12) | ((bytes[1] & 0x3f) << 6) | (bytes[2] & 0x3f)
    : ((bytes[0] & 0x07) << 18) | ((bytes[1] & 0x3f) << 12) | ((bytes[2] & 0x3f) << 6) | (bytes[3] & 0x3f);
  if (pwc) *pwc = w;
  return w == 0 ? 0 : used;
}
static int encode(int32_t w, uint8_t *o) {
  if (w < 0) return -1;
  if (w < 0x80) { o[0] = (uint8_t)w; return 1; }
  if (w < 0x800) { o[0] = 0xc0 | (w >> 6); o[1] = 0x80 | (w & 0x3f); return 2; }
  if (w >= 0xd800 && w <= 0xdfff) return -1;
  if (w < 0x10000) { o[0] = 0xe0 | (w >> 12); o[1] = 0x80 | ((w >> 6) & 0x3f); o[2] = 0x80 | (w & 0x3f); return 3; }
  if (w <= 0x10ffff) { o[0] = 0xf0 | (w >> 18); o[1] = 0x80 | ((w >> 12) & 0x3f); o[2] = 0x80 | ((w >> 6) & 0x3f); o[3] = 0x80 | (w & 0x3f); return 4; }
  return -1;
}
static size_t wcrtomb_u(char *s, int32_t w, uint8_t *ps, int u8) {
  if (ps) memset(ps, 0, 8);
  if (!s) return 1;
  if (!u8) { if (w < 0 || w > 255) { set_errno(D_EILSEQ); return (size_t)-1; } s[0] = (char)w; return 1; }
  int n = encode(w, (uint8_t *)s); if (n < 0) { set_errno(D_EILSEQ); return (size_t)-1; } return (size_t)n;
}

static size_t d_mbrtowc(int32_t *pwc, const char *s, size_t n, uint8_t *ps) { return mbrtowc_u(pwc, (const uint8_t *)s, n, ps ? ps : st_mbrtowc, utf8(NULL, 0)); }
static size_t d_mbrtowc_l(int32_t *pwc, const char *s, size_t n, uint8_t *ps, void *l) { return mbrtowc_u(pwc, (const uint8_t *)s, n, ps ? ps : st_mbrtowc, utf8(l, 1)); }
static size_t d_mbrlen(const char *s, size_t n, uint8_t *ps) { return mbrtowc_u(NULL, (const uint8_t *)s, n, ps ? ps : st_mbrlen, utf8(NULL, 0)); }
static size_t d_mbrlen_l(const char *s, size_t n, uint8_t *ps, void *l) { return mbrtowc_u(NULL, (const uint8_t *)s, n, ps ? ps : st_mbrlen, utf8(l, 1)); }
static int mbtowc_u(int32_t *pwc, const char *s, size_t n, uint8_t *st, int u8) {
  if (!s) { memset(st, 0, 8); return 0; }
  size_t r = mbrtowc_u(pwc, (const uint8_t *)s, n, st, u8);
  if (r == (size_t)-2) { memset(st, 0, 8); set_errno(D_EILSEQ); return -1; }
  return (int)r;
}
static int d_mbtowc(int32_t *pwc, const char *s, size_t n) { return mbtowc_u(pwc, s, n, st_mbtowc, utf8(NULL, 0)); }
static int d_mbtowc_l(int32_t *pwc, const char *s, size_t n, void *l) { return mbtowc_u(pwc, s, n, st_mbtowc, utf8(l, 1)); }
static int d_mblen(const char *s, size_t n) { return mbtowc_u(NULL, s, n, st_mblen, utf8(NULL, 0)); }
static int d_mblen_l(const char *s, size_t n, void *l) { return mbtowc_u(NULL, s, n, st_mblen, utf8(l, 1)); }
static size_t d_wcrtomb(char *s, int32_t w, uint8_t *ps) { return wcrtomb_u(s, w, ps ? ps : st_wcrtomb, utf8(NULL, 0)); }
static size_t d_wcrtomb_l(char *s, int32_t w, uint8_t *ps, void *l) { return wcrtomb_u(s, w, ps ? ps : st_wcrtomb, utf8(l, 1)); }
static int d_wctomb(char *s, int32_t w) { return s ? (int)wcrtomb_u(s, w, NULL, utf8(NULL, 0)) : 0; }
static int d_wctomb_l(char *s, int32_t w, void *l) { return s ? (int)wcrtomb_u(s, w, NULL, utf8(l, 1)) : 0; }
static int32_t btowc_u(int c, int u8) { if (c == -1) return -1; if (u8 && (c & 0xff) >= 0x80) return -1; return c & 0xff; }
static int32_t d_btowc(int c) { return btowc_u(c, utf8(NULL, 0)); }
static int32_t d_btowc_l(int c, void *l) { return btowc_u(c, utf8(l, 1)); }
static int wctob_u(int32_t w, int u8) { if (w < 0 || w > (u8 ? 0x7f : 0xff)) return -1; return w; }
static int d_wctob(int32_t w) { return wctob_u(w, utf8(NULL, 0)); }
static int d_wctob_l(int32_t w, void *l) { return wctob_u(w, utf8(l, 1)); }

// the string conversions: nms bytes at most (mbsnrtowcs) into len wide characters at most
static size_t mbsnrtowcs_u(int32_t *dst, const char **src, size_t nms, size_t len, uint8_t *ps, int u8) {
  const char *s = *src; size_t count = 0;
  while (!dst || count < len) {
    int32_t w; size_t r = mbrtowc_u(&w, (const uint8_t *)s, nms, ps, u8);
    if (r == (size_t)-1) { *src = s; return (size_t)-1; }
    if (r == (size_t)-2) { if (dst) *src = s + nms; return count; }   // the source ended inside a character (held in ps)
    if (r == 0) { if (dst) { dst[count] = 0; *src = NULL; } return count; }
    if (dst) dst[count] = w;
    s += r; nms -= r; count++;
  }
  *src = s; return count;
}
static size_t d_mbsnrtowcs(int32_t *d, const char **s, size_t nms, size_t len, uint8_t *ps) { return mbsnrtowcs_u(d, s, nms, len, ps ? ps : st_mbsrtowcs, utf8(NULL, 0)); }
static size_t d_mbsnrtowcs_l(int32_t *d, const char **s, size_t nms, size_t len, uint8_t *ps, void *l) { return mbsnrtowcs_u(d, s, nms, len, ps ? ps : st_mbsrtowcs, utf8(l, 1)); }
static size_t d_mbsrtowcs(int32_t *d, const char **s, size_t len, uint8_t *ps) { return mbsnrtowcs_u(d, s, (size_t)-1, len, ps ? ps : st_mbsrtowcs, utf8(NULL, 0)); }
static size_t d_mbsrtowcs_l(int32_t *d, const char **s, size_t len, uint8_t *ps, void *l) { return mbsnrtowcs_u(d, s, (size_t)-1, len, ps ? ps : st_mbsrtowcs, utf8(l, 1)); }
static size_t d_mbstowcs(int32_t *d, const char *s, size_t len) { uint8_t ps[128] = { 0 }; return mbsnrtowcs_u(d, &s, (size_t)-1, len, ps, utf8(NULL, 0)); }
static size_t d_mbstowcs_l(int32_t *d, const char *s, size_t len, void *l) { uint8_t ps[128] = { 0 }; return mbsnrtowcs_u(d, &s, (size_t)-1, len, ps, utf8(l, 1)); }
static size_t wcsnrtombs_u(char *dst, const int32_t **src, size_t nwc, size_t len, int u8) {
  const int32_t *s = *src; size_t count = 0; char buf[4];
  for (; nwc; nwc--, s++) {
    if (!*s) { if (dst) { if (count < len) { dst[count] = 0; *src = NULL; } else *src = s; } return count; }
    size_t r = wcrtomb_u(buf, *s, NULL, u8);
    if (r == (size_t)-1) { if (dst) *src = s; return (size_t)-1; }
    if (dst) { if (count + r > len) { *src = s; return count; } memcpy(dst + count, buf, r); }
    count += r;
  }
  if (dst) *src = s;
  return count;
}
static size_t d_wcsnrtombs(char *d, const int32_t **s, size_t nwc, size_t len, uint8_t *ps) { if (ps) memset(ps, 0, 8); return wcsnrtombs_u(d, s, nwc, len, utf8(NULL, 0)); }
static size_t d_wcsnrtombs_l(char *d, const int32_t **s, size_t nwc, size_t len, uint8_t *ps, void *l) { if (ps) memset(ps, 0, 8); return wcsnrtombs_u(d, s, nwc, len, utf8(l, 1)); }
static size_t d_wcsrtombs(char *d, const int32_t **s, size_t len, uint8_t *ps) { if (ps) memset(ps, 0, 8); return wcsnrtombs_u(d, s, (size_t)-1, len, utf8(NULL, 0)); }
static size_t d_wcsrtombs_l(char *d, const int32_t **s, size_t len, uint8_t *ps, void *l) { if (ps) memset(ps, 0, 8); return wcsnrtombs_u(d, s, (size_t)-1, len, utf8(l, 1)); }
static size_t d_wcstombs(char *d, const int32_t *s, size_t len) { return wcsnrtombs_u(d, &s, (size_t)-1, len, utf8(NULL, 0)); }
static size_t d_wcstombs_l(char *d, const int32_t *s, size_t len, void *l) { return wcsnrtombs_u(d, &s, (size_t)-1, len, utf8(l, 1)); }

// ---- the rest of the *_l family: the C locale's behavior
extern int dsh_ctype_maskrune(int c, unsigned long mask);
extern int dsh_ctype_tolower(int c), dsh_ctype_toupper(int c);
static int d_maskrune_l(int c, unsigned long m, void *l) { (void)l; return dsh_ctype_maskrune(c, m); }
static int d_tolower_l(int c, void *l) { (void)l; return dsh_ctype_tolower(c); }
static int d_toupper_l(int c, void *l) { (void)l; return dsh_ctype_toupper(c); }
static int d_strcoll_l(const char *a, const char *b, void *l) { (void)l; return strcmp(a, b); }   // C collates by byte value
static size_t d_strxfrm_l(char *d, const char *s, size_t n, void *l) {
  (void)l; size_t k = strlen(s); if (n) { size_t m = k < n - 1 ? k : n - 1; memcpy(d, s, m); d[m] = 0; } return k;
}
static int d_wcscoll_l(const int32_t *a, const int32_t *b, void *l) { (void)l; for (;; a++, b++) { if (*a != *b) return *a < *b ? -1 : 1; if (!*a) return 0; } }
static size_t d_wcsxfrm_l(int32_t *d, const int32_t *s, size_t n, void *l) {
  (void)l; size_t k = 0; while (s[k]) k++;
  if (n) { size_t m = k < n - 1 ? k : n - 1; memcpy(d, s, 4 * m); d[m] = 0; } return k;
}
static size_t d_strftime_l(char *s, size_t n, const char *f, const struct tm *t, void *l) { (void)l; return strftime(s, n, f, t); }
static double d_strtod_l(const char *s, char **e, void *l) { (void)l; return strtod(s, e); }
static float d_strtof_l(const char *s, char **e, void *l) { (void)l; return strtof(s, e); }
// printf with a locale: the C locale's formatting (the trampolines in tramp.S hand the variadic slots on)
extern int dsh_snprintf(char *buf, size_t n, const char *fmt, const uint64_t *va);
extern int dsh_asprintf(char **ret, const char *fmt, const uint64_t *va);
int dsh_snprintf_l(char *b, size_t n, void *l, const char *fmt, const uint64_t *va) { (void)l; return dsh_snprintf(b, n, fmt, va); }
int dsh_asprintf_l(char **r, void *l, const char *fmt, const uint64_t *va) { (void)l; return dsh_asprintf(r, fmt, va); }
extern void dv_snprintf_l(void), dv_asprintf_l(void);
static void *g_c_locale_var;   // _c_locale: a locale_t variable holding the C locale's handle

void locale_init(void) {
  if (!g_c_handle) { g_c_handle = calloc(1, sizeof *g_c_handle); *g_c_handle = g_c; }
  g_c_locale_var = g_c_handle;
  g_global = g_c;
}

#define E(n, f) { n, (void *)f }
const host_sym locale_table[] = {
  E("_setlocale", d_setlocale), E("_newlocale", d_newlocale), E("_duplocale", d_duplocale), E("_freelocale", d_freelocale),
  E("_uselocale", d_uselocale), E("_querylocale", d_querylocale), E("_localeconv", d_localeconv), E("_localeconv_l", d_localeconv_l),
  E("__c_locale", &g_c_locale_var), E("____mb_cur_max", d_mb_cur_max), E("____mb_cur_max_l", d_mb_cur_max_l),
  E("_mbrtowc", d_mbrtowc), E("_mbrtowc_l", d_mbrtowc_l), E("_mbrlen", d_mbrlen), E("_mbrlen_l", d_mbrlen_l),
  E("_mbtowc", d_mbtowc), E("_mbtowc_l", d_mbtowc_l), E("_mblen", d_mblen), E("_mblen_l", d_mblen_l),
  E("_wcrtomb", d_wcrtomb), E("_wcrtomb_l", d_wcrtomb_l), E("_wctomb", d_wctomb), E("_wctomb_l", d_wctomb_l),
  E("_btowc", d_btowc), E("_btowc_l", d_btowc_l), E("_wctob", d_wctob), E("_wctob_l", d_wctob_l),
  E("_mbsrtowcs", d_mbsrtowcs), E("_mbsrtowcs_l", d_mbsrtowcs_l), E("_mbsnrtowcs", d_mbsnrtowcs), E("_mbsnrtowcs_l", d_mbsnrtowcs_l),
  E("_mbstowcs", d_mbstowcs), E("_mbstowcs_l", d_mbstowcs_l),
  E("_wcsrtombs", d_wcsrtombs), E("_wcsrtombs_l", d_wcsrtombs_l), E("_wcsnrtombs", d_wcsnrtombs), E("_wcsnrtombs_l", d_wcsnrtombs_l),
  E("_wcstombs", d_wcstombs), E("_wcstombs_l", d_wcstombs_l),
  E("___maskrune_l", d_maskrune_l), E("____tolower_l", d_tolower_l), E("____toupper_l", d_toupper_l),
  E("_strcoll_l", d_strcoll_l), E("_strxfrm_l", d_strxfrm_l), E("_wcscoll_l", d_wcscoll_l), E("_wcsxfrm_l", d_wcsxfrm_l),
  E("_strftime_l", d_strftime_l), E("_strtod_l", d_strtod_l), E("_strtof_l", d_strtof_l), E("_strtold_l", d_strtod_l),
  E("_snprintf_l", dv_snprintf_l), E("_asprintf_l", dv_asprintf_l),
  { NULL, NULL }
};
