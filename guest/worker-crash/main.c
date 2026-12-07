// Synthetic: a NULL dereference on a dispatch worker while main's thread waits on a semaphore. The whole process
// stops with that fault (on macOS: SIGSEGV, status 139); main's thread never prints again.
#include <dispatch/dispatch.h>
#include <stdio.h>
int main(void) {
  printf("start\n"); fflush(stdout);
  dispatch_semaphore_t s = dispatch_semaphore_create(0);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ volatile int *p = 0; *p = 1; dispatch_semaphore_signal(s); });
  dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
  printf("unreachable\n");
  return 0;
}
