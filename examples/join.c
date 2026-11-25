#include "stc.h"

#include <stdio.h>

/* joined
 */

struct join_example {
  struct stc_coroutine *coroutine;
  int joined;
};

static void *step_once(void *argument) {
  (void)argument;
  stc_yield();
  return NULL;
}

static void *wait_for_step(void *argument) {
  struct join_example *example = argument;
  stc_join(example->coroutine);
  printf("joined\n");
  example->joined = 1;
  return NULL;
}

int main(void) {
  struct join_example example = {NULL, 0};
  if (stc_initialize() != 0) {
    return 1;
  }
  example.coroutine = stc_submit(step_once, NULL);
  if (example.coroutine == NULL || stc_submit(wait_for_step, &example) == NULL) {
    return 1;
  }
  stc_run();
  return example.joined == 1 ? 0 : 1;
}
