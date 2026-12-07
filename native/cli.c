// Command-line runner for development over adb:  iosrun <mach-o | Name.app> [args...]
//   a .app directory is the app's bundle: its executable (Name.app/Name) runs, the whole bundle is placed in the app's container
//   IOSRUN_ROOT     sandbox directory the guest's absolute paths are rooted in
//   IOSRUN_SYSROOT  directory holding the open runtime's dylibs at their install paths (usr/lib/libobjc.A.dylib, ...)
//   IOSRUN_VERBOSE  1: report every library the loader could not find
#include "runtime.h"
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int session_run(const uint8_t *bytes, size_t len, const char *name, const char *sandbox_root, const char *sysroot, int argc, char **argv);

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <arm64 iOS Mach-O> [args...]\n", argv[0]); return 2; }
#ifdef M_BIONIC_SET_HEAP_TAGGING_LEVEL
  mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, 0);   // host pointers the guest may see stay untagged (as the app's manifest asks)
#endif
  char exe[1024]; const char *path = argv[1]; size_t pl = strlen(path);
  while (pl > 1 && path[pl - 1] == '/') pl--;
  if (pl > 4 && !strncmp(path + pl - 4, ".app", 4)) {   // Name.app/Name (CFBundleExecutable is the bundle's name for every app built here)
    char nm[256]; const char *s = path + pl; while (s > path && s[-1] != '/') s--;
    snprintf(nm, sizeof nm, "%.*s", (int)(path + pl - 4 - s), s);
    snprintf(exe, sizeof exe, "%.*s/%s", (int)pl, path, nm);
    static char bdir[1024]; snprintf(bdir, sizeof bdir, "%.*s", (int)pl, path); g_bundle_src = bdir;
    path = exe;
  }
  FILE *f = fopen(path, "rb"); if (!f) { perror(path); return 2; }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc(n); if (fread(b, 1, n, f) != (size_t)n) { perror("read"); return 2; } fclose(f);
  console_echo_stdout = 1;
  g_verbose = getenv("IOSRUN_VERBOSE") ? atoi(getenv("IOSRUN_VERBOSE")) : 0;
  int rc = session_run(b, n, path, getenv("IOSRUN_ROOT"), getenv("IOSRUN_SYSROOT"), argc - 1, argv + 1);
  return rc < 0 ? 1 : rc;
}
