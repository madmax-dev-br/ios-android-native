// Objective-C from several threads at once: per-thread runtime state (TSD), the runtime's locks, method caches that
// grow (and free their old storage) while other threads send messages through them, and classes made at run time.
// Prints only totals, so the output is the same on every run and on macOS.
#import <objc/NSObject.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define THREADS 8
#define ROUNDS 20000
#define SELS 300

@interface Counter : NSObject { @public long _n; }
- (void)bump;
@end
@implementation Counter
- (void)bump { _n++; }
@end

static long imp_value(id self, SEL _cmd) { (void)self; return (long)strlen(sel_getName(_cmd)); }
static SEL sels[SELS];
static long totals[THREADS];

static void *worker(void *arg) {
  long t = (long)arg, sum = 0;
  Counter *c = [[Counter alloc] init];
  for (int i = 0; i < ROUNDS; i++) {
    [c bump];
    NSObject *o = [[NSObject alloc] init];   // alloc/release traffic through the runtime's side tables
    [o retain]; [o release]; [o release];
    // every thread walks the selectors in its own order, so caches grow (and are replaced) under concurrent readers
    SEL s = sels[(i * 7 + t * 31) % SELS];
    sum += ((long (*)(id, SEL))objc_msgSend)(c, s);
  }
  totals[t] = sum + c->_n;
  [c release];
  return NULL;
}

int main(void) {
  for (int i = 0; i < SELS; i++) {
    char name[32]; snprintf(name, sizeof name, "valueNumber%d", i);
    sels[i] = sel_registerName(name);
    class_addMethod([Counter class], sels[i], (IMP)imp_value, "l@:");
  }
  Class dyn = objc_allocateClassPair([Counter class], "DynamicCounter", 0);
  objc_registerClassPair(dyn);
  pthread_t th[THREADS];
  for (long t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, worker, (void *)t);
  for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
  long all = 0;
  for (int t = 0; t < THREADS; t++) { printf("thread %d: %ld\n", t, totals[t]); all += totals[t]; }
  printf("total %ld\n", all);
  Counter *d = [[dyn alloc] init];
  printf("runtime class %s, superclass %s, responds %d\n", class_getName(object_getClass(d)),
         class_getName(class_getSuperclass(object_getClass(d))), (int)[d respondsToSelector:sels[SELS - 1]]);
  [d release];
  return 0;
}
