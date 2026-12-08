// The open SwiftUI's host (the C symbols `swiftui_host_*` the lab's SwiftUI image leaves undefined and the loader binds by
// flat lookup), as the ios-browser-lab's abi/host-additions/swiftui-host.mjs answers them, over an embedder:
//  * the CLI's (default): the deterministic text metrics of the lab's Node runs (0.5 em per grapheme, 0.6 em at weight
//    >= 600; ascent 0.8, descent 0.2, cap height 0.7 em), a 402 x 874 @3 light surface with the lab's safe area, and a
//    script of events (IOSRUN_EVENTS, below; default: IOSRUN_FRAMES frames at 60 Hz, 1 if unset, then quit). Each frame's
//    op stream goes to IOSRUN_FRAMES_DIR/frame-NNN.json when that is set; the console says how big each one was.
//  * the APK's (jni.c, swiftui_set_embedder): the platform's text metrics, the view's size, touches, and a painter.
// Interactive embedders get frames paced as the lab page paces them (engines/binary/bridge.mjs): pending input first; a
// frame once the delay the graph asked for (nextUpdate) has passed, at most one per 16 ms while it asks for 0; otherwise a
// "wait" of at most 16 ms, so the guest's main thread idles on a timer and its other work runs (the guest calls
// next_event from a main-queue work item: blocking there would stall the main queue).
// Image and color assets come from the bundle's Assets.car through car.c (the lab's reader, ported); an image's pixels go
// to the embedder's bitmap() as "car:<group id>" the first time image_info answers it.
// Not provided: the binary draw list (swiftui_host_frame_formats answers 0: frames are JSON), localized strings from the
// host (-1: the key is its own text, as the lab's default services; the Darwin build reads the bundle's tables itself).
#include "runtime.h"
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "swiftui_host.h"
#include "car.h"

// ---------------- the embedder ----------------
static const swiftui_embedder *E;   // NULL: the CLI's
void swiftui_set_embedder(const swiftui_embedder *e) { E = e; }

static double fake_size(const char *spec, size_t n, int *weight) {   // "<weight> <normal|italic> <size> <family>"
  char b[128]; size_t k = n < sizeof b - 1 ? n : sizeof b - 1; memcpy(b, spec, k); b[k] = 0;
  int w = 400; char style[16]; double size = 17; sscanf(b, "%d %15s %lf", &w, style, &size);
  if (weight) *weight = w; return size;
}
// grapheme clusters, approximately: code points that do not combine with the previous one (combining marks, variation
// selectors, zero-width joiners and what they join, emoji modifiers, regional-indicator pairs)
static size_t graphemes(const uint8_t *s, size_t n) {
  size_t count = 0; int join = 0, ri = 0;
  for (size_t i = 0; i < n;) {
    uint32_t c = s[i]; int len = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (len > 1) { c &= 0xff >> (len + 1); for (int j = 1; j < len && i + j < n; j++) c = c << 6 | (s[i + j] & 0x3f); }
    i += len;
    int extend = (c >= 0x300 && c <= 0x36f) || (c >= 0x1ab0 && c <= 0x1aff) || (c >= 0x20d0 && c <= 0x20ff) || (c >= 0xfe00 && c <= 0xfe0f) ||
                 (c >= 0xfe20 && c <= 0xfe2f) || (c >= 0x1f3fb && c <= 0x1f3ff) || (c >= 0xe0020 && c <= 0xe007f) || c == 0x200d;
    if (c >= 0x1f1e6 && c <= 0x1f1ff) { if (ri) { ri = 0; continue; } ri = 1; } else ri = 0;
    if (extend || join) { join = c == 0x200d; continue; }
    count++;
  }
  return count;
}
static double cli_measure(const char *spec, size_t sl, const char *text, size_t tl) {
  int w; double size = fake_size(spec, sl, &w);
  return (double)graphemes((const uint8_t *)text, tl) * size * (w >= 600 ? 0.6 : 0.5);
}
static void cli_metrics(const char *spec, size_t sl, double out[4]) {
  double size = fake_size(spec, sl, NULL);
  out[0] = 0.8 * size; out[1] = 0.2 * size; out[2] = 0; out[3] = 0.7 * size;
}

// ---------------- events ----------------
// One queue, filled by the embedder (swiftui_post_event) or by the CLI's script. kind and values as next_event answers them.
typedef struct ev { int kind; double v[8]; char *text; size_t len; struct ev *next; } ev;
static ev *q_head, *q_tail; static int q_closed;
static int uikit_loop;   // the app's main loop is UIKit's (uikit_host_next_event): it draws only on frame events
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *pending_text; static size_t pending_len;
void swiftui_post_event(int kind, const double *v, int nv, const char *text, size_t len) {
  ev *e = calloc(1, sizeof *e); e->kind = kind;
  for (int i = 0; i < nv && i < 8; i++) e->v[i] = v[i];
  if (text) { e->text = malloc(len ? len : 1); memcpy(e->text, text, len); e->len = len; }
  pthread_mutex_lock(&q_lock);
  if (q_tail) q_tail->next = e; else q_head = e; q_tail = e;
  // UIKit does not ask for a frame after input: one is queued after each event, as a display link would tick
  if (uikit_loop && kind != 0 && kind != 6 && kind != -1) { ev *f = calloc(1, sizeof *f); f->kind = 0; q_tail->next = f; q_tail = f; }
  pthread_mutex_unlock(&q_lock);
}
void swiftui_close(void) { pthread_mutex_lock(&q_lock); q_closed = 1; pthread_mutex_unlock(&q_lock); }
static ev *take(void) {
  pthread_mutex_lock(&q_lock);
  ev *e = q_head;
  // a pointer move followed by more moves of the same touch (with nothing else between) is delivered as the last one,
  // as UIKit coalesces touches (the lab page does the same)
  while (e && e->kind == 1 && e->v[0] == 1 && e->next && e->next->kind == 1 && e->next->v[0] == 1) { q_head = e->next; free(e->text); free(e); e = q_head; }
  if (e) { q_head = e->next; if (!q_head) q_tail = NULL; }
  pthread_mutex_unlock(&q_lock);
  return e;
}
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double t0, deadline = -1, last_frame = -1e9; static long nframes;

// the CLI's script: IOSRUN_EVENTS="frame@0;down:201,460@100;up:201,460@150;frame@200;wait:50;quit" (times in ms).
// Without it: IOSRUN_FRAMES frames at 60 Hz (default 1), then quit.
static void cli_script(void) {
  const char *s = getenv("IOSRUN_EVENTS");
  if (!s || !*s) {
    long n = getenv("IOSRUN_FRAMES") ? atol(getenv("IOSRUN_FRAMES")) : 1; if (n < 1) n = 1;
    for (long i = 0; i < n; i++) { double t = i * 1000.0 / 60; swiftui_post_event(0, &t, 1, NULL, 0); }
    swiftui_post_event(-1, NULL, 0, NULL, 0); return;
  }
  char *copy = strdup(s);
  for (char *tok = strtok(copy, ";"); tok; tok = strtok(NULL, ";")) {
    double x = 0, y = 0, t = 0; char *at = strchr(tok, '@'); if (at) t = atof(at + 1);
    if (!strncmp(tok, "frame", 5)) swiftui_post_event(0, &t, 1, NULL, 0);
    else if (!strncmp(tok, "down:", 5) || !strncmp(tok, "move:", 5) || !strncmp(tok, "up:", 3) || !strncmp(tok, "cancel:", 7)) {
      int phase = tok[0] == 'd' ? 0 : tok[0] == 'm' ? 1 : tok[0] == 'u' ? 2 : 3;
      sscanf(strchr(tok, ':') + 1, "%lf,%lf", &x, &y); double v[4] = { phase, x, y, t }; swiftui_post_event(1, v, 4, NULL, 0);
    } else if (!strncmp(tok, "wait:", 5)) { double ms = atof(tok + 5); swiftui_post_event(6, &ms, 1, NULL, 0); }
    else if (!strncmp(tok, "dark", 4) || !strncmp(tok, "light", 5)) { double v[3] = { tok[0] == 'd', 3, -1 }; swiftui_post_event(3, v, 3, NULL, 0); }
    else if (!strncmp(tok, "quit", 4)) swiftui_post_event(-1, NULL, 0, NULL, 0);
    else guest_fail("IOSRUN_EVENTS: unknown event \"%s\"", tok);
  }
  free(copy);
}

// ---------------- the host functions ----------------
static double h_measure_text(const char *spec, long sl, const char *text, long tl) {
  return E && E->measure_text ? E->measure_text(spec, (size_t)sl, text, (size_t)tl) : cli_measure(spec, (size_t)sl, text, (size_t)tl);
}
static int h_font_metrics(const char *spec, long sl, double *out) {
  if (E && E->font_metrics) E->font_metrics(spec, (size_t)sl, out); else cli_metrics(spec, (size_t)sl, out);
  return 0;
}
// ---------------- asset catalogs (car.c: the lab's assetscar reader, ported) ----------------
// The main bundle's Assets.car, opened on first use (the lab's createCarAssets defaults: Display P3, phone, scale
// round(s) || 3), and the catalogs of other bundles UIKit hands over (uikit_host_car_open), by path. One lock: the reader
// keeps per-catalog caches.
static pthread_mutex_t car_lock = PTHREAD_MUTEX_INITIALIZER;
static car *main_car; static int main_car_state;   // 0 not looked for, 1 open, -1 none (no bundle, no file, or unreadable)
static unsigned char *sent_ids; static int nsent;  // main-catalog group ids whose pixels went to the embedder
typedef struct carent { char *path; car *c; struct carent *next; } carent;
static carent *cars;
static void car_report(const char *m) { console_printf("[assets] %s\n", m); }
static car *main_catalog(void) {   // with car_lock held
  if (main_car_state) return main_car;
  main_car_state = -1;
  car_set_report(car_report);
  if (!g_bundle_src) return NULL;
  char p[1200]; snprintf(p, sizeof p, "%s/Assets.car", g_bundle_src);
  FILE *f = fopen(p, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *b = n > 0 ? malloc((size_t)n) : NULL;
  if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); console_printf("[assets] Assets.car of the app: not read\n"); return NULL; }
  fclose(f);
  char err[300]; main_car = car_open(b, (size_t)n, err, sizeof err);   // the catalog keeps its own copy
  free(b);
  if (!main_car) { console_printf("[assets] Assets.car of the app: %s\n", err); return NULL; }
  main_car_state = 1;
  return main_car;
}
// the reader's straight RGBA (premultiplied as stored, then unpremultiplied as the lab's straightRGBA()) -> premultiplied
// BGRA, rounding at both steps as the lab does: the same pixels its page and UIKit get
static uint8_t *to_bgra(const uint8_t *pm, int w, int h) {
  size_t n = (size_t)w * h * 4; uint8_t *o = malloc(n ? n : 1);
  for (size_t i = 0; i < n; i += 4) {
    unsigned a = pm[i + 3]; o[i + 3] = (uint8_t)a;
    for (int k = 0; k < 3; k++) {
      unsigned st = a ? (unsigned)fmin(255, lround(pm[i + k] * 255.0 / a)) : 0;
      o[i + 2 - k] = (uint8_t)lround(st * a / 255.0);
    }
  }
  return o;
}
static int h_image_info(const char *name, long len, double scale, long dark, double *out) {
  pthread_mutex_lock(&car_lock);
  car *c = main_catalog(); int ok = c ? car_image(c, name, (size_t)len, scale, dark != 0, out) : 0;
  if (ok) {
    int id = (int)out[0];
    if (id >= nsent) { int m = id * 2 + 16; sent_ids = realloc(sent_ids, (size_t)m); memset(sent_ids + nsent, 0, (size_t)(m - nsent)); nsent = m; }
    if (!sent_ids[id]) {   // the pixels go to the painter once, as the lab's `imagebitmap` before the frame that names them
      sent_ids[id] = 1;
      int w, h; char err[300]; const uint8_t *pm = car_bitmap(c, id, &w, &h, err, sizeof err);
      if (!pm) console_printf("[assets] image \"%.*s\": %s\n", (int)len, name, err);
      else if (E && E->bitmap) {
        uint8_t *bgra = to_bgra(pm, w, h); char key[32]; int kl = snprintf(key, sizeof key, "car:%d", id);
        E->bitmap(key, (size_t)kl, w, h, w * 4, bgra); free(bgra);
      }
    }
  }
  pthread_mutex_unlock(&car_lock);
  return ok;
}
static int h_color_info(const char *name, long len, long dark, double *out) {
  pthread_mutex_lock(&car_lock);
  car *c = main_catalog(); int n = c ? car_color(c, name, (size_t)len, dark != 0, 0, out) : 0;
  pthread_mutex_unlock(&car_lock);
  return n ? 1 : 0;
}
static int h_surface(double *out) {
  double d[8] = { 402, 874, 3, 0, 62, 0, 34, 0 };
  if (E && E->surface) E->surface(d);
  memcpy(out, d, sizeof d);
  if (t0 == 0) t0 = now_ms();
  if (!E) cli_script();
  else { double z = 0; swiftui_post_event(0, &z, 1, NULL, 0); }   // the first frame, queued at start as the lab's bridge does
  return 0;
}
static int deliver(ev *e, double *out) {
  int k = e->kind;
  memcpy(out, e->v, sizeof e->v);
  if (e->text) { free(pending_text); pending_text = (uint8_t *)e->text; pending_len = e->len; e->text = NULL; }
  free(e);
  if (k == 0) { last_frame = now_ms(); deadline = -1; }
  return k;
}
static int h_next_event(double *out, double next_update) {
  ev *e = take();
  if (e) return deliver(e, out);
  if (!E) return -1;   // the CLI's script is over
  pthread_mutex_lock(&q_lock); int closed = q_closed; pthread_mutex_unlock(&q_lock);
  if (closed) return -1;
  double now = now_ms();
  if (next_update >= 0) {
    double pace = next_update == 0 && nframes > 0 ? last_frame + 16 : 0;
    // the earliest of the update already waited for and the one the app asks for now (an event since may have made
    // it sooner: a touch while an animation's next step is far off)
    double want = fmax(now + next_update * 1000, pace);
    if (deadline < 0 || want < deadline) deadline = want;
    if (now >= deadline) { deadline = -1; last_frame = now; out[0] = now - t0; return 0; }
  }
  out[0] = fmax(1, fmin(16, next_update >= 0 && deadline >= 0 ? deadline - now : 16));
  return 6;   // wait
}
static void h_text_input_copy(uint8_t *buf, long len) { size_t n = (size_t)len < pending_len ? (size_t)len : pending_len; if (n && buf) memcpy(buf, pending_text, n); }
static int h_present(const char *json, long len, double t) {
  nframes++;
  if (E && E->present) return E->present(json, (size_t)len, t);
  const char *dir = getenv("IOSRUN_FRAMES_DIR");
  if (dir && *dir) {
    char p[1024]; snprintf(p, sizeof p, "%s/frame-%03ld.json", dir, nframes);
    FILE *f = fopen(p, "w"); if (!f) guest_fail("swiftui_host_present: cannot write %s", p);
    fwrite(json, 1, (size_t)len, f); fclose(f);
  }
  console_printf("[runtime] swiftui frame %ld at %.1f ms: %ld bytes of ops\n", nframes, t, len);
  return 0;
}
static int h_frame_formats(void) { return 0; }
static int h_present_binary(const void *b, long n, double t) { (void)b; (void)n; (void)t; guest_fail("swiftui_host_present_binary: this embedder reads JSON frames (swiftui_host_frame_formats answered 0)"); }
// the app's key-value store (@AppStorage, @SceneStorage): in memory for the run, or the embedder's
typedef struct kv { char *k, *v; size_t vl; struct kv *next; } kv;
static kv *g_kv; static pthread_mutex_t kv_lock = PTHREAD_MUTEX_INITIALIZER;
static kv **kv_find(const char *k, size_t kl) { for (kv **p = &g_kv; *p; p = &(*p)->next) if (strlen((*p)->k) == kl && !memcmp((*p)->k, k, kl)) return p; return NULL; }
static long h_kv_get(const char *k, long kl, char *out, long cap) {
  pthread_mutex_lock(&kv_lock); kv **p = kv_find(k, (size_t)kl); long r = -1;
  if (p) { r = (long)(*p)->vl; if (r <= cap && out) memcpy(out, (*p)->v, (size_t)r); }
  pthread_mutex_unlock(&kv_lock); return r;
}
static void h_kv_set(const char *k, long kl, const char *v, long vl) {
  pthread_mutex_lock(&kv_lock); kv **p = kv_find(k, (size_t)kl);
  if (!p) { kv *n = calloc(1, sizeof *n); n->k = strndup(k, (size_t)kl); n->next = g_kv; g_kv = n; p = &g_kv; }
  free((*p)->v); (*p)->v = malloc((size_t)vl + 1); memcpy((*p)->v, v, (size_t)vl); (*p)->vl = (size_t)vl;
  pthread_mutex_unlock(&kv_lock);
}
static void h_kv_remove(const char *k, long kl) {
  pthread_mutex_lock(&kv_lock); kv **p = kv_find(k, (size_t)kl);
  if (p) { kv *d = *p; *p = d->next; free(d->k); free(d->v); free(d); }
  pthread_mutex_unlock(&kv_lock);
}
static int h_open_url(const char *u, long n) {   // listed, never followed (the lab's default services)
  console_printf("[runtime] swiftui: the app asked to open %.*s (not followed)\n", (int)n, u);
  return E && E->open_url ? E->open_url(u, (size_t)n) : 1;
}
static void h_text_input_focus(long id, double x, double y, double w, double h, long flags, const char *text, long len) {
  if (E && E->text_focus) E->text_focus((int)id, x, y, w, h, (int)flags, text, (size_t)len);
}
static void h_text_input_blur(long id) { if (E && E->text_blur) E->text_blur((int)id); }
static long h_localized_string(const char *t, long tl, const char *k, long kl, long has, double num, char *out, long cap) {
  (void)t; (void)tl; (void)k; (void)kl; (void)has; (void)num; (void)out; (void)cap; return -1;
}


// ---------------- UIKit's host (uikit_host_*, the lab's uikit/host-additions/uikit-host.mjs) ----------------
// The same embedder, queue and frames as SwiftUI's: UIKit's screen is SwiftUI's surface, its frames the same op stream.
static void report_once(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void report_once(const char *fmt, ...) {
  static char *seen[256]; static int n; static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  char buf[600]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  pthread_mutex_lock(&m);
  for (int i = 0; i < n; i++) if (!strcmp(seen[i], buf)) { pthread_mutex_unlock(&m); return; }
  if (n < 256) seen[n++] = strdup(buf);
  pthread_mutex_unlock(&m);
  console_printf("%s\n", buf);
}
// width, height, scale, dark, safe area top, left, bottom, right, then the interface orientation (UIInterfaceOrientation; 0:
// UIKit takes it from the size, portrait when taller than wide), as the lab's uikit-host.mjs answers it
static int u_screen(double *out) { int r = h_surface(out); out[8] = 0; return r; }
static int u_event(const char *k, long kl, const char *d, long dl) {   // UIKit's reports (pasteboard, haptics, unsupported APIs...)
  report_once("[uikit] %.*s %.*s", (int)kl, k, (int)(dl > 300 ? 300 : dl), d);
  return 0;
}
static int u_open_url(const char *u, long n) {
  console_printf("[runtime] uikit: the app asked to open %.*s (refused: this runtime opens no URLs for the app)\n", (int)n, u);
  return 0;
}
static long u_next_event(double *out, double next_update) {   // long: UIKit declares it so (-1 must be 64-bit)
  if (!uikit_loop) {   // from now on a frame follows every input event; any already queued get theirs
    pthread_mutex_lock(&q_lock); uikit_loop = 1;
    for (ev *e = q_head; e; e = e->next) if (e->kind != 0 && e->kind != 6 && e->kind != -1 && !(e->next && e->next->kind == 0)) {
      ev *f = calloc(1, sizeof *f); f->kind = 0; f->next = e->next; e->next = f; if (q_tail == e) q_tail = f; e = f;
    }
    pthread_mutex_unlock(&q_lock);
  }
  return h_next_event(out, next_update);
}
static long u_launch_url(void) { free(pending_text); pending_text = NULL; pending_len = 0; return 0; }
static int u_webview(long op, long id, const char *json, long len) {
  (void)op; (void)json; (void)len;
  guest_fail("uikit_host_webview (web view %ld): this runtime has no web view to show WKWebView content in", id);
}
static int u_share(long id, const char *json, long len) { report_once("[uikit] share sheet %ld (%.*s): not shown, this runtime has none", id, (int)(len > 200 ? 200 : len), json); return 0; }
static int u_bitmap(const char *id, long idl, long w, long h, long bpr, const uint8_t *data) {
  if (E && E->bitmap) E->bitmap(id, (size_t)idl, (int)w, (int)h, (int)bpr, data);
  else report_once("[uikit] bitmap pixels (%ldx%ld) are not drawn by this embedder", w, h);
  return 0;
}
static int u_bitmap_release(const char *id, long idl) { if (E && E->bitmap_release) E->bitmap_release(id, (size_t)idl); return 0; }
// Assets.car of another bundle (UIImage imageNamed:inBundle:, UIColor colorNamed:inBundle:), as uikit-host.mjs answers.
static car *car_at(const char *path, long pl) {   // with car_lock held
  for (carent *e = cars; e; e = e->next) if ((long)strlen(e->path) == pl && !memcmp(e->path, path, (size_t)pl)) return e->c;
  return NULL;
}
static int u_car_open(const char *path, long pl, const void *b, long bl) {
  pthread_mutex_lock(&car_lock);
  car_set_report(car_report);
  int ok = car_at(path, pl) != NULL;
  if (!ok) {
    char err[300]; car *c = car_open(b, (size_t)(bl > 0 ? bl : 0), err, sizeof err);
    if (!c) { report_once("[uikit] unsupported: asset catalog of the bundle at %.*s (%s)", (int)pl, path, err); }
    else { carent *e = calloc(1, sizeof *e); e->path = strndup(path, (size_t)pl); e->c = c; e->next = cars; cars = e; ok = 1; }
  }
  pthread_mutex_unlock(&car_lock);
  return ok;
}
// 1: out = [pixel width, height, scale, template, cap insets x4, resizing] and premultiplied BGRA at px; 2: a JPEG file
// (out[9] = its length, the bytes at px); 0: none
static int u_car_image(const char *path, long pl, const char *name, long nl, double scale, long dark, double *out, uint8_t *px) {
  pthread_mutex_lock(&car_lock);
  int ret = 0; car *c = car_at(path, pl); double r[10];
  if (c && car_image(c, name, (size_t)nl, scale, dark != 0, r)) {
    int id = (int)r[0]; size_t el; const uint8_t *enc = car_encoded(c, id, &el);
    if (enc) { out[0] = r[1]; out[1] = r[2]; for (int k = 3; k < 10; k++) out[k - 1] = r[k]; out[9] = (double)el; if (px) memcpy(px, enc, el); ret = 2; }
    else {
      int w, h; char err[300]; const uint8_t *pm = car_bitmap(c, id, &w, &h, err, sizeof err);
      if (!pm) console_printf("[assets] image \"%.*s\": %s\n", (int)nl, name, err);
      else {
        out[0] = w; out[1] = h; for (int k = 3; k < 10; k++) out[k - 1] = r[k];
        if (px) { uint8_t *bgra = to_bgra(pm, w, h); memcpy(px, bgra, (size_t)w * h * 4); free(bgra); }
        ret = 1;
      }
    }
  }
  pthread_mutex_unlock(&car_lock);
  return ret;
}
static int u_car_color(const char *path, long pl, const char *name, long nl, long dark, double *out, long srgb) {
  pthread_mutex_lock(&car_lock);
  car *c = car_at(path, pl); int n = c ? car_color(c, name, (size_t)nl, dark != 0, srgb == 1, out) : 0;
  pthread_mutex_unlock(&car_lock);
  return n ? 1 : 0;
}
static long u_car_data(const char *path, long pl, const char *name, long nl, uint8_t *buf, long cap, char *uti_buf, long uti_cap) {
  pthread_mutex_lock(&car_lock);
  long n = -1; car *c = car_at(path, pl); const uint8_t *b; const char *uti;
  if (c && (n = car_data(c, name, (size_t)nl, &b, &uti)) >= 0) {
    if (buf) memcpy(buf, b, (size_t)(n < cap ? n : cap));
    if (uti_buf && uti_cap > 0) { size_t u = strlen(uti); if (u > (size_t)uti_cap - 1) u = (size_t)uti_cap - 1; memcpy(uti_buf, uti, u); uti_buf[u] = 0; }
  }
  pthread_mutex_unlock(&car_lock);
  return n;
}
static long u_image_why(const char *path, long pl, const char *name, long nl, char *buf, long cap, long dark, double scale) {
  pthread_mutex_lock(&car_lock);
  char tmp[1024]; size_t n = 0; const char *fixed = NULL;
  if (pl == 0) { car *c = main_catalog(); if (c) n = car_why(c, name, (size_t)nl, scale, dark != 0, tmp, sizeof tmp); else fixed = "the app has no Assets.car (or this embedder gives no catalog for the main bundle)"; }
  else { car *c = car_at(path, pl); if (c) n = car_why(c, name, (size_t)nl, scale, dark != 0, tmp, sizeof tmp); else fixed = "its Assets.car could not be opened (reported as unsupported)"; }
  pthread_mutex_unlock(&car_lock);
  if (fixed) { n = strlen(fixed); if (buf && cap > 0) memcpy(buf, fixed, (size_t)((long)n < cap ? (long)n : cap)); return (long)n; }
  if (buf && cap > 0 && n) {   // longer than tmp: ask again into the caller's buffer
    if (n <= sizeof tmp) memcpy(buf, tmp, (size_t)((long)n < cap ? (long)n : cap));
    else { pthread_mutex_lock(&car_lock); car *c = pl ? car_at(path, pl) : main_car; if (c) car_why(c, name, (size_t)nl, scale, dark != 0, buf, (size_t)cap); pthread_mutex_unlock(&car_lock); }
  }
  return (long)n;
}
static long u_font(const char *json, long jl, const void *b, long bl) {
  (void)b;
  report_once("[uikit] font not loaded (%ld bytes): this embedder loads no fonts, text in it uses the system text style; its vertical metrics are its own: %.*s",
              bl, (int)(jl > 200 ? 200 : jl), json);
  return -1;
}
static int u_launch_screen(const char *json, long len) {
  if (E && E->present) { E->present(json, (size_t)len, 0); return 0; }   // shown until the app's first frame
  const char *dir = getenv("IOSRUN_FRAMES_DIR");
  if (dir && *dir) { char p[1024]; snprintf(p, sizeof p, "%s/launch-screen.json", dir); FILE *f = fopen(p, "w"); if (f) { fwrite(json, 1, (size_t)len, f); fclose(f); } }
  console_printf("[runtime] uikit launch screen: %ld bytes of ops\n", len);
  return 0;
}
// A custom symbol of a catalog (an Xcode .symbolset): uikit_host_symbol_glyph(path, len, name, len, weight, size, out, cap)
// answers the number of values of its glyph (car_symbol_glyph) and writes up to cap of them at out; 0 when the catalog has
// no symbol of that name, -1 when it has one this cannot read (reported by name). A path of length 0 is the main bundle's.
static long u_symbol_glyph(const char *path, long pl, const char *name, long nl, long weight, long size, double *out, long cap) {
  pthread_mutex_lock(&car_lock);
  car *c = pl == 0 ? main_catalog() : car_at(path, pl); char why[400]; long n = 0;
  if (c) n = car_symbol_glyph(c, name, (size_t)nl, (int)weight, (int)size, out, out ? cap : 0, why, sizeof why);
  pthread_mutex_unlock(&car_lock);
  if (n < 0) report_once("[uikit] unsupported custom symbol image: %s", why);
  return n;
}
static int u_present_binary(const void *b, long n, double t) { (void)b; (void)n; (void)t; guest_fail("uikit_host_present_binary: this embedder reads JSON frames (uikit_host_frame_formats answered 0)"); }

#define U(n, f) { "_uikit_host_" n, (void *)f }
const host_sym uikit_table[] = {
  U("screen", u_screen), U("measure_text", h_measure_text), U("font_metrics", h_font_metrics), U("event", u_event),
  U("open_url", u_open_url), U("image_info", h_image_info), U("color_info", h_color_info), U("next_event", u_next_event),
  U("present", h_present), U("launch_screen", u_launch_screen), U("text_input_focus", h_text_input_focus),
  U("text_input_blur", h_text_input_blur), U("text_input_copy", h_text_input_copy), U("webview", u_webview), U("share", u_share),
  U("bitmap", u_bitmap), U("bitmap_release", u_bitmap_release), U("car_open", u_car_open), U("car_image", u_car_image),
  U("car_color", u_car_color), U("car_data", u_car_data), U("symbol_glyph", u_symbol_glyph), U("image_why", u_image_why), U("font", u_font),
  U("frame_formats", h_frame_formats), U("present_binary", u_present_binary), U("launch_url", u_launch_url),
  { NULL, NULL }
};

double swiftui_time_origin(void) { return t0; }

void swiftui_host_reset(void) {
  pthread_mutex_lock(&q_lock); while (q_head) { ev *e = q_head; q_head = e->next; free(e->text); free(e); } q_tail = NULL; q_closed = 0; pthread_mutex_unlock(&q_lock);
  pthread_mutex_lock(&kv_lock); while (g_kv) { kv *d = g_kv; g_kv = d->next; free(d->k); free(d->v); free(d); } pthread_mutex_unlock(&kv_lock);
  pthread_mutex_lock(&car_lock);
  if (main_car) car_free(main_car);
  main_car = NULL; main_car_state = 0; free(sent_ids); sent_ids = NULL; nsent = 0;
  while (cars) { carent *e = cars; cars = e->next; car_free(e->c); free(e->path); free(e); }
  pthread_mutex_unlock(&car_lock);
  free(pending_text); pending_text = NULL; pending_len = 0; uikit_loop = 0; t0 = 0; deadline = -1; last_frame = -1e9; nframes = 0;
}

#define S(n, f) { n, (void *)f }
const host_sym swiftui_table[] = {
  S("_swiftui_host_measure_text", h_measure_text), S("_swiftui_host_font_metrics", h_font_metrics), S("_swiftui_host_image_info", h_image_info),
  S("_swiftui_host_color_info", h_color_info), S("_swiftui_host_surface", h_surface), S("_swiftui_host_next_event", h_next_event),
  S("_swiftui_host_present", h_present), S("_swiftui_host_text_input_copy", h_text_input_copy), S("_swiftui_host_frame_formats", h_frame_formats),
  S("_swiftui_host_present_binary", h_present_binary), S("_swiftui_host_kv_get", h_kv_get), S("_swiftui_host_kv_set", h_kv_set),
  S("_swiftui_host_kv_remove", h_kv_remove), S("_swiftui_host_open_url", h_open_url), S("_swiftui_host_text_input_focus", h_text_input_focus),
  S("_swiftui_host_text_input_blur", h_text_input_blur), S("_swiftui_host_localized_string", h_localized_string),
  { NULL, NULL }
};
