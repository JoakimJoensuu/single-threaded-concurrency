#include "stc.h"

#include <stdio.h>

enum { step_count = 3 };

static void print_steps(void *argument) {
  const char *name = argument;
  for (int step = 0; step < step_count; step++) {
    printf("%s %d\n", name, step);
    stc_yield();
  }
}

int main() {
  if (stc_init() != 0) {
    return 1;
  }
  if (stc_spawn(print_steps, "one") == nullptr) {
    return 1;
  }
  if (stc_spawn(print_steps, "two") == nullptr) {
    return 1;
  }
  stc_run();
  return 0;
}
