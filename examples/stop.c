#include "stc.h"

#include <stdio.h>

/* canceled
 */

enum {
  nanoseconds_per_millisecond = 1000000,
  pause_milliseconds          = 20,
};

static void wait_for_stop(void *argument) {
  int *canceled = argument;
  if (stc_sleep(pause_milliseconds * 1ULL * nanoseconds_per_millisecond) != 0) {
    printf("canceled\n");
    *canceled = 1;
  }
}

static void request_stop(void *argument) {
  (void)argument;
  stc_stop();
}

int main() {
  int canceled = 0;
  if (stc_initialize() != 0) {
    return 1;
  }
  if (stc_submit(wait_for_stop, &canceled) == nullptr ||
      stc_submit(request_stop, nullptr) == nullptr) {
    return 1;
  }
  stc_run();
  return canceled == 1 ? 0 : 1;
}
