// setjmp / longjmp: the return values, callee-saved integer and floating-point registers across the jump, a jump out
// of nested calls, _setjmp (mask untouched) and setjmp / sigsetjmp (mask restored), and a jump between threads' own
// buffers. The output is the same on macOS and on the device.
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>

static jmp_buf jb;
static sigjmp_buf sjb;

static __attribute__((noinline)) void deep(int n, int v) { if (n == 0) longjmp(jb, v); deep(n - 1, v); }

static int blocked(int sig) { sigset_t s; sigprocmask(SIG_BLOCK, NULL, &s); return sigismember(&s, sig); }

static int hops_of[3], last_of[3];
static void *worker(void *arg) {
  jmp_buf mine; volatile int hops = 0;
  int r = setjmp(mine);
  if (r < 5) { hops++; longjmp(mine, r + 1); }
  hops_of[(long)arg] = hops; last_of[(long)arg] = r;
  return NULL;
}

int main(void) {
  volatile int count = 0; volatile double acc = 1.5;
  int r = setjmp(jb);
  printf("setjmp returned %d\n", r);
  if (r == 0) { count++; acc *= 2; deep(10, 7); }
  if (r == 7) { count++; acc *= 2; longjmp(jb, 0); }
  printf("count %d, acc %.2f (longjmp(.., 0) gives 1: %s)\n", count, acc, r == 1 ? "yes" : "no");

  register long keep = 0x1234567;   // a callee-saved value live across the jump
  register double kd = 3.25;
  if (setjmp(jb) == 0) deep(3, 2);
  printf("callee-saved kept: %lx %.2f\n", keep, kd);

  sigset_t one; sigemptyset(&one); sigaddset(&one, SIGUSR1);
  if (_setjmp(jb) == 0) { sigprocmask(SIG_BLOCK, &one, NULL); _longjmp(jb, 1); }
  printf("after _longjmp, SIGUSR1 blocked: %d\n", blocked(SIGUSR1));
  sigprocmask(SIG_UNBLOCK, &one, NULL);

  if (setjmp(jb) == 0) { sigprocmask(SIG_BLOCK, &one, NULL); longjmp(jb, 1); }
  printf("after longjmp, SIGUSR1 blocked: %d\n", blocked(SIGUSR1));

  if (sigsetjmp(sjb, 1) == 0) { sigprocmask(SIG_BLOCK, &one, NULL); siglongjmp(sjb, 1); }
  printf("after siglongjmp (mask saved), SIGUSR1 blocked: %d\n", blocked(SIGUSR1));
  if (sigsetjmp(sjb, 0) == 0) { sigprocmask(SIG_BLOCK, &one, NULL); siglongjmp(sjb, 1); }
  printf("after siglongjmp (mask not saved), SIGUSR1 blocked: %d\n", blocked(SIGUSR1));

  pthread_t t[3];
  for (long i = 0; i < 3; i++) pthread_create(&t[i], NULL, worker, (void *)i);
  for (int i = 0; i < 3; i++) { pthread_join(t[i], NULL); printf("thread %d: %d hops, last value %d\n", i, hops_of[i], last_of[i]); }
  return 0;
}
