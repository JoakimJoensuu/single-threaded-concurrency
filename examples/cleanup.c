#include "stc.h"

#include <stdio.h>

/* return
 * defer second
 * defer first
 * before exit
 * defer exit
 * parked
 * defer killed
 * killer
 */

static void print_defer(void *argument) {
  const char *name = argument;
  printf("defer %s\n", name);
}

static void complete(void *argument) {
  (void)argument;
  if (stc_defer(print_defer, (void *)"first") != 0) {
    return;
  }
  if (stc_defer(print_defer, (void *)"second") != 0) {
    return;
  }
  printf("return\n");
}

static void leave(void *argument) {
  (void)argument;
  if (stc_defer(print_defer, (void *)"exit") != 0) {
    return;
  }
  printf("before exit\n");
  stc_finish();
}

static void park(void *argument) {
  (void)argument;
  if (stc_defer(print_defer, (void *)"killed") != 0) {
    return;
  }
  printf("parked\n");
  stc_yield();
  printf("resumed\n");
}

static void kill_parked(void *argument) {
  stc_kill(argument);
  printf("killer\n");
}

int main() {
  if (stc_initialize() != 0) {
    return 1;
  }
  if (stc_submit(complete, nullptr) == nullptr) {
    return 1;
  }
  if (stc_submit(leave, nullptr) == nullptr) {
    return 1;
  }
  struct stc_coroutine *parked = stc_submit(park, nullptr);
  if (parked == nullptr) {
    return 1;
  }
  if (stc_submit(kill_parked, parked) == nullptr) {
    return 1;
  }
  stc_run();
  return 0;
}
