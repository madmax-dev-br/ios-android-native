// OS objects (dispatch objects, os_log_t, workgroups) are Objective-C objects on Darwin: classes OS_object (an NSObject
// subclass), OS_dispatch_queue, OS_os_workgroup, ... (the hierarchy measured on macOS's libdispatch). Swift and Objective-C
// code retains them through objc_retain / swift_unknownObjectRetain, and frameworks subclass them or name them as data.
// Ported from the ios-browser-lab's libsystem/os-objects.js:
//  * the classes are data symbols bound at load, before libobjc runs: their class and metaclass memory is reserved then
//    (in the guest heap, below the isa mask) and objc lays the classes out in it (objc_initializeClassPair) once libobjc's
//    own image is mapped and before any image that names them is (dyld.c maps in that order);
//  * OS_object has immortal retain/release (the objects this runtime hands out live for the whole process);
//  * every object gets a raw isa pointing at its class; objects made before the classes exist get it when they do.
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *HIER[][2] = {
  { "OS_object", "NSObject" }, { "OS_os_log", "OS_object" }, { "OS_os_activity", "OS_object" },
  { "OS_dispatch_object", "OS_object" }, { "OS_dispatch_queue", "OS_dispatch_object" },
  { "OS_dispatch_queue_serial_executor", "OS_dispatch_queue" }, { "OS_dispatch_queue_serial", "OS_dispatch_queue_serial_executor" },
  { "OS_dispatch_queue_concurrent", "OS_dispatch_queue" }, { "OS_dispatch_queue_main", "OS_dispatch_queue_serial" },
  { "OS_dispatch_queue_global", "OS_dispatch_queue" }, { "OS_dispatch_source", "OS_dispatch_object" },
  { "OS_dispatch_group", "OS_dispatch_object" }, { "OS_dispatch_semaphore", "OS_dispatch_object" },
  { "OS_dispatch_data", "OS_dispatch_object" }, { "OS_dispatch_io", "OS_dispatch_object" },
  { "OS_dispatch_workloop", "OS_dispatch_queue_serial_executor" }, { "OS_dispatch_queue_attr", "OS_dispatch_object" },
  { "OS_dispatch_data_empty", "OS_dispatch_data" }, { "OS_os_workgroup", "OS_object" },
  { "OS_os_workgroup_interval", "OS_os_workgroup" }, { "OS_os_workgroup_parallel", "OS_os_workgroup" },
  { "OS_nw_object", "OS_object" }, { "OS_nw_path_monitor", "OS_nw_object" }, { "OS_nw_path", "OS_nw_object" },
};
#define NCLS (int)(sizeof HIER / sizeof HIER[0])

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static void *reserved_cls[NCLS], *reserved_meta[NCLS], *made[NCLS];
static int ready;
typedef struct { void **slot; int k; } pending_t;
static pending_t *pend; static int npend, cap_pend;

static int index_of(const char *name) { for (int i = 0; i < NCLS; i++) if (!strcmp(HIER[i][0], name)) return i; return -1; }

// _OBJC_CLASS_$_OS_x / _OBJC_METACLASS_$_OS_x: the reserved memory (zeroed until the class is made)
void *os_class_symbol(const char *sym) {
  int meta;
  if (!strncmp(sym, "_OBJC_CLASS_$_", 14)) { meta = 0; sym += 14; }
  else if (!strncmp(sym, "_OBJC_METACLASS_$_", 18)) { meta = 1; sym += 18; }
  else return NULL;
  int k = index_of(sym); if (k < 0) return NULL;
  pthread_mutex_lock(&lock);
  if (!reserved_cls[k]) { reserved_cls[k] = gh_calloc(1, 64); reserved_meta[k] = gh_calloc(1, 64); }
  void *r = meta ? reserved_meta[k] : reserved_cls[k];
  pthread_mutex_unlock(&lock);
  return r;
}

static void *(*o_lookUpClass)(const char *);
static void *(*o_initializeClassPair)(void *, const char *, void *, void *);
static void *(*o_allocateClassPair)(void *, const char *, size_t);
static void (*o_registerClassPair)(void *);
static int (*o_class_addMethod)(void *, void *, void *, const char *);
static void *(*o_class_setSuperclass)(void *, void *);
static void *(*o_sel_registerName)(const char *);

static void *imm_self(void *self, void *sel) { (void)sel; return self; }
static void imm_void(void *self, void *sel) { (void)self; (void)sel; }
static unsigned long imm_count(void *self, void *sel) { (void)self; (void)sel; return ~0UL; }
static int imm_yes(void *self, void *sel) { (void)self; (void)sel; return 1; }
static int imm_no(void *self, void *sel) { (void)self; (void)sel; return 0; }
static void add_immortal(void *cls) {
  struct { const char *sel, *types; void *imp; } m[] = {
    { "retain", "@16@0:8", imm_self }, { "release", "v16@0:8", imm_void }, { "autorelease", "@16@0:8", imm_self },
    { "retainCount", "Q16@0:8", imm_count }, { "_tryRetain", "B16@0:8", imm_yes }, { "_isDeallocating", "B16@0:8", imm_no },
    { "allowsWeakReference", "B16@0:8", imm_yes }, { "retainWeakReference", "B16@0:8", imm_yes },
  };
  for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) o_class_addMethod(cls, o_sel_registerName(m[i].sel), m[i].imp, m[i].types);
}
static void *make(int k) {
  if (made[k]) return made[k];
  void *cls = o_lookUpClass(HIER[k][0]);
  if (!cls) {
    void *ndd = !strcmp(HIER[k][0], "OS_dispatch_data") ? o_lookUpClass("_NSDispatchData") : NULL;   // with Foundation: NSData
    void *sup = ndd ? ndd : !strcmp(HIER[k][1], "NSObject") ? o_lookUpClass("NSObject") : make(index_of(HIER[k][1]));
    if (!sup) guest_fail("OS objects: superclass %s of %s is not known to libobjc", HIER[k][1], HIER[k][0]);
    if (reserved_cls[k]) cls = o_initializeClassPair(sup, HIER[k][0], reserved_cls[k], reserved_meta[k]);
    else cls = o_allocateClassPair(sup, HIER[k][0], 0);
    if (!cls) guest_fail("OS objects: libobjc refused to make class %s", HIER[k][0]);
    if (!strcmp(HIER[k][0], "OS_object") || ndd) add_immortal(cls);
    o_registerClassPair(cls);
  }
  return made[k] = cls;
}
#define NEED(v, n) do { *(void **)&v = macho_flat_lookup(n); if (!v) guest_fail("OS objects: libobjc does not export %s", n); } while (0)
// called by dyld.c once libobjc's own image is mapped (NSObject exists) and before the images that name these classes
void os_objects_ready(void) {
  if (ready) return;
  NEED(o_lookUpClass, "_objc_lookUpClass"); NEED(o_initializeClassPair, "_objc_initializeClassPair");
  NEED(o_allocateClassPair, "_objc_allocateClassPair"); NEED(o_registerClassPair, "_objc_registerClassPair");
  NEED(o_class_addMethod, "_class_addMethod"); NEED(o_sel_registerName, "_sel_registerName");
  for (int k = 0; k < NCLS; k++) make(k);
  pthread_mutex_lock(&lock);
  ready = 1;
  for (int i = 0; i < npend; i++) *pend[i].slot = made[pend[i].k];
  npend = 0;
  pthread_mutex_unlock(&lock);
}
// after images are mapped: dispatch data are NSData where Foundation is in the process. OS_dispatch_data's superclass is
// then Foundation's _NSDispatchData (macOS: OS_dispatch_data < _NSDispatchData < NSData < NSObject), which takes it out of
// OS_object, so it gets OS_object's immortal retain/release itself. The class exists before Foundation is mapped (it is made
// with libobjc), so it is moved under _NSDispatchData once that class is known.
static int data_reparented;
void os_objects_images_mapped(void) {
  if (!ready || data_reparented) return;
  void *ndd = o_lookUpClass("_NSDispatchData"); if (!ndd) return;
  int k = index_of("OS_dispatch_data");
  if (!o_class_setSuperclass) { *(void **)&o_class_setSuperclass = macho_flat_lookup("_class_setSuperclass"); if (!o_class_setSuperclass) guest_fail("OS objects: libobjc does not export class_setSuperclass"); }
  data_reparented = 1;
  void *cls = made[k];
  if (*(void **)((uint8_t *)cls + 8) == ndd) return;   // made under it already
  o_class_setSuperclass(cls, ndd);
  add_immortal(cls);
}
// gives an object this runtime made its class (its isa, at offset 0)
void os_object_init(void *obj, const char *cls) {
  int k = index_of(cls); if (k < 0) guest_fail("OS objects: no class %s", cls);
  pthread_mutex_lock(&lock);
  if (ready) *(void **)obj = made[k];
  else {
    if (npend == cap_pend) { cap_pend = cap_pend ? 2 * cap_pend : 32; pend = realloc(pend, sizeof *pend * cap_pend); }
    pend[npend].slot = obj; pend[npend].k = k; npend++;
  }
  pthread_mutex_unlock(&lock);
}
void os_objects_reset(void) {
  pthread_mutex_lock(&lock);
  memset(reserved_cls, 0, sizeof reserved_cls); memset(reserved_meta, 0, sizeof reserved_meta); memset(made, 0, sizeof made);
  ready = 0; npend = 0; data_reparented = 0;
  pthread_mutex_unlock(&lock);
}
