#include "stc.h"

#include <errno.h>
#ifdef __linux__
#include <asm-generic/errno.h>
#endif
#include <stdio.h>

/* timeout
 */

enum {
  nanoseconds_per_millisecond = 1000000,
  pause_milliseconds          = 20,
};

struct pull_example {
  struct stc_queue *queue;
  int timed_out;
};

static void *pull_briefly(void *argument) {
  struct pull_example *example = argument;
  void *value = NULL;
  if (stc_pull_for(example->queue, &value,
                   pause_milliseconds * 1ULL * nanoseconds_per_millisecond) != 0 &&
      errno == ETIMEDOUT) {
    printf("timeout\n");
    example->timed_out = 1;
  }
  return NULL;
}

int main(void) {
  struct pull_example example = {NULL, 0};
  if (stc_initialize() != 0) {
    return 1;
  }
  example.queue = stc_queue();
  if (example.queue == NULL || stc_submit(pull_briefly, &example) == NULL) {
    return 1;
  }
  stc_run();
  stc_discard(example.queue);
  return example.timed_out == 1 ? 0 : 1;
}
