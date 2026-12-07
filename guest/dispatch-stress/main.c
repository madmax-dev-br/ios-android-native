// Synthetic: libdispatch semantics under load. Every line printed is deterministic; the macOS run is the oracle.
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

static long counter;
static void bump(void *p) { (void)p; counter++; }   // only ever on a serial queue: no data race if ordering holds

int main(void) {
  // 1. serial queue: 20000 async items from 8 producers run one at a time, and FIFO per producer
  dispatch_queue_t serial = dispatch_queue_create("t.serial", NULL);
  dispatch_queue_t gq = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
  static int last[8]; __block int order_bad = 0;
  dispatch_group_t g = dispatch_group_create();
  for (int p = 0; p < 8; p++) dispatch_group_async(g, gq, ^{
    for (int i = 1; i <= 2500; i++) dispatch_async(serial, ^{ if (last[p] != i - 1) order_bad++; last[p] = i; counter++; });
  });
  dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
  dispatch_sync(serial, ^{});
  printf("serial: count=%ld fifo=%s\n", counter, order_bad ? "broken" : "ok");

  // 2. concurrent queue with barriers: readers never see a barrier in progress
  dispatch_queue_t conc = dispatch_queue_create("t.conc", DISPATCH_QUEUE_CONCURRENT);
  __block atomic_int readers = 0; __block atomic_int overlap = 0; __block int value = 0;
  for (int round = 0; round < 200; round++) {
    for (int r = 0; r < 10; r++) dispatch_async(conc, ^{ atomic_fetch_add(&readers, 1); volatile int v = value; (void)v; atomic_fetch_sub(&readers, 1); });
    dispatch_barrier_async(conc, ^{ if (atomic_load(&readers)) atomic_fetch_add(&overlap, 1); value++; });
  }
  dispatch_barrier_sync(conc, ^{});
  printf("barrier: value=%d overlap=%d\n", value, atomic_load(&overlap));

  // 3. dispatch_apply on a global queue, and a group with 1000 concurrent items
  __block atomic_long sum = 0;
  dispatch_apply(1000, gq, ^(size_t i) { atomic_fetch_add(&sum, (long)i); });
  dispatch_group_t g2 = dispatch_group_create();
  for (int i = 1; i <= 1000; i++) dispatch_group_async(g2, gq, ^{ atomic_fetch_add(&sum, i); });
  long w = dispatch_group_wait(g2, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
  printf("apply+group: sum=%ld wait=%ld\n", atomic_load(&sum), w);

  // 4. semaphores: a timeout, then a producer/consumer handoff
  dispatch_semaphore_t s = dispatch_semaphore_create(0);
  long t = dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC));
  __block int got = 0;
  for (int i = 0; i < 500; i++) dispatch_async(gq, ^{ dispatch_semaphore_signal(s); });
  for (int i = 0; i < 500; i++) got += dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER) == 0;
  printf("semaphore: timeout=%s handoffs=%d\n", t ? "yes" : "no", got);

  // 5. dispatch_sync onto a serial queue from many threads; dispatch_sync_f; queue labels and context
  __block long synced = 0;
  dispatch_apply(64, gq, ^(size_t i) { (void)i; dispatch_sync(serial, ^{ synced++; }); });
  dispatch_sync_f(serial, NULL, bump);
  dispatch_set_context(serial, (void *)0x1234);
  printf("sync: %ld label=%s ctx=%p\n", synced, dispatch_queue_get_label(serial), dispatch_get_context(serial));

  // 6. group notify, dispatch_after in order, a repeating timer source, then the main queue and exit from it
  dispatch_group_t g3 = dispatch_group_create();
  dispatch_group_enter(g3);
  dispatch_group_notify(g3, dispatch_get_main_queue(), ^{ printf("notify on main: %s\n", pthread_main_np() ? "yes" : "no"); });
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), serial, ^{ printf("after 150ms\n"); });   // wide gaps: the order must not hang on scheduling delay
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC), serial, ^{ printf("after 10ms\n"); dispatch_group_leave(g3); });
  __block int ticks = 0;
  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, serial);
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), 10 * NSEC_PER_MSEC, 0);
  dispatch_source_set_event_handler(timer, ^{
    if (++ticks == 5) dispatch_source_cancel(timer);
  });
  dispatch_source_set_cancel_handler(timer, ^{
    printf("timer cancelled\n");
    dispatch_async(dispatch_get_main_queue(), ^{ printf("timer: %d ticks, main=%s\nend\n", ticks, pthread_main_np() ? "yes" : "no"); fflush(stdout); exit(0); });
  });
  dispatch_resume(timer);
  dispatch_main();
}
