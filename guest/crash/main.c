// Synthetic: dereferences a null pointer after some output. The runtime must report the fault and survive.
#include <stdio.h>
int main(void) {
  printf("about to fault\n");
  volatile int *p = (int *)0;
  return *p;
}
