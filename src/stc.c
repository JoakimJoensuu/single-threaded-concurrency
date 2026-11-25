#include "stc.h"

#include "platform.h"

#include <errno.h>
#include <limits.h>

#ifndef ECANCELED
#define ECANCELED 125
#endif
#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef EPIPE
#define EPIPE 32
#endif
#ifndef ENOMEM
#define ENOMEM 12
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/common_interface_defs.h>
#endif

struct deferral {
  void (*function)(void *);
  void *argument;
  struct deferral *next;
};

enum ready_kind {
  ready_coroutine,
  ready_watcher,
};

struct ready {
  struct ready *next;
  enum ready_kind kind;
};

struct io_park;

struct io_slot {
  struct io_park *park;
  struct stc_watcher *watcher;
  unsigned occurred;
};

struct io_park {
  struct stc_coroutine *coroutine;
  struct io_slot *slots;
  size_t count;
  bool resumed;
};

struct stc_coroutine {
  struct ready ready;
  void *(*function)(void *);
  void *argument;
  struct switch_context context;
  void *mapping;
  size_t mapping_size;
  void *stack;
  size_t stack_size;
  struct deferral *deferrals;
  void *fake_stack;
  struct io_park *park;
  struct io_park record;
  struct io_slot fixed;
  struct stc_coroutine *park_next;
  struct stc_coroutine *join_head;
  struct stc_coroutine *join_next;
  struct stc_coroutine *joining;
  struct stc_queue *queue_wait;
  struct stc_coroutine *queue_next;
  struct stc_coroutine *condemned_next;
  void *queue_value;
  void *result;
  bool pushing;
  bool accepted;
  uint64_t deadline;
  uint32_t sleep_index;
  bool entered;
  bool finished;
  bool parked;
  bool canceled;
  bool listed;
  bool timed_out;
  bool condemned;
};

struct stc_watcher {
  struct ready ready;
  struct wait_source source;
  struct stc_watcher *registered;
  struct stc_watcher *edge_next;
  void (*function)(unsigned readiness, void *argument);
  void (*cleanup)(void *argument);
  void *argument;
  intptr_t descriptor;
  unsigned readiness;
  unsigned pending;
  unsigned latched;
  unsigned seen;
  bool queued;
  bool silenced;
  bool cleaning;
  bool suspended;
  bool edge_linked;
};

struct scheduler {
  struct ready *ready_head;
  struct ready *ready_tail;
  struct stc_watcher *watchers;
  struct stc_watcher *edge_watchers;
  struct stc_watcher *active_watcher;
  struct stc_watcher timer_watcher;
  struct stc_coroutine *current;
  struct stc_coroutine *departed;
  struct switch_context context;
  void *stack;
  size_t stack_size;
  void *fake_stack;
  struct stc_coroutine *resumer;
  struct stc_coroutine *park_head;
  struct stc_coroutine **sleep_heap;
  struct stc_queue *queues;
  struct stc_coroutine *condemned_head;
  struct platform_state platform;
  size_t stack_limit;
  uint32_t sleep_count;
  uint32_t sleep_capacity;
  uint32_t watcher_count;
  uint32_t join_count;
  uint32_t queue_count;
  bool running;
  bool running_defers;
  bool stopping;
  bool initialized;
};

static struct scheduler *scheduler(void) {
  static struct scheduler state;
  return &state;
}

static void enter_coroutine(void);

static void enqueue_ready(struct ready *item) {
  item->next = NULL;
  if (scheduler()->ready_tail == NULL) {
    scheduler()->ready_head = item;
    scheduler()->ready_tail = item;
    return;
  }
  scheduler()->ready_tail->next = item;
  scheduler()->ready_tail = item;
}

static void enqueue_coroutine(struct stc_coroutine *coroutine) {
  if (coroutine->condemned || coroutine->listed) {
    return;
  }
  coroutine->listed = true;
  enqueue_ready(&coroutine->ready);
}

static struct ready *dequeue_ready(void) {
  struct ready *item = scheduler()->ready_head;
  if (item == NULL) {
    return NULL;
  }
  scheduler()->ready_head = item->next;
  item->next = NULL;
  if (scheduler()->ready_head == NULL) {
    scheduler()->ready_tail = NULL;
  }
  return item;
}

static void free_deferrals(struct stc_coroutine *coroutine) {
  while (coroutine->deferrals != NULL) {
    struct deferral *deferral = coroutine->deferrals;
    coroutine->deferrals = deferral->next;
    free(deferral);
  }
}

static void destroy_coroutine(struct stc_coroutine *coroutine) {
  if (scheduler()->departed == coroutine) {
    scheduler()->departed = NULL;
  }
  if (coroutine->join_head != NULL || coroutine->joining != NULL || coroutine->queue_wait != NULL) {
    abort();
  }
  free_deferrals(coroutine);
  release_stack(coroutine->mapping, coroutine->mapping_size);
  free(coroutine);
}

static size_t align_up(size_t size, size_t page) {
  size_t remainder = size % page;
  if (remainder == 0) {
    return size;
  }
  size_t padding = page - remainder;
  if (size > SIZE_MAX - padding) {
    return 0;
  }
  return size + padding;
}

static void note_stack_switch(void **fake_stack_save, const void *bottom, size_t size) {
#ifdef __SANITIZE_ADDRESS__
  __sanitizer_start_switch_fiber(fake_stack_save, bottom, size);
#else
  (void)fake_stack_save;
  (void)bottom;
  (void)size;
#endif
}

static void resume_stack_tracking(void *fake_stack_save) {
#ifdef __SANITIZE_ADDRESS__
  __sanitizer_finish_switch_fiber(fake_stack_save, NULL, NULL);
#else
  (void)fake_stack_save;
#endif
}

static void prepare_coroutine(struct stc_coroutine *coroutine, void *stack_top,
                              void (*entry)(void)) {
  prepare_context(&coroutine->context, stack_top, entry);
}

static void swap_from_scheduler(struct stc_coroutine *target) {
  swap_context(&scheduler()->context, &target->context, target->stack, target->stack_size);
}

static void swap_to_scheduler(struct stc_coroutine *self) {
  swap_context(&self->context, &scheduler()->context, scheduler()->stack, scheduler()->stack_size);
}

static void swap_between(struct stc_coroutine *origin, struct stc_coroutine *target) {
  swap_context(&origin->context, &target->context, target->stack, target->stack_size);
}

static void switch_from_scheduler(struct stc_coroutine *target) {
  scheduler()->current = target;
  scheduler()->departed = target;
  note_stack_switch(&scheduler()->fake_stack, target->stack, target->stack_size);
  swap_from_scheduler(target);
  resume_stack_tracking(scheduler()->fake_stack);
  scheduler()->current = NULL;
}

static bool switch_directly(struct stc_coroutine *self) {
  struct ready *head = scheduler()->ready_head;
  struct stc_coroutine *target = NULL;
  if (scheduler()->condemned_head != NULL || scheduler()->sleep_count > 0 ||
      scheduler()->watcher_count > 0 || head == NULL || head->kind != ready_coroutine) {
    return false;
  }
  target = (struct stc_coroutine *)dequeue_ready();
  target->listed = false;
  if (target == self) {
    return true;
  }
  scheduler()->current = target;
  scheduler()->departed = target;
  note_stack_switch(&self->fake_stack, target->stack, target->stack_size);
  swap_between(self, target);
  resume_stack_tracking(self->fake_stack);
  return true;
}

static void yield_to_scheduler(void) {
  struct stc_coroutine *self = scheduler()->current;
  if (switch_directly(self)) {
    return;
  }
  note_stack_switch(&self->fake_stack, scheduler()->stack, scheduler()->stack_size);
  scheduler()->current = NULL;
  swap_to_scheduler(self);
  resume_stack_tracking(self->fake_stack);
}

static void clear_wait_deadline(struct stc_coroutine *coroutine);

static void unlink_joiner(struct stc_coroutine *joiner) {
  struct stc_coroutine *target = joiner->joining;
  if (target == NULL) {
    return;
  }
  struct stc_coroutine **link = &target->join_head;
  while (*link != NULL) {
    if (*link == joiner) {
      *link = joiner->join_next;
      joiner->join_next = NULL;
      joiner->joining = NULL;
      if (scheduler()->join_count == 0) {
        abort();
      }
      scheduler()->join_count--;
      return;
    }
    link = &(*link)->join_next;
  }
  abort();
}

static void wake_joiners(struct stc_coroutine *coroutine) {
  while (coroutine->join_head != NULL) {
    struct stc_coroutine *joiner = coroutine->join_head;
    coroutine->join_head = joiner->join_next;
    joiner->join_next = NULL;
    joiner->joining = NULL;
    if (scheduler()->join_count == 0) {
      abort();
    }
    scheduler()->join_count--;
    clear_wait_deadline(joiner);
    joiner->result = coroutine->result;
    if (joiner != scheduler()->current) {
      enqueue_coroutine(joiner);
    }
  }
}

static void detach_join(struct stc_coroutine *coroutine) {
  unlink_joiner(coroutine);
  wake_joiners(coroutine);
}

_Noreturn static void finish_to_scheduler(void) {
  struct stc_coroutine *self = scheduler()->current;
  self->finished = true;
  detach_join(self);
  note_stack_switch(NULL, scheduler()->stack, scheduler()->stack_size);
  scheduler()->current = NULL;
  swap_to_scheduler(self);
  abort();
}

static void run_defers(struct stc_coroutine *coroutine) {
  bool nested = scheduler()->running_defers;
  scheduler()->running_defers = true;
  while (coroutine->deferrals != NULL) {
    struct deferral *deferral = coroutine->deferrals;
    coroutine->deferrals = deferral->next;
    void (*function)(void *) = deferral->function;
    void *argument = deferral->argument;
    free(deferral);
    function(argument);
  }
  scheduler()->running_defers = nested;
}

static void discard_suspended_stack(struct stc_coroutine *coroutine) {
  resume_stack_tracking(coroutine->fake_stack);
  coroutine->fake_stack = NULL;
  note_stack_switch(NULL, coroutine->stack, coroutine->stack_size);
  resume_stack_tracking(NULL);
}

static void enter_coroutine(void) {
  resume_stack_tracking(NULL);
  struct stc_coroutine *self = scheduler()->current;
  self->entered = true;
  self->result = self->function(self->argument);
  run_defers(self);
  finish_to_scheduler();
}

_Noreturn static void enter_cleanup(void) {
  struct stc_coroutine *self = scheduler()->current;
  struct stc_coroutine *killer = scheduler()->resumer;
  discard_suspended_stack(self);
  run_defers(self);
  scheduler()->resumer = NULL;
  if (killer == NULL) {
    note_stack_switch(NULL, scheduler()->stack, scheduler()->stack_size);
    scheduler()->current = NULL;
    swap_to_scheduler(self);
    abort();
  }
  note_stack_switch(NULL, killer->stack, killer->stack_size);
  scheduler()->current = killer;
  swap_between(self, killer);
  abort();
}

static void remove_ready(struct ready *item) {
  struct ready *previous = NULL;
  struct ready *queued = scheduler()->ready_head;
  while (queued != NULL) {
    if (queued == item) {
      if (previous == NULL) {
        scheduler()->ready_head = item->next;
      } else {
        previous->next = item->next;
      }
      if (scheduler()->ready_tail == item) {
        scheduler()->ready_tail = previous;
      }
      item->next = NULL;
      return;
    }
    previous = queued;
    queued = queued->next;
  }
  abort();
}

static struct stc_watcher *watcher_from(struct wait_source *source) {
  return (struct stc_watcher *)((unsigned char *)source - offsetof(struct stc_watcher, source));
}

enum { initial_sleep_capacity = 8 };

static void move_toward_soonest(uint32_t index) {
  struct stc_coroutine **heap = scheduler()->sleep_heap;
  while (index > 1) {
    uint32_t parent = index / 2;
    if (heap[parent]->deadline <= heap[index]->deadline) {
      break;
    }
    struct stc_coroutine *swapped = heap[parent];
    heap[parent] = heap[index];
    heap[index] = swapped;
    heap[parent]->sleep_index = parent;
    heap[index]->sleep_index = index;
    index = parent;
  }
}

static void move_toward_latest(uint32_t index) {
  struct stc_coroutine **heap = scheduler()->sleep_heap;
  uint32_t count = scheduler()->sleep_count;
  for (;;) {
    uint32_t left = index * 2;
    uint32_t right = left + 1;
    uint32_t soonest = index;
    if (left <= count && heap[left]->deadline < heap[soonest]->deadline) {
      soonest = left;
    }
    if (right <= count && heap[right]->deadline < heap[soonest]->deadline) {
      soonest = right;
    }
    if (soonest == index) {
      break;
    }
    struct stc_coroutine *swapped = heap[index];
    heap[index] = heap[soonest];
    heap[soonest] = swapped;
    heap[index]->sleep_index = index;
    heap[soonest]->sleep_index = soonest;
    index = soonest;
  }
}

static int sleep_insert(struct stc_coroutine *coroutine) {
  if (scheduler()->sleep_count + 1 >= scheduler()->sleep_capacity) {
    if (scheduler()->sleep_capacity > UINT32_MAX / 2) {
      return -1;
    }
    uint32_t capacity =
        scheduler()->sleep_capacity == 0 ? initial_sleep_capacity : scheduler()->sleep_capacity * 2;
    void *memory =
        realloc((void *)scheduler()->sleep_heap, (size_t)capacity * sizeof(struct stc_coroutine *));
    if (memory == NULL) {
      return -1;
    }
    scheduler()->sleep_heap = (struct stc_coroutine **)memory;
    scheduler()->sleep_capacity = capacity;
  }
  uint32_t index = scheduler()->sleep_count + 1;
  scheduler()->sleep_heap[index] = coroutine;
  coroutine->sleep_index = index;
  scheduler()->sleep_count = index;
  move_toward_soonest(index);
  return 0;
}

static void sleep_remove(struct stc_coroutine *coroutine) {
  uint32_t index = coroutine->sleep_index;
  uint32_t last = scheduler()->sleep_count;
  coroutine->sleep_index = 0;
  scheduler()->sleep_count = last - 1;
  if (index == last) {
    return;
  }
  scheduler()->sleep_heap[index] = scheduler()->sleep_heap[last];
  scheduler()->sleep_heap[index]->sleep_index = index;
  move_toward_soonest(index);
  move_toward_latest(index);
}

static struct stc_coroutine *sleep_pop(void) {
  struct stc_coroutine *root = scheduler()->sleep_heap[1];
  uint32_t last = scheduler()->sleep_count;
  root->sleep_index = 0;
  scheduler()->sleep_count = last - 1;
  if (last == 1) {
    return root;
  }
  scheduler()->sleep_heap[1] = scheduler()->sleep_heap[last];
  scheduler()->sleep_heap[1]->sleep_index = 1;
  move_toward_latest(1);
  return root;
}

static int next_deadline(uint64_t *deadline) {
  if (scheduler()->sleep_count == 0) {
    return 0;
  }
  *deadline = scheduler()->sleep_heap[1]->deadline;
  return 1;
}

static void rearm_timer(void) {
  uint64_t deadline = 0;
  if (next_deadline(&deadline) == 0) {
    disarm_timer(&scheduler()->platform);
    return;
  }
  if (arm_timer(&scheduler()->platform, deadline) != 0) {
    abort();
  }
}

static int arm_earliest(void) {
  uint64_t deadline = 0;
  if (next_deadline(&deadline) == 0) {
    abort();
  }
  return arm_timer(&scheduler()->platform, deadline);
}

static void clear_wait_deadline(struct stc_coroutine *coroutine) {
  if (coroutine->sleep_index == 0) {
    return;
  }
  bool root = coroutine->sleep_index == 1;
  sleep_remove(coroutine);
  if (root) {
    rearm_timer();
  }
}

static void wake_due(void) {
  uint64_t now = monotonic_now();
  while (scheduler()->sleep_count > 0 && scheduler()->sleep_heap[1]->deadline <= now) {
    struct stc_coroutine *coroutine = sleep_pop();
    if ((coroutine->park != NULL && !coroutine->park->resumed) || coroutine->joining != NULL ||
        coroutine->queue_wait != NULL) {
      coroutine->timed_out = true;
    }
    enqueue_coroutine(coroutine);
  }
  rearm_timer();
}

static void fire_timer(unsigned readiness, void *argument) {
  (void)readiness;
  (void)argument;
  clear_timer(&scheduler()->platform);
  wake_due();
}

static void prepare_timer_watcher(void) {
  struct stc_watcher *watcher = &scheduler()->timer_watcher;
  watcher->ready.kind = ready_watcher;
  watcher->ready.next = NULL;
  watcher->source.reserved = false;
  watcher->registered = NULL;
  watcher->edge_next = NULL;
  watcher->function = fire_timer;
  watcher->cleanup = NULL;
  watcher->argument = NULL;
  watcher->descriptor = -1;
  watcher->readiness = stc_readable;
  watcher->pending = 0;
  watcher->latched = 0;
  watcher->seen = 0;
  watcher->queued = false;
  watcher->silenced = false;
  watcher->cleaning = false;
  watcher->suspended = false;
  watcher->edge_linked = false;
}

int stc_initialize(void) {
  if (scheduler()->initialized) {
    abort();
  }
  prepare_timer_watcher();
  if (read_scheduler_stack(&scheduler()->stack, &scheduler()->stack_size) != 0 ||
      read_stack_limit(&scheduler()->stack_limit) != 0 ||
      open_platform(&scheduler()->platform, &scheduler()->timer_watcher.source) != 0) {
    return -1;
  }
  scheduler()->initialized = true;
  return 0;
}

struct stc_coroutine *stc_submit(void *(*function)(void *), void *argument) {
  if (!scheduler()->initialized || function == NULL || scheduler()->running_defers) {
    abort();
  }

  size_t page = page_size();
  if (page == 0) {
    return NULL;
  }
  size_t usable = align_up(scheduler()->stack_limit, page);
  if (usable == 0 || usable > SIZE_MAX - page) {
    return NULL;
  }

  size_t mapping_size = usable + page;
  void *mapping = create_stack(mapping_size);
  if (mapping == NULL) {
    return NULL;
  }

  struct stc_coroutine *coroutine = malloc(sizeof(*coroutine));
  if (coroutine == NULL) {
    release_stack(mapping, mapping_size);
    return NULL;
  }

  unsigned char *stack = mapping;
  stack += page;
  coroutine->function = function;
  coroutine->argument = argument;
  coroutine->mapping = mapping;
  coroutine->mapping_size = mapping_size;
  coroutine->stack = stack;
  coroutine->stack_size = usable;
  prepare_coroutine(coroutine, stack + usable, enter_coroutine);
  coroutine->ready.kind = ready_coroutine;
  coroutine->ready.next = NULL;
  coroutine->deferrals = NULL;
  coroutine->fake_stack = NULL;
  coroutine->park = NULL;
  coroutine->record.coroutine = NULL;
  coroutine->record.slots = NULL;
  coroutine->record.count = 0;
  coroutine->record.resumed = false;
  coroutine->fixed.park = NULL;
  coroutine->fixed.watcher = NULL;
  coroutine->fixed.occurred = 0;
  coroutine->park_next = NULL;
  coroutine->join_head = NULL;
  coroutine->join_next = NULL;
  coroutine->joining = NULL;
  coroutine->queue_wait = NULL;
  coroutine->queue_next = NULL;
  coroutine->condemned_next = NULL;
  coroutine->queue_value = NULL;
  coroutine->result = NULL;
  coroutine->pushing = false;
  coroutine->accepted = false;
  coroutine->sleep_index = 0;
  coroutine->entered = false;
  coroutine->finished = false;
  coroutine->parked = false;
  coroutine->canceled = false;
  coroutine->listed = false;
  coroutine->timed_out = false;
  coroutine->condemned = false;
  enqueue_coroutine(coroutine);
  return coroutine;
}

static void link_parked(struct stc_coroutine *coroutine) {
  coroutine->parked = true;
  coroutine->park_next = scheduler()->park_head;
  scheduler()->park_head = coroutine;
}

static void unlink_parked(struct stc_coroutine *coroutine) {
  if (!coroutine->parked) {
    return;
  }
  struct stc_coroutine **link = &scheduler()->park_head;
  while (*link != NULL) {
    if (*link == coroutine) {
      *link = coroutine->park_next;
      coroutine->park_next = NULL;
      break;
    }
    link = &(*link)->park_next;
  }
  coroutine->parked = false;
}

static int wait_canceled(struct stc_coroutine *coroutine) {
  if (!coroutine->canceled && !scheduler()->stopping) {
    return 0;
  }
  coroutine->canceled = false;
  errno = ECANCELED;
  return -1;
}

static void cancel_queue_waits(void);

void stc_stop(void) {
  if (!scheduler()->running || scheduler()->running_defers) {
    abort();
  }
  scheduler()->stopping = true;
  while (scheduler()->sleep_count > 0) {
    struct stc_coroutine *coroutine = sleep_pop();
    coroutine->canceled = true;
    coroutine->timed_out = false;
    enqueue_coroutine(coroutine);
  }
  rearm_timer();
  while (scheduler()->park_head != NULL) {
    struct stc_coroutine *coroutine = scheduler()->park_head;
    struct io_park *park = coroutine->park;
    unlink_parked(coroutine);
    if (park != NULL) {
      for (size_t index = 0; index < park->count; index++) {
        struct stc_watcher *watcher = park->slots[index].watcher;
        park->slots[index].watcher = NULL;
        if (watcher != NULL) {
          stc_unwatch(watcher);
        }
      }
    }
    coroutine->canceled = true;
    coroutine->timed_out = false;
    enqueue_coroutine(coroutine);
  }
  cancel_queue_waits();
}

int stc_stopping(void) {
  if (!scheduler()->initialized) {
    abort();
  }
  return scheduler()->stopping ? 1 : 0;
}

struct stc_coroutine *stc_self(void) {
  if (!scheduler()->initialized) {
    abort();
  }
  return scheduler()->current;
}

void stc_yield(void) {
  if (scheduler()->current == NULL || scheduler()->running_defers) {
    abort();
  }
  enqueue_coroutine(scheduler()->current);
  yield_to_scheduler();
}

int stc_sleep(uint64_t nanoseconds) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == NULL || scheduler()->running_defers) {
    abort();
  }
  if (wait_canceled(self) != 0) {
    return -1;
  }
  if (nanoseconds == 0) {
    enqueue_coroutine(self);
    yield_to_scheduler();
    return wait_canceled(self);
  }
  uint64_t now = monotonic_now();
  if (now > UINT64_MAX - nanoseconds) {
    return -1;
  }
  self->deadline = now + nanoseconds;
  if (sleep_insert(self) != 0) {
    return -1;
  }
  if (self->sleep_index == 1 && arm_earliest() != 0) {
    sleep_remove(self);
    return -1;
  }
  yield_to_scheduler();
  return wait_canceled(self);
}

int stc_defer(void (*function)(void *), void *argument) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == NULL || function == NULL) {
    abort();
  }
  struct deferral *deferral = malloc(sizeof(*deferral));
  if (deferral == NULL) {
    return -1;
  }
  deferral->function = function;
  deferral->argument = argument;
  deferral->next = self->deferrals;
  self->deferrals = deferral;
  return 0;
}

_Noreturn void stc_finish(void) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == NULL || scheduler()->running_defers) {
    abort();
  }
  run_defers(self);
  finish_to_scheduler();
}

static void cancel_park(struct stc_coroutine *coroutine);
static void leave_queue(struct stc_coroutine *coroutine);

static void condemn(struct stc_coroutine *coroutine) {
  if (coroutine->condemned) {
    abort();
  }
  unlink_joiner(coroutine);
  coroutine->condemned = true;
  coroutine->condemned_next = scheduler()->condemned_head;
  scheduler()->condemned_head = coroutine;
}

void stc_kill(struct stc_coroutine *coroutine) {
  struct stc_coroutine *killer = scheduler()->current;
  if (!scheduler()->initialized || coroutine == NULL || coroutine == killer ||
      coroutine->condemned) {
    abort();
  }
  if (coroutine->park != NULL) {
    cancel_park(coroutine);
  }
  leave_queue(coroutine);
  if (coroutine->sleep_index != 0) {
    bool root = coroutine->sleep_index == 1;
    sleep_remove(coroutine);
    if (root) {
      rearm_timer();
    }
  }
  if (coroutine->listed) {
    remove_ready(&coroutine->ready);
    coroutine->listed = false;
  }
  if (!coroutine->entered) {
    detach_join(coroutine);
    destroy_coroutine(coroutine);
    return;
  }
  if (killer == NULL) {
    condemn(coroutine);
    return;
  }
  unsigned char *top = coroutine->stack;
  prepare_coroutine(coroutine, top + coroutine->stack_size, enter_cleanup);
  scheduler()->resumer = killer;
  scheduler()->current = coroutine;
  note_stack_switch(&killer->fake_stack, coroutine->stack, coroutine->stack_size);
  swap_between(killer, coroutine);
  resume_stack_tracking(killer->fake_stack);
  scheduler()->current = killer;
  scheduler()->resumer = NULL;
  detach_join(coroutine);
  destroy_coroutine(coroutine);
}

static int join_until(struct stc_coroutine *coroutine, const uint64_t *deadline);

void *stc_join(struct stc_coroutine *coroutine) {
  struct stc_coroutine *self = scheduler()->current;
  (void)join_until(coroutine, NULL);
  return self->result;
}

static unsigned event_mask(void) {
  return stc_readable | stc_priority | stc_writable | stc_error | stc_hangup | stc_read_normal |
         stc_read_band | stc_write_normal | stc_write_band | stc_message | stc_read_hangup;
}

static unsigned behavior_mask(void) {
  return stc_exclusive | stc_wakeup | stc_once | stc_edge;
}

static void require_readiness(unsigned readiness) {
  unsigned known = event_mask() | behavior_mask();
  if ((readiness & ~known) != 0 || (readiness & event_mask()) == 0) {
    abort();
  }
}

static unsigned terminal_conditions(unsigned occurred) {
  return occurred & (stc_error | stc_hangup | stc_read_hangup);
}

static void link_edge(struct stc_watcher *watcher) {
  if (watcher->edge_linked) {
    return;
  }
  watcher->edge_next = scheduler()->edge_watchers;
  scheduler()->edge_watchers = watcher;
  watcher->edge_linked = true;
}

static void unlink_edge(struct stc_watcher *watcher) {
  struct stc_watcher *previous = NULL;
  struct stc_watcher *current = scheduler()->edge_watchers;
  if (!watcher->edge_linked) {
    return;
  }
  while (current != NULL) {
    if (current == watcher) {
      if (previous == NULL) {
        scheduler()->edge_watchers = watcher->edge_next;
      } else {
        previous->edge_next = watcher->edge_next;
      }
      watcher->edge_next = NULL;
      watcher->edge_linked = false;
      return;
    }
    previous = current;
    current = current->edge_next;
  }
  abort();
}

static void retarget_edge(struct stc_watcher *watcher) {
  if ((watcher->readiness & stc_edge) != 0) {
    link_edge(watcher);
    return;
  }
  unlink_edge(watcher);
}

static void detach_interest(struct stc_watcher *watcher) {
  /* The shared timer stays registered for the whole run. */
  if (watcher == &scheduler()->timer_watcher || watcher->silenced || watcher->suspended) {
    return;
  }
  silence_watch(&scheduler()->platform, watcher->descriptor);
  watcher->suspended = true;
}

static void attach_interest(struct stc_watcher *watcher) {
  if (!watcher->suspended || watcher->silenced) {
    return;
  }
  watcher->suspended = false;
  struct watch_request request = {
      .source = &watcher->source,
      .descriptor = watcher->descriptor,
      .readiness = watcher->readiness,
  };
  modify_watch(&scheduler()->platform, &request);
}

static void release_edges(bool complete) {
  struct stc_watcher *watcher = scheduler()->edge_watchers;
  while (watcher != NULL) {
    if (complete && (!watcher->suspended || watcher->seen != 0)) {
      watcher->latched &= watcher->seen;
    }
    watcher->seen = 0;
    watcher = watcher->edge_next;
  }
}

static void dispatch_ready(int count, int capacity, struct watch_event *events) {
  for (int index = 0; index < count; index++) {
    struct wait_source *source = events[index].source;
    struct stc_watcher *watcher = watcher_from(source);
    if (watcher->silenced) {
      continue;
    }
    unsigned interesting =
        (events[index].occurred & watcher->readiness) | terminal_conditions(events[index].occurred);
    watcher->seen |= interesting;
    unsigned fired = interesting;
    if ((watcher->readiness & stc_edge) != 0) {
      fired = interesting & ~watcher->latched;
      watcher->latched |= interesting;
    }
    if (fired == 0) {
      continue;
    }
    watcher->pending |= fired;
    if ((watcher->readiness & stc_once) != 0 && !watcher->silenced) {
      silence_watch(&scheduler()->platform, watcher->descriptor);
      watcher->silenced = true;
    }
    if (watcher->queued) {
      continue;
    }
    watcher->queued = true;
    enqueue_ready(&watcher->ready);
    detach_interest(watcher);
  }
  release_edges(count < capacity);
}

static void accept_blocked(void) {
  struct watch_event events[ready_batch_capacity];
  int count = wait_ready(&scheduler()->platform, events, ready_batch_capacity);
  dispatch_ready(count, ready_batch_capacity, events);
}

static void accept_polled(void) {
  struct watch_event events[ready_batch_capacity];
  int count = poll_ready(&scheduler()->platform, events, ready_batch_capacity);
  dispatch_ready(count, ready_batch_capacity, events);
}

static struct stc_watcher *find_watcher(intptr_t descriptor) {
  struct stc_watcher *watcher = scheduler()->watchers;
  while (watcher != NULL) {
    if (watcher->descriptor == descriptor) {
      return watcher;
    }
    watcher = watcher->registered;
  }
  return NULL;
}

static void unregister_watcher(struct stc_watcher *watcher) {
  struct stc_watcher *previous = NULL;
  struct stc_watcher *current = scheduler()->watchers;
  while (current != NULL) {
    if (current == watcher) {
      if (previous == NULL) {
        scheduler()->watchers = watcher->registered;
      } else {
        previous->registered = watcher->registered;
      }
      watcher->registered = NULL;
      scheduler()->watcher_count--;
      return;
    }
    previous = current;
    current = current->registered;
  }
  abort();
}

struct stc_watcher *stc_watch(intptr_t descriptor, unsigned readiness,
                              void (*function)(unsigned readiness, void *argument),
                              void (*cleanup)(void *argument), void *argument) {
  if (!scheduler()->initialized || function == NULL) {
    abort();
  }
  require_readiness(readiness);
  if (scheduler()->watcher_count == UINT32_MAX || find_watcher(descriptor) != NULL) {
    return NULL;
  }
  struct stc_watcher *watcher = malloc(sizeof(*watcher));
  if (watcher == NULL) {
    return NULL;
  }
  watcher->ready.kind = ready_watcher;
  watcher->ready.next = NULL;
  watcher->source.reserved = false;
  watcher->function = function;
  watcher->cleanup = cleanup;
  watcher->argument = argument;
  watcher->descriptor = descriptor;
  watcher->readiness = readiness;
  watcher->pending = 0;
  watcher->latched = 0;
  watcher->seen = 0;
  watcher->queued = false;
  watcher->silenced = false;
  watcher->cleaning = false;
  watcher->suspended = false;
  watcher->edge_linked = false;
  watcher->edge_next = NULL;
  struct watch_request request = {
      .source = &watcher->source,
      .descriptor = descriptor,
      .readiness = readiness,
  };
  if (add_watch(&scheduler()->platform, &request) != 0) {
    free(watcher);
    return NULL;
  }
  watcher->registered = scheduler()->watchers;
  scheduler()->watchers = watcher;
  scheduler()->watcher_count++;
  retarget_edge(watcher);
  return watcher;
}

void stc_modify(struct stc_watcher *watcher, unsigned readiness) {
  if (!scheduler()->initialized || watcher == NULL || watcher->cleaning) {
    abort();
  }
  require_readiness(readiness);
  watcher->readiness = readiness;
  watcher->latched = 0;
  watcher->seen = 0;
  watcher->pending &= (readiness & event_mask()) | (stc_error | stc_hangup | stc_read_hangup);
  if (watcher->queued && watcher->pending == 0) {
    remove_ready(&watcher->ready);
    watcher->queued = false;
  }
  watcher->suspended = false;
  struct watch_request request = {
      .source = &watcher->source,
      .descriptor = watcher->descriptor,
      .readiness = readiness,
  };
  modify_watch(&scheduler()->platform, &request);
  watcher->silenced = false;
  retarget_edge(watcher);
}

void stc_unwatch(struct stc_watcher *watcher) {
  if (!scheduler()->initialized || watcher == NULL || watcher->cleaning) {
    abort();
  }
  watcher->cleaning = true;
  if (scheduler()->active_watcher == watcher) {
    scheduler()->active_watcher = NULL;
  }
  if (watcher->queued) {
    remove_ready(&watcher->ready);
    watcher->queued = false;
  }
  unlink_edge(watcher);
  remove_watch(&scheduler()->platform, watcher->descriptor);
  unregister_watcher(watcher);
  void (*cleanup)(void *) = watcher->cleanup;
  void *argument = watcher->argument;
  if (cleanup != NULL) {
    cleanup(argument);
  }
  free(watcher);
}

static void resume_io(unsigned readiness, void *argument) {
  struct io_slot *slot = argument;
  struct io_park *park = slot->park;
  slot->occurred |= readiness;
  if (park->resumed) {
    return;
  }
  park->resumed = true;
  unlink_parked(park->coroutine);
  if (park->coroutine->sleep_index != 0) {
    bool root = park->coroutine->sleep_index == 1;
    sleep_remove(park->coroutine);
    if (root) {
      rearm_timer();
    }
  }
  for (size_t index = 0; index < park->count; index++) {
    struct io_slot *other = &park->slots[index];
    struct stc_watcher *watcher = other->watcher;
    if (watcher == NULL) {
      continue;
    }
    if (watcher->queued) {
      other->occurred |= watcher->pending;
    }
    other->watcher = NULL;
    stc_unwatch(watcher);
  }
  enqueue_coroutine(park->coroutine);
}

static void cancel_park(struct stc_coroutine *coroutine) {
  struct io_park *park = coroutine->park;
  if (park == NULL) {
    return;
  }
  if (park != &coroutine->record) {
    abort();
  }
  coroutine->park = NULL;
  unlink_parked(coroutine);
  for (size_t index = 0; index < park->count; index++) {
    struct stc_watcher *watcher = park->slots[index].watcher;
    park->slots[index].watcher = NULL;
    if (watcher != NULL) {
      stc_unwatch(watcher);
    }
  }
  if (park->slots != &coroutine->fixed) {
    free(park->slots);
  }
  park->slots = NULL;
  park->count = 0;
}

static struct stc_coroutine *require_current(void) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == NULL || scheduler()->running_defers) {
    abort();
  }
  return self;
}

static struct io_park *create_park(size_t count) {
  struct stc_coroutine *self = require_current();
  struct io_slot *slots = NULL;
  struct io_park *park = &self->record;
  if (self->park != NULL || count == 0) {
    abort();
  }
  if (count == 1) {
    slots = &self->fixed;
  } else {
    slots = calloc(count, sizeof(*slots));
    if (slots == NULL) {
      return NULL;
    }
  }
  park->coroutine = self;
  park->slots = slots;
  park->count = count;
  park->resumed = false;
  for (size_t index = 0; index < count; index++) {
    slots[index].park = park;
    slots[index].watcher = NULL;
    slots[index].occurred = 0;
  }
  self->park = park;
  link_parked(self);
  return park;
}

static int absolute_deadline(uint64_t nanoseconds, uint64_t *deadline) {
  uint64_t now = monotonic_now();
  if (nanoseconds > UINT64_MAX - now) {
    return -1;
  }
  *deadline = now + nanoseconds;
  return 0;
}

static int finish_park(struct stc_coroutine *self) {
  if (wait_canceled(self) != 0) {
    self->timed_out = false;
    if (self->sleep_index != 0) {
      bool root = self->sleep_index == 1;
      sleep_remove(self);
      if (root) {
        rearm_timer();
      }
    }
    cancel_park(self);
    return -1;
  }
  bool ready = self->park != NULL && self->park->resumed;
  bool timed_out = self->timed_out;
  self->timed_out = false;
  if (self->sleep_index != 0) {
    bool root = self->sleep_index == 1;
    sleep_remove(self);
    if (root) {
      rearm_timer();
    }
  }
  cancel_park(self);
  if (!ready && timed_out) {
    errno = ETIMEDOUT;
    return -1;
  }
  return 0;
}

static int arm_park_deadline(struct stc_coroutine *self, const uint64_t *deadline) {
  if (deadline == NULL) {
    return 0;
  }
  self->deadline = *deadline;
  self->timed_out = false;
  if (sleep_insert(self) != 0) {
    return -1;
  }
  if (self->sleep_index == 1 && arm_earliest() != 0) {
    sleep_remove(self);
    return -1;
  }
  return 0;
}

static int join_until(struct stc_coroutine *coroutine, const uint64_t *deadline) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == NULL || scheduler()->running_defers || coroutine == NULL || coroutine == self) {
    abort();
  }
  self->joining = coroutine;
  self->join_next = NULL;
  struct stc_coroutine **link = &coroutine->join_head;
  while (*link != NULL) {
    link = &(*link)->join_next;
  }
  *link = self;
  if (scheduler()->join_count == UINT32_MAX) {
    abort();
  }
  scheduler()->join_count++;
  if (deadline != NULL && arm_park_deadline(self, deadline) != 0) {
    unlink_joiner(self);
    return -1;
  }
  yield_to_scheduler();
  if (wait_canceled(self) != 0) {
    self->timed_out = false;
    clear_wait_deadline(self);
    if (self->joining != NULL) {
      unlink_joiner(self);
    }
    return -1;
  }
  if (self->joining == NULL) {
    self->timed_out = false;
    clear_wait_deadline(self);
    return 0;
  }
  bool timed_out = self->timed_out;
  self->timed_out = false;
  clear_wait_deadline(self);
  if (!timed_out) {
    abort();
  }
  unlink_joiner(self);
  errno = ETIMEDOUT;
  return -1;
}

int stc_join_for(struct stc_coroutine *coroutine, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  struct stc_coroutine *self = scheduler()->current;
  if (self == NULL || scheduler()->running_defers || coroutine == NULL || coroutine == self) {
    abort();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return join_until(coroutine, &deadline);
}

static int park_for(intptr_t descriptor, unsigned readiness, const uint64_t *deadline) {
  struct stc_coroutine *self = require_current();
  if (wait_canceled(self) != 0) {
    return -1;
  }
  struct io_park *park = create_park(1);
  if (park == NULL) {
    return -1;
  }
  park->slots[0].watcher = stc_watch(descriptor, readiness, resume_io, NULL, &park->slots[0]);
  if (park->slots[0].watcher == NULL) {
    cancel_park(self);
    return -1;
  }
  if (arm_park_deadline(self, deadline) != 0) {
    cancel_park(self);
    return -1;
  }
  yield_to_scheduler();
  return finish_park(self);
}

static intptr_t await_read(intptr_t descriptor, void *buffer, size_t length,
                           const uint64_t *deadline) {
  if (wait_canceled(require_current()) != 0 || enable_nonblocking(descriptor) != 0) {
    return -1;
  }
  for (;;) {
    intptr_t count = transfer_read(descriptor, buffer, length);
    if (count >= 0 || !transfer_blocked()) {
      return count;
    }
    if (park_for(descriptor, stc_readable, deadline) != 0) {
      return -1;
    }
  }
}

static intptr_t await_write(intptr_t descriptor, const void *buffer, size_t length,
                            const uint64_t *deadline) {
  if (wait_canceled(require_current()) != 0 || enable_nonblocking(descriptor) != 0) {
    return -1;
  }
  for (;;) {
    intptr_t count = transfer_write(descriptor, buffer, length);
    if (count >= 0 || !transfer_blocked()) {
      return count;
    }
    if (park_for(descriptor, stc_writable, deadline) != 0) {
      return -1;
    }
  }
}

intptr_t stc_yield_read(intptr_t descriptor, void *buffer, size_t length) {
  require_current();
  if (length > 0 && buffer == NULL) {
    abort();
  }
  return await_read(descriptor, buffer, length, NULL);
}

intptr_t stc_yield_read_for(intptr_t descriptor, void *buffer, size_t length,
                            uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (length > 0 && buffer == NULL) {
    abort();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return await_read(descriptor, buffer, length, &deadline);
}

intptr_t stc_yield_write(intptr_t descriptor, const void *buffer, size_t length) {
  require_current();
  if (length > 0 && buffer == NULL) {
    abort();
  }
  return await_write(descriptor, buffer, length, NULL);
}

intptr_t stc_yield_write_for(intptr_t descriptor, const void *buffer, size_t length,
                             uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (length > 0 && buffer == NULL) {
    abort();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return await_write(descriptor, buffer, length, &deadline);
}

static intptr_t await_accept(intptr_t descriptor, const uint64_t *deadline) {
  if (wait_canceled(require_current()) != 0 || enable_nonblocking(descriptor) != 0) {
    return -1;
  }
  for (;;) {
    intptr_t accepted = transfer_accept(descriptor);
    if (accepted >= 0 || !transfer_blocked()) {
      return accepted;
    }
    if (park_for(descriptor, stc_readable, deadline) != 0) {
      return -1;
    }
  }
}

intptr_t stc_yield_accept(intptr_t descriptor) {
  return await_accept(descriptor, NULL);
}

intptr_t stc_yield_accept_for(intptr_t descriptor, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return await_accept(descriptor, &deadline);
}

int stc_yield_connect(intptr_t descriptor, const void *address, size_t length) {
  require_current();
  if (address == NULL || length == 0) {
    abort();
  }
  if (wait_canceled(scheduler()->current) != 0 || enable_nonblocking(descriptor) != 0) {
    return -1;
  }
  int started = transfer_connect(descriptor, address, length);
  if (started == 0) {
    return 0;
  }
  if (started < 0 || park_for(descriptor, stc_writable, NULL) != 0) {
    return -1;
  }
  return transfer_connected(descriptor);
}

int stc_yield_connect_for(intptr_t descriptor, const void *address, size_t length,
                          uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (address == NULL || length == 0) {
    abort();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0 || wait_canceled(scheduler()->current) != 0 ||
      enable_nonblocking(descriptor) != 0) {
    return -1;
  }
  int started = transfer_connect(descriptor, address, length);
  if (started == 0) {
    return 0;
  }
  if (started < 0 || park_for(descriptor, stc_writable, &deadline) != 0) {
    return -1;
  }
  return transfer_connected(descriptor);
}

static int await_poll(struct stc_poll *polls, size_t count, const uint64_t *deadline) {
  struct stc_coroutine *self = require_current();
  if (wait_canceled(self) != 0) {
    return -1;
  }
  if (count == 0) {
    return 0;
  }
  if (polls == NULL || count > INT_MAX) {
    abort();
  }
  for (size_t index = 0; index < count; index++) {
    require_readiness(polls[index].readiness);
    polls[index].occurred = 0;
  }
  struct io_park *park = create_park(count);
  if (park == NULL) {
    return -1;
  }
  for (size_t index = 0; index < count; index++) {
    park->slots[index].watcher = stc_watch(polls[index].descriptor, polls[index].readiness,
                                           resume_io, NULL, &park->slots[index]);
    if (park->slots[index].watcher == NULL) {
      cancel_park(self);
      return -1;
    }
  }
  if (arm_park_deadline(self, deadline) != 0) {
    cancel_park(self);
    return -1;
  }
  yield_to_scheduler();
  if (wait_canceled(self) != 0) {
    self->timed_out = false;
    if (self->sleep_index != 0) {
      bool root = self->sleep_index == 1;
      sleep_remove(self);
      if (root) {
        rearm_timer();
      }
    }
    cancel_park(self);
    return -1;
  }
  int ready = 0;
  for (size_t index = 0; index < count; index++) {
    polls[index].occurred = park->slots[index].occurred;
    if (polls[index].occurred != 0) {
      ready++;
    }
  }
  bool timed_out = self->timed_out && !park->resumed;
  self->timed_out = false;
  if (self->sleep_index != 0) {
    bool root = self->sleep_index == 1;
    sleep_remove(self);
    if (root) {
      rearm_timer();
    }
  }
  cancel_park(self);
  if (ready == 0 && timed_out) {
    errno = ETIMEDOUT;
    return -1;
  }
  return ready;
}

int stc_yield_poll(struct stc_poll *polls, size_t count) {
  return await_poll(polls, count, NULL);
}

int stc_yield_poll_for(struct stc_poll *polls, size_t count, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return await_poll(polls, count, &deadline);
}

enum { initial_queue_capacity = 8 };

struct stc_queue {
  void **slots;
  size_t capacity;
  size_t head;
  size_t count;
  size_t limit;
  struct stc_queue *next;
  struct stc_coroutine *pushers;
  struct stc_coroutine *pullers;
  bool limited;
  bool closed;
};

static void append_waiter(struct stc_coroutine **head, struct stc_coroutine *coroutine) {
  coroutine->queue_next = NULL;
  while (*head != NULL) {
    head = &(*head)->queue_next;
  }
  *head = coroutine;
}

static struct stc_coroutine *take_waiter(struct stc_coroutine **head) {
  struct stc_coroutine *coroutine = *head;
  *head = coroutine->queue_next;
  coroutine->queue_next = NULL;
  coroutine->queue_wait = NULL;
  if (scheduler()->queue_count == 0) {
    abort();
  }
  scheduler()->queue_count--;
  clear_wait_deadline(coroutine);
  return coroutine;
}

static void leave_queue(struct stc_coroutine *coroutine) {
  struct stc_queue *queue = coroutine->queue_wait;
  if (queue == NULL) {
    return;
  }
  struct stc_coroutine **link = coroutine->pushing ? &queue->pushers : &queue->pullers;
  while (*link != NULL) {
    if (*link == coroutine) {
      *link = coroutine->queue_next;
      coroutine->queue_next = NULL;
      coroutine->queue_wait = NULL;
      if (scheduler()->queue_count == 0) {
        abort();
      }
      scheduler()->queue_count--;
      clear_wait_deadline(coroutine);
      return;
    }
    link = &(*link)->queue_next;
  }
  abort();
}

static void cancel_queue_waits(void) {
  struct stc_queue *queue = scheduler()->queues;
  while (queue != NULL) {
    while (queue->pushers != NULL) {
      struct stc_coroutine *coroutine = take_waiter(&queue->pushers);
      coroutine->accepted = false;
      coroutine->canceled = true;
      enqueue_coroutine(coroutine);
    }
    while (queue->pullers != NULL) {
      struct stc_coroutine *coroutine = take_waiter(&queue->pullers);
      coroutine->accepted = false;
      coroutine->canceled = true;
      enqueue_coroutine(coroutine);
    }
    queue = queue->next;
  }
}

static void release_waiters(struct stc_coroutine **head) {
  while (*head != NULL) {
    struct stc_coroutine *coroutine = take_waiter(head);
    coroutine->accepted = false;
    enqueue_coroutine(coroutine);
  }
}

static bool room_for_another(const struct stc_queue *queue) {
  if (!queue->limited) {
    return true;
  }
  return queue->count < queue->limit;
}

static void wake_next_pusher(struct stc_queue *queue) {
  if (queue->pushers == NULL || !room_for_another(queue)) {
    return;
  }
  struct stc_coroutine *pusher = take_waiter(&queue->pushers);
  pusher->accepted = false;
  enqueue_coroutine(pusher);
}

static int grow_queue(struct stc_queue *queue) {
  size_t capacity = initial_queue_capacity;
  if (queue->capacity != 0) {
    if (queue->capacity > SIZE_MAX / 2) {
      errno = ENOMEM;
      return -1;
    }
    capacity = queue->capacity * 2;
  }
  if (queue->limited && capacity > queue->limit) {
    capacity = queue->limit;
  }
  if (capacity <= queue->capacity || capacity > SIZE_MAX / sizeof(void *)) {
    errno = ENOMEM;
    return -1;
  }
  void **slots = (void **)malloc(capacity * sizeof(*slots));
  if (slots == NULL) {
    errno = ENOMEM;
    return -1;
  }
  for (size_t index = 0; index < queue->count; index++) {
    slots[index] = queue->slots[(queue->head + index) % queue->capacity];
  }
  free((void *)queue->slots);
  queue->slots = slots;
  queue->head = 0;
  queue->capacity = capacity;
  return 0;
}

static int store_value(struct stc_queue *queue, void *value) {
  if (queue->count == queue->capacity && grow_queue(queue) != 0) {
    return -1;
  }
  queue->slots[(queue->head + queue->count) % queue->capacity] = value;
  queue->count++;
  return 0;
}

static void *take_stored(struct stc_queue *queue) {
  void *value = queue->slots[queue->head];
  queue->count--;
  queue->head++;
  if (queue->head == queue->capacity) {
    queue->head = 0;
  }
  return value;
}

static bool hand_to_puller(struct stc_queue *queue, void *value) {
  if (queue->pullers == NULL) {
    return false;
  }
  if (queue->count != 0) {
    abort();
  }
  struct stc_coroutine *puller = take_waiter(&queue->pullers);
  puller->queue_value = value;
  puller->accepted = true;
  enqueue_coroutine(puller);
  return true;
}

static int park_on_queue(struct stc_queue *queue, struct stc_coroutine *self, bool pushing,
                         void *value, const uint64_t *deadline) {
  if (scheduler()->queue_count == UINT32_MAX) {
    abort();
  }
  self->queue_wait = queue;
  self->queue_value = value;
  self->pushing = pushing;
  self->accepted = false;
  append_waiter(pushing ? &queue->pushers : &queue->pullers, self);
  scheduler()->queue_count++;
  if (deadline != NULL && arm_park_deadline(self, deadline) != 0) {
    leave_queue(self);
    return -1;
  }
  yield_to_scheduler();
  return 0;
}

struct stc_queue *stc_queue(void) {
  if (!scheduler()->initialized || scheduler()->running_defers) {
    abort();
  }
  struct stc_queue *queue = calloc(1, sizeof(*queue));
  if (queue == NULL) {
    return NULL;
  }
  queue->next = scheduler()->queues;
  scheduler()->queues = queue;
  return queue;
}

static int push_until(struct stc_queue *queue, void *value, const uint64_t *deadline) {
  struct stc_coroutine *self = require_current();
  if (queue == NULL) {
    abort();
  }
  for (;;) {
    if (wait_canceled(self) != 0) {
      self->timed_out = false;
      return -1;
    }
    if (queue->closed) {
      self->timed_out = false;
      errno = EPIPE;
      return -1;
    }
    if (hand_to_puller(queue, value)) {
      self->timed_out = false;
      return 0;
    }
    if (room_for_another(queue)) {
      if (store_value(queue, value) != 0) {
        return -1;
      }
      self->timed_out = false;
      wake_next_pusher(queue);
      return 0;
    }
    if (self->timed_out) {
      self->timed_out = false;
      leave_queue(self);
      errno = ETIMEDOUT;
      return -1;
    }
    if (park_on_queue(queue, self, true, value, deadline) != 0) {
      return -1;
    }
    if (self->accepted) {
      self->timed_out = false;
      return 0;
    }
  }
}

int stc_push(struct stc_queue *queue, void *value) {
  return push_until(queue, value, NULL);
}

int stc_push_for(struct stc_queue *queue, void *value, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (queue == NULL) {
    abort();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return push_until(queue, value, &deadline);
}

static int pull_until(struct stc_queue *queue, void **value, const uint64_t *deadline) {
  struct stc_coroutine *self = require_current();
  if (queue == NULL || value == NULL) {
    abort();
  }
  for (;;) {
    if (queue->count > 0) {
      *value = take_stored(queue);
      self->timed_out = false;
      wake_next_pusher(queue);
      return 0;
    }
    if (queue->pushers != NULL) {
      struct stc_coroutine *pusher = take_waiter(&queue->pushers);
      *value = pusher->queue_value;
      pusher->accepted = true;
      self->timed_out = false;
      enqueue_coroutine(pusher);
      return 0;
    }
    if (wait_canceled(self) != 0) {
      self->timed_out = false;
      return -1;
    }
    if (queue->closed) {
      self->timed_out = false;
      errno = EPIPE;
      return -1;
    }
    if (self->timed_out) {
      self->timed_out = false;
      leave_queue(self);
      errno = ETIMEDOUT;
      return -1;
    }
    if (park_on_queue(queue, self, false, NULL, deadline) != 0) {
      return -1;
    }
    if (self->accepted) {
      *value = self->queue_value;
      self->timed_out = false;
      return 0;
    }
  }
}

int stc_pull(struct stc_queue *queue, void **value) {
  return pull_until(queue, value, NULL);
}

int stc_pull_for(struct stc_queue *queue, void **value, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (queue == NULL || value == NULL) {
    abort();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return pull_until(queue, value, &deadline);
}

void stc_limit(struct stc_queue *queue, size_t count) {
  if (!scheduler()->initialized || scheduler()->running_defers || queue == NULL) {
    abort();
  }
  queue->limited = true;
  queue->limit = count;
  wake_next_pusher(queue);
}

void stc_unlimit(struct stc_queue *queue) {
  if (!scheduler()->initialized || scheduler()->running_defers || queue == NULL) {
    abort();
  }
  queue->limited = false;
  wake_next_pusher(queue);
}

void stc_close(struct stc_queue *queue) {
  if (!scheduler()->initialized || scheduler()->running_defers || queue == NULL) {
    abort();
  }
  queue->closed = true;
  release_waiters(&queue->pushers);
  if (queue->count == 0) {
    release_waiters(&queue->pullers);
  }
}

void stc_discard(struct stc_queue *queue) {
  if (!scheduler()->initialized || queue == NULL || queue->pushers != NULL ||
      queue->pullers != NULL) {
    abort();
  }
  struct stc_queue **link = &scheduler()->queues;
  while (*link != NULL) {
    if (*link == queue) {
      *link = queue->next;
      free((void *)queue->slots);
      free(queue);
      return;
    }
    link = &(*link)->next;
  }
  abort();
}

static void kill_from_scheduler(struct stc_coroutine *coroutine) {
  unsigned char *top = coroutine->stack;
  prepare_coroutine(coroutine, top + coroutine->stack_size, enter_cleanup);
  scheduler()->resumer = NULL;
  scheduler()->current = coroutine;
  note_stack_switch(&scheduler()->fake_stack, coroutine->stack, coroutine->stack_size);
  swap_from_scheduler(coroutine);
  resume_stack_tracking(scheduler()->fake_stack);
  scheduler()->current = NULL;
  scheduler()->resumer = NULL;
  detach_join(coroutine);
  destroy_coroutine(coroutine);
}

static void reap_condemned(void) {
  while (scheduler()->condemned_head != NULL) {
    struct stc_coroutine *coroutine = scheduler()->condemned_head;
    scheduler()->condemned_head = coroutine->condemned_next;
    coroutine->condemned_next = NULL;
    kill_from_scheduler(coroutine);
  }
}

static bool run_can_return(void) {
  if (scheduler()->condemned_head != NULL) {
    abort();
  }
  if (scheduler()->sleep_count != 0 || scheduler()->watcher_count != 0) {
    return false;
  }
  if (scheduler()->join_count != 0 || scheduler()->queue_count != 0) {
    abort();
  }
  return true;
}

void stc_run(void) {
  if (!scheduler()->initialized || scheduler()->current != NULL) {
    abort();
  }
  scheduler()->running = true;
  scheduler()->stopping = false;
  unsigned turns = 0;
  for (;;) {
    reap_condemned();
    if (scheduler()->sleep_count > 0 || scheduler()->watcher_count > 0) {
      if (scheduler()->ready_head == NULL) {
        accept_blocked();
        turns = 0;
      } else if (turns == 0) {
        accept_polled();
        turns = 8;
      }
    }
    struct ready *next = dequeue_ready();
    if (next == NULL) {
      if (run_can_return()) {
        break;
      }
      continue;
    }
    if (next->kind == ready_coroutine) {
      struct stc_coroutine *coroutine = (struct stc_coroutine *)next;
      coroutine->listed = false;
      switch_from_scheduler(coroutine);
      struct stc_coroutine *departed = scheduler()->departed;
      scheduler()->departed = NULL;
      if (departed != NULL && departed->finished) {
        destroy_coroutine(departed);
      }
      if (turns > 0) {
        turns--;
      }
      continue;
    }
    struct stc_watcher *watcher = (struct stc_watcher *)next;
    unsigned readiness = watcher->pending;
    watcher->pending = 0;
    watcher->queued = false;
    scheduler()->active_watcher = watcher;
    watcher->function(readiness, watcher->argument);
    watcher = scheduler()->active_watcher;
    scheduler()->active_watcher = NULL;
    if (watcher != NULL) {
      attach_interest(watcher);
    }
  }
  scheduler()->running = false;
  scheduler()->stopping = false;
}
