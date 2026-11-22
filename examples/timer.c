#include "stc.h"

#include <stdio.h>

/* tick
 * tick
 */

enum {
  nanoseconds_per_millisecond = 1000000,
  pause_milliseconds          = 20,
  tick_count                  = 2,
};

struct beats {
  struct stc_timer *timer;
  int heard;
};

static void tick(void *argument) {
  struct beats *beats = argument;
  printf("tick\n");
  beats->heard++;
  if (beats->heard == tick_count) {
    stc_untimer(beats->timer);
  }
}

int main() {
  struct beats beats = {nullptr, 0};
  if (stc_initialize() != 0) {
    return 1;
  }
  beats.timer =
      stc_every(pause_milliseconds * 1ULL * nanoseconds_per_millisecond, tick, nullptr, &beats);
  if (beats.timer == nullptr) {
    return 1;
  }
  stc_run();
  return beats.heard == tick_count ? 0 : 1;
}
