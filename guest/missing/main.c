// Synthetic: imports two libSystem functions the runtime does not implement. The one never called must not matter
// (binding is lazy); the one called must stop the run by name.
#include <ifaddrs.h>
#include <stdio.h>
#include <unistd.h>
int main(int argc, char **argv) {
  printf("before the missing call\n");
  if (argc > 99) { struct ifaddrs *ifa; getifaddrs(&ifa); }   // never runs
  int r = acct(NULL);   // process accounting: not part of this runtime
  printf("unreachable: %d\n", r);
  return 0;
}
