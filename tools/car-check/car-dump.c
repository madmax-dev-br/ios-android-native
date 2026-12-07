// Dumps what native/car.c answers for a catalog (every name x appearance x scale: image, pixels hash, why; colors per
// gamut; data sets), in the format of car-dump.mjs (the ios-browser-lab reader's answers), to diff the two.
//   cc -I native -I .work/lzfse/src tools/car-check/car-dump.c native/car.c .work/lzfse/src/{lzfse_decode,lzfse_decode_base,lzfse_fse,lzvn_decode_base}.c -lm
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "car.h"
static void quiet(const char *m) { (void)m; }
static unsigned long long fnv(const uint8_t *p, size_t n) { unsigned long long h = 1469598103934665603ULL; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; } return h; }
static void num(double v) { printf(" %.9f", v + 0.0); }
int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb"); if (!f) return 2;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc((size_t)n); if (fread(b, 1, (size_t)n, f) != (size_t)n) return 2; fclose(f);
  car_set_report(quiet);
  char err[600]; car *c = car_open(b, (size_t)n, err, sizeof err);
  if (!c) { printf("OPEN-ERROR %s\n", err); return 0; }
  for (int i = 0; i < car_name_count(c); i++) {
    const char *nm = car_name_at(c, i); size_t nl = strlen(nm);
    for (int dark = 0; dark < 2; dark++) for (int s = 1; s <= 3; s++) {
      double o[10];
      printf("I %s %d %d:", nm, dark, s);
      if (car_image(c, nm, nl, s, dark, o)) {
        for (int k = 0; k < 10; k++) num(o[k]);
        int w, h; const uint8_t *px = car_bitmap(c, (int)o[0], &w, &h, err, sizeof err);
        if (px) printf(" | %dx%d %016llx", w, h, fnv(px, (size_t)w * h * 4)); else { size_t el; if (car_encoded(c, (int)o[0], &el)) printf(" | encoded %zu", el); else printf(" | ERR"); }
      } else printf(" none");
      char why[800]; size_t wl = car_why(c, nm, nl, s, dark, why, sizeof why - 1); why[wl < sizeof why - 1 ? wl : sizeof why - 1] = 0;
      printf("\nW %s %d %d: ", nm, dark, s); if (wl) fwrite(why, 1, wl < sizeof why - 1 ? wl : sizeof why - 1, stdout); else printf("-"); printf("\n");
    }
    for (int dark = 0; dark < 2; dark++) for (int g = 0; g < 2; g++) {
      double o[4]; int k = car_color(c, nm, nl, dark, g, o);
      printf("C %s %d %d:", nm, dark, g);
      if (!k) printf(" none"); for (int j = 0; j < k; j++) num(o[j]);
      printf("\n");
    }
    const uint8_t *d; const char *uti; long dl = car_data(c, nm, nl, &d, &uti);
    if (dl >= 0) printf("D %s: %ld %016llx %s\n", nm, dl, fnv(d, (size_t)dl), uti); else printf("D %s: none\n", nm);
  }
  car_free(c);
  return 0;
}
