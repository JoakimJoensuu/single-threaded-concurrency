#include "stc.h"

#include <stdio.h>

/* pulled
 */

struct handoff {
  struct stc_queue *queue;
  int pulled;
};

static void send_word(void *argument) {
  struct handoff *handoff = argument;
  stc_push(handoff->queue, "pulled");
}

static void receive_word(void *argument) {
  struct handoff *handoff = argument;
  void *value = nullptr;
  if (stc_pull(handoff->queue, &value) == 0) {
    printf("%s\n", (const char *)value);
    handoff->pulled = 1;
  }
}

int main() {
  struct handoff handoff = {nullptr, 0};
  if (stc_initialize() != 0) {
    return 1;
  }
  handoff.queue = stc_queue();
  if (handoff.queue == nullptr || stc_submit(receive_word, &handoff) == nullptr ||
      stc_submit(send_word, &handoff) == nullptr) {
    return 1;
  }
  stc_run();
  stc_discard(handoff.queue);
  return handoff.pulled == 1 ? 0 : 1;
}
