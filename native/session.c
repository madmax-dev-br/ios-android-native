// One run of a guest executable: load it and the libraries it links, report what the binary needs, run main, report
// how it ended. Shared by the command-line runner (adb) and the JNI bridge (the app).
#define _GNU_SOURCE
#include "runtime.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

int g_verbose;

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int session_run(const uint8_t *bytes, size_t len, const char *name, const char *sandbox_root, const char *sysroot, int argc, char **argv) {
  char err[512];
  snprintf(g_sysroot, sizeof g_sysroot, "%s", sysroot ? sysroot : "");
  libsystem_init(sandbox_root, NULL);
  // the app's name: the file's, without directories and extension; the executable gets its place in the app's container
  char app[128]; const char *bn = strrchr(name, '/'); snprintf(app, sizeof app, "%s", bn ? bn + 1 : name);
  char *dot = strrchr(app, '.'); if (dot && dot != app) *dot = 0;
  extern const char *guest_container_prepare(const char *app, const uint8_t *exe, size_t len);
  const char *vp = guest_container_prepare(app, bytes, len);
  char *args[64]; int na = 0; args[na++] = (char *)vp;
  for (int i = 1; i < argc && na < 63; i++) args[na++] = argv[i];
  args[na] = NULL; argc = na; argv = args;
  macho_reset();
  console_printf("[runtime] loading %s (%zu bytes) natively on this arm64 CPU\n", name, len);
  double t0 = now_ms();
  if (macho_load_main(bytes, len, argv && argv[0] ? argv[0] : name, err, sizeof err)) { console_printf("[runtime] refused: %s\n", err); return -1; }
  macho_image *m = g_main_image;
  console_printf("[runtime] %d images mapped in %.1f ms; main at %p, %s, minos 0x%x, sdk 0x%x\n", g_nimgs, now_ms() - t0,
                 m->header, m->platform[0] ? m->platform : "?", m->minos, m->sdk);
  for (int i = 0; i < g_nimgs; i++) {
    macho_image *im = g_imgs[i];
    console_printf("[runtime]   %-28s %p %6zu KiB%s%s", im->short_name, im->header, im->size / 1024, im->has_objc ? " objc" : "",
                   im->is_libsystem_member ? " (libSystem member)" : "");
    if (im->tsd_sites > 0) console_printf(", %d TSD reads routed to the runtime", im->tsd_sites);
    if (im->tsd_sites < 0) console_printf(", %d TSD reads in app code (left as is: they read 0 on Linux)", -im->tsd_sites);
    console_printf("\n");
    for (int d = 0; d < im->ndeps; d++)
      if (im->deps[d].missing && !im->deps[d].weak) {
        if (im->deps[d].alias[0]) console_printf("[runtime]     links %s: answered by %s%s%s (an overlay stub; what they lack fails by name if used)\n", im->deps[d].name,
                                                 im->deps[d].alias[0]->short_name, im->deps[d].alias[1] ? " and " : "", im->deps[d].alias[1] ? im->deps[d].alias[1]->short_name : "");
        else console_printf("[runtime]     links %s: not in this runtime (its symbols fail by name if used)\n", im->deps[d].name);
      }
  }
  int nm = macho_unresolved_count();
  if (nm) {
    console_printf("[runtime] unresolved (fail by name only if used):");
    int show = g_verbose > 1 ? nm : 40;   // IOSRUN_VERBOSE=2: all of them
    for (int i = 0; i < nm && i < show; i++) console_printf(" %s", macho_unresolved_name(i));
    console_printf(nm > show ? " ... (%d)\n" : "\n", nm);
  }
  console_printf("[runtime] ---- app output ----\n");
  guest_run run; memset(&run, 0, sizeof run);
  t0 = now_ms();
  macho_run_main(argc, argv, &run);
  double dt = now_ms() - t0;
  if (g_verbose) {
    extern int platform_sync_stats(int *moved); int moved, calls = platform_sync_stats(&moved);
    console_printf("[runtime] restartable ranges: %d synchronize calls, %d threads moved to a recovery address\n", calls, moved);
  }
  if (run.exited == 1) console_printf("[runtime] ---- exited with code %d after %.1f ms ----\n", run.exit_code, dt);
  else console_printf("[runtime] ---- stopped after %.1f ms: %s ----\n", dt, run.reason);
  return run.exited == 1 ? run.exit_code : -2;
}
