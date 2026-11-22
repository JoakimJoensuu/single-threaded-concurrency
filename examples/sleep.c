#include "stc.h"

#include <stdio.h>

/* first
 * second
 * woke
 */

enum {
  nanoseconds_per_millisecond = 1000000,
  pause_milliseconds          = 50,
};

static void sleeper(void *argument) {
  (void)argument;
  printf("first\n");
  if (stc_sleep(pause_milliseconds * 1ULL * nanoseconds_per_millisecond) != 0) {
    return;
  }
  printf("woke\n");
}

static void print_second(void *argument) {
  (void)argument;
  printf("second\n");
}

int main() {
  if (stc_initialize() != 0) {
    return 1;
  }
  if (stc_submit(sleeper, nullptr) == nullptr) {
    return 1;
  }
  if (stc_submit(print_second, nullptr) == nullptr) {
    return 1;
  }
  stc_run();
  return 0;
}
