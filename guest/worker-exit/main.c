// Synthetic: exit() called on a dispatch worker while main's thread sits in dispatch_main. The process ends with that
// status, the output written so far is kept, and main's thread never prints again.
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main(void) {
  printf("start\n"); fflush(stdout);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ usleep(20000); printf("worker exits 7\n"); fflush(stdout); exit(7); });
  dispatch_async(dispatch_get_main_queue(), ^{ printf("main queue ran\n"); fflush(stdout); });
  dispatch_main();
}
