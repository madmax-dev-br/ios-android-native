// Native Mach-O loader: maps arm64 iOS images (the app's executable and the open runtime's dylibs) below the iOS address
// limit in this Android process, binds them two-level (each import looked up in the library its ordinal names; libSystem
// is the host table plus its member dylibs), applies chained fixups or dyld-info opcodes and runs their code on the CPU.
//
// The app's bytes are never changed except the pointer slots its fixups name. The runtime's own dylibs (built from open
// source for this lab, loaded from the system root) get one ISA adaptation: Darwin reads its per-thread data with
// `mrs xN, tpidrro_el0`, which Linux leaves 0 for 64-bit tasks, so each such instruction becomes a branch to an island
// that loads the Darwin per-thread block into xN (every other register and the flags preserved).
#define _GNU_SOURCE
#include "macho.h"
#include "runtime.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define S_ATTR_PURE_INSTRUCTIONS 0x80000000u
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400u
#define LC_UUID 0x1b
#define LC_RPATH 0x8000001c
#define EXPORT_SYMBOL_FLAGS_KIND_MASK 0x03
#define EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE 0x02
#define EXPORT_SYMBOL_FLAGS_REEXPORT 0x08
#define EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER 0x10

macho_image *g_imgs[128];
int g_nimgs;
macho_image *g_main_image;
char g_sysroot[512];

static int fail(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int fail(char *err, size_t n, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); return -1;
}
static uint64_t uleb(const uint8_t **p, const uint8_t *end) {
  uint64_t r = 0; int s = 0;
  while (*p < end) { uint8_t b = *(*p)++; r |= (uint64_t)(b & 0x7f) << s; s += 7; if (!(b & 0x80)) break; }
  return r;
}
static int64_t sleb(const uint8_t **p, const uint8_t *end) {
  int64_t r = 0; int s = 0; uint8_t b = 0;
  while (*p < end) { b = *(*p)++; r |= (int64_t)(b & 0x7f) << s; s += 7; if (!(b & 0x80)) break; }
  if (s < 64 && (b & 0x40)) r |= -((int64_t)1 << s);
  return r;
}

// ---------------- unresolved imports: one guard region for the process ----------------
static uint8_t *g_guard; static size_t g_guard_size = 1 << 20;
static char **g_missing; static int g_nmissing, g_missing_cap;
static pthread_mutex_t g_missing_lock = PTHREAD_MUTEX_INITIALIZER;

static void *missing_addr(const char *name, const char *lib) {
  pthread_mutex_lock(&g_missing_lock);
  if (!g_guard) g_guard = mmap(NULL, g_guard_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  char full[400]; snprintf(full, sizeof full, "%s (%s)", name, lib);
  void *r = NULL;
  for (int i = 0; i < g_nmissing; i++) if (!strcmp(g_missing[i], full)) { r = g_guard + 16 * (size_t)i; break; }
  if (!r) {
    if (g_nmissing == g_missing_cap) { g_missing_cap = g_missing_cap ? 2 * g_missing_cap : 128; g_missing = realloc(g_missing, sizeof(char *) * g_missing_cap); }
    if ((size_t)g_nmissing * 16 < g_guard_size) { g_missing[g_nmissing] = strdup(full); r = g_guard + 16 * (size_t)g_nmissing++; }
    else r = g_guard;
  }
  pthread_mutex_unlock(&g_missing_lock);
  return r;
}
const char *macho_missing_name_for(uintptr_t addr) {
  if (!g_guard || addr < (uintptr_t)g_guard || addr >= (uintptr_t)g_guard + g_guard_size) return NULL;
  size_t i = (addr - (uintptr_t)g_guard) / 16;
  return i < (size_t)g_nmissing ? g_missing[i] : "(unresolved import)";
}
int macho_unresolved_count(void) { return g_nmissing; }
const char *macho_unresolved_name(int i) { return i < g_nmissing ? g_missing[i] : ""; }

// ---------------- lookups ----------------
macho_image *macho_image_at(const void *a) {
  for (int i = 0; i < g_nimgs; i++) if ((const uint8_t *)a >= g_imgs[i]->base && (const uint8_t *)a < g_imgs[i]->base + g_imgs[i]->size) return g_imgs[i];
  return NULL;
}
macho_image *macho_image_by_header(const void *mh) {
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i]->header == mh) return g_imgs[i];
  return NULL;
}
macho_section *macho_section_named(macho_image *img, const char *seg, const char *sect) {
  for (int i = 0; i < img->nsects; i++) if (!strcmp(img->sects[i].name, sect) && (!seg || !strcmp(img->sects[i].seg, seg))) return &img->sects[i];
  return NULL;
}

static void *lookup_in_dep(macho_image *img, int ordinal, const char *name, int depth);

static void *trie_lookup(macho_image *img, const char *name, int depth) {
  if (!img->exports || !img->exports_size) return NULL;
  const uint8_t *start = img->exports, *end = start + img->exports_size, *p = start;
  const char *s = name;
  for (;;) {
    if (p >= end) return NULL;
    uint64_t term = uleb(&p, end);
    const uint8_t *children = p + term;
    if (*s == 0 && term) {
      uint64_t flags = uleb(&p, end);
      if (flags & EXPORT_SYMBOL_FLAGS_REEXPORT) {
        uint64_t ord = uleb(&p, end);
        const char *imp = (const char *)p;
        return lookup_in_dep(img, (int)ord, *imp ? imp : name, depth + 1);
      }
      uint64_t off = uleb(&p, end);
      if (flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) {
        uint64_t resolver = uleb(&p, end);
        void *(*fn)(void) = (void *(*)(void))(img->header + resolver);
        return fn();
      }
      if ((flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) == EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) return (void *)(uintptr_t)off;
      return img->header + off;
    }
    p = children;
    if (p >= end) return NULL;
    uint8_t n = *p++;
    const uint8_t *next = NULL;
    for (uint8_t i = 0; i < n; i++) {
      const char *edge = (const char *)p; size_t el = strlen(edge); p += el + 1;
      uint64_t node = uleb(&p, end);
      if (!next && !strncmp(edge, s, el)) { next = start + node; s += el; }
    }
    if (!next) return NULL;
    p = next;
  }
}

void *macho_lookup_export(macho_image *img, const char *name) {
  void *r = trie_lookup(img, name, 0);
  if (r) return r;
  for (int i = 0; i < img->ndeps; i++)   // whole-library re-exports (LC_REEXPORT_DYLIB)
    if (img->deps[i].reexport && (r = lookup_in_dep(img, i + 1, name, 1))) return r;
  return NULL;
}

static void *libsystem_lookup(const char *name) {
  void *r = host_lookup(name);
  if (r) return r;
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i]->is_libsystem_member && (r = trie_lookup(g_imgs[i], name, 1))) return r;
  return NULL;
}

void *macho_flat_lookup(const char *name) {
  void *r = libsystem_lookup(name);
  for (int i = 0; !r && i < g_nimgs; i++) r = trie_lookup(g_imgs[i], name, 1);
  return r;
}

static void *lookup_in_dep(macho_image *img, int ordinal, const char *name, int depth) {
  if (depth > 16) return NULL;
  if (ordinal == 0) return trie_lookup(img, name, depth);
  if (ordinal == -1) return g_main_image ? macho_lookup_export(g_main_image, name) : NULL;
  if (ordinal == -2 || ordinal == -3) return macho_flat_lookup(name);
  if (ordinal < 0 || ordinal > img->ndeps) return NULL;
  macho_dep *d = &img->deps[ordinal - 1];
  if (d->is_host) return libsystem_lookup(name);
  if (d->img) { void *r = trie_lookup(d->img, name, depth); if (r) return r;
    for (int i = 0; i < d->img->ndeps; i++) if (d->img->deps[i].reexport && (r = lookup_in_dep(d->img, i + 1, name, depth + 1))) return r; }
  for (int k = 0; k < 2 && d->alias[k]; k++) { void *r = macho_lookup_export(d->alias[k], name); if (r) return r; }   // an overlay stub (overlay_alias)
  return NULL;
}

static const char *ordinal_lib(macho_image *img, int ordinal) {
  if (ordinal == 0) return img->short_name;
  if (ordinal == -1) return "main executable";
  if (ordinal == -2) return "flat namespace";
  if (ordinal == -3) return "weak lookup";
  if (ordinal > 0 && ordinal <= img->ndeps) { const char *n = img->deps[ordinal - 1].name, *s = strrchr(n, '/'); return s ? s + 1 : n; }
  return "?";
}

static void *bind_target(macho_image *img, int ordinal, const char *name, int weak) {
  img->nimports++;
  void *a = lookup_in_dep(img, ordinal, name, 0);
  if (a) return a;
  // the two-level lookup failed in a library that is loaded: dyld's flat fallback over every loaded image, as the lab's
  // dyld does and records (e.g. a class an SDK stub lists under Foundation that lives in CFNetwork)
  if (ordinal > 0 && ordinal <= img->ndeps && img->deps[ordinal - 1].img && !img->deps[ordinal - 1].is_host) {
    for (int i = 0; i < g_nimgs && !a; i++) a = trie_lookup(g_imgs[i], name, 1);
    if (a) { if (g_verbose > 1) console_printf("[runtime] %s: %s expected in %s, found by flat fallback\n", img->short_name, name, ordinal_lib(img, ordinal)); return a; }
  }
  if (weak) return NULL;
  return missing_addr(name, ordinal_lib(img, ordinal));
}

// ---------------- fixups ----------------
static int apply_chained(macho_image *img, struct linkedit_data_command *lc, char *err, size_t errlen) {
  const uint8_t *blob = img->file + lc->dataoff;
  const struct dyld_chained_fixups_header *h = (const void *)blob;
  if (h->fixups_version != 0) return fail(err, errlen, "chained fixups version %u not supported", h->fixups_version);
  if (h->symbols_format != 0) return fail(err, errlen, "compressed chained-fixup symbol names not supported");
  const char *symbols = (const char *)blob + h->symbols_offset;
  uint32_t n = h->imports_count;
  void **targets = calloc(n ? n : 1, sizeof(void *));
  int64_t *addends = calloc(n ? n : 1, sizeof(int64_t));
  const uint8_t *imp = blob + h->imports_offset;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t name_off; int weak, ord; int64_t addend = 0;
    if (h->imports_format == DYLD_CHAINED_IMPORT) {
      uint32_t v; memcpy(&v, imp + 4 * i, 4); ord = (int8_t)(v & 0xff); weak = (v >> 8) & 1; name_off = v >> 9;
    } else if (h->imports_format == DYLD_CHAINED_IMPORT_ADDEND) {
      uint32_t v; int32_t a; memcpy(&v, imp + 8 * i, 4); memcpy(&a, imp + 8 * i + 4, 4);
      ord = (int8_t)(v & 0xff); weak = (v >> 8) & 1; name_off = v >> 9; addend = a;
    } else if (h->imports_format == DYLD_CHAINED_IMPORT_ADDEND64) {
      uint64_t v; memcpy(&v, imp + 16 * i, 8); memcpy(&addend, imp + 16 * i + 8, 8);
      ord = (int16_t)(v & 0xffff); weak = (v >> 16) & 1; name_off = (uint32_t)(v >> 32);
    } else { free(targets); free(addends); return fail(err, errlen, "chained import format %u not supported", h->imports_format); }
    targets[i] = bind_target(img, ord, symbols + name_off, weak);
    addends[i] = addend;
  }
  const uint8_t *starts = blob + h->starts_offset;
  uint32_t seg_count; memcpy(&seg_count, starts, 4);
  for (uint32_t s = 0; s < seg_count && (int)s < img->nsegs; s++) {
    uint32_t off; memcpy(&off, starts + 4 + 4 * s, 4);
    if (!off) continue;
    const struct dyld_chained_starts_in_segment *ss = (const void *)(starts + off);
    uint16_t fmt = ss->pointer_format;
    if (fmt != DYLD_CHAINED_PTR_64 && fmt != DYLD_CHAINED_PTR_64_OFFSET) {
      free(targets); free(addends);
      return fail(err, errlen, "chained pointer format %u (arm64e/pointer authentication) is not supported yet", fmt);
    }
    for (uint16_t p = 0; p < ss->page_count; p++) {
      uint16_t ps = ss->page_start[p];
      if (ps == DYLD_CHAINED_PTR_START_NONE) continue;
      uint8_t *loc = img->header + ss->segment_offset + (uint64_t)p * ss->page_size + ps;
      for (;;) {
        uint64_t raw; memcpy(&raw, loc, 8);
        uint64_t next = (raw >> 51) & 0xfff, val;
        if (raw >> 63) {
          uint32_t ord = raw & 0xffffff; int64_t add = (raw >> 24) & 0xff;
          if (ord >= n) { free(targets); free(addends); return fail(err, errlen, "chained bind ordinal %u out of range", ord); }
          val = targets[ord] ? (uint64_t)(uintptr_t)targets[ord] + add + addends[ord] : 0;
        } else {
          uint64_t target = raw & 0xfffffffffULL, high8 = (raw >> 36) & 0xff;
          uint64_t a = fmt == DYLD_CHAINED_PTR_64 ? target + img->slide : (uint64_t)(uintptr_t)img->header + target;
          val = a | (high8 << 56);
        }
        memcpy(loc, &val, 8);
        if (!next) break;
        loc += next * 4;
      }
    }
  }
  free(targets); free(addends);
  return 0;
}

static uint8_t *seg_addr(macho_image *img, int idx, uint64_t off) {
  if (idx < 0 || idx >= img->nsegs || !img->segs[idx].mem) return NULL;
  return img->segs[idx].mem + off;
}
static int apply_rebases(macho_image *img, const uint8_t *p, const uint8_t *end, char *err, size_t errlen) {
  int seg = 0; uint64_t off = 0;
  while (p < end) {
    uint8_t b = *p++, op = b & REBASE_OPCODE_MASK, imm = b & REBASE_IMMEDIATE_MASK;
    uint64_t count, skip;
    switch (op) {
      case REBASE_OPCODE_DONE: return 0;
      case REBASE_OPCODE_SET_TYPE_IMM: break;
      case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: seg = imm; off = uleb(&p, end); break;
      case REBASE_OPCODE_ADD_ADDR_ULEB: off += uleb(&p, end); break;
      case REBASE_OPCODE_ADD_ADDR_IMM_SCALED: off += imm * 8; break;
      case REBASE_OPCODE_DO_REBASE_IMM_TIMES: count = imm; skip = 0; goto doreb;
      case REBASE_OPCODE_DO_REBASE_ULEB_TIMES: count = uleb(&p, end); skip = 0; goto doreb;
      case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB: count = 1; skip = uleb(&p, end); goto doreb;
      case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB: count = uleb(&p, end); skip = uleb(&p, end); goto doreb;
      default: return fail(err, errlen, "rebase opcode 0x%x not supported", op);
    }
    continue;
  doreb:
    for (uint64_t i = 0; i < count; i++) {
      uint8_t *loc = seg_addr(img, seg, off);
      if (!loc) return fail(err, errlen, "rebase outside the image");
      uint64_t v; memcpy(&v, loc, 8); v += img->slide; memcpy(loc, &v, 8);
      off += 8 + skip;
    }
  }
  return 0;
}
static int apply_binds(macho_image *img, const uint8_t *p, const uint8_t *end, int lazy, char *err, size_t errlen) {
  int seg = 0, weak = 0, ord = 0; uint64_t off = 0; int64_t addend = 0; const char *sym = NULL;
  while (p < end) {
    uint8_t b = *p++, op = b & BIND_OPCODE_MASK, imm = b & BIND_IMMEDIATE_MASK;
    uint64_t count, skip;
    switch (op) {
      case BIND_OPCODE_DONE: if (lazy) break; return 0;
      case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM: ord = imm; break;
      case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB: ord = (int)uleb(&p, end); break;
      case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM: ord = imm ? (int)(int8_t)(BIND_OPCODE_MASK | imm) : 0; break;
      case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
        sym = (const char *)p; weak = imm & BIND_SYMBOL_FLAGS_WEAK_IMPORT; p += strlen(sym) + 1; break;
      case BIND_OPCODE_SET_TYPE_IMM: break;
      case BIND_OPCODE_SET_ADDEND_SLEB: addend = sleb(&p, end); break;
      case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: seg = imm; off = uleb(&p, end); break;
      case BIND_OPCODE_ADD_ADDR_ULEB: off += uleb(&p, end); break;
      case BIND_OPCODE_DO_BIND: count = 1; skip = 0; goto dobind;
      case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB: count = 1; skip = uleb(&p, end); goto dobind;
      case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED: count = 1; skip = imm * 8; goto dobind;
      case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: count = uleb(&p, end); skip = uleb(&p, end); goto dobind;
      default: return fail(err, errlen, "bind opcode 0x%x not supported", op);
    }
    continue;
  dobind:
    for (uint64_t i = 0; i < count; i++) {
      uint8_t *loc = seg_addr(img, seg, off);
      if (!loc || !sym) return fail(err, errlen, "bind outside the image");
      void *t = bind_target(img, ord, sym, weak);
      uint64_t v = t ? (uint64_t)(uintptr_t)t + addend : 0;
      memcpy(loc, &v, 8);
      off += 8 + skip;
    }
  }
  return 0;
}

// ---------------- TSD adaptation (runtime images only) ----------------
extern void dsh_tsd_common(void);
#define MRS_TPIDRRO_MASK 0xffffffe0u
#define MRS_TPIDRRO 0xd53bd060u
#define SVC_0x80 0xd4001001u
#define ISLAND_BYTES 32

static int count_sites(macho_image *img, const struct mach_header_64 *mh, int *svc) {
  int n = 0; *svc = 0;
  const uint8_t *lcp = img->file + sizeof *mh;
  for (uint32_t i = 0; i < mh->ncmds; i++) {
    const struct load_command *lc = (const void *)lcp;
    if (lc->cmd == LC_SEGMENT_64) {
      const struct segment_command_64 *sc = (const void *)lc;
      const struct section_64 *s = (const void *)(sc + 1);
      for (uint32_t k = 0; k < sc->nsects; k++, s++) {
        if (!(s->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) || !s->offset) continue;
        const uint32_t *w = (const uint32_t *)(img->file + s->offset);
        for (uint64_t j = 0; j < s->size / 4; j++) {
          if ((w[j] & MRS_TPIDRRO_MASK) == MRS_TPIDRRO) n++;
          else if (w[j] == SVC_0x80) (*svc)++;
        }
      }
    }
    lcp += lc->cmdsize;
  }
  return n;
}

static uint32_t b_to(const void *from, const void *to, uint32_t op) {
  intptr_t d = ((intptr_t)to - (intptr_t)from) >> 2;
  return op | ((uint32_t)d & 0x3ffffff);
}

static void rewrite_tsd(macho_image *img, uint8_t *islands) {
  // islands[0..31]: a stub that saves x16 in the island's frame and jumps to the host routine (out of branch range)
  uint32_t *stub = (uint32_t *)islands;
  stub[0] = 0xf9000bf0;                     // str x16, [sp, #16]
  stub[1] = 0x58000070;                     // ldr x16, #12  (the literal at stub[4])
  stub[2] = 0xd61f0200;                     // br x16
  stub[3] = 0xd503201f;                     // nop
  void *target = (void *)dsh_tsd_common; memcpy(&stub[4], &target, 8);
  uint32_t *isl = (uint32_t *)(islands + 32);
  int k = 0;
  for (int i = 0; i < img->nsects; i++) {
    macho_section *s = &img->sects[i];
    if (!(s->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))) continue;
    uint32_t *w = (uint32_t *)s->addr;
    for (uint64_t j = 0; j < s->size / 4; j++) {
      if ((w[j] & MRS_TPIDRRO_MASK) != MRS_TPIDRRO) continue;
      uint32_t rt = w[j] & 31;
      uint32_t *c = isl + 8 * k++;
      c[0] = 0xd10283ff;                    // sub sp, sp, #160   (frame below Darwin's 128-byte red zone)
      c[1] = 0xf90003fe;                    // str x30, [sp]
      c[2] = b_to(&c[2], stub, 0x94000000); // bl stub
      c[3] = 0xf94003fe;                    // ldr x30, [sp]
      c[4] = 0xf94007e0 | rt;               // ldr xRt, [sp, #8]
      c[5] = 0x910283ff;                    // add sp, sp, #160
      c[6] = b_to(&c[6], &w[j + 1], 0x14000000);   // b back
      c[7] = 0xd503201f;
      w[j] = b_to(&w[j], c, 0x14000000);    // b island
    }
  }
}

typedef struct load_state { struct linkedit_data_command *chained; struct dyld_info_command *dinfo; size_t island_bytes, image_span; int sites; } load_state;
static int finish_image(macho_image *img, load_state *st, char *err, size_t errlen);
static int g_defer_finish;   // set while libSystem's members are mapped: they bind only once all of them are visible
static int is_libsystem_member(const char *name);

// libSystem re-exports its members (/usr/lib/system/*): the ones the sysroot holds (built from open source) are loaded
// once, the first time an image links libSystem; the rest of libSystem is the host table.
static int members_loaded;
static void load_libsystem_members(void) {
  if (members_loaded || !g_sysroot[0]) return;
  members_loaded = 1;
  char dir[600]; snprintf(dir, sizeof dir, "%s/usr/lib/system", g_sysroot);
  DIR *dp = opendir(dir); if (!dp) return;
  char names[32][256]; int n = 0;
  for (struct dirent *e; (e = readdir(dp)) && n < 32;) {
    size_t l = strlen(e->d_name);
    if (l > 6 && !strcmp(e->d_name + l - 6, ".dylib")) snprintf(names[n++], 256, "/usr/lib/system/%s", e->d_name);
  }
  closedir(dp);
  // map and register every member first, so a member's imports from another member resolve whatever the order
  macho_image *mapped[32]; int nm = 0;
  g_defer_finish = 1;
  for (int i = 0; i < n; i++) {
    char e2[512];
    macho_image *m = macho_load_path(names[i], NULL, e2, sizeof e2);
    if (m && m->pending) mapped[nm++] = m;
    else if (!m) console_printf("[runtime] libSystem member %s: %s\n", names[i], e2);
  }
  g_defer_finish = 0;
  for (int i = 0; i < nm; i++) {
    char e2[512];
    if (!finish_image(mapped[i], mapped[i]->pending, e2, sizeof e2)) console_printf("[runtime] libSystem member %s: %s\n", mapped[i]->short_name, e2);
  }
}

// ---------------- load one image ----------------
static int read_file(const char *path, uint8_t **out, size_t *len) {
  int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
  struct stat st; if (fstat(fd, &st)) { close(fd); return -1; }
  uint8_t *b = malloc(st.st_size ? st.st_size : 1); size_t got = 0;
  while (got < (size_t)st.st_size) { ssize_t r = read(fd, b + got, st.st_size - got); if (r <= 0) break; got += r; }
  close(fd);
  if (got != (size_t)st.st_size) { free(b); return -1; }
  *out = b; *len = got; return 0;
}

static macho_image *load_image(uint8_t *file, size_t len, const char *path, int is_main, int is_runtime, char *err, size_t errlen);

// image paths are guest paths, as dyld reports them (/usr/lib/..., /private/var/containers/.../X.app/Frameworks/...);
// the file behind one is in the system root (the runtime's images) or else in the app's sandbox (its own)
static int host_of(const char *guest, char *out, size_t n) {
  struct stat st;
  snprintf(out, n, "%s%s", g_sysroot, guest);
  if (g_sysroot[0] && stat(out, &st) == 0) return 0;
  const char *hp = guest_vpath(guest, out, n);
  if (hp != out) snprintf(out, n, "%s", hp);
  return stat(out, &st) == 0 ? 0 : -1;
}
// install name -> guest path; *host gets the file holding it
static int resolve_path(const char *name, macho_image *loader, char *out, size_t n, char *host, size_t hn) {
  if (!strncmp(name, "@rpath/", 7)) {
    macho_image *chain[2] = { loader, g_main_image };
    for (int c = 0; c < 2; c++) {
      if (!chain[c]) continue;
      for (int i = 0; i < chain[c]->nrpaths; i++) {
        char rp[512]; snprintf(rp, sizeof rp, "%s/%s", chain[c]->rpaths[i], name + 7);
        if (resolve_path(rp, chain[c], out, n, host, hn) == 0) return 0;
      }
    }
    return -1;
  }
  if (!strncmp(name, "@executable_path/", 17) || !strncmp(name, "@loader_path/", 13)) {
    macho_image *base = name[1] == 'e' ? g_main_image : loader;
    if (!base) return -1;
    char dir[512]; snprintf(dir, sizeof dir, "%s", base->path); char *sl = strrchr(dir, '/'); if (sl) *sl = 0;
    snprintf(out, n, "%s/%s", dir, strchr(name, '/') + 1);
  } else if (name[0] == '/') snprintf(out, n, "%s", name);
  else return -1;
  return host_of(out, host, hn);
}

macho_image *macho_load_path(const char *install_name, macho_image *loader, char *err, size_t errlen) {
  for (int i = 0; i < g_nimgs; i++) if (!strcmp(g_imgs[i]->path, install_name)) return g_imgs[i];
  char path[512], host[1024];
  if (resolve_path(install_name, loader, path, sizeof path, host, sizeof host)) { fail(err, errlen, "library not found: %s", install_name); return NULL; }
  for (int i = 0; i < g_nimgs; i++) if (!strcmp(g_imgs[i]->path, path)) return g_imgs[i];
  uint8_t *file; size_t len;
  if (read_file(host, &file, &len)) { fail(err, errlen, "cannot read %s: %s", host, strerror(errno)); return NULL; }
  int runtime = g_sysroot[0] && !strncmp(host, g_sysroot, strlen(g_sysroot));
  return load_image(file, len, path, 0, runtime, err, errlen);
}

static int is_libsystem_member(const char *name) { return !strncmp(name, "/usr/lib/system/", 16); }

static macho_image *load_image(uint8_t *file, size_t len, const char *path, int is_main, int is_runtime, char *err, size_t errlen) {
  uint32_t magic; memcpy(&magic, file, 4);
  if (__builtin_bswap32(magic) == FAT_MAGIC || __builtin_bswap32(magic) == FAT_MAGIC_64) {
    int is64 = __builtin_bswap32(magic) == FAT_MAGIC_64;
    uint32_t nfat = __builtin_bswap32(((const struct fat_header *)file)->nfat_arch);
    const uint8_t *found = NULL; size_t flen = 0; int saw_arm64e = 0, saw_x86 = 0;
    for (uint32_t i = 0; i < nfat; i++) {
      uint32_t ct, cs; uint64_t o, s;
      if (is64) { const struct fat_arch_64 *a = (const void *)(file + 8 + 32 * i);
        ct = __builtin_bswap32(a->cputype); cs = __builtin_bswap32(a->cpusubtype); o = __builtin_bswap64(a->offset); s = __builtin_bswap64(a->size); }
      else { const struct fat_arch *a = (const void *)(file + 8 + 20 * i);
        ct = __builtin_bswap32(a->cputype); cs = __builtin_bswap32(a->cpusubtype); o = __builtin_bswap32(a->offset); s = __builtin_bswap32(a->size); }
      if (ct == 0x01000007) saw_x86 = 1;   // CPU_TYPE_X86_64
      if (ct != CPU_TYPE_ARM64) continue;
      if ((cs & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E) { saw_arm64e = 1; continue; }
      if (o + s <= len) { found = file + o; flen = s; }
    }
    if (!found) { fail(err, errlen, "%s: %s", path, saw_arm64e ? "only an arm64e slice (pointer authentication): not supported yet" : saw_x86 ? "only an x86_64 slice (an Intel Mac simulator build): its machine code cannot run on an arm64 CPU; build for arm64" : "universal binary without an arm64 slice"); return NULL; }
    uint8_t *thin = malloc(flen); memcpy(thin, found, flen); free(file); file = thin; len = flen; memcpy(&magic, file, 4);
  }
  if (len < 32 || magic != MH_MAGIC_64) { fail(err, errlen, "%s: not a 64-bit Mach-O", path); return NULL; }
  const struct mach_header_64 *mh = (const void *)file;
  if (mh->cputype == 0x01000007) { fail(err, errlen, "%s: x86_64 (an Intel Mac simulator build): its machine code cannot run on an arm64 CPU; build for arm64", path); return NULL; }
  if (mh->cputype != CPU_TYPE_ARM64) { fail(err, errlen, "%s: cputype 0x%x is not arm64", path, mh->cputype); return NULL; }
  if ((mh->cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E) { fail(err, errlen, "%s: arm64e (pointer authentication): not supported yet", path); return NULL; }
  if (mh->filetype != MH_EXECUTE && mh->filetype != MH_DYLIB && mh->filetype != 0x8 /* MH_BUNDLE */) { fail(err, errlen, "%s: filetype %u not loadable", path, mh->filetype); return NULL; }
  char install_id[256] = "";
  if (mh->filetype == MH_DYLIB) {   // a file whose id is an image already loaded (libswiftCompatibilitySpan is libswiftCore's file): that image
    const uint8_t *lc = file + sizeof *mh;
    for (uint32_t i = 0; i < mh->ncmds && lc + 8 <= file + len; i++) {
      const struct load_command *c = (const void *)lc;
      if (c->cmd == LC_ID_DYLIB) { const struct dylib_command *d = (const void *)lc; snprintf(install_id, sizeof install_id, "%s", (const char *)lc + d->name_off); break; }
      lc += c->cmdsize;
    }
    for (int i = 0; install_id[0] && i < g_nimgs; i++) if (!strcmp(g_imgs[i]->install_id, install_id)) { free(file); return g_imgs[i]; }
  }

  macho_image *img = calloc(1, sizeof *img);
  snprintf(img->install_id, sizeof img->install_id, "%s", install_id);
  snprintf(img->path, sizeof img->path, "%s", path);
  const char *sl = strrchr(img->path, '/'); img->short_name = sl ? sl + 1 : img->path;
  img->is_main = is_main; img->is_runtime = is_runtime; img->file = file; img->file_len = len; img->filetype = mh->filetype;

  uint64_t lo = UINT64_MAX, hi = 0;
  struct linkedit_data_command *chained = NULL, *exports_trie = NULL; struct dyld_info_command *dinfo = NULL;
  const uint8_t *lcp = file + sizeof *mh;
  for (uint32_t i = 0; i < mh->ncmds; i++) {
    struct load_command *lc = (void *)lcp;
    if ((const uint8_t *)lc + lc->cmdsize > file + len) { fail(err, errlen, "%s: load command %u past the end", path, i); return NULL; }
    switch (lc->cmd) {
      case LC_SEGMENT_64: {
        struct segment_command_64 *sc = (void *)lc;
        if (img->nsegs == 16) { fail(err, errlen, "%s: too many segments", path); return NULL; }
        macho_segment *s = &img->segs[img->nsegs++];
        snprintf(s->name, 17, "%.16s", sc->segname); s->vmaddr = sc->vmaddr; s->vmsize = sc->vmsize;
        s->fileoff = sc->fileoff; s->filesize = sc->filesize; s->initprot = sc->initprot;
        int pagezero = sc->initprot == 0 && sc->maxprot == 0 && sc->filesize == 0;
        if (!pagezero && sc->vmsize) { if (sc->vmaddr < lo) lo = sc->vmaddr; if (sc->vmaddr + sc->vmsize > hi) hi = sc->vmaddr + sc->vmsize; }
        if (sc->fileoff + sc->filesize > len) { fail(err, errlen, "%s: segment %.16s past the end", path, sc->segname); return NULL; }
        img->nsects += sc->nsects;
        break;
      }
      case LC_ENCRYPTION_INFO_64:
        if (((struct encryption_info_command_64 *)lc)->cryptid != 0) {
          fail(err, errlen, "%s: encrypted binary (cryptid != 0, App Store FairPlay): refused. Only unencrypted developer builds run.", path); return NULL; }
        break;
      case LC_MAIN: img->entryoff = ((struct entry_point_command *)lc)->entryoff; img->has_main = 1; break;
      case LC_DYLD_CHAINED_FIXUPS: chained = (void *)lc; break;
      case LC_DYLD_EXPORTS_TRIE: exports_trie = (void *)lc; break;
      case LC_DYLD_INFO: case LC_DYLD_INFO_ONLY: dinfo = (void *)lc; break;
      case LC_UUID: memcpy(img->uuid, (uint8_t *)lc + 8, 16); img->has_uuid = 1; break;
      case LC_RPATH: if (img->nrpaths < 8) snprintf(img->rpaths[img->nrpaths++], 256, "%s", (const char *)lc + ((uint32_t *)lc)[2]); break;
      case LC_LOAD_DYLIB: case LC_LOAD_WEAK_DYLIB: case LC_REEXPORT_DYLIB: case LC_LAZY_LOAD_DYLIB: case LC_LOAD_UPWARD_DYLIB:
        if (img->ndeps < 64) {
          struct dylib_command *dc = (void *)lc; macho_dep *d = &img->deps[img->ndeps++];
          snprintf(d->name, sizeof d->name, "%s", (const char *)lc + dc->name_off);
          d->weak = lc->cmd == LC_LOAD_WEAK_DYLIB; d->upward = lc->cmd == LC_LOAD_UPWARD_DYLIB; d->reexport = lc->cmd == LC_REEXPORT_DYLIB;
        }
        break;
      case LC_BUILD_VERSION: {
        struct build_version_command *bv = (void *)lc;
        snprintf(img->platform, sizeof img->platform, "%s", bv->platform == PLATFORM_IOS ? "iOS" :
                 bv->platform == PLATFORM_IOSSIMULATOR ? "iOS Simulator" : bv->platform == 1 ? "macOS" : "other");
        img->minos = bv->minos; img->sdk = bv->sdk;
        break;
      }
    }
    lcp += lc->cmdsize;
  }
  if (is_main && !img->has_main) { fail(err, errlen, "%s: no LC_MAIN entry point", path); return NULL; }
  // An arm64 iOS Simulator build is the same machine code, Mach-O and ABI as a device build, linked against the same
  // install names (the simulator runtime is the iOS userland built for a Mac): it runs as the device's, named in the run.
  if (!strcmp(img->platform, "iOS Simulator") && is_main) console_printf("[runtime] %s: an iOS Simulator build (arm64), run as on the device\n", img->short_name);
  if (lo == UINT64_MAX) { fail(err, errlen, "%s: no mappable segment", path); return NULL; }

  int svc = 0, sites = count_sites(img, mh, &svc);
  img->svc_sites = svc;
  size_t island_bytes = (is_runtime && sites) ? (size_t)(sites + 1) * ISLAND_BYTES : 0;
  size_t image_span = ((hi - lo) + 0x3fff) & ~(uint64_t)0x3fff;
  img->size = image_span + ((island_bytes + 0x3fff) & ~(size_t)0x3fff);
  img->base = guest_map_image(lo, img->size);
  if (!img->base) { fail(err, errlen, "%s: no room below the iOS address limit for %zu bytes", path, img->size); return NULL; }
  img->slide = (intptr_t)img->base - (intptr_t)lo;

  img->sects = calloc(img->nsects ? img->nsects : 1, sizeof(macho_section));
  int ns = 0; lcp = file + sizeof *mh;
  for (uint32_t i = 0, si = 0; i < mh->ncmds; i++) {
    struct load_command *lc = (void *)lcp;
    if (lc->cmd == LC_SEGMENT_64) {
      struct segment_command_64 *sc = (void *)lc; macho_segment *s = &img->segs[si++];
      if (sc->vmsize && sc->vmaddr >= lo) {
        s->mem = (uint8_t *)(uintptr_t)(sc->vmaddr + img->slide);
        memcpy(s->mem, file + sc->fileoff, sc->filesize);
        if (sc->fileoff == 0 && sc->filesize) img->header = s->mem;
      }
      struct section_64 *sect = (void *)(sc + 1);
      for (uint32_t k = 0; k < sc->nsects; k++, sect++) {
        macho_section *o = &img->sects[ns++];
        snprintf(o->seg, 17, "%.16s", sect->segname); snprintf(o->name, 17, "%.16s", sect->sectname);
        o->addr = (uint8_t *)(uintptr_t)(sect->addr + img->slide); o->size = sect->size; o->flags = sect->flags;
      }
    }
    lcp += lc->cmdsize;
  }
  if (!img->header) { fail(err, errlen, "%s: no segment maps the Mach-O header", path); return NULL; }
  if (exports_trie) { img->exports = file + exports_trie->dataoff; img->exports_size = exports_trie->datasize; }
  else if (dinfo && dinfo->export_size) { img->exports = file + dinfo->export_off; img->exports_size = dinfo->export_size; }
  img->has_objc = macho_section_named(img, NULL, "__objc_imageinfo") != NULL;

  if (g_nimgs == 128) { fail(err, errlen, "too many images"); return NULL; }
  g_imgs[g_nimgs++] = img;
  if (is_main) g_main_image = img;
  if (is_runtime && is_libsystem_member(path)) img->is_libsystem_member = 1;   // exports visible from now on

  load_state *st = calloc(1, sizeof *st);
  st->chained = chained; st->dinfo = dinfo; st->island_bytes = island_bytes; st->image_span = image_span; st->sites = sites;
  if (g_defer_finish) { img->pending = st; return img; }   // mapped and registered; finish_image binds it later
  return finish_image(img, st, err, errlen) ? img : NULL;
}

// The second half of loading: dependencies, fixups, initializers, TLV, TSD sites, protections.
// Install names the sysroot answers with other images, as the lab's loader does (macho/macho/dyld.js ALIASES, overlayAlias):
// an app that links one of these binds its symbols, two-level, in the listed images in order; a symbol none of them exports
// stays unresolved by name under the name the app linked. Used only when the name itself is not a file of the sysroot.
//   - libswift_DarwinFoundation1/2/3 and the split platform overlays (libswift_errno, _math, _stdio, _time, sys_time,
//     _signal, unistd): their names are module Darwin's, which the lab's single libswiftDarwin holds;
//   - libswiftCoreGraphics: a re-export stub of CoreGraphics.framework whose CGFloat names moved to libswiftCoreFoundation
//     (deployment target 16.0), so both are searched;
//   - any other /usr/lib/swift/libswiftM.dylib: the thin re-export stub of M.framework, when the sysroot has it.
static void overlay_alias(macho_dep *d, macho_image *img) {
  static const char *SW = "/usr/lib/swift/libswift";
  const char *n = d->name; size_t sl = strlen(SW), nl = strlen(n);
  if (strncmp(n, SW, sl) || nl < sl + 7 || strcmp(n + nl - 6, ".dylib")) return;
  char m[128]; size_t ml = nl - sl - 6; if (!ml || ml >= sizeof m) return;
  memcpy(m, n + sl, ml); m[ml] = 0;
  static const char *darwin[] = { "_DarwinFoundation1", "_DarwinFoundation2", "_DarwinFoundation3", "_errno", "_math", "_stdio", "_time", "sys_time", "_signal", "unistd", NULL };
  char t[2][256] = { "", "" }; char e[256];
  for (int i = 0; darwin[i]; i++) if (!strcmp(m, darwin[i])) snprintf(t[0], sizeof t[0], "/usr/lib/swift/libswiftDarwin.dylib");
  if (!t[0][0]) {
    if (!((m[0] >= 'A' && m[0] <= 'Z') || (m[0] >= 'a' && m[0] <= 'z'))) return;
    snprintf(t[0], sizeof t[0], "/System/Library/Frameworks/%s.framework/%s", m, m);
    if (!strcmp(m, "CoreGraphics")) snprintf(t[1], sizeof t[1], "/usr/lib/swift/libswiftCoreFoundation.dylib");
  }
  for (int i = 0, k = 0; i < 2; i++) if (t[i][0] && (d->alias[k] = macho_load_path(t[i], img, e, sizeof e))) k++;
}

static int finish_image(macho_image *img, load_state *st, char *err, size_t errlen) {
  struct linkedit_data_command *chained = st->chained; struct dyld_info_command *dinfo = st->dinfo;
  size_t island_bytes = st->island_bytes, image_span = st->image_span; int sites = st->sites;
  uint8_t *file = img->file; const char *path = img->path;
  free(st); img->pending = NULL;

  // dependencies first (so binding finds them); libSystem itself is the host, plus its member dylibs the root holds
  for (int i = 0; i < img->ndeps; i++) {
    macho_dep *d = &img->deps[i];
    if (!strcmp(d->name, "/usr/lib/libSystem.B.dylib")) { d->is_host = 1; load_libsystem_members(); continue; }
    char e2[512];
    d->img = macho_load_path(d->name, img, e2, sizeof e2);
    if (!d->img) {
      if (is_libsystem_member(d->name)) { d->is_host = 1; continue; }   // a libSystem member the root lacks: the host answers
      d->missing = 1;
      overlay_alias(d, img);
      if (!d->weak && g_verbose) console_printf("[runtime] %s: %s (its symbols fail by name if used)\n", img->short_name, e2);
    } else if (is_libsystem_member(d->name)) d->img->is_libsystem_member = 1;
  }

  if (chained) { if (apply_chained(img, chained, err, errlen)) return 0; }
  else if (dinfo) {
    if (dinfo->rebase_size && apply_rebases(img, file + dinfo->rebase_off, file + dinfo->rebase_off + dinfo->rebase_size, err, errlen)) return 0;
    if (dinfo->bind_size && apply_binds(img, file + dinfo->bind_off, file + dinfo->bind_off + dinfo->bind_size, 0, err, errlen)) return 0;
    if (dinfo->lazy_bind_size && apply_binds(img, file + dinfo->lazy_bind_off, file + dinfo->lazy_bind_off + dinfo->lazy_bind_size, 1, err, errlen)) return 0;
  }

  uint8_t *tstart = NULL, *tend = NULL;
  for (int i = 0; i < img->nsects; i++) {
    macho_section *s = &img->sects[i]; uint32_t type = s->flags & 0xff;
    if (type == S_MOD_INIT_FUNC_POINTERS) {
      size_t cnt = s->size / 8; img->inits = realloc(img->inits, sizeof(void *) * (img->ninits + cnt));
      for (size_t j = 0; j < cnt; j++) memcpy(&img->inits[img->ninits++], s->addr + 8 * j, 8);
    } else if (type == S_INIT_FUNC_OFFSETS) {
      size_t cnt = s->size / 4; img->inits = realloc(img->inits, sizeof(void *) * (img->ninits + cnt));
      for (size_t j = 0; j < cnt; j++) { uint32_t o; memcpy(&o, s->addr + 4 * j, 4); img->inits[img->ninits++] = img->header + o; }
    } else if (type == S_THREAD_LOCAL_VARIABLES) { img->tlv_vars = s->addr; img->tlv_vars_size = s->size; }
    else if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
      if (!tstart || s->addr < tstart) tstart = s->addr;
      if (s->addr + s->size > tend) tend = s->addr + s->size;
    }
  }
  if (tstart) { img->tlv_template = tstart; img->tlv_total_size = tend - tstart; }
  tlv_register_image(img);
  if (island_bytes) { rewrite_tsd(img, img->base + image_span); img->tsd_sites = sites; }
  else img->tsd_sites = -sites;   // negative: found in an app image, left as is (reported)
  if (img->has_objc) dyld_unique_selrefs(img);

  long pg = sysconf(_SC_PAGESIZE);
  for (int s = 0; s < img->nsegs; s++) {
    macho_segment *sg = &img->segs[s];
    if (!sg->mem) continue;
    uintptr_t a = (uintptr_t)sg->mem & ~(uintptr_t)(pg - 1);
    size_t l = (((uintptr_t)sg->mem + sg->vmsize) - a + pg - 1) & ~(size_t)(pg - 1);
    int prot = sg->initprot & 7;
    if (prot & PROT_EXEC) __builtin___clear_cache((char *)sg->mem, (char *)sg->mem + sg->vmsize);
    if (mprotect((void *)a, l, prot) != 0) { fail(err, errlen, "%s: mprotect(%s, %d) failed: %s", path, sg->name, prot, strerror(errno)); return 0; }
  }
  // The lab's libobjc sorts the relative method lists of system images (/usr/lib, /System/Library) in place the first time
  // it prepares them, as the dyld shared cache builder sorts them on a device (the lab's objc4 patch
  // 0003-lab-system-method-lists): a sysroot image's __TEXT,__objc_methlist pages stay writable, and executable too where
  // a page also holds code (the section can start on the page __stubs ends on).
  if (img->is_runtime) for (int i = 0; i < img->nsects; i++) {
    macho_section *s = &img->sects[i];
    if (strcmp(s->seg, "__TEXT") || strcmp(s->name, "__objc_methlist") || !s->size) continue;
    uintptr_t a = (uintptr_t)s->addr & ~(uintptr_t)(pg - 1), e = ((uintptr_t)s->addr + s->size + pg - 1) & ~(uintptr_t)(pg - 1);
    int prot = PROT_READ | PROT_WRITE;
    for (int j = 0; j < img->nsects; j++) {
      macho_section *c = &img->sects[j];
      if ((c->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) && (uintptr_t)c->addr < e && (uintptr_t)c->addr + c->size > a) prot |= PROT_EXEC;
    }
    if (mprotect((void *)a, e - a, prot) != 0) { fail(err, errlen, "%s: mprotect(__objc_methlist, %d) failed: %s", path, prot, strerror(errno)); return 0; }
  }
  if (island_bytes) {
    uint8_t *isl = img->base + image_span; size_t il = img->size - image_span;
    __builtin___clear_cache((char *)isl, (char *)isl + il);
    if (mprotect(isl, il, PROT_READ | PROT_EXEC)) { fail(err, errlen, "%s: islands mprotect failed", path); return 0; }
  }
  return 1;
}

int macho_load_main(const uint8_t *bytes, size_t len, const char *vpath, char *err, size_t errlen) {
  uint8_t *copy = malloc(len); memcpy(copy, bytes, len);
  // libSystem's members first, completely: loaded from inside a dependency walk, a member could bind against an image
  // (libc++) that is registered but has not reached its own dependencies yet (libc++ -> libc++abi -> libSystem -> member)
  load_libsystem_members();
  return load_image(copy, len, vpath, 1, 0, err, errlen) ? 0 : -1;
}

void macho_reset(void) { g_nimgs = 0; g_main_image = NULL; members_loaded = 0; os_objects_reset(); }   // old images stay mapped; a new run gets a new list

// ---------------- run ----------------
typedef int (*darwin_main_fn)(int, char **, char **, char **);
static char *g_apple[] = { "executable_path=/var/containers/Bundle/Application/app/app", NULL };
struct run_args { int argc; char **argv; guest_run *run; };

static void *run_thread(void *p) {
  struct run_args *a = p;
  g_current_run = a->run;
  guest_primary_begin(a->run);
  guest_thread_enter();
  stack_t ss = { .ss_sp = malloc(64 * 1024), .ss_size = 64 * 1024, .ss_flags = 0 };
  sigaltstack(&ss, NULL);
  if (sigsetjmp(a->run->exit_jmp, 0) == 0) {
    dyld_reset_run(a->argc, a->argv);
    extern void mach_ports_reset(void); mach_ports_reset(); sockets_reset(); signals_reset(); keychain_reset(); { extern void swiftui_host_reset(void); swiftui_host_reset(); }
    dispatch_reset();
    dyld_objc_after_load();                 // libSystem's initializer: _objc_init, then every image's initializers
    for (int i = 0; i < g_nimgs; i++) dyld_run_initializers(g_imgs[i]);
    int rc = ((darwin_main_fn)(g_main_image->header + g_main_image->entryoff))(a->argc, a->argv, guest_environ, g_apple);
    guest_exit(rc);
  }
  guest_thread_gone();
  int left = guest_stop_others();   // the process is over: its other threads stop too
  if (left > 0) console_printf("[runtime] %d guest thread(s) still blocked in the host after the run ended\n", left);
  g_current_run = NULL;
  return NULL;
}

int macho_run_main(int argc, char **argv, guest_run *run) {
  faults_install();
  platform_install();
  struct run_args a = { argc, argv, run };
  pthread_attr_t at; pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, 8 << 20);
  pthread_t t;
  if (pthread_create(&t, &at, run_thread, &a)) { snprintf(run->reason, sizeof run->reason, "pthread_create failed"); return -1; }
  pthread_join(t, NULL);
  return run->exit_code;
}
