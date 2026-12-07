// The guest's address space below the iOS user limit.
//
// The open runtime is built for iOS's address-space limit (objc4 OBJC_VM_MAX_ADDRESS = 0xFC0000000: class pointers and
// class data pointers are packed into 36-bit fields). Android's own heap and mmap areas live far above that, so every
// image and every heap block the guest gets comes from regions reserved here, below the limit:
//   0x100000000 .. 0x300000000   Mach-O images (bump; the main executable lands at its preferred 0x100000000)
//   0x300000000 .. 0xF00000000   guest heap (size classes + large chunks), committed as it grows
#define _GNU_SOURCE
#include "runtime.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define IMG_LO 0x100000000ULL
#define IMG_HI 0x300000000ULL
#define HEAP_LO 0x300000000ULL
#define HEAP_HI 0xF00000000ULL
#define COMMIT_STEP (64ULL << 20)

static pthread_mutex_t img_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t img_next = IMG_LO;

// Maps `size` bytes RW at the lowest free address >= `want` (aligned to 16 KiB) inside the image region.
void *guest_map_image(uint64_t want, size_t size) {
  pthread_mutex_lock(&img_lock);
  uint64_t at = want >= IMG_LO && want + size <= IMG_HI ? want : img_next;
  at = (at + 0x3fff) & ~0x3fffULL;
  void *p = MAP_FAILED;
  for (int tries = 0; tries < 4096 && at + size <= IMG_HI; tries++) {
    p = mmap((void *)at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == (void *)at) break;
    if (p != MAP_FAILED) { munmap(p, size); p = MAP_FAILED; }   // old kernel ignoring the flag: placed elsewhere
    at = (at < img_next ? img_next : at + 0x100000);
    at = (at + 0x3fff) & ~0x3fffULL;
  }
  if (p != MAP_FAILED && (uint64_t)p + size > img_next) img_next = ((uint64_t)p + size + 0x3fff) & ~0x3fffULL;
  pthread_mutex_unlock(&img_lock);
  return p == MAP_FAILED ? NULL : p;
}

// ---------------- heap ----------------
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *heap_base, *heap_bump, *heap_committed;
static int heap_ok = -1;

#define MAGIC 0x6f697367u        // "gsio"
#define MAGIC_ALIGNED 0x6e67696cu
#define NCLASS 28
typedef struct { uint32_t magic, cls; uint64_t size; } hdr;   // 16 bytes, keeps 16-byte alignment
static const size_t class_size[NCLASS] = {
  16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 768, 1024, 1536, 2048, 3072, 4096,
  6144, 8192, 16384, 32768, 49152, 65536 };
typedef struct freeblk { struct freeblk *next; } freeblk;
static freeblk *free_small[NCLASS];
typedef struct bigblk { struct bigblk *next; size_t span; } bigblk;   // span includes the header
static bigblk *free_big;

static int heap_init_locked(void) {
  if (heap_ok >= 0) return heap_ok;
  void *p = mmap((void *)HEAP_LO, HEAP_HI - HEAP_LO, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (p != (void *)HEAP_LO) { if (p != MAP_FAILED) munmap(p, HEAP_HI - HEAP_LO); heap_ok = 0; return 0; }
  heap_base = heap_bump = heap_committed = p;
  heap_ok = 1; return 1;
}

static void *bump(size_t n) {   // heap_lock held
  if (!heap_init_locked()) return NULL;
  n = (n + 15) & ~(size_t)15;
  if ((uint64_t)(heap_bump + n) > HEAP_HI) return NULL;
  while (heap_bump + n > heap_committed) {
    if (mprotect(heap_committed, COMMIT_STEP, PROT_READ | PROT_WRITE)) return NULL;
    heap_committed += COMMIT_STEP;
  }
  void *r = heap_bump; heap_bump += n; return r;
}

static int class_for(size_t n) { for (int i = 0; i < NCLASS; i++) if (n <= class_size[i]) return i; return -1; }

void *gh_malloc(size_t n) {
  if (n == 0) n = 1;
  int c = class_for(n);
  pthread_mutex_lock(&heap_lock);
  hdr *h;
  if (c >= 0) {
    if (free_small[c]) { h = (hdr *)((uint8_t *)free_small[c] - sizeof(hdr)); free_small[c] = free_small[c]->next; }
    else if (!(h = bump(sizeof(hdr) + class_size[c]))) { pthread_mutex_unlock(&heap_lock); errno = ENOMEM; return NULL; }
    h->size = class_size[c];
  } else {
    size_t span = (sizeof(hdr) + n + 0x3fff) & ~(size_t)0x3fff;
    bigblk **pp = &free_big, *b = NULL;
    for (; *pp; pp = &(*pp)->next) if ((*pp)->span >= span && (*pp)->span <= span * 2) { b = *pp; *pp = b->next; break; }
    if (b) { span = b->span; h = (hdr *)b; }
    else if (!(h = bump(span))) { pthread_mutex_unlock(&heap_lock); errno = ENOMEM; return NULL; }
    h->size = span - sizeof(hdr);
  }
  pthread_mutex_unlock(&heap_lock);
  h->magic = MAGIC; h->cls = (uint32_t)c;
  return h + 1;
}

int gh_contains(const void *p) { return heap_base && (const uint8_t *)p >= heap_base && (const uint8_t *)p < heap_bump; }

static hdr *header_of(void *p) {
  hdr *h = (hdr *)p - 1;
  if (h->magic == MAGIC_ALIGNED) h = (hdr *)(uintptr_t)h->size - 1;   // aligned block: header points back to the real block
  return h;
}

void gh_free(void *p) {
  if (!p) return;
  hdr *h = header_of(p);
  if (h->magic != MAGIC) guest_fail("free(%p): not a live heap block (double free or corruption)", p);
  h->magic = 0;
  pthread_mutex_lock(&heap_lock);
  if (h->cls != (uint32_t)-1) { freeblk *f = (freeblk *)(h + 1); f->next = free_small[h->cls]; free_small[h->cls] = f; }
  else {
    size_t span = h->size + sizeof(hdr);
    if (span > 65536) madvise((uint8_t *)h + 16384, span - 16384, MADV_DONTNEED);   // give the pages back, keep the range
    bigblk *b = (bigblk *)h; b->span = span; b->next = free_big; free_big = b;
  }
  pthread_mutex_unlock(&heap_lock);
}

size_t gh_size(const void *p) {
  if (!p) return 0;
  hdr *h = header_of((void *)p);
  size_t s = h->size;
  if ((hdr *)p - 1 != h) s -= (size_t)((const uint8_t *)p - (const uint8_t *)(h + 1));
  return s;
}

void *gh_calloc(size_t a, size_t b) {
  size_t n; if (__builtin_mul_overflow(a, b, &n)) { errno = ENOMEM; return NULL; }
  void *p = gh_malloc(n); if (p) memset(p, 0, n); return p;
}

void *gh_realloc(void *p, size_t n) {
  if (!p) return gh_malloc(n);
  if (n == 0) { gh_free(p); return NULL; }
  size_t old = gh_size(p);
  if (n <= old && (hdr *)p - 1 == header_of(p) && n > old / 2) return p;
  void *q = gh_malloc(n); if (!q) return NULL;
  memcpy(q, p, old < n ? old : n); gh_free(p); return q;
}

void *gh_memalign(size_t align, size_t n) {
  if (align <= 16) return gh_malloc(n);
  uint8_t *raw = gh_malloc(n + align + sizeof(hdr));
  if (!raw) return NULL;
  uintptr_t a = ((uintptr_t)raw + sizeof(hdr) + align - 1) & ~(uintptr_t)(align - 1);
  if (a == (uintptr_t)raw) return raw;
  hdr *h = (hdr *)a - 1; h->magic = MAGIC_ALIGNED; h->cls = 0; h->size = (uint64_t)(uintptr_t)raw;
  return (void *)a;
}

char *gh_strdup(const char *s) { size_t n = strlen(s) + 1; char *d = gh_malloc(n); if (d) memcpy(d, s, n); return d; }
char *gh_strndup(const char *s, size_t m) { size_t n = strnlen(s, m); char *d = gh_malloc(n + 1); if (d) { memcpy(d, s, n); d[n] = 0; } return d; }
// a block the host allocated (vasprintf, getline...) handed to the guest: copied into the guest heap
char *gh_adopt(char *host, size_t n) { if (!host) return NULL; char *d = gh_malloc(n + 1); if (d) { memcpy(d, host, n); d[n] = 0; } free(host); return d; }
