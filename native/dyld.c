// The dyld API the open runtime (libobjc, libunwind, later the Swift runtime) and apps call, answered from the loader's
// real image list. Ported from the ios-browser-lab's macho/dyld-api.js. There is no shared cache: every image is mapped
// from its own file. What is not answered here is unresolved and fails by name.
#define _GNU_SOURCE
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "version_sets.h"

// ---------------- selector table (role of dyld's prebuilt selectors; objc4 patch 0002 of the lab) ----------------
static pthread_mutex_t sel_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { const char *name; const char *sel; } sel_ent;
static sel_ent *sel_tab; static size_t sel_cap, sel_count;
static uint64_t hash_str(const char *s) { uint64_t h = 1469598103934665603ULL; while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ULL; } return h; }
static const char *sel_get_locked(const char *name) {
  if (!sel_cap) return NULL;
  for (size_t i = hash_str(name) & (sel_cap - 1);; i = (i + 1) & (sel_cap - 1)) {
    if (!sel_tab[i].name) return NULL;
    if (!strcmp(sel_tab[i].name, name)) return sel_tab[i].sel;
  }
}
static void sel_put_locked(const char *name, const char *sel) {
  if ((sel_count + 1) * 2 > sel_cap) {
    size_t nc = sel_cap ? sel_cap * 2 : 4096; sel_ent *nt = calloc(nc, sizeof *nt);
    for (size_t i = 0; i < sel_cap; i++) if (sel_tab[i].name)
      for (size_t j = hash_str(sel_tab[i].name) & (nc - 1);; j = (j + 1) & (nc - 1)) if (!nt[j].name) { nt[j] = sel_tab[i]; break; }
    free(sel_tab); sel_tab = nt; sel_cap = nc;
  }
  for (size_t i = hash_str(name) & (sel_cap - 1);; i = (i + 1) & (sel_cap - 1))
    if (!sel_tab[i].name) { sel_tab[i].name = sel; sel_tab[i].sel = sel; sel_count++; return; }
}
void dyld_unique_selrefs(macho_image *img) {
  pthread_mutex_lock(&sel_lock);
  for (int i = 0; i < img->nsects; i++) {
    macho_section *s = &img->sects[i];
    if (strcmp(s->name, "__objc_selrefs")) continue;
    for (uint64_t o = 0; o + 8 <= s->size; o += 8) {
      const char *ptr; memcpy(&ptr, s->addr + o, 8);
      if (!ptr) continue;
      const char *sel = sel_get_locked(ptr);
      if (!sel) sel_put_locked(ptr, ptr); else if (sel != ptr) memcpy(s->addr + o, &sel, 8);
    }
  }
  img->selrefs_uniqued = 1;
  pthread_mutex_unlock(&sel_lock);
}
static const char *d_lab_register_selector(const char *name, int copy) {
  if (!name) return NULL;
  pthread_mutex_lock(&sel_lock);
  const char *sel = sel_get_locked(name);
  if (!sel) { sel = (copy & 1) && !macho_image_at(name) ? gh_strdup(name) : name; sel_put_locked(sel, sel); }
  pthread_mutex_unlock(&sel_lock);
  return sel;
}
static const char *d_get_objc_selector(const char *name) {
  if (!name) return NULL;
  pthread_mutex_lock(&sel_lock); const char *s = sel_get_locked(name); pthread_mutex_unlock(&sel_lock); return s;
}
static int d_lab_selrefs_uniqued(const void *mh) { macho_image *i = macho_image_by_header(mh); return i && i->selrefs_uniqued; }

// ---------------- Objective-C registration ----------------
static uintptr_t objc_version;
static void *objc_mapped, *objc_init_cb;
static uint8_t mark_mutable_block[32]; static uint64_t mark_mutable_desc[2];
static void mark_mutable_invoke(void *block, const void *mh) { (void)block; (void)mh; }   // images are always writable here

static void *objc_info(macho_image *img) {
  if (!img->objc_info) { uint64_t *i = gh_calloc(1, 32); i[0] = (uint64_t)(uintptr_t)img->header; i[1] = (uint64_t)(uintptr_t)img->path; img->objc_info = i; }
  return img->objc_info;
}
static int img_objc_mapped[128];   // by index in g_imgs

static void objc_map_list(macho_image **list, int n);
static void objc_map_new(void) {
  if (!objc_mapped) return;
  macho_image *list[128]; int n = 0;
  // libobjc's own image first, alone: then the OS object classes (os_objects.c) can be made before an image naming them is read
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i]->has_objc && !img_objc_mapped[i] && !strcmp(g_imgs[i]->install_id, "/usr/lib/libobjc.A.dylib")) {
    img_objc_mapped[i] = 1; list[n++] = g_imgs[i];
    objc_map_list(list, n); n = 0;
    os_objects_ready();
  }
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i]->has_objc && !img_objc_mapped[i]) { img_objc_mapped[i] = 1; list[n++] = g_imgs[i]; }
  if (n) { objc_map_list(list, n); os_objects_images_mapped(); }
}
static void objc_map_list(macho_image **list, int n) {
  if (objc_version <= 1) {
    const char **paths = gh_malloc(8 * n); const void **mhs = gh_malloc(8 * n);
    for (int i = 0; i < n; i++) { paths[i] = list[i]->path; mhs[i] = list[i]->header; }
    ((void (*)(unsigned, const char **, const void **))objc_mapped)(n, paths, mhs);
    return;
  }
  uint8_t *infos = gh_malloc(32 * n);
  for (int i = 0; i < n; i++) memcpy(infos + 32 * i, objc_info(list[i]), 32);
  if (objc_version >= 3) ((void (*)(unsigned, void *, void *))objc_mapped)(n, infos, mark_mutable_block);
  else ((void (*)(unsigned, void *))objc_mapped)(n, infos);
}
static void objc_init_image(macho_image *img) {
  if (!objc_init_cb || img->objc_inited || !img->has_objc) return;
  img->objc_inited = 1;
  if (objc_version <= 1) ((void (*)(const char *, const void *))objc_init_cb)(img->path, img->header);
  else ((void (*)(void *))objc_init_cb)(objc_info(img));
}
static void objc_register(uintptr_t version, void *mapped, void *init, void *unmapped) {
  (void)unmapped;
  objc_version = version; objc_mapped = mapped; objc_init_cb = init;
  void *gb = macho_flat_lookup("__NSConcreteGlobalBlock");   // the "mark image mutable" block handed to mapped (version >= 3)
  memcpy(mark_mutable_block, &gb, 8);
  uint32_t flags = 1u << 28, res = 0; memcpy(mark_mutable_block + 8, &flags, 4); memcpy(mark_mutable_block + 12, &res, 4);
  void *inv = (void *)mark_mutable_invoke; memcpy(mark_mutable_block + 16, &inv, 8);
  mark_mutable_desc[0] = 0; mark_mutable_desc[1] = 32; void *dp = mark_mutable_desc; memcpy(mark_mutable_block + 24, &dp, 8);
  objc_map_new();
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i]->initialized || g_imgs[i]->visiting) objc_init_image(g_imgs[i]);
}
static void d_objc_notify_register(void *mapped, void *init, void *unmapped) { objc_register(1, mapped, init, unmapped); }
static void d_objc_register_callbacks(const uintptr_t *cb) {
  if (cb[0] < 1 || cb[0] > 4) guest_fail("_dyld_objc_register_callbacks version %lu is not known (1-4 are implemented)", (unsigned long)cb[0]);
  objc_register(cb[0], (void *)cb[1], (void *)cb[2], (void *)cb[3]);
}

// ---------------- initializers ----------------
typedef void (*darwin_init_fn)(int, char **, char **, char **, void *);
static char *init_argv[] = { "app", NULL };
static char *init_apple[] = { NULL };
static int g_argc = 1; static char **g_argv = init_argv; static char *g_progname = "app";

void dyld_run_initializers(macho_image *img) {
  if (img->initialized || img->visiting) return;
  img->visiting = 1;
  for (int i = 0; i < img->ndeps; i++) if (img->deps[i].img && !img->deps[i].upward) dyld_run_initializers(img->deps[i].img);
  objc_init_image(img);   // +load methods run right before the image's own initializers
  for (int i = 0; i < img->ninits; i++) ((darwin_init_fn)img->inits[i])(g_argc, g_argv, guest_environ, init_apple, NULL);
  img->initialized = 1; img->visiting = 0;
}

static void (*add_image_cbs[32])(const void *, intptr_t); static int nadd_image_cbs;

void dyld_objc_after_load(void) {
  // libSystem's initializer: its member dylibs first, then libdispatch_init -> _objc_init
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i]->is_libsystem_member) dyld_run_initializers(g_imgs[i]);
  for (int i = 0; i < g_nimgs; i++) {
    if (strcmp(g_imgs[i]->short_name, "libobjc.A.dylib")) continue;
    void (*objc_init)(void) = (void (*)(void))macho_lookup_export(g_imgs[i], "__objc_init");
    if (!objc_init) guest_fail("libobjc.A.dylib does not export _objc_init");
    objc_init();
  }
}

// ---------------- image queries ----------------
static uint32_t d_image_count(void) { return (uint32_t)g_nimgs; }
static const void *d_get_image_header(uint32_t i) { return i < (uint32_t)g_nimgs ? g_imgs[i]->header : NULL; }
static const char *d_get_image_name(uint32_t i) { return i < (uint32_t)g_nimgs ? g_imgs[i]->path : NULL; }
static intptr_t d_get_image_vmaddr_slide(uint32_t i) { return i < (uint32_t)g_nimgs ? g_imgs[i]->slide : 0; }
static intptr_t d_get_image_slide(const void *mh) { macho_image *i = macho_image_by_header(mh); return i ? i->slide : 0; }
static const void *d_get_prog_image_header(void) { return g_main_image ? g_main_image->header : NULL; }
static int d_get_image_uuid(const void *mh, uint8_t *out) { macho_image *i = macho_image_by_header(mh); if (!i || !i->has_uuid) return 0; memcpy(out, i->uuid, 16); return 1; }
static const void *d_image_header_containing(const void *a) { macho_image *i = macho_image_at(a); return i ? i->header : NULL; }
static const char *d_image_path_containing(const void *a) { macho_image *i = macho_image_at(a); return i ? i->path : NULL; }
static int d_is_memory_immutable(const void *a, size_t len) {
  macho_image *img = macho_image_at(a); if (!img) return 0;
  for (int i = 0; i < img->nsegs; i++) { macho_segment *s = &img->segs[i];
    if (s->mem && (const uint8_t *)a >= s->mem && (const uint8_t *)a + len <= s->mem + s->vmsize) return !(s->initprot & 2); }
  return 0;
}
static int d_shared_cache_some_image_overridden(void) { return 0; }   // there is no shared cache
static const void *d_get_shared_cache_range(size_t *len) { if (len) *len = 0; return NULL; }
// dyld's *_at_least (DyldAPIs.cpp), as the lab's macho/dyld-api.js: a version set (platform 0xffffffff) goes through the
// version-set table; a platform version counts for iOS (2) only; the image's LC_BUILD_VERSION field (sdk or minos) decides
static int at_least(macho_image *img, uint64_t packed, int minos) {
  uint32_t platform = (uint32_t)packed, version = (uint32_t)(packed >> 32), want = 0;
  if (!img) return 1;
  if (platform == 0xffffffffu) {
    size_t n = sizeof VERSION_SETS / sizeof VERSION_SETS[0];
    int found = 0;
    for (size_t i = 0; i < n; i++) if (VERSION_SETS[i].set == version) { want = VERSION_SETS[i].ios; found = 1; break; }
    if (!found) guest_fail("dyld version set 0x%08x is not in the runtime's table (native/version_sets.h)", version);
  } else if (platform == 2) want = version;
  else return 0;
  return (minos ? img->minos : img->sdk) >= want;
}
static int d_program_sdk_at_least(uint64_t packed) { return at_least(g_main_image, packed, 0); }
static int d_program_minos_at_least(uint64_t packed) { return at_least(g_main_image, packed, 1); }
static int d_sdk_at_least(const void *mh, uint64_t packed) { macho_image *i = macho_image_at(mh); return at_least(i ? i : g_main_image, packed, 0); }
static int d_minos_at_least(const void *mh, uint64_t packed) { macho_image *i = macho_image_at(mh); return at_least(i ? i : g_main_image, packed, 1); }
static uint32_t d_get_program_sdk_version(void) { return g_main_image ? g_main_image->sdk : 0; }
static uint32_t d_get_program_min_os_version(void) { return g_main_image ? g_main_image->minos : 0; }
static uint32_t d_get_active_platform(void) { return 2; }   // PLATFORM_IOS
static void d_register_func_for_add_image(void (*fn)(const void *, intptr_t)) {
  if (nadd_image_cbs < 32) add_image_cbs[nadd_image_cbs++] = fn;
  for (int i = 0; i < g_nimgs; i++) fn(g_imgs[i]->header, g_imgs[i]->slide);
}
static void d_register_func_for_remove_image(void *fn) { (void)fn; }   // images are never unloaded

typedef struct { const void *mh; const void *dwarf; uintptr_t dwarf_len; const void *compact; uintptr_t compact_len; } unwind_sections;
static int d_find_unwind_sections(const void *addr, unwind_sections *out) {
  macho_image *img = macho_image_at(addr); if (!img) return 0;
  macho_section *eh = macho_section_named(img, "__TEXT", "__eh_frame"), *cu = macho_section_named(img, "__TEXT", "__unwind_info");
  out->mh = img->header; out->dwarf = eh ? eh->addr : NULL; out->dwarf_len = eh ? eh->size : 0;
  out->compact = cu ? cu->addr : NULL; out->compact_len = cu ? cu->size : 0;
  return 1;
}

typedef struct { void *buffer; uint64_t size; } section_loc;
static const char *KINDS[][2] = {
  {"__TEXT","__swift5_protos"},{"__TEXT","__swift5_proto"},{"__TEXT","__swift5_types"},{"__TEXT","__swift5_replace"},
  {"__TEXT","__swift5_replac2"},{"__TEXT","__swift5_acfuncs"},{"D","__objc_imageinfo"},{"D","__objc_selrefs"},{"D","__objc_msgrefs"},
  {"D","__objc_classrefs"},{"D","__objc_superrefs"},{"D","__objc_protorefs"},{"D","__objc_classlist"},{"D","__objc_nlclslist"},
  {"D","__objc_stublist"},{"D","__objc_catlist"},{"D","__objc_catlist2"},{"D","__objc_nlcatlist"},{"D","__objc_protolist"},
  {"D","__objc_fork_ok"},{"D","__objc_rawisa"} };
static section_loc d_lookup_section_info(const void *mh, void *loc, uint32_t kind) {
  (void)loc;
  section_loc r = { NULL, 0 };
  if (kind >= sizeof KINDS / sizeof KINDS[0]) { r.size = (uint64_t)-1; return r; }
  macho_image *img = macho_image_by_header(mh); if (!img) return r;
  for (int i = 0; i < img->nsects; i++) {
    macho_section *s = &img->sects[i];
    if (strcmp(s->name, KINDS[kind][1])) continue;
    int ok = KINDS[kind][0][0] == 'D' ? (!strncmp(s->seg, "__DATA", 6) || !strcmp(s->seg, "__OBJC_RO") || !strncmp(s->seg, "__AUTH", 6))
                                      : !strcmp(s->seg, KINDS[kind][0]);
    if (ok) { r.buffer = s->addr; r.size = s->size; return r; }
  }
  return r;
}
static void *d_getsectiondata(const void *mh, const char *seg, const char *sect, unsigned long *size) {
  macho_image *img = macho_image_by_header(mh); macho_section *s = img ? macho_section_named(img, seg, sect) : NULL;
  if (!s) { *size = 0; return NULL; } *size = s->size; return s->addr;
}
static void *d_getsegmentdata(const void *mh, const char *seg, unsigned long *size) {
  macho_image *img = macho_image_by_header(mh);
  for (int i = 0; img && i < img->nsegs; i++) if (!strcmp(img->segs[i].name, seg) && img->segs[i].mem) { *size = img->segs[i].vmsize; return img->segs[i].mem; }
  *size = 0; return NULL;
}
static char *d_getsectdatafromheader_64(const void *mh, const char *seg, const char *sect, uint64_t *size) {
  macho_image *img = macho_image_by_header(mh); macho_section *s = img ? macho_section_named(img, seg, sect) : NULL;
  if (!s) { *size = 0; return NULL; } *size = s->size; return (char *)(s->addr - img->slide);   // the unslid address, as libmacho answers
}

// ---------------- crt ----------------
static char ***d_NSGetEnviron(void) { return &guest_environ; }
static const void *d_NSGetMachExecuteHeader(void) { return g_main_image ? g_main_image->header : NULL; }
static int *d_NSGetArgc(void) { return &g_argc; }
static char ***d_NSGetArgv(void) { return &g_argv; }
static char **d_NSGetProgname(void) { return &g_progname; }

// ---------------- dlopen family ----------------
#define RTLD_NEXT_D ((void *)-1)
#define RTLD_DEFAULT_D ((void *)-2)
#define RTLD_SELF_D ((void *)-3)
#define RTLD_MAIN_ONLY_D ((void *)-5)
static __thread char dl_err[512]; static __thread int dl_err_set;
static void *d_dlopen(const char *path, int mode) {
  (void)mode;
  if (!path) return g_main_image;
  char err[512];
  int before = g_nimgs;
  macho_image *img = macho_load_path(path, g_main_image, err, sizeof err);
  if (!img) { snprintf(dl_err, sizeof dl_err, "dlopen(%s): %s", path, err); dl_err_set = 1; return NULL; }
  if (g_nimgs > before) {
    objc_map_new();
    for (int i = before; i < g_nimgs; i++) for (int k = 0; k < nadd_image_cbs; k++) add_image_cbs[k](g_imgs[i]->header, g_imgs[i]->slide);
    dyld_run_initializers(img);
  }
  return img;
}
static void *d_dlsym(void *h, const char *name) {
  char sym[512]; snprintf(sym, sizeof sym, "_%s", name);
  void *r = NULL;
  if (h == RTLD_DEFAULT_D || h == RTLD_NEXT_D || h == RTLD_SELF_D) r = macho_flat_lookup(sym);
  else if (h == RTLD_MAIN_ONLY_D) r = g_main_image ? macho_lookup_export(g_main_image, sym) : NULL;
  else for (int i = 0; i < g_nimgs; i++) if (g_imgs[i] == h) { r = macho_lookup_export(g_imgs[i], sym); break; }
  if (!r) { snprintf(dl_err, sizeof dl_err, "dlsym(%s): symbol not found", name); dl_err_set = 1; }
  return r;
}
static char *d_dlerror(void) { if (!dl_err_set) return NULL; dl_err_set = 0; return dl_err; }
static int d_dlclose(void *h) { (void)h; return 0; }   // images are never unloaded (as dyld for images with ObjC or Swift)
typedef struct { const char *fname; void *fbase; const char *sname; void *saddr; } darwin_dl_info;
static int d_dladdr(const void *addr, darwin_dl_info *info) {
  macho_image *img = macho_image_at(addr); if (!img) return 0;
  info->fname = img->path; info->fbase = img->header; info->sname = NULL; info->saddr = NULL;
  return 1;
}
static const void *d_get_dlopen_image_header(void *h) {
  if (h == RTLD_MAIN_ONLY_D) return g_main_image ? g_main_image->header : NULL;
  for (int i = 0; i < g_nimgs; i++) if (g_imgs[i] == h) return g_imgs[i]->header;
  return NULL;
}

#define E(n, f) { n, (void *)f }
const host_sym dyld_table[] = {
  E("__dyld_lab_register_selector", d_lab_register_selector), E("__dyld_lab_selrefs_uniqued", d_lab_selrefs_uniqued),
  E("__dyld_get_objc_selector", d_get_objc_selector), E("__dyld_objc_notify_register", d_objc_notify_register),
  E("__dyld_objc_register_callbacks", d_objc_register_callbacks),
  E("__dyld_image_count", d_image_count), E("__dyld_get_image_header", d_get_image_header), E("__dyld_get_image_name", d_get_image_name),
  E("__dyld_get_image_vmaddr_slide", d_get_image_vmaddr_slide), E("__dyld_get_image_slide", d_get_image_slide),
  E("__dyld_get_prog_image_header", d_get_prog_image_header), E("__dyld_get_image_uuid", d_get_image_uuid),
  E("_dyld_image_header_containing_address", d_image_header_containing), E("_dyld_image_path_containing_address", d_image_path_containing),
  E("__dyld_is_memory_immutable", d_is_memory_immutable), E("_dyld_shared_cache_some_image_overridden", d_shared_cache_some_image_overridden),
  E("__dyld_get_shared_cache_range", d_get_shared_cache_range), E("_dyld_program_sdk_at_least", d_program_sdk_at_least),
  E("_dyld_program_minos_at_least", d_program_minos_at_least), E("_dyld_sdk_at_least", d_sdk_at_least), E("_dyld_minos_at_least", d_minos_at_least),
  E("_dyld_get_program_sdk_version", d_get_program_sdk_version), E("_dyld_get_program_min_os_version", d_get_program_min_os_version),
  E("_dyld_get_active_platform", d_get_active_platform),
  E("__dyld_register_func_for_add_image", d_register_func_for_add_image), E("__dyld_register_func_for_remove_image", d_register_func_for_remove_image),
  E("__dyld_find_unwind_sections", d_find_unwind_sections), E("__dyld_lookup_section_info", d_lookup_section_info),
  E("_getsectiondata", d_getsectiondata), E("_getsegmentdata", d_getsegmentdata), E("_getsectdatafromheader_64", d_getsectdatafromheader_64),
  E("__NSGetEnviron", d_NSGetEnviron), E("__NSGetMachExecuteHeader", d_NSGetMachExecuteHeader), E("__NSGetArgc", d_NSGetArgc),
  E("__NSGetArgv", d_NSGetArgv), E("__NSGetProgname", d_NSGetProgname),
  E("_dlopen", d_dlopen), E("_dlsym", d_dlsym), E("_dlerror", d_dlerror), E("_dlclose", d_dlclose), E("_dladdr", d_dladdr),
  E("__dyld_get_dlopen_image_header", d_get_dlopen_image_header),
  { NULL, NULL }
};

void dyld_reset_run(int argc, char **argv) {
  g_argc = argc; g_argv = argv; g_progname = argv && argv[0] ? (strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0]) : "app";
  memset(img_objc_mapped, 0, sizeof img_objc_mapped);
  objc_version = 0; objc_mapped = objc_init_cb = NULL; nadd_image_cbs = 0;
}
