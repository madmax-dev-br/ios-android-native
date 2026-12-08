// The embedder of the open SwiftUI's host (swiftui_host.c): the APK's (jni.c) or, with none set, the CLI's.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
  double (*measure_text)(const char *spec, size_t spec_len, const char *text, size_t text_len);   // width in points
  void (*font_metrics)(const char *spec, size_t spec_len, double out[4]);   // ascent, descent, leading, cap height (points)
  void (*surface)(double out[8]);   // width, height, scale, scheme (0 light, 1 dark), safe area top, leading, bottom, trailing
  int (*present)(const char *json, size_t len, double time_ms);   // one frame's op stream; nonzero stops the app
  int (*open_url)(const char *url, size_t len);
  void (*text_focus)(int id, double x, double y, double w, double h, int flags, const char *text, size_t len);
  void (*text_blur)(int id);
  // UIKit's pixels for the painter's `bitmap` op (premultiplied BGRA rows), and their release; NULL: reported, not drawn
  void (*bitmap)(const char *id, size_t id_len, int width, int height, int bytes_per_row, const uint8_t *data);
  void (*bitmap_release)(const char *id, size_t id_len);
} swiftui_embedder;

void swiftui_set_embedder(const swiftui_embedder *e);
// events, as swiftui_host_next_event answers them: 0 frame (time ms), 1 pointer (phase 0 down / 1 move / 2 up / 3 cancel,
// x, y, time ms), 2 wheel, 3 environment (dark, scale, dynamic type index or -1), 4 safe area, 5 text input (+ text),
// 7 open URL (+ text), 8 scene phase, 13 screen resized (width, height, scale, safe area top, leading, bottom, trailing,
// interface orientation or 0: SwiftUI reads the first seven, UIKit all eight), -1 quit
void swiftui_post_event(int kind, const double *v, int nv, const char *text, size_t len);
void swiftui_close(void);   // the next event the guest asks for is quit
void swiftui_host_reset(void);
double swiftui_time_origin(void);   // CLOCK_MONOTONIC ms at the guest's first swiftui_host_surface (0 before it)
