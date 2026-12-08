// Assets.car reader (see car.h): the ios-browser-lab's assetscar/reader and abi/host-additions/assets-car.mjs in C, with the
// same layout knowledge (assetscar/FORMAT.md) and the same answers; the JavaScript it follows is named per section.
// BOM integers are big-endian, everything inside the catalog's blocks little-endian.
#include "car.h"
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "lzfse.h"
#include "lzvn_decode_base.h"

// ---------------- errors: a decode or parse failure unwinds to the entry point with its message
typedef struct { jmp_buf jb; char *err; size_t errlen; } trap;
static __thread trap *T;
__attribute__((noreturn, format(printf, 1, 2))) static void fail(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  if (T && T->err && T->errlen) vsnprintf(T->err, T->errlen, fmt, ap);
  va_end(ap);
  longjmp(T->jb, 1);
}
static void default_report(const char *m) { fprintf(stderr, "[assets] %s\n", m); }
static void (*report_fn)(const char *) = default_report;
void car_set_report(void (*r)(const char *)) { report_fn = r ? r : default_report; }
__attribute__((format(printf, 1, 2))) static void reportf(const char *fmt, ...) {
  char b[700]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); report_fn(b);
}

// ---------------- bytes
typedef struct { const uint8_t *p; size_t n; } span;
static span sub(span s, size_t off, size_t len) {
  if (off > s.n) fail("read past the end of a block (offset %zu of %zu)", off, s.n);
  if (len > s.n - off) len = s.n - off;   // as Uint8Array.subarray: clamped
  return (span){ s.p + off, len };
}
static void need(span s, size_t off, size_t len) { if (off > s.n || len > s.n - off) fail("read past the end of a block (%zu bytes at %zu of %zu)", len, off, s.n); }
static uint16_t le16(span s, size_t o) { need(s, o, 2); return (uint16_t)(s.p[o] | s.p[o + 1] << 8); }
static uint32_t le32(span s, size_t o) { need(s, o, 4); return (uint32_t)s.p[o] | (uint32_t)s.p[o + 1] << 8 | (uint32_t)s.p[o + 2] << 16 | (uint32_t)s.p[o + 3] << 24; }
static uint32_t be32(span s, size_t o) { need(s, o, 4); return (uint32_t)s.p[o] << 24 | (uint32_t)s.p[o + 1] << 16 | (uint32_t)s.p[o + 2] << 8 | (uint32_t)s.p[o + 3]; }
static uint16_t be16(span s, size_t o) { need(s, o, 2); return (uint16_t)(s.p[o] << 8 | s.p[o + 1]); }
static double lef64(span s, size_t o) { need(s, o, 8); double d; memcpy(&d, s.p + o, 8); return d; }
static int tag_is(span s, size_t o, const char *t) { return o + 4 <= s.n && !memcmp(s.p + o, t, 4); }
// a NUL-terminated string field
static void cstr(span s, char *out, size_t cap) { size_t n = 0; while (n < s.n && s.p[n] && n + 1 < cap) { out[n] = (char)s.p[n]; n++; } out[n] = 0; }

typedef struct { uint8_t *p; size_t n, cap; } buf;
static void bput(buf *b, const uint8_t *d, size_t n) {
  if (b->n + n > b->cap) { size_t c = b->cap ? b->cap : 4096; while (c < b->n + n) c *= 2; b->p = realloc(b->p, c); b->cap = c; }
  memcpy(b->p + b->n, d, n); b->n += n;
}

// ---------------- LZFSE / LZVN (lzfse.mjs's role, by Apple's lzfse): output grows until the stream fits
static uint8_t *lz_inflate(span src, size_t hint, size_t *outn) {
  int lzfse = src.n >= 3 && src.p[0] == 'b' && src.p[1] == 'v' && src.p[2] == 'x';
  size_t cap = hint ? hint : src.n * 4 + 64;
  static __thread uint8_t *scratch; if (!scratch) scratch = malloc(lzfse_decode_scratch_size() + 1);
  for (;;) {
    uint8_t *o = malloc(cap + 1);
    size_t n;
    if (lzfse) {
      n = lzfse_decode_buffer(o, cap, src.p, src.n, scratch);
      if (n == 0 && src.n > 8) { free(o); fail("LZFSE: the stream does not decode"); }
      if (n == cap) { free(o); cap *= 2; continue; }   // full: maybe cut short
    } else {
      lzvn_decoder_state st; memset(&st, 0, sizeof st);
      st.src = src.p; st.src_end = src.p + src.n; st.dst = st.dst_begin = o; st.dst_end = o + cap;
      lzvn_decode(&st);
      n = (size_t)(st.dst - o);
      if (!st.end_of_stream && n == cap) { free(o); cap *= 2; continue; }
    }
    *outn = n; return o;
  }
}

// ---------------- BOM store (bom.mjs)
typedef struct { uint32_t addr, len; } bblock;
typedef struct { char name[64]; uint32_t id; } bvar;
typedef struct { span file; bblock *blocks; uint32_t nblocks; bvar *vars; uint32_t nvars; } bom;

static span bom_block(bom *b, uint32_t id) {
  if (id >= b->nblocks) fail("BOM block %u does not exist", id);
  if ((uint64_t)b->blocks[id].addr + b->blocks[id].len > b->file.n) fail("BOM block %u out of range", id);
  return (span){ b->file.p + b->blocks[id].addr, b->blocks[id].len };
}
static int bom_var(bom *b, const char *name, uint32_t *id) { for (uint32_t i = 0; i < b->nvars; i++) if (!strcmp(b->vars[i].name, name)) { *id = b->vars[i].id; return 1; } return 0; }
static void bom_open(bom *b, span f) {
  memset(b, 0, sizeof *b); b->file = f;
  if (f.n < 32 || memcmp(f.p, "BOMStore", 8)) fail("not a BOM store (magic \"BOMStore\" missing)");
  uint32_t io = be32(f, 16), il = be32(f, 20), vo = be32(f, 24), vl = be32(f, 28);
  if ((uint64_t)io + il > f.n || (uint64_t)vo + vl > f.n) fail("BOM index or vars out of range");
  uint32_t n = be32(f, io);
  b->blocks = calloc(n ? n : 1, sizeof *b->blocks);
  for (uint32_t i = 0; i < n; i++) { size_t p = io + 4 + (size_t)i * 8; if (p + 8 > (size_t)io + il) break; b->blocks[i].addr = be32(f, p); b->blocks[i].len = be32(f, p + 4); b->nblocks = i + 1; }
  size_t p = vo; uint32_t vc = be32(f, p); p += 4;
  b->vars = calloc(vc ? vc : 1, sizeof *b->vars);
  for (uint32_t i = 0; i < vc; i++) {
    need(f, p, 5); uint32_t id = be32(f, p); uint8_t len = f.p[p + 4]; need(f, p + 5, len);
    size_t k = len < 63 ? len : 63; memcpy(b->vars[i].name, f.p + p + 5, k); b->vars[i].name[k] = 0; b->vars[i].id = id; b->nvars = i + 1;
    p += 5 + len;
  }
}
// every {key block, value block} of a tree variable, leaves left to right
typedef void (*tree_fn)(void *ctx, span key, span value);
static void bom_tree(bom *b, const char *name, tree_fn fn, void *ctx) {
  uint32_t id; if (!bom_var(b, name, &id)) return;
  span t = bom_block(b, id);
  if (!tag_is(t, 0, "tree")) fail("BOM variable %s is not a tree", name);
  uint32_t paths = be32(t, 8);
  for (int guard = 0;; guard++) {
    if (guard > 64) fail("BOM tree loop");
    span pb = bom_block(b, paths);
    if (be16(pb, 0)) break;
    paths = be32(pb, 12);
  }
  for (int guard = 0; paths; guard++) {
    if (guard > (int)b->nblocks) fail("BOM leaf loop");
    span pb = bom_block(b, paths);
    uint16_t count = be16(pb, 2); uint32_t fwd = be32(pb, 4);
    for (uint16_t i = 0; i < count; i++) {
      uint32_t v = be32(pb, 12 + (size_t)i * 8), k = be32(pb, 16 + (size_t)i * 8);
      fn(ctx, bom_block(b, k), bom_block(b, v));
    }
    paths = fwd;
  }
}

// ---------------- the catalog (car.mjs)
enum { A_IDENTIFIER = 17, A_SCALE = 12, A_IDIOM = 15, A_APPEARANCE = 7, A_LOCALIZATION = 13, A_GAMUT = 24, A_SCH = 20, A_SCV = 21,
       A_MEMORY = 22, A_GRAPHICS = 23, A_DEPLOYMENT = 25, A_GLYPH_WEIGHT = 26, A_GLYPH_SIZE = 27, NATTR = 32 };
enum { T_IMAGE, T_COLOR, T_DATA, T_VECTOR, T_VGLYPH, T_MULTISIZE, T_PACKED, T_OTHER };
static const char *COMPRESSION[] = { "uncompressed", "rle", "zip", "lzvn", "lzfse", "jpeg-lzfse", "blurred", "astc", "palette-img", "hevc", "deepmap-lzfse", "deepmap2" };
static const char *layout_name(int l, char *tmp, size_t n) {
  static const struct { int v; const char *n; } L[] = {
    {6,"gradient"},{7,"effect"},{9,"vector"},{10,"one-part-fixed"},{11,"one-part-tile"},{12,"one-part-scale"},
    {20,"three-part-horizontal-tile"},{21,"three-part-horizontal-scale"},{22,"three-part-horizontal-uniform"},
    {23,"three-part-vertical-tile"},{24,"three-part-vertical-scale"},{25,"three-part-vertical-uniform"},
    {30,"nine-part-tile"},{31,"nine-part-scale"},{32,"nine-part-horizontal-uniform"},{33,"nine-part-vertical-uniform"},
    {34,"nine-part-edges-only"},{40,"six-part"},{50,"animation-filmstrip"},{1000,"data"},{1001,"external-link"},{1002,"layer-stack"},
    {1003,"internal-link"},{1004,"packed-image"},{1005,"name-list"},{1007,"texture"},{1008,"texture-image"},{1009,"color"},
    {1010,"multisize-image"},{1011,"layer-reference"},{1012,"content-rendition"},{1013,"recognition-object"},{1017,"vector-glyph"},
    // an Icon Composer icon (Xcode 27.2): named after assetutil's AssetType of the same renditions; their contents are not read
    {1019,"icon-image-stack"},{1020,"icon-group"},{1021,"named-gradient"} };
  for (size_t i = 0; i < sizeof L / sizeof *L; i++) if (L[i].v == l) return L[i].n;
  snprintf(tmp, n, "layout-%d", l); return tmp;
}

typedef struct { uint32_t x, y, w, h; } rect;
typedef struct {
  uint16_t key[NATTR]; uint32_t has;       // key values by attribute id; has: bit per attribute in the key format
  int type;
  // CSI header
  uint32_t flags, width, height, colorspace; uint16_t layout; char pixfmt[5], name[129]; int pflen; span payload;
  int nslices; rect slices[9]; int has_metrics; uint32_t metrics_w, metrics_h; uint32_t bytes_per_row; char uti[128];
  int has_link; rect link_rect; uint16_t link_layout; uint16_t link_key[NATTR]; uint32_t link_has;
  int compression;                         // CELM code (9: hevc), -1 none, 100 jpeg, 101 heif
  span glyph_metrics;                      // a vector glyph's metrics record (TLV 1018), empty when none
  uint32_t width_r, height_r;              // the image's size (metrics for encoded ones)
  int template_intent;                     // 1 template, 2 original, 0 automatic
  int color_space, ncomps; double comps[8];   // color
  // the decoded bitmap (premultiplied RGBA), cached
  uint8_t *rgba; int dw, dh; char *derr;
  uint8_t *raw; size_t rawn;               // a data set's or JPEG's file, cached
} rend;

typedef struct { char *name; int ident; } facet;
typedef struct { uint16_t id; char name[64]; } named;
typedef struct { int dark, scale; char *name; int rend; } group;

struct car {
  uint8_t *bytes; bom b;
  uint32_t keyfmt[NATTR]; int nkey;
  named appear[32]; int nappear;
  facet *facets; int nfacets, capf;
  rend *r; int nr, capr;
  group *groups; int ngroups, capg;
};

static void parse_link(rend *r, span d) {
  if (!tag_is(d, 0, "KLNI")) fail("internal link: missing \"INLK\" tag");
  r->has_link = 1;
  r->link_rect = (rect){ le32(d, 8), le32(d, 12), le32(d, 16), le32(d, 20) };
  r->link_layout = le16(d, 24);
  uint16_t n = le16(d, 26);
  for (size_t q = 30; q + 4 <= 28 + (size_t)n; q += 4) {
    uint16_t a = le16(d, q), v = le16(d, q + 2);
    if (!a) break;
    if (a < NATTR) { r->link_key[a] = v; r->link_has |= 1u << a; }
  }
}

static void parse_csi(rend *r, span b) {
  if (!tag_is(b, 0, "ISTC")) fail("rendition: missing \"CTSI\" header");
  r->flags = le32(b, 8); r->width = le32(b, 12); r->height = le32(b, 16);
  uint32_t pf = le32(b, 24);
  r->pixfmt[0] = (char)(pf >> 24); r->pixfmt[1] = (char)(pf >> 16); r->pixfmt[2] = (char)(pf >> 8); r->pixfmt[3] = (char)pf; r->pixfmt[4] = 0;
  r->pflen = 4; while (r->pflen > 0 && r->pixfmt[r->pflen - 1] == ' ') r->pixfmt[--r->pflen] = 0;   // trailing spaces only (NULs stay, as the JS string keeps them)
  r->colorspace = le32(b, 28) & 0xf;
  r->layout = le16(b, 36);
  cstr(sub(b, 40, 128), r->name, sizeof r->name);
  uint32_t tlvlen = le32(b, 168);
  size_t p = 184, end = 184 + (size_t)tlvlen;
  while (p + 8 <= end) {
    uint32_t t = le32(b, p), l = le32(b, p + 4);
    span d = sub(b, p + 8, l);
    if (t == 0x3e9) { uint32_t n = le32(d, 0); r->nslices = n > 9 ? 9 : (int)n; for (int i = 0; i < r->nslices; i++) r->slices[i] = (rect){ le32(d, 4 + 16 * i), le32(d, 8 + 16 * i), le32(d, 12 + 16 * i), le32(d, 16 + 16 * i) }; if (n > 9) r->nslices = (int)n; }
    else if (t == 0x3eb) { if (le32(d, 0) > 0) { r->has_metrics = 1; r->metrics_w = le32(d, 4 + 16); r->metrics_h = le32(d, 4 + 20); } }
    else if (t == 0x3ed) { uint32_t n = le32(d, 0); cstr(sub(d, 8, n), r->uti, sizeof r->uti); }
    else if (t == 0x3ef) r->bytes_per_row = le32(d, 0);
    else if (t == 0x3f2) parse_link(r, d);
    else if (t == 1018) r->glyph_metrics = d;
    p += 8 + l;
  }
  r->payload = end <= b.n ? (span){ b.p + end, b.n - end } : (span){ b.p + b.n, 0 };
  r->template_intent = r->flags & 8 ? 1 : r->flags & 0x10 ? 0 : 2;
}

static void describe(rend *r) {
  span p = r->payload;
  r->compression = -1;
  int is_vector = !!(r->flags & 4);
  if (r->layout == 1009 || tag_is(p, 0, "RLOC")) {
    r->type = T_COLOR;
    uint32_t fl = le32(p, 8), n = le32(p, 12);
    r->color_space = (int)(fl & 0xff); r->ncomps = n > 8 ? 8 : (int)n;
    for (int i = 0; i < r->ncomps; i++) r->comps[i] = lef64(p, 16 + 8 * (size_t)i);
  } else if (r->layout == 1003 && r->has_link) r->type = T_IMAGE;
  else if (r->layout == 1004) { r->type = T_PACKED; if (tag_is(p, 0, "MLEC")) r->compression = (int)le32(p, 8); }
  else if (r->layout == 1000) r->type = T_DATA;
  else if (r->layout == 1010) r->type = T_MULTISIZE;
  else if (r->layout == 1017) r->type = T_VGLYPH;
  else if (r->layout == 9 || (is_vector && !tag_is(p, 0, "MLEC"))) r->type = T_VECTOR;
  else if (tag_is(p, 0, "MLEC")) { r->type = T_IMAGE; r->compression = (int)le32(p, 8); }
  else if (tag_is(p, 0, "DWAR")) {
    int jpeg = !strcmp(r->pixfmt, "JPEG"), heif = !strcmp(r->pixfmt, "HEIF");
    r->type = jpeg || heif ? T_IMAGE : T_DATA; if (jpeg) r->compression = 100; if (heif) r->compression = 101;
  } else r->type = T_OTHER;
  if (r->type == T_IMAGE) {
    r->width_r = r->width; r->height_r = r->height;
    if (!r->width_r && r->has_metrics) { r->width_r = r->metrics_w; r->height_r = r->metrics_h; }
  }
}

typedef struct { car *c; int which; } tctx;
static void on_named(void *x, span k, span v) {
  car *c = ((tctx *)x)->c;
  if (c->nappear >= 32) return;
  named *n = &c->appear[c->nappear++]; n->id = le16(v, 0);
  size_t m = k.n < 63 ? k.n : 63; memcpy(n->name, k.p, m); n->name[m] = 0;
}
static void on_facet(void *x, span k, span v) {
  car *c = ((tctx *)x)->c;
  if (c->nfacets == c->capf) { c->capf = c->capf ? c->capf * 2 : 64; c->facets = realloc(c->facets, (size_t)c->capf * sizeof *c->facets); }
  facet *f = &c->facets[c->nfacets++];
  f->name = strndup((const char *)k.p, k.n); f->ident = -1;
  uint16_t n = le16(v, 4);
  for (uint16_t i = 0; i < n; i++) if (le16(v, 6 + 4 * (size_t)i) == A_IDENTIFIER) f->ident = le16(v, 8 + 4 * (size_t)i);
}
static void on_rendition(void *x, span k, span v) {
  car *c = ((tctx *)x)->c;
  if (c->nr == c->capr) { c->capr = c->capr ? c->capr * 2 : 64; c->r = realloc(c->r, (size_t)c->capr * sizeof *c->r); }
  rend *r = &c->r[c->nr++]; memset(r, 0, sizeof *r);
  for (int i = 0; i < c->nkey; i++) { uint32_t a = c->keyfmt[i]; if (a < NATTR) { r->key[a] = le16(k, 2 * (size_t)i); r->has |= 1u << a; } }
  parse_csi(r, v);
  describe(r);
}

car *car_open(const uint8_t *bytes, size_t len, char *err, size_t errlen) {
  car *c = calloc(1, sizeof *c);
  trap t = { .err = err, .errlen = errlen }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; car_free(c); return NULL; }
  c->bytes = malloc(len ? len : 1); memcpy(c->bytes, bytes, len);
  bom_open(&c->b, (span){ c->bytes, len });
  uint32_t id;
  if (!bom_var(&c->b, "CARHEADER", &id)) fail("not an asset catalog: no CARHEADER");
  if (!tag_is(bom_block(&c->b, id), 0, "RATC")) fail("CARHEADER: missing \"RATC\" tag");
  if (!bom_var(&c->b, "KEYFORMAT", &id)) fail("KEYFORMAT: missing");
  span kf = bom_block(&c->b, id);
  if (!tag_is(kf, 0, "tmfk")) fail("KEYFORMAT: missing \"kfmt\" tag");
  uint32_t n = le32(kf, 8); c->nkey = n > NATTR ? NATTR : (int)n;
  for (int i = 0; i < c->nkey; i++) c->keyfmt[i] = le32(kf, 12 + 4 * (size_t)i);
  tctx x = { c, 0 };
  bom_tree(&c->b, "APPEARANCEKEYS", on_named, &x);
  bom_tree(&c->b, "FACETKEYS", on_facet, &x);
  bom_tree(&c->b, "RENDITIONS", on_rendition, &x);
  T = prev;
  return c;
}

void car_free(car *c) {
  if (!c) return;
  for (int i = 0; i < c->nfacets; i++) free(c->facets[i].name);
  for (int i = 0; i < c->nr; i++) { free(c->r[i].rgba); free(c->r[i].derr); free(c->r[i].raw); }
  for (int i = 0; i < c->ngroups; i++) free(c->groups[i].name);
  free(c->facets); free(c->r); free(c->groups); free(c->b.blocks); free(c->b.vars); free(c->bytes); free(c);
}

static facet *find_facet(car *c, const char *name, size_t nl) {
  for (int i = 0; i < c->nfacets; i++) if (strlen(c->facets[i].name) == nl && !memcmp(c->facets[i].name, name, nl)) return &c->facets[i];
  return NULL;
}
static uint16_t K(const rend *r, int a) { return (r->has >> a) & 1 ? r->key[a] : 0; }

// ---------------- rendition selection (select.mjs)
static int appearance_id(car *c, const char *n) { for (int i = 0; i < c->nappear; i++) if (!strcmp(c->appear[i].name, n)) return c->appear[i].id; return -1; }
static int select_rendition(car *c, const char *name, size_t nl, int scale, int dark, int p3) {
  facet *f = find_facet(c, name, nl);
  if (!f || f->ident < 0) return -1;
  int *cand = malloc(sizeof(int) * (size_t)(c->nr + 1)); int nc = 0;
  for (int i = 0; i < c->nr; i++) {
    rend *r = &c->r[i];
    if (K(r, A_IDENTIFIER) == f->ident && (r->has >> A_IDENTIFIER & 1) && (r->type == T_IMAGE || r->type == T_COLOR || r->type == T_DATA || r->type == T_VECTOR || r->type == T_VGLYPH || r->type == T_MULTISIZE)) cand[nc++] = i;
  }
  int best = -1;
  if (!nc) goto out;
  { int m = 0; for (int i = 0; i < nc; i++) if (c->r[cand[i]].type != T_VECTOR && c->r[cand[i]].type != T_VGLYPH) cand[m++] = cand[i]; if (m) nc = m; else {
      // all vector: keep them (cand untouched)
    } }
  // an app icon set's "MultiSized Image" (layout 1010) only lists the sizes of its member images: those images are the
  // answer (a single-size 1024 icon has both at scale 1, where the list would otherwise tie with the image)
  { int m = 0; for (int i = 0; i < nc; i++) if (c->r[cand[i]].type != T_MULTISIZE) cand[m++] = cand[i]; if (m) nc = m; }
  { int m = 0; for (int i = 0; i < nc; i++) if (K(&c->r[cand[i]], A_IDIOM) == 1) m++;
    int want = m ? 1 : 0, k = 0; for (int i = 0; i < nc; i++) if (K(&c->r[cand[i]], A_IDIOM) == want) cand[k++] = cand[i]; nc = k; }
  if (!nc) goto out;
  int order[5], no = 0;
  { const char *dk[] = { "UIAppearanceDark", "UIAppearanceAny" }, *lt[] = { "UIAppearanceLight", "UIAppearanceAny" };
    const char **o = dark ? dk : lt; int has0 = 0;
    for (int i = 0; i < 2; i++) { int id = appearance_id(c, o[i]); if (id >= 0) { order[no++] = id; if (id == 0) has0 = 1; } }
    if (!has0) order[no++] = 0; }
  #define APR(r) ({ int _v = K(r, A_APPEARANCE), _k = 1000000; for (int _i = 0; _i < no; _i++) if (order[_i] == _v) { _k = _i; break; } _k; })
  { int k = 0; for (int i = 0; i < nc; i++) if (APR(&c->r[cand[i]]) != 1000000) cand[k++] = cand[i]; nc = k; }
  if (!nc) goto out;
  int dt = 0, gc = 0, mc = 0;
  for (int i = 0; i < nc; i++) { rend *r = &c->r[cand[i]]; if (K(r, A_DEPLOYMENT) > dt) dt = K(r, A_DEPLOYMENT); if (K(r, A_GRAPHICS) > gc) gc = K(r, A_GRAPHICS); if (K(r, A_MEMORY) > mc) mc = K(r, A_MEMORY); }
  long bs[10] = { 0 };
  for (int i = 0; i < nc; i++) {
    rend *r = &c->r[cand[i]];
    int s = K(r, A_SCALE);
    long sc = (!s || r->type == T_COLOR || r->type == T_DATA || s == scale) ? 0 : s > scale ? 10 + (s - scale) : 100 + (scale - s);
    int g = K(r, A_GAMUT);
    long gr = p3 ? (g == 1 ? 0 : 1) : (g == 0 ? 0 : 1);
    long sh = K(r, A_SCH) == 0 ? 0 : 2, sv = K(r, A_SCV) == 0 ? 0 : 2;   // traits ask for size class "any"
    long loc = K(r, A_LOCALIZATION) == 0 ? 1 : 2;
    #define BELOW(v, lim) ((v) <= (lim) ? (long)(lim) - (v) : 1000000L + (v))
    long sc_[10] = { K(r, A_IDIOM) == 1 ? 0 : 1, APR(r), sc, gr, sh, sv, loc, BELOW(K(r, A_DEPLOYMENT), dt), BELOW(K(r, A_GRAPHICS), gc), BELOW(K(r, A_MEMORY), mc) };
    int better = best < 0;
    if (!better) for (int k = 0; k < 10; k++) if (sc_[k] != bs[k]) { better = sc_[k] < bs[k]; break; }
    if (better) { best = cand[i]; memcpy(bs, sc_, sizeof bs); }
  }
out:
  free(cand);
  return best;
}

// ---------------- bitmaps
static int bpp_of(const char *f) {
  if (!strcmp(f, "ARGB") || !strcmp(f, "BGRA") || !strcmp(f, "GA16")) return 4;
  if (!strcmp(f, "GA8") || !strcmp(f, "RGB5")) return 2;
  if (!strcmp(f, "RGBW")) return 8;
  if (!strcmp(f, "A8")) return 1;
  return 0;
}

static uint8_t *decode_rle(span d, uint32_t W, uint32_t rows, int bpp) {
  if (le32(d, 4) != W || le32(d, 8) != rows) fail("rle: header %ux%u for %ux%u", le32(d, 4), le32(d, 8), W, rows);
  uint8_t *out = calloc((size_t)W * rows * bpp + 1, 1);
  for (uint32_t y = 0; y < rows; y++) {
    size_t q = le32(d, 12 + 4 * (size_t)y); uint32_t x = 0;
    while (x < W) {
      uint32_t hd = le32(d, q); q += 4; uint32_t n = hd & 0x7fffffff;
      if (x + n > W) { free(out); fail("rle: run overflows row %u", y); }
      if (hd & 0x80000000u) { need(d, q, (size_t)bpp); for (uint32_t i = 0; i < n; i++) memcpy(out + ((size_t)y * W + x + i) * bpp, d.p + q, (size_t)bpp); q += (size_t)bpp; }
      else { need(d, q, (size_t)n * bpp); memcpy(out + ((size_t)y * W + x) * bpp, d.p + q, (size_t)n * bpp); q += (size_t)n * bpp; }
      x += n;
    }
  }
  return out;
}

static uint8_t *decode_palette_img(span raw, uint32_t W, uint32_t rows) {
  if (le32(raw, 0) != 0xcafef00du) fail("palette-img: missing 0xCAFEF00D magic");
  uint32_t count = le16(raw, 8);
  span pal = sub(raw, 10, (size_t)count * 4), idx = sub(raw, 10 + (size_t)count * 4, raw.n);
  need(pal, 0, (size_t)count * 4);
  int bits = count <= 2 ? 1 : count <= 4 ? 2 : count <= 16 ? 4 : count <= 256 ? 8 : 16;
  size_t stride = (((size_t)W * bits + 15) / 16) * 2;
  if (idx.n < stride * rows) fail("palette-img: %zu index bytes for %ux%u at %d bits", idx.n, W, rows, bits);
  size_t n = (size_t)W * rows;
  uint8_t *out = malloc(n * 4 + 1);
  for (size_t i = 0; i < n; i++) {
    size_t x = i % W, y = i / W, row = y * stride; uint32_t k;
    if (bits == 16) k = idx.p[row + 2 * x] | idx.p[row + 2 * x + 1] << 8;
    else { size_t bp = x * bits, q = row + 2 * (bp >> 4); uint32_t word = idx.p[q] | idx.p[q + 1] << 8; k = (word >> (16 - bits - (bp & 15))) & ((1u << bits) - 1); }
    if (k >= count) { free(out); fail("palette-img: index %u >= %u", k, count); }
    out[i * 4] = pal.p[k * 4 + 3]; out[i * 4 + 1] = pal.p[k * 4 + 2]; out[i * 4 + 2] = pal.p[k * 4 + 1]; out[i * 4 + 3] = pal.p[k * 4];
  }
  return out;
}

// ---------------- deepmap containers (deepmap.mjs)
static void decode_predicted(span raw, uint32_t W, uint32_t H, int C, uint8_t *dst) {
  size_t n = (size_t)W * H; int NC = C == 4 ? 3 : 1, alpha = C == 4 || C == 2;
  size_t needn = (alpha ? n : 0) + H + 2 * (size_t)NC * n;
  if (raw.n < needn) fail("deepmap2/predicted: %zu bytes, expected %zu", raw.n, needn);
  const uint8_t *A = alpha ? raw.p : NULL; size_t q = alpha ? n : 0;
  const uint8_t *modes = raw.p + q; q += H;
  const uint8_t *hi = raw.p + q; q += (size_t)NC * n;
  const uint8_t *lo = raw.p + q;
  int32_t *T_ = malloc(sizeof(int32_t) * n * NC + 4);
  for (uint32_t y = 0; y < H; y++) {
    int m = modes[y];
    if (m > 4) { free(T_); fail("undecodable: deepmap2/predicted row filter %d", m); }
    for (uint32_t x = 0; x < W; x++) {
      long i = (long)y * W + x, ia = x > 0 ? i - 1 : -1, ib = y > 0 ? i - (long)W : -1, ic = x > 0 && y > 0 ? i - (long)W - 1 : -1;
      long sel = -2;
      if (m == 1) {
        int32_t a = ia >= 0 ? T_[ia * NC] : 0, b = ib >= 0 ? T_[ib * NC] : 0, cc = ic >= 0 ? T_[ic * NC] : 0;
        sel = labs((long)b - cc) <= labs((long)a - cc) ? ia : ib;
      }
      for (int k = 0; k < NC; k++) {
        int raw16 = hi[i * NC + k] << 8 | lo[i * NC + k];
        int r = raw16 & 1 ? -(raw16 >> 1) : raw16 >> 1;
        int32_t a = ia >= 0 ? T_[ia * NC + k] : 0, b = ib >= 0 ? T_[ib * NC + k] : 0, pred;
        switch (m) {
          case 0: pred = 0; break;
          case 1: pred = sel >= 0 ? T_[sel * NC + k] : 0; break;
          case 2: pred = a; break;
          case 3: pred = b; break;
          default: pred = x == 0 ? b : (int32_t)((a + b + 1) / 2);   // C division truncates toward zero, as Math.trunc
        }
        T_[i * NC + k] = pred + r;
      }
    }
  }
  for (size_t i = 0; i < n; i++) {
    if (NC == 3) {
      int32_t Y = T_[i * 3], cb = T_[i * 3 + 1], cr = T_[i * 3 + 2];
      int32_t R = Y - cb - cr, G = Y + cr, B = Y + cb - cr;
      if ((R | G | B) & ~255) { free(T_); fail("deepmap2/predicted: component out of range at pixel %zu", i); }
      dst[i * 4] = (uint8_t)B; dst[i * 4 + 1] = (uint8_t)G; dst[i * 4 + 2] = (uint8_t)R; dst[i * 4 + 3] = A[i];
    } else {
      int32_t g = T_[i];
      if (g & ~255) { free(T_); fail("deepmap2/predicted: gray out of range at pixel %zu", i); }
      if (C == 2) { dst[i * 2] = (uint8_t)g; dst[i * 2 + 1] = A[i]; } else dst[i] = (uint8_t)g;
    }
  }
  free(T_);
}

static uint8_t *decode_dmp2(span b, uint32_t rows, uint32_t width) {
  uint32_t magic = le32(b, 0);
  if (magic != 0x32706d64u && magic != 0x70616d64u) fail("deepmap: missing \"dmp2\"/\"dmap\" magic");
  int dmap = magic == 0x70616d64u;
  need(b, 0, 8);
  int kind = b.p[4], v1 = b.p[5], v2 = b.p[6], C = b.p[7];
  size_t q = 8; uint32_t W = width, bandH = 0;
  if (!dmap) { W = le16(b, q); bandH = le16(b, q + 2); q += 4; }
  span pal = { 0 }; uint32_t pcount = 0;
  if (kind == 4) { pcount = le16(b, q); q += 4; pal = sub(b, q, (size_t)pcount * C); need(pal, 0, (size_t)pcount * C); q += (size_t)pcount * C; }
  size_t data_start = q;
  const char *mn = dmap ? "dmap" : "dmp2";
  if (W != width) fail("deepmap: container width %u for a %u-pixel rendition", W, width);
  if (C != 4 && C != 2 && C != 1) fail("deepmap2: unsupported channel count %d", C);
  if (v1 != 1 || v2 != 0x0a) fail("deepmap2: unknown header bytes %d,%d (kind %d)", v1, v2, kind);
  size_t outn = (size_t)W * rows * C;
  uint8_t *out = calloc(outn + 1, 1);
  if (kind == 1) { if (data_start + outn > b.n) { free(out); fail("deepmap2/raw: truncated"); } memcpy(out, b.p + data_start, outn); return out; }
  if (kind != 2 && kind != 3 && kind != 4) { free(out); fail("undecodable: deepmap2/kind%d", kind); }
  int ns = 0, capn = 16; span *st = malloc(sizeof *st * (size_t)capn);
  for (size_t p = data_start; p + 4 <= b.n;) {
    uint32_t len = le32(b, p); p += 4;
    if (!len) break;
    if (p + len > b.n) { free(st); free(out); fail("%s: stream length %u out of range", mn, len); }
    if (ns == capn) { capn *= 2; st = realloc(st, sizeof *st * (size_t)capn); }
    st[ns++] = (span){ b.p + p, len }; p += len;
  }
  if (!ns) { free(st); free(out); fail("%s: no data stream", mn); }
  // st is freed on every way out below (the error paths leak it only when a stream does not decode: rare and small)
  int NC = C == 4 ? 3 : 1;
  #define BAND_BYTES(bh) ((C == 4 || C == 2 ? (size_t)W * (bh) : 0) + (bh) + 2 * (size_t)NC * W * (bh))
  if (dmap && ns > 1) {
    // 256 x 256 tiles, one stream each, rows of tiles from the top, each from the left
    uint32_t TS = 256, tx = (W + TS - 1) / TS, ty = (rows + TS - 1) / TS;
    if ((uint32_t)ns != tx * ty) { free(out); fail("undecodable: dmap with %d streams for %ux%u", ns, W, rows); }
    for (int k = 0; k < ns; k++) {
      uint32_t x0 = (k % tx) * TS, y0 = (k / tx) * TS, sw = W - x0 < TS ? W - x0 : TS, sh = rows - y0 < TS ? rows - y0 : TS;
      buf one = { 0 }; bput(&one, b.p, data_start);
      uint8_t l4[4] = { (uint8_t)st[k].n, (uint8_t)(st[k].n >> 8), (uint8_t)(st[k].n >> 16), (uint8_t)(st[k].n >> 24) };
      bput(&one, l4, 4); bput(&one, st[k].p, st[k].n);
      trap t = { .err = T->err, .errlen = T->errlen }; trap *prev = T; T = &t;
      if (setjmp(t.jb)) { T = prev; free(one.p); free(out); longjmp(T->jb, 1); }
      uint8_t *s = decode_dmp2((span){ one.p, one.n }, sh, sw);
      T = prev; free(one.p);
      for (uint32_t y = 0; y < sh; y++) memcpy(out + (((size_t)y0 + y) * W + x0) * C, s + (size_t)y * sw * C, (size_t)sw * C);
      free(s);
    }
    free(st);
    return out;
  }
  if (kind == 2) {
    uint32_t bh0 = bandH ? bandH : rows, y0 = 0;
    for (int k = 0; k < ns; k++) {
      if (y0 >= rows) { free(out); fail("%s/predicted: more bands than rows", mn); }
      uint32_t bh = rows - y0 < bh0 ? rows - y0 : bh0;
      size_t rn; uint8_t *raw = lz_inflate(st[k], BAND_BYTES(bh), &rn);
      trap t = { .err = T->err, .errlen = T->errlen }; trap *prev = T; T = &t;
      if (setjmp(t.jb)) { T = prev; free(raw); free(out); longjmp(T->jb, 1); }
      decode_predicted((span){ raw, rn }, W, bh, C, out + (size_t)y0 * W * C);
      T = prev; free(raw);
      y0 += bh;
    }
    if (y0 != rows) { free(out); fail("%s/predicted: bands cover %u of %u rows", mn, y0, rows); }
    free(st);
    return out;
  }
  buf raw = { 0 };
  if (ns == 1) { size_t rn; uint8_t *r = lz_inflate(st[0], outn, &rn); raw.p = r; raw.n = rn; raw.cap = rn; }
  else for (int k = 0; k < ns; k++) { size_t rn; uint8_t *r = lz_inflate(st[k], 0, &rn); bput(&raw, r, rn); free(r); }
  if (kind == 3) {
    if (raw.n < outn) { free(raw.p); free(out); fail("%s/plain: %zu bytes for %zu", mn, raw.n, outn); }
    memcpy(out, raw.p, outn);
  } else {
    size_t n = (size_t)W * rows; int isz = pcount <= 256 ? 1 : 2;
    if (raw.n < n * isz) { free(raw.p); free(out); fail("%s/palette: %zu index bytes for %zu pixels", mn, raw.n, n); }
    for (size_t i = 0; i < n; i++) {
      uint32_t ix = isz == 1 ? raw.p[i] : (uint32_t)(raw.p[2 * i] | raw.p[2 * i + 1] << 8);
      if (ix >= pcount) { free(raw.p); free(out); fail("%s/palette: index %u >= %u", mn, ix, pcount); }
      for (int k = 0; k < C; k++) out[i * C + k] = pal.p[ix * C + k];
    }
  }
  free(raw.p);
  free(st);
  return out;
}

// one chunk of rows -> stored pixels (fmt's bytes per pixel, tight rows)
static uint8_t *decode_chunk(int comp, span data, uint32_t W, uint32_t rows, const char *fmt, uint32_t bytes_per_row) {
  int bpp = bpp_of(fmt);
  if (!bpp) fail("undecodable: pixel-format/%s", fmt);
  size_t needn = (size_t)W * rows * bpp, tight = (size_t)W * bpp;
  #define TAKE(raw_, rn_, what) do { \
    uint8_t *_o = malloc(needn + 1); \
    if (bytes_per_row > tight && rows && (rn_) >= (size_t)bytes_per_row * (rows - 1) + tight) { \
      for (uint32_t _y = 0; _y < rows; _y++) memcpy(_o + _y * tight, (raw_) + (size_t)_y * bytes_per_row, tight); \
    } else { if ((rn_) < needn) { free(_o); fail("%s: %zu bytes for %zu", what, (size_t)(rn_), needn); } memcpy(_o, (raw_), needn); } \
    return _o; } while (0)
  switch (comp) {
    case 0: TAKE(data.p, data.n, "uncompressed");
    case 1: return decode_rle(data, W, rows, bpp);
    case 3: case 4: {
      size_t rn; uint8_t *r = comp == 3 ? NULL : lz_inflate(data, needn, &rn);
      if (comp == 3) {   // lzvn: always the raw stream
        lzvn_decoder_state s; size_t cap = needn ? needn : 64;
        for (;;) {
          r = malloc(cap + 1); memset(&s, 0, sizeof s); s.src = data.p; s.src_end = data.p + data.n; s.dst = s.dst_begin = r; s.dst_end = r + cap;
          lzvn_decode(&s); rn = (size_t)(s.dst - r);
          if (!s.end_of_stream && rn == cap) { free(r); cap *= 2; continue; }
          break;
        }
      }
      trap t = { .err = T->err, .errlen = T->errlen }; trap *prev = T; T = &t;
      if (setjmp(t.jb)) { T = prev; free(r); longjmp(T->jb, 1); }
      uint8_t *o = malloc(needn + 1);
      if (bytes_per_row > tight && rows && rn >= (size_t)bytes_per_row * (rows - 1) + tight) for (uint32_t y = 0; y < rows; y++) memcpy(o + y * tight, r + (size_t)y * bytes_per_row, tight);
      else { if (rn < needn) { free(o); fail("%s: %zu bytes for %zu", comp == 3 ? "lzvn" : "lzfse", rn, needn); } memcpy(o, r, needn); }
      T = prev; free(r); return o;
    }
    case 8: {
      if (bpp != 4) fail("undecodable: palette-img/%s", fmt);
      size_t rn; uint8_t *r = lz_inflate(data, needn, &rn);
      trap t = { .err = T->err, .errlen = T->errlen }; trap *prev = T; T = &t;
      if (setjmp(t.jb)) { T = prev; free(r); longjmp(T->jb, 1); }
      uint8_t *o = decode_palette_img((span){ r, rn }, W, rows);
      T = prev; free(r); return o;
    }
    case 10: case 11: {
      if (strcmp(fmt, "ARGB") && strcmp(fmt, "GA8")) fail("undecodable: %s/%s", COMPRESSION[comp], fmt);
      span inner = sub(data, 16, le32(data, 8));
      if (inner.n >= 8 && inner.p[7] != bpp) fail("%s: %d channels for pixel format %s", COMPRESSION[comp], inner.p[7], fmt);
      uint8_t *px = decode_dmp2(inner, rows, W);
      return px;   // its length is W * rows * channels, the format's bytes per pixel for ARGB (4) and GA8 (2)
    }
    default:
      if (comp >= 0 && comp < (int)(sizeof COMPRESSION / sizeof *COMPRESSION)) fail("undecodable: %s", COMPRESSION[comp]);
      fail("undecodable: compression-%d", comp);
  }
}

// stored pixels -> premultiplied RGBA8
static uint8_t *to_rgba(const uint8_t *px, size_t n, const char *fmt) {
  uint8_t *o = calloc(n * 4 + 1, 1);
  if (!strcmp(fmt, "ARGB") || !strcmp(fmt, "BGRA")) for (size_t i = 0; i < n; i++) { o[i * 4] = px[i * 4 + 2]; o[i * 4 + 1] = px[i * 4 + 1]; o[i * 4 + 2] = px[i * 4]; o[i * 4 + 3] = px[i * 4 + 3]; }
  else if (!strcmp(fmt, "GA8")) for (size_t i = 0; i < n; i++) { o[i * 4] = o[i * 4 + 1] = o[i * 4 + 2] = px[i * 2]; o[i * 4 + 3] = px[i * 2 + 1]; }
  else if (!strcmp(fmt, "A8")) for (size_t i = 0; i < n; i++) o[i * 4 + 3] = px[i];
  else if (!strcmp(fmt, "RGB5")) for (size_t i = 0; i < n; i++) {
    unsigned v = px[i * 2] | px[i * 2 + 1] << 8;
    #define E5(c) (uint8_t)(((c) << 3) | ((c) >> 2))
    o[i * 4] = E5((v >> 10) & 31); o[i * 4 + 1] = E5((v >> 5) & 31); o[i * 4 + 2] = E5(v & 31); o[i * 4 + 3] = 255;
  } else { free(o); fail("undecodable: pixel-format/%s", fmt); }
  return o;
}

static rend *link_target(car *c, rend *from) {
  rend *best = NULL; int bestagree = -1, nfit = 0;
  for (int i = 0; i < c->nr; i++) {
    rend *x = &c->r[i];
    if (x->type != T_PACKED) continue;
    int ok = 1;
    for (int a = 0; a < NATTR && ok; a++) if ((from->link_has >> a) & 1) ok = K(x, a) == from->link_key[a];
    if (!ok) continue;
    nfit++;
    int agree = 0;
    for (int k = 0; k < c->nkey; k++) { uint32_t a = c->keyfmt[k]; if (a >= NATTR || ((from->link_has >> a) & 1) || a == A_IDENTIFIER) continue; if (K(x, (int)a) == K(from, (int)a)) agree++; }
    if (!best || agree > bestagree) { best = x; bestagree = agree; }
  }
  (void)nfit;
  return best;
}

// The HEIF file of a HEVC-coded rendition: the 'RAWD' data as it is ('HEIF' pixel format), or the file inside a 'CELM'
// payload of compression 9, which is `u32 1, u32 length` then the file (the lab's assetscar/FORMAT.md section 10)
static uint8_t *raw_data(rend *r, size_t *n);
static uint8_t *heif_file(rend *r, size_t *n) {
  if (r->compression == 101) return raw_data(r, n);
  span p = r->payload;
  if (!tag_is(p, 0, "MLEC")) fail("rendition \"%s\": missing \"CELM\" header", r->name);
  span d = sub(p, 16, le32(p, 12));
  if (d.n < 8 || le32(d, 0) != 1) fail("rendition \"%s\": hevc payload starts with %u, not 1", r->name, d.n >= 4 ? le32(d, 0) : 0);
  uint32_t len = le32(d, 4);
  if (8 + (size_t)len > d.n) fail("rendition \"%s\": hevc payload of %u bytes in %zu", r->name, len, d.n - 8);
  uint8_t *o = malloc(len + 1); memcpy(o, d.p + 8, len); *n = len; return o;
}
static car_heif_decoder heif_decoder;
void car_set_heif_decoder(car_heif_decoder d) { heif_decoder = d; }

static void decode_image(car *c, rend *r) {
  if (r->rgba) return;
  if (r->derr) fail("%s", r->derr);
  char err[400]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; r->derr = strdup(err); fail("%s", err); }
  if (r->type == T_IMAGE && r->has_link) {
    rend *a = link_target(c, r);
    if (!a) fail("internal link of \"%s\" points to a missing rendition", r->name);
    decode_image(c, a);
    rect L = r->link_rect;
    long top = (long)a->dh - L.y - L.h;
    if ((long)L.x + L.w > a->dw || top < 0) fail("internal link rect outside atlas for \"%s\"", r->name);
    uint8_t *o = malloc((size_t)L.w * L.h * 4 + 1);
    for (uint32_t row = 0; row < L.h; row++) memcpy(o + (size_t)row * L.w * 4, a->rgba + (((size_t)top + row) * a->dw + L.x) * 4, (size_t)L.w * 4);
    r->rgba = o; r->dw = (int)L.w; r->dh = (int)L.h;
  } else if (r->type == T_IMAGE || r->type == T_PACKED) {
    if (r->compression == 100) fail("undecodable: jpeg (encoded image data, see rawData())");
    if (r->compression == 101 || r->compression == 9) {   // a HEVC-coded HEIF image: the embedder's decoder (car_set_heif_decoder)
      if (!heif_decoder) fail("undecodable: heif (HEVC-coded HEIF image: this embedder offers no HEIF decoder)");
      size_t fl; uint8_t *file = heif_file(r, &fl); int w = 0, h = 0; char why[300] = "";
      uint8_t *st = heif_decoder(file, fl, &w, &h, why, sizeof why);
      free(file);
      if (!st) fail("the HEIF image could not be decoded: %s", why[0] ? why : "the decoder answered nothing");
      uint32_t ew = r->width ? r->width : r->width_r, eh = r->width ? r->height : r->height_r;   // a 'RAWD' HEIF rendition's size is its metrics'
      if ((uint32_t)w != ew || (uint32_t)h != eh) { free(st); fail("HEIF rendition \"%s\" decoded to %dx%d, its header says %ux%u", r->name, w, h, ew, eh); }
      size_t n = (size_t)w * h * 4;   // straight -> premultiplied, rounded as the lab's provideDecoded
      for (size_t i = 0; i < n; i += 4) { unsigned a = st[i + 3]; if (a != 255) for (int k = 0; k < 3; k++) st[i + k] = (uint8_t)lround(st[i + k] * a / 255.0); }
      r->rgba = st; r->dw = w; r->dh = h; T = prev; return;
    }
    span p = r->payload; uint32_t W = r->width, H = r->height; int bpp = bpp_of(r->pixfmt); if (!bpp) bpp = 4;
    if (!tag_is(p, 0, "MLEC")) fail("bitmap: missing \"CELM\" header");
    int comp = (int)le32(p, 8);
    uint8_t *px = calloc((size_t)W * H * bpp + 1, 1); uint32_t y = 0;
    trap t2 = { .err = err, .errlen = sizeof err }; trap *prev2 = T; T = &t2;
    if (setjmp(t2.jb)) { T = prev2; free(px); fail("%s", err); }
    #define PUT(rows_, data_) do { uint8_t *_d = decode_chunk(comp, data_, W, rows_, r->pixfmt, r->bytes_per_row); \
      if ((size_t)(y + (rows_)) * W * bpp > (size_t)W * H * bpp) { free(_d); fail("bitmap chunks cover more than %u rows", H); } \
      memcpy(px + (size_t)y * W * bpp, _d, (size_t)W * (rows_) * bpp); free(_d); y += (rows_); } while (0)
    if (p.n >= 20 && tag_is(p, 16, "KCBC")) {
      uint32_t n = le32(p, 12); size_t q = 16;
      for (uint32_t i = 0; i < n; i++) {
        if (!tag_is(p, q, "KCBC")) fail("bitmap: chunk %u missing \"BCBK\" tag", i);
        uint32_t rows = le32(p, q + 12), len = le32(p, q + 16);
        PUT(rows, sub(p, q + 20, len));
        q += 20 + (size_t)len;
      }
    } else PUT(H, sub(p, 16, le32(p, 12)));
    if (y != H) fail("bitmap chunks cover %u of %u rows", y, H);
    uint8_t *rgba = to_rgba(px, (size_t)W * H, r->pixfmt);
    T = prev2; free(px);
    r->rgba = rgba; r->dw = (int)W; r->dh = (int)H;
  } else fail("rendition \"%s\" is not a bitmap", r->name);
  T = prev;
}

static uint8_t *raw_data(rend *r, size_t *n) {
  span p = r->payload;
  if (!tag_is(p, 0, "DWAR")) fail("rendition \"%s\" has no raw data", r->name);
  uint32_t flags = le32(p, 4), len = le32(p, 8);
  span d = sub(p, 12, len);
  if (flags & 1) return lz_inflate(d, (size_t)len * 4, n);
  uint8_t *o = malloc(d.n + 1); memcpy(o, d.p, d.n); *n = d.n; return o;
}

// ---------------- the host adapter (assets-car.mjs)
static int scale_of(double s) { int v = (int)lround(s); return v ? v : 3; }
static int slicing(const rend *r, int layout, double caps[4], int *resizing) {
  char tmp[32]; const char *nm = layout_name(layout, tmp, sizeof tmp);
  caps[0] = caps[1] = caps[2] = caps[3] = 0; *resizing = -1;
  if (!strstr(nm, "part") || strstr(nm, "one-part")) return 0;
  *resizing = strstr(nm, "tile") ? 1 : 0;
  const rect *s = r->slices;
  if (r->nslices == 9) { caps[0] = s[0].h; caps[1] = s[0].w; caps[2] = s[6].h; caps[3] = s[2].w; return 1; }
  if (r->nslices == 3 && strstr(nm, "horizontal")) { caps[1] = s[0].w; caps[3] = s[2].w; return 1; }
  if (r->nslices == 3 && strstr(nm, "vertical")) { caps[0] = s[0].h; caps[2] = s[2].h; return 1; }
  return 0;
}

int car_image(car *c, const char *name, size_t nl, double scale, int dark, double out[10]) {
  char err[300]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; reportf("image \"%.*s\": %s", (int)nl, name, err); return 0; }
  int sc = scale_of(scale);
  int ri = select_rendition(c, name, nl, sc, dark, 1);
  if (ri < 0 || c->r[ri].type != T_IMAGE) { T = prev; return 0; }
  rend *r = &c->r[ri];
  int id = -1;
  for (int i = 0; i < c->ngroups; i++) if (c->groups[i].dark == dark && c->groups[i].scale == sc && strlen(c->groups[i].name) == nl && !memcmp(c->groups[i].name, name, nl)) { id = i; break; }
  if (id < 0) {
    if (c->ngroups == c->capg) { c->capg = c->capg ? c->capg * 2 : 16; c->groups = realloc(c->groups, (size_t)c->capg * sizeof *c->groups); }
    id = c->ngroups++; c->groups[id] = (group){ dark, sc, strndup(name, nl), ri };
  }
  double s = K(r, A_SCALE) ? K(r, A_SCALE) : 1;   // r.scale (key.scale ?? 1) || 1
  double caps[4]; int resizing;
  int sliced = slicing(r, r->has_link ? r->link_layout : r->layout, caps, &resizing);
  out[0] = id; out[1] = r->width_r; out[2] = r->height_r; out[3] = s; out[4] = r->template_intent;
  for (int k = 0; k < 4; k++) out[5 + k] = sliced ? caps[k] / s : 0;
  out[9] = resizing;
  T = prev;
  return 1;
}

static const double P3_TO_SRGB[3][3] = { { 1.2249401, -0.2249404, 0 }, { -0.0420569, 1.0420571, 0 }, { -0.0196376, -0.0786361, 1.0982735 } };
static double dec_tf(double v) { double a = fabs(v), s = v < 0 ? -1 : v > 0 ? 1 : 0; return s * (a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4)); }
static double enc_tf(double v) { double a = fabs(v), s = v < 0 ? -1 : v > 0 ? 1 : 0; return s * (a <= 0.0031308 ? a * 12.92 : 1.055 * pow(a, 1 / 2.4) - 0.055); }
static const char *CSPACE[] = { "generic", "srgb", "gray gamma 22", "p3", "extended srgb", "extended linear srgb", "extended gray" };

int car_color(car *c, const char *name, size_t nl, int dark, int srgb_gamut, double out[4]) {
  char err[300]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; reportf("color \"%.*s\": %s", (int)nl, name, err); return 0; }
  int ri = select_rendition(c, name, nl, 3, dark, !srgb_gamut);
  T = prev;
  if (ri < 0 || c->r[ri].type != T_COLOR) return 0;
  rend *r = &c->r[ri]; const double *k = r->comps;
  if (r->ncomps == 2) { out[0] = out[1] = out[2] = k[0]; out[3] = k[1]; return 4; }
  double a = r->ncomps > 3 ? k[3] : 1;
  switch (r->color_space) {
    case 1: case 4: out[0] = k[0]; out[1] = k[1]; out[2] = k[2]; out[3] = a; return 4;
    case 5: out[0] = enc_tf(k[0]); out[1] = enc_tf(k[1]); out[2] = enc_tf(k[2]); out[3] = a; return 4;
    case 3: { double l[3] = { dec_tf(k[0]), dec_tf(k[1]), dec_tf(k[2]) };
      for (int i = 0; i < 3; i++) out[i] = enc_tf(P3_TO_SRGB[i][0] * l[0] + P3_TO_SRGB[i][1] * l[1] + P3_TO_SRGB[i][2] * l[2]);
      out[3] = a; return 4; }
    default: {
      char tmp[32]; const char *sp = r->color_space >= 0 && r->color_space < 7 ? CSPACE[r->color_space] : (snprintf(tmp, sizeof tmp, "colorspace-%d", r->color_space), tmp);
      reportf("color \"%.*s\": colour space %s is not converted (components used as sRGB)", (int)nl, name, sp);
      int n = r->ncomps < 4 ? r->ncomps : 4; for (int i = 0; i < n; i++) out[i] = k[i]; return n;
    }
  }
}

long car_data(car *c, const char *name, size_t nl, const uint8_t **bytes, const char **uti) {
  char err[300]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; reportf("data set \"%.*s\": %s", (int)nl, name, err); return -1; }
  int ri = select_rendition(c, name, nl, 3, 0, 1);
  if (ri < 0 || c->r[ri].type != T_DATA) { T = prev; return -1; }
  rend *r = &c->r[ri];
  if (!r->raw) r->raw = raw_data(r, &r->rawn);
  T = prev;
  *bytes = r->raw; *uti = r->uti;
  return (long)r->rawn;
}

const uint8_t *car_bitmap(car *c, int id, int *w, int *h, char *err, size_t errlen) {
  if (id < 0 || id >= c->ngroups) { snprintf(err, errlen, "no image group %d", id); return NULL; }
  rend *r = &c->r[c->groups[id].rend];
  trap t = { .err = err, .errlen = errlen }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; return NULL; }
  decode_image(c, r);
  T = prev;
  *w = r->dw; *h = r->dh;
  return r->rgba;
}

const uint8_t *car_encoded(car *c, int id, size_t *len) {
  if (id < 0 || id >= c->ngroups) return NULL;
  rend *r = &c->r[c->groups[id].rend];
  if (r->compression != 100) return NULL;
  char err[200]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; return NULL; }
  if (!r->raw) r->raw = raw_data(r, &r->rawn);
  T = prev;
  *len = r->rawn; return r->raw;
}

static size_t put(char *b, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static size_t put(char *b, size_t cap, const char *fmt, ...) {
  char tmp[1200]; va_list ap; va_start(ap, fmt); int n = vsnprintf(tmp, sizeof tmp, fmt, ap); va_end(ap);
  if (n < 0) return 0;
  if (b && cap) memcpy(b, tmp, (size_t)n < cap ? (size_t)n : cap);
  return (size_t)n;
}
static size_t details(car *c, rend *r, char *o, size_t cap) {
  char tmp[32]; size_t n = 0;
  char tag[5] = { 0 }; if (r->payload.n >= 4) { tag[0] = (char)r->payload.p[3]; tag[1] = (char)r->payload.p[2]; tag[2] = (char)r->payload.p[1]; tag[3] = (char)r->payload.p[0]; }
  n += (size_t)snprintf(o + n, cap - n, "layout %d %s, pixel format '", r->layout, layout_name(r->layout, tmp, sizeof tmp));
  for (int i = 0; i < r->pflen && n + 1 < cap; i++) o[n++] = r->pixfmt[i];
  o[n] = 0;
  n += (size_t)snprintf(o + n, cap - n, "', payload '%s'", tag[0] ? tag : "none");
  if (r->has_link) { rend *a = link_target(c, r); if (a) n += (size_t)snprintf(o + n, cap - n, ", internal link to %s (%s)", a->name, a->compression >= 0 && a->compression < 12 ? COMPRESSION[a->compression] : "unknown compression"); else n += (size_t)snprintf(o + n, cap - n, ", internal link to a missing atlas"); }
  else if (r->compression >= 0) n += (size_t)snprintf(o + n, cap - n, ", compression %s", r->compression == 100 ? "jpeg" : r->compression == 101 ? "heif" : r->compression < 12 ? COMPRESSION[r->compression] : "unknown");
  if (r->type == T_VECTOR || r->type == T_VGLYPH) n += (size_t)snprintf(o + n, cap - n, ", vector source %s", r->pixfmt);
  if (r->width || r->height) n += (size_t)snprintf(o + n, cap - n, ", %ux%u px", r->width, r->height);
  n += (size_t)snprintf(o + n, cap - n, ", scale %d, flags 0x%x%s%s%s", (r->has >> A_SCALE) & 1 ? K(r, A_SCALE) : 1, r->flags, r->name[0] ? ", file \"" : "", r->name, r->name[0] ? "\"" : "");
  return n < cap ? n : cap - 1;
}
// prefix + details (which may hold NUL bytes) + suffix
static size_t put3(char *b, size_t cap, const char *pre, const char *d, size_t dl, const char *suf) {
  size_t a = strlen(pre), z = strlen(suf), n = a + dl + z;
  if (b && cap) { char *t = malloc(n + 1); memcpy(t, pre, a); memcpy(t + a, d, dl); memcpy(t + a + dl, suf, z); memcpy(b, t, n < cap ? n : cap); free(t); }
  return n;
}

size_t car_why(car *c, const char *name, size_t nl, double scale, int dark, char *buf, size_t cap) {
  facet *f = find_facet(c, name, nl);
  if (!f) {
    for (int i = 0; i < c->nfacets; i++) if (strlen(c->facets[i].name) == nl && !strncasecmp(c->facets[i].name, name, nl))
      return put(buf, cap, "no asset named \"%.*s\" in this catalog (it has \"%s\": names are case-sensitive)", (int)nl, name, c->facets[i].name);
    return put(buf, cap, "no asset named \"%.*s\" in this catalog", (int)nl, name);
  }
  char err[300]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  if (setjmp(t.jb)) { T = prev; return put(buf, cap, "\"%.*s\": %s", (int)nl, name, err); }
  int ri = select_rendition(c, name, nl, scale_of(scale), dark, 1);
  T = prev;
  if (ri < 0) return put(buf, cap, "the asset \"%.*s\" has no rendition for this device (idiom phone, scale %d, %s appearance)", (int)nl, name, scale_of(scale), dark ? "dark" : "light");
  rend *r = &c->r[ri];
  if (r->type == T_COLOR) return put(buf, cap, "\"%.*s\" is a color set, not an image", (int)nl, name);
  if (r->type == T_DATA) return put(buf, cap, "\"%.*s\" is a data set, not an image", (int)nl, name);
  char d[600];
  if (r->type != T_IMAGE) {
    static const char *TN[] = { "image", "color", "data", "vector", "vector-glyph", "multisize", "packed", "other" };
    size_t dl = details(c, r, d, sizeof d); char pre[400];
    snprintf(pre, sizeof pre, "\"%.*s\" found, but its rendition kind %s is not an image the lab reads (", (int)nl, name, TN[r->type]);
    return put3(buf, cap, pre, d, dl, ")");
  }
  if (r->compression == 100) return 0;
  trap t2 = { .err = err, .errlen = sizeof err }; T = &t2;
  if (setjmp(t2.jb)) { T = prev; size_t dl = details(c, r, d, sizeof d); char pre[800];
    snprintf(pre, sizeof pre, "\"%.*s\" found, but its rendition could not be decoded (%s; ", (int)nl, name, err);
    return put3(buf, cap, pre, d, dl, ")"); }
  decode_image(c, r);
  T = prev;
  return 0;
}

// ---------------- custom symbols (the lab's uikit/host-additions/symbol-glyph.mjs) ----------------
// A .symbolset compiled by actool into a vector-glyph rendition (layout 1017): its raw data is a compiled SVG (the glyph's
// paths, a group transform mapping them into a viewBox that is the glyph's bounds at the reference point size); its
// metrics record (TLV 1018) gives the reference point size, baseline, cap height and the padding UIKit adds. The values:
// [weight, size used, reference point size, baseline offset, cap height, unknown (0), padding left, top, right, bottom,
//  viewBox width, height, path count, then per path: rule (0 nonzero, 1 even-odd), value count, the commands
//  (0 x y move, 1 x y line, 3 c1x c1y c2x c2y x y cubic, 4 close)]
typedef struct { double *v; size_t n, cap; } dvec;
static void dpush(dvec *d, double x) { if (d->n == d->cap) { d->cap = d->cap ? d->cap * 2 : 256; d->v = realloc(d->v, d->cap * sizeof *d->v); } d->v[d->n++] = x; }
static void mmul(const double a[6], const double b[6], double o[6]) {
  double r[6] = { a[0] * b[0] + a[2] * b[1], a[1] * b[0] + a[3] * b[1], a[0] * b[2] + a[2] * b[3], a[1] * b[2] + a[3] * b[3],
                  a[0] * b[4] + a[2] * b[5] + a[4], a[1] * b[4] + a[3] * b[5] + a[5] };
  memcpy(o, r, sizeof r);
}
// an attribute of a tag (the text between "<name" and ">"), as a NUL-terminated copy in out; 0 when absent
static int svg_attr(const char *tag, size_t tl, const char *a, char *out, size_t cap) {
  size_t al = strlen(a);
  for (size_t i = 0; i + al + 2 <= tl; i++) {
    if (i && ((tag[i - 1] >= 'a' && tag[i - 1] <= 'z') || (tag[i - 1] >= 'A' && tag[i - 1] <= 'Z') || (tag[i - 1] >= '0' && tag[i - 1] <= '9') || tag[i - 1] == '_' || tag[i - 1] == '-')) continue;
    if (strncmp(tag + i, a, al) || tag[i + al] != '=' || tag[i + al + 1] != '"') continue;
    const char *v = tag + i + al + 2, *e = memchr(v, '"', tl - (size_t)(v - tag)); if (!e) return 0;
    size_t n = (size_t)(e - v); if (n >= cap) n = cap - 1; memcpy(out, v, n); out[n] = 0; return 1;
  }
  return 0;
}
static int nums(const char *s, double *v, int max) {   // numbers separated by spaces or commas
  int n = 0; char *e;
  while (*s && n < max) { while (*s == ' ' || *s == ',' || *s == '\t' || *s == '\n' || *s == '\r') s++; if (!*s) break; double x = strtod(s, &e); if (e == s) break; v[n++] = x; s = e; }
  return n;
}
static void svg_transform(const char *t, double m[6]) {
  static const double I[6] = { 1, 0, 0, 1, 0, 0 }; memcpy(m, I, sizeof I);
  while (t && *t) {
    while (*t == ' ' || *t == ',') t++;
    if (!*t) break;
    const char *open = strchr(t, '('), *close = open ? strchr(open, ')') : NULL;
    if (!open || !close) fail("transform \"%s\"", t);
    char fn[16]; size_t fl = (size_t)(open - t); while (fl && t[fl - 1] == ' ') fl--; if (fl >= sizeof fn) fl = sizeof fn - 1; memcpy(fn, t, fl); fn[fl] = 0;
    char args[200]; size_t n = (size_t)(close - open - 1); if (n >= sizeof args) n = sizeof args - 1; memcpy(args, open + 1, n); args[n] = 0;
    double v[6] = { 0 }; int k = nums(args, v, 6), has1 = k > 1;
    if (!strcmp(fn, "matrix")) mmul(m, v, m);
    else if (!strcmp(fn, "translate")) { double x[6] = { 1, 0, 0, 1, v[0], has1 ? v[1] : 0 }; mmul(m, x, m); }
    else if (!strcmp(fn, "scale")) { double x[6] = { v[0], 0, 0, has1 ? v[1] : v[0], 0, 0 }; mmul(m, x, m); }
    else if (!strcmp(fn, "rotate")) {
      double a = v[0] * M_PI / 180, c = cos(a), sn = sin(a), cx = has1 ? v[1] : 0, cy = k > 2 ? v[2] : 0;
      double t1[6] = { 1, 0, 0, 1, cx, cy }, r[6] = { c, sn, -sn, c, 0, 0 }, t2[6] = { 1, 0, 0, 1, -cx, -cy };
      mmul(m, t1, m); mmul(m, r, m); mmul(m, t2, m);
    } else fail("transform %s", fn);
    t = close + 1;
  }
}
// path data tokens, as the lab's regex /[a-zA-Z]|[-+]?(?:\d*\.\d+|\d+\.?)(?:[eE][-+]?\d+)?/g finds them
typedef struct { char s[40]; int cmd; } tok;
static int tokenize(const char *d, tok **out) {
  int n = 0, cap = 0; tok *t = NULL;
  #define DIG(c) ((c) >= '0' && (c) <= '9')
  for (const char *p = d; *p;) {
    const char *b = p, *q = p; int ok = 0, cmd = 0;
    if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) { q = p + 1; ok = cmd = 1; }
    else {
      if (*q == '+' || *q == '-') q++;
      const char *r = q; while (DIG(*r)) r++;
      if (*r == '.' && DIG(r[1])) { r++; while (DIG(*r)) r++; ok = 1; }
      else if (r > q) { if (*r == '.') r++; ok = 1; }
      if (ok) { q = r; if (*q == 'e' || *q == 'E') { const char *x = q + 1; if (*x == '+' || *x == '-') x++; if (DIG(*x)) { while (DIG(*x)) x++; q = x; } } }
    }
    if (!ok) { p++; continue; }
    if (n == cap) { cap = cap ? cap * 2 : 128; t = realloc(t, (size_t)cap * sizeof *t); }
    size_t l = (size_t)(q - b); if (l >= sizeof t[n].s) l = sizeof t[n].s - 1;
    memcpy(t[n].s, b, l); t[n].s[l] = 0; t[n].cmd = cmd; n++; p = q;
  }
  #undef DIG
  *out = t; return n;
}
typedef struct { tok *t; int n, i; char cmd; const double *m; double vx, vy; dvec *o; double x, y, sx, sy, cx, cy, qx, qy; } pathst;
static double pnum(pathst *s) { if (s->i >= s->n || s->t[s->i].cmd) fail("path data ends early at \"%c\"", s->cmd); return strtod(s->t[s->i++].s, NULL); }
static double pflag(pathst *s) {   // arc flags may be written without separators ("a7 7 0 0110 0")
  if (s->i >= s->n) fail("path data ends early in an arc");
  char *t = s->t[s->i].s;
  if (strlen(t) > 1 && (t[0] == '0' || t[0] == '1')) { double v = t[0] - '0'; memmove(t, t + 1, strlen(t)); return v; }
  s->i++; return strtod(t, NULL);
}
static void ppt(pathst *s, double x, double y) { const double *m = s->m; dpush(s->o, m[0] * x + m[2] * y + m[4] - s->vx); dpush(s->o, m[1] * x + m[3] * y + m[5] - s->vy); }
static void pcubic(pathst *s, double x1, double y1, double x2, double y2, double nx, double ny) {
  dpush(s->o, 3); ppt(s, x1, y1); ppt(s, x2, y2); ppt(s, nx, ny); s->cx = x2; s->cy = y2; s->x = nx; s->y = ny;
}
// an elliptical arc (SVG endpoint parameterization, SVG 1.1 appendix F.6) as cubic Béziers of at most a quarter turn each
static void parc(pathst *s, double x1, double y1, double rx, double ry, double rotd, double large, double sweep, double x2, double y2) {
  if (x1 == x2 && y1 == y2) return;
  rx = fabs(rx); ry = fabs(ry);
  if (!rx || !ry) { pcubic(s, x1, y1, x2, y2, x2, y2); return; }
  double phi = rotd * M_PI / 180, co = cos(phi), si = sin(phi);
  double dx = (x1 - x2) / 2, dy = (y1 - y2) / 2, xp = co * dx + si * dy, yp = -si * dx + co * dy;
  double lam = xp * xp / (rx * rx) + yp * yp / (ry * ry);
  if (lam > 1) { rx *= sqrt(lam); ry *= sqrt(lam); }
  double num = rx * rx * ry * ry - rx * rx * yp * yp - ry * ry * xp * xp, den = rx * rx * yp * yp + ry * ry * xp * xp;
  double k = (large == sweep ? -1 : 1) * sqrt(fmax(0, num / den));
  double cxp = k * rx * yp / ry, cyp = -k * ry * xp / rx;
  double cx = co * cxp - si * cyp + (x1 + x2) / 2, cy = si * cxp + co * cyp + (y1 + y2) / 2;
  #define ANG(ux, uy, vx, vy) atan2((ux) * (vy) - (uy) * (vx), (ux) * (vx) + (uy) * (vy))
  double t1 = ANG(1, 0, (xp - cxp) / rx, (yp - cyp) / ry);
  double dt = ANG((xp - cxp) / rx, (yp - cyp) / ry, (-xp - cxp) / rx, (-yp - cyp) / ry);
  #undef ANG
  if (!sweep && dt > 0) dt -= 2 * M_PI; else if (sweep && dt < 0) dt += 2 * M_PI;
  int n = (int)fmax(1, ceil(fabs(dt) / (M_PI / 2) - 1e-9)); double step = dt / n, kk = 4.0 / 3 * tan(step / 4), t = t1;
  for (int j = 0; j < n; j++, t += step) {
    double ax = cx + rx * cos(t) * co - ry * sin(t) * si, ay = cy + rx * cos(t) * si + ry * sin(t) * co;
    double t2 = t + step, bx = j == n - 1 ? x2 : cx + rx * cos(t2) * co - ry * sin(t2) * si, by = j == n - 1 ? y2 : cy + rx * cos(t2) * si + ry * sin(t2) * co;
    double dax = -rx * sin(t) * co - ry * cos(t) * si, day = -rx * sin(t) * si + ry * cos(t) * co;
    double dbx = -rx * sin(t2) * co - ry * cos(t2) * si, dby = -rx * sin(t2) * si + ry * cos(t2) * co;
    pcubic(s, ax + kk * dax, ay + kk * day, bx - kk * dbx, by - kk * dby, bx, by);
  }
}
// SVG path data -> the painter's commands, each point mapped by m and moved by the viewBox origin
static void flatten(const char *d, const double m[6], double vx, double vy, dvec *o) {
  pathst s = { 0 }; s.m = m; s.vx = vx; s.vy = vy; s.o = o; s.n = tokenize(d, &s.t);
  char prev = 0;
  while (s.i < s.n) {
    if (s.t[s.i].cmd) s.cmd = s.t[s.i++].s[0];
    else if (!s.cmd) { free(s.t); fail("path data does not start with a command"); }
    int rel = s.cmd >= 'a'; char C = (char)(rel ? s.cmd - 32 : s.cmd); double ox = rel ? s.x : 0, oy = rel ? s.y : 0;
    switch (C) {
      case 'M': { double nx = ox + pnum(&s), ny = oy + pnum(&s); dpush(o, 0); ppt(&s, nx, ny); s.x = s.sx = nx; s.y = s.sy = ny; s.cmd = rel ? 'l' : 'L'; break; }
      case 'L': { double nx = ox + pnum(&s), ny = oy + pnum(&s); dpush(o, 1); ppt(&s, nx, ny); s.x = nx; s.y = ny; break; }
      case 'H': { double nx = ox + pnum(&s); dpush(o, 1); ppt(&s, nx, s.y); s.x = nx; break; }
      case 'V': { double ny = oy + pnum(&s); dpush(o, 1); ppt(&s, s.x, ny); s.y = ny; break; }
      case 'C': { double a[6]; for (int k = 0; k < 6; k++) a[k] = (k & 1 ? oy : ox) + pnum(&s); pcubic(&s, a[0], a[1], a[2], a[3], a[4], a[5]); break; }
      case 'S': {
        double x1 = s.x, y1 = s.y; if (prev == 'C' || prev == 'S') { x1 = 2 * s.x - s.cx; y1 = 2 * s.y - s.cy; }
        double x2 = ox + pnum(&s), y2 = oy + pnum(&s), nx = ox + pnum(&s), ny = oy + pnum(&s); pcubic(&s, x1, y1, x2, y2, nx, ny); break;
      }
      case 'Q': case 'T': {
        double x1, y1;
        if (C == 'Q') { x1 = ox + pnum(&s); y1 = oy + pnum(&s); }
        else if (prev == 'Q' || prev == 'T') { x1 = 2 * s.x - s.qx; y1 = 2 * s.y - s.qy; } else { x1 = s.x; y1 = s.y; }
        double nx = ox + pnum(&s), ny = oy + pnum(&s), x = s.x, y = s.y;
        pcubic(&s, x + 2.0 / 3 * (x1 - x), y + 2.0 / 3 * (y1 - y), nx + 2.0 / 3 * (x1 - nx), ny + 2.0 / 3 * (y1 - ny), nx, ny);
        s.qx = x1; s.qy = y1; break;
      }
      case 'A': {
        double rx = pnum(&s), ry = pnum(&s), rot = pnum(&s), large = pflag(&s), sweep = pflag(&s), nx = ox + pnum(&s), ny = oy + pnum(&s);
        parc(&s, s.x, s.y, rx, ry, rot, large, sweep, nx, ny); s.x = nx; s.y = ny; break;
      }
      case 'Z': dpush(o, 4); s.x = s.sx; s.y = s.sy; break;
      default: { char c = s.cmd; free(s.t); fail("path command %c", c); }
    }
    prev = C;
  }
  free(s.t);
}

long car_symbol_glyph(car *c, const char *name, size_t nl, int weight, int size, double *out, long cap, char *why, size_t whylen) {
  if (why && whylen) why[0] = 0;
  facet *f = find_facet(c, name, nl);
  if (!f || f->ident < 0) return 0;
  rend *pick = NULL, *regular = NULL, *first = NULL;
  #define GW(r) (K(r, A_GLYPH_WEIGHT) >= 1 && K(r, A_GLYPH_WEIGHT) <= 9 ? K(r, A_GLYPH_WEIGHT) : 4)
  #define GS(r) (K(r, A_GLYPH_SIZE) >= 1 && K(r, A_GLYPH_SIZE) <= 3 ? K(r, A_GLYPH_SIZE) : 2)
  for (int i = 0; i < c->nr; i++) {
    rend *r = &c->r[i];
    if (r->type != T_VGLYPH || !((r->has >> A_IDENTIFIER) & 1) || K(r, A_IDENTIFIER) != f->ident) continue;
    if (!first) first = r;
    if (!pick && GW(r) == weight && GS(r) == size) pick = r;
    if (!regular && GW(r) == 4 && GS(r) == 2) regular = r;
  }
  if (!pick) pick = regular ? regular : first;
  if (!pick) return 0;
  if (pick->glyph_metrics.n < 36) { snprintf(why, whylen, "the symbol \"%.*s\" has no glyph metrics record of the known form (TLV 1018)", (int)nl, name); return -1; }
  char err[300]; trap t = { .err = err, .errlen = sizeof err }; trap *prev = T; T = &t;
  dvec v = { 0 }; char *svg = NULL;
  if (setjmp(t.jb)) { T = prev; free(v.v); free(svg); snprintf(why, whylen, "the symbol \"%.*s\"'s glyph could not be read (%s)", (int)nl, name, err); return -1; }
  span m = pick->glyph_metrics; float fm[7]; for (int i = 0; i < 7; i++) { uint32_t u = le32(m, 8 + 4 * (size_t)i); memcpy(&fm[i], &u, 4); }
  dpush(&v, GW(pick)); dpush(&v, GS(pick)); dpush(&v, le32(m, 4)); for (int i = 0; i < 7; i++) dpush(&v, fm[i]);
  size_t sl; uint8_t *raw = raw_data(pick, &sl); svg = malloc(sl + 1); memcpy(svg, raw, sl); svg[sl] = 0; free(raw);
  char attr[4096];
  const char *vbp = strstr(svg, "viewBox=\"");
  if (!vbp) fail("its compiled SVG has no viewBox");
  double vb[4] = { 0 }; { const char *e = strchr(vbp + 9, '"'); size_t n = e ? (size_t)(e - vbp - 9) : 0; if (n >= sizeof attr) n = sizeof attr - 1; memcpy(attr, vbp + 9, n); attr[n] = 0; nums(attr, vb, 4); }
  dpush(&v, vb[2]); dpush(&v, vb[3]);
  size_t count_at = v.n; dpush(&v, 0);
  double stack[64][6] = { { 1, 0, 0, 1, 0, 0 } }; int depth = 0, count = 0;
  for (const char *p = strchr(svg, '<'); p; p = strchr(p + 1, '<')) {
    int close = p[1] == '/'; const char *el = p + 1 + close; int isg = el[0] == 'g' && (el[1] == ' ' || el[1] == '>' || el[1] == '/' || el[1] == '\t' || el[1] == '\n');
    int isp = !strncmp(el, "path", 4) && (el[4] == ' ' || el[4] == '>' || el[4] == '/' || el[4] == '\t' || el[4] == '\n');
    if (!isg && !isp) continue;
    const char *e = strchr(p, '>'); if (!e) break;
    const char *tag = el + (isg ? 1 : 4); size_t tl = (size_t)(e - tag); int self = tl && tag[tl - 1] == '/';
    if (isg) {
      if (close) { if (depth) depth--; }
      else if (!self) { double tm[6]; svg_transform(svg_attr(tag, tl, "transform", attr, sizeof attr) ? attr : NULL, tm); if (depth < 63) { mmul(stack[depth], tm, stack[depth + 1]); depth++; } }
      continue;
    }
    if (close) continue;
    char *d = malloc(tl + 1);
    if (!svg_attr(tag, tl, "d", d, tl + 1)) { free(d); continue; }
    double tm[6], pm[6]; svg_transform(svg_attr(tag, tl, "transform", attr, sizeof attr) ? attr : NULL, tm); mmul(stack[depth], tm, pm);
    int evenodd = 0;
    if (svg_attr(tag, tl, "fill-rule", attr, sizeof attr)) evenodd = !strcmp(attr, "evenodd");
    else if (svg_attr(tag, tl, "style", attr, sizeof attr)) { char *fr = strstr(attr, "fill-rule:"); if (fr) { fr += 10; while (*fr == ' ') fr++; evenodd = !strncmp(fr, "evenodd", 7); } }
    dpush(&v, evenodd); size_t n_at = v.n; dpush(&v, 0);
    flatten(d, pm, vb[0], vb[1], &v); free(d);
    v.v[n_at] = (double)(v.n - n_at - 1); count++;
  }
  T = prev;
  v.v[count_at] = count;
  #undef GW
  #undef GS
  long n = (long)v.n;
  if (out) memcpy(out, v.v, sizeof(double) * (size_t)(cap < n ? cap : n));
  free(v.v); free(svg);
  return n;
}

int car_name_count(car *c) { return c->nfacets; }
const char *car_name_at(car *c, int i) { return i >= 0 && i < c->nfacets ? c->facets[i].name : NULL; }
