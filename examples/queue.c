#include "stc.h"

#include <stdio.h>

/* pulled
 */

struct handoff {
  struct stc_queue *queue;
  int pulled;
};

static void *send_word(void *argument) {
  struct handoff *handoff = argument;
  stc_push(handoff->queue, "pulled");
  return NULL;
}

static void *receive_word(void *argument) {
  struct handoff *handoff = argument;
  void *value = NULL;
  if (stc_pull(handoff->queue, &value) == 0) {
    printf("%s\n", (const char *)value);
    handoff->pulled = 1;
  }
  return NULL;
}

int main(void) {
  struct handoff handoff = {NULL, 0};
  if (stc_initialize() != 0) {
    return 1;
  }
  handoff.queue = stc_queue();
  if (handoff.queue == NULL || stc_submit(receive_word, &handoff) == NULL ||
      stc_submit(send_word, &handoff) == NULL) {
    return 1;
  }
  stc_run();
  stc_discard(handoff.queue);
  return handoff.pulled == 1 ? 0 : 1;
}
