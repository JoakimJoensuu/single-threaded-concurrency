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

static void *complete(void *argument) {
  (void)argument;
  if (stc_defer(print_defer, (void *)"first") != 0) {
    return NULL;
  }
  if (stc_defer(print_defer, (void *)"second") != 0) {
    return NULL;
  }
  printf("return\n");
  return NULL;
}

static void *leave(void *argument) {
  (void)argument;
  if (stc_defer(print_defer, (void *)"exit") != 0) {
    return NULL;
  }
  printf("before exit\n");
  stc_finish();
}

static void *park(void *argument) {
  (void)argument;
  if (stc_defer(print_defer, (void *)"killed") != 0) {
    return NULL;
  }
  printf("parked\n");
  stc_yield();
  printf("resumed\n");
  return NULL;
}

static void *kill_parked(void *argument) {
  stc_kill(argument);
  printf("killer\n");
  return NULL;
}

int main(void) {
  if (stc_initialize() != 0) {
    return 1;
  }
  if (stc_submit(complete, NULL) == NULL) {
    return 1;
  }
  if (stc_submit(leave, NULL) == NULL) {
    return 1;
  }
  struct stc_coroutine *parked = stc_submit(park, NULL);
  if (parked == NULL) {
    return 1;
  }
  if (stc_submit(kill_parked, parked) == NULL) {
    return 1;
  }
  stc_run();
  return 0;
}
