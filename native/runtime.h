// Shared declarations of the native iOS-on-Android runtime.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>

// ---- console: everything the guest writes to fd 1/2 and every report line goes here ----
void console_write(const char *s, size_t n);
void console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
size_t console_take(char *out, size_t cap);   // drains up to cap-1 bytes, NUL-terminated
void console_reset(void);
extern int console_echo_stdout;                // CLI build: also echo to the process's own stdout
extern int g_verbose;

// ---- guest memory below the iOS address limit (guestheap.c) ----
void *guest_map_image(uint64_t want, size_t size);
void *gh_malloc(size_t n);
void *gh_calloc(size_t a, size_t b);
void *gh_realloc(void *p, size_t n);
void *gh_memalign(size_t align, size_t n);
void gh_free(void *p);
size_t gh_size(const void *p);
int gh_contains(const void *p);
char *gh_strdup(const char *s);
char *gh_strndup(const char *s, size_t n);
char *gh_adopt(char *host, size_t n);

// ---- host symbol table (libSystem implemented over bionic) ----
typedef struct { const char *name; void *addr; } host_sym;
void *host_lookup(const char *macho_name);     // "_printf" -> address, or NULL
void libsystem_init(const char *sandbox_root, const char *exe_vpath);
size_t host_symbol_count(void);
extern char **guest_environ;

// ---- guest run state ----
typedef struct guest_run {
  sigjmp_buf exit_jmp;
  int exit_code;
  int exited;          // 1 = exit()/return, 2 = crash/fault, 3 = refused at load
  char reason[512];
} guest_run;
extern __thread guest_run *g_current_run;      // set on threads that run guest code
_Noreturn void guest_exit(int code);
_Noreturn void guest_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void guest_run_atexit(void);

// ---- loaded images ----
typedef struct macho_section { char seg[17], name[17]; uint8_t *addr; uint64_t size; uint32_t flags; } macho_section;
typedef struct macho_segment { char name[17]; uint64_t vmaddr, vmsize, fileoff, filesize; int initprot; uint8_t *mem; } macho_segment;
struct macho_image;
typedef struct macho_dep {
  char name[256];
  struct macho_image *img;   // NULL: host libSystem (is_host) or not found (missing)
  int is_host, weak, upward, reexport, missing;
  struct macho_image *alias[2];   // a missing overlay stub's install name answered by these images (overlay_alias)
} macho_dep;

typedef struct macho_image {
  char path[512];
  const char *short_name;
  int is_main, is_runtime, is_libsystem_member;
  uint8_t *file; size_t file_len;            // own copy of the file (link-edit data stays readable)
  uint8_t *base; size_t size;                // mapping (image + TSD islands)
  intptr_t slide; uint8_t *header;
  uint32_t filetype;
  macho_segment segs[16]; int nsegs;
  macho_section *sects; int nsects;
  const uint8_t *exports; size_t exports_size;
  macho_dep deps[64]; int ndeps;
  char rpaths[8][256]; int nrpaths;
  uint64_t entryoff; int has_main;
  uint8_t uuid[16]; int has_uuid;
  uint32_t sdk, minos;
  int nimports;
  void **inits; int ninits;
  uint8_t *tlv_template; size_t tlv_total_size;
  uint8_t *tlv_vars; size_t tlv_vars_size;
  int tsd_sites, svc_sites;                  // TSD reads rewritten (runtime images) / found (app: reported)
  int has_objc, selrefs_uniqued, objc_inited, initialized, visiting;
  void *objc_info;                           // 32-byte _dyld_objc_notify_mapped_info
  char platform[32];
  char install_id[256];                      // LC_ID_DYLIB (dylibs): two files with one id are one image, as in dyld
  void *pending;                             // loader state between mapping and binding (libSystem members)
} macho_image;

extern macho_image *g_imgs[128];
extern int g_nimgs;
extern macho_image *g_main_image;
extern char g_sysroot[512];

int macho_load_main(const uint8_t *file, size_t len, const char *vpath, char *err, size_t errlen);
macho_image *macho_load_path(const char *install_name, macho_image *loader, char *err, size_t errlen);
void *macho_lookup_export(macho_image *img, const char *name);
void *macho_flat_lookup(const char *name);
macho_image *macho_image_at(const void *addr);
macho_image *macho_image_by_header(const void *mh);
macho_section *macho_section_named(macho_image *img, const char *seg, const char *sect);
const char *macho_missing_name_for(uintptr_t addr);
int macho_unresolved_count(void);
const char *macho_unresolved_name(int i);
int macho_run_main(int argc, char **argv, guest_run *run);
void macho_reset(void);

// dyld API (dyld.c)
void dyld_objc_after_load(void);
void dyld_run_initializers(macho_image *img);
void dyld_unique_selrefs(macho_image *img);
void dyld_reset_run(int argc, char **argv);

// tlv
void tlv_register_image(macho_image *img);
void *tlv_get_addr_c(void *desc);

// Darwin per-thread data (TSD) and thread registry (platform.c)
uint64_t *darwin_tsd_base(void);
void guest_thread_enter(void);
void guest_thread_leave(void);
void guest_thread_gone(void);
void platform_install(void);
void guest_primary_begin(guest_run *run);
void guest_process_stop(const guest_run *from);
int guest_stop_others(void);
void guest_check_stop(void);          // at the runtime's wait points: unwinds this thread if the process is stopping
int guest_stopping(void);
int guest_is_main_thread(void);
void dispatch_reset(void);
void guest_set_errno(int darwin);   // errno as the guest reads it (Darwin numbering)
int guest_errno(void);
int sock_nosigpipe(int fd);
void sockets_reset(void);
void keychain_reset(void);   // libsystem_more.c
void signals_reset(void); void signals_pipe(void); void signals_abort(void);   // signals.c   // sockets.c: the descriptor has SO_NOSIGPIPE
int guest_errno_from_host(int linux_errno);
extern const char *g_bundle_src;   // a host directory holding the app's bundle (Name.app), copied into its container; NULL: the executable alone
const char *guest_vpath(const char *p, char *buf, size_t n);   // a guest path as the host path that holds it
void *os_class_symbol(const char *sym);
void os_objects_images_mapped(void);
void os_objects_ready(void);
void os_object_init(void *obj, const char *cls);
void os_objects_reset(void);
void guest_on_stop(void (*wake)(void));   // called when a stop starts, to wake the runtime's own waits
int guest_spawn_thread(void *(*fn)(void *), void *arg, size_t stack);

// crash handling
void faults_install(void);
