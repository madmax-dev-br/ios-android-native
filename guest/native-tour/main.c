// Synthetic iOS command-line program: exercises the libSystem surface the native runtime implements.
// Built for arm64-apple-ios (device) on the Mac; its expected output comes from the macOS build of the same file.
#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static __thread int tls_counter = 7;
static int total;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int finished;

static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

static void *worker(void *arg) {
  int id = (int)(long)arg;
  tls_counter += id;              // each thread has its own copy, starting at 7
  int mine = tls_counter;
  long sum = 0;
  for (int i = 0; i < 100000; i++) sum += i % (id + 2);
  pthread_mutex_lock(&lock);
  total += mine;
  finished++;
  pthread_cond_signal(&cond);
  pthread_mutex_unlock(&lock);
  return (void *)sum;
}

static void bye(void) { printf("atexit handler ran\n"); }

int main(int argc, char **argv) {
  atexit(bye);
  printf("== variadics ==\n");
  printf("int %d, neg %i, unsigned %u, hex %#x, char %c, str %s\n", 42, -7, 3000000000u, 255, 'Z', "ok");
  printf("long %ld, long long %lld, size %zu, ptrdiff %td\n", 1L << 40, -(1LL << 50), (size_t)123, (ptrdiff_t)-5);
  printf("double %.3f, exp %e, g %g, long double %.2Lf\n", 3.14159, 12345.678, 0.0001, (long double)2.5);
  printf("mixed: %d %.1f %s %c %lu %.2f\n", 1, 2.5, "three", '4', 5UL, 6.25);
  char buf[64];
  int n = snprintf(buf, sizeof buf, "%05d|%-4s|%+.2f", 42, "ab", 1.5);
  printf("snprintf -> \"%s\" (%d)\n", buf, n);
  int a = 0; float f = 0; char word[16];
  int got = sscanf("17 2.25 hello", "%d %f %15s", &a, &f, word);
  printf("sscanf -> %d: %d %.2f %s\n", got, a, f, word);

  printf("== libc ==\n");
  int arr[] = { 9, 3, 7, 1, 8, 2 };
  qsort(arr, 6, sizeof arr[0], cmp);
  printf("qsort:"); for (int i = 0; i < 6; i++) printf(" %d", arr[i]); printf("\n");
  printf("ctype: isalpha('q')=%d isdigit('5')=%d isspace('x')=%d toupper('m')=%c\n",
         !!isalpha('q'), !!isdigit('5'), !!isspace('x'), toupper('m'));
  printf("math: sqrt(2)=%.6f sin(1)=%.6f pow(2,10)=%.0f\n", sqrt(2.0), sin(1.0), pow(2, 10));
  printf("strtod(\"6.02e23\")=%g strtol(\"ff\",16)=%ld\n", strtod("6.02e23", NULL), strtol("ff", NULL, 16));
  char *heap = strdup("heap copy");
  printf("strdup: %s (%zu)\n", heap, strlen(heap));
  free(heap);

  printf("== files ==\n");
  const char *path = "/tmp/native-tour.txt";
  FILE *fp = fopen(path, "w");
  if (!fp) { printf("fopen failed\n"); return 1; }
  fprintf(fp, "line %d\nline %d\n", 1, 2);
  fclose(fp);
  struct stat st;
  printf("stat: %d, size %lld, regular %d\n", stat(path, &st), (long long)st.st_size, S_ISREG(st.st_mode));
  fp = fopen(path, "r");
  char line[32]; int lines = 0;
  while (fgets(line, sizeof line, fp)) lines++;
  fclose(fp);
  printf("read back %d lines\n", lines);
  int fd = open("/tmp/native-tour.bin", O_CREAT | O_TRUNC | O_WRONLY, 0644);
  printf("open(O_CREAT) ok: %d, wrote %zd\n", fd >= 0, write(fd, "abc", 3));
  close(fd);
  unlink(path);
  unlink("/tmp/native-tour.bin");

  printf("== threads ==\n");
  pthread_t t[4];
  for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, (void *)i);
  pthread_mutex_lock(&lock);
  while (finished < 4) pthread_cond_wait(&cond, &lock);
  pthread_mutex_unlock(&lock);
  long sums = 0;
  for (int i = 0; i < 4; i++) { void *r; pthread_join(t[i], &r); sums += (long)r; }
  printf("4 threads done, tls total %d (expect 34), main tls still %d, sums %ld\n", total, tls_counter, sums);

  printf("== time ==\n");
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  usleep(20000);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
  printf("slept >= 20 ms: %d\n", ms >= 20);

  printf("== cpu ==\n");
  volatile double acc = 0;
  for (int i = 1; i < 20000000; i++) acc += 1.0 / i;
  printf("harmonic(2e7) = %.6f\n", acc);
  printf("argc=%d argv[0] set=%d\n", argc, argv[0] != NULL);
  exit(3);
}
