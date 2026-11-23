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
  ready_timer,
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
  void (*function)(void *);
  void *argument;
  struct switch_context context;
  void *mapping;
  size_t mapping_size;
  void *stack;
  size_t stack_size;
  struct deferral *deferrals;
  void *fake_stack;
  struct io_park *park;
  struct stc_coroutine *park_next;
  struct stc_coroutine *join_head;
  struct stc_coroutine *join_next;
  struct stc_coroutine *joining;
  struct stc_queue *queue_wait;
  struct stc_coroutine *queue_next;
  struct stc_coroutine *condemned_next;
  void *queue_value;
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
};

struct stc_timer {
  struct ready ready;
  void (*function)(void *);
  void (*cleanup)(void *);
  void *argument;
  uint64_t deadline;
  uint64_t interval;
  uint32_t index;
  bool queued;
  bool cleaning;
};

struct scheduler {
  struct ready *ready_head;
  struct ready *ready_tail;
  struct stc_watcher *watchers;
  struct stc_coroutine *current;
  struct switch_context context;
  void *stack;
  size_t stack_size;
  void *fake_stack;
  struct stc_coroutine *resumer;
  struct stc_coroutine *park_head;
  struct stc_coroutine **sleep_heap;
  struct stc_timer **timer_heap;
  struct stc_queue *queues;
  struct stc_coroutine *condemned_head;
  struct platform_state platform;
  size_t stack_limit;
  struct stc_timer *firing;
  uint32_t sleep_count;
  uint32_t sleep_capacity;
  uint32_t timer_count;
  uint32_t timer_capacity;
  uint32_t watcher_count;
  uint32_t join_count;
  uint32_t queue_count;
  bool running;
  bool running_defers;
  bool stopping;
  bool initialized;
};

static struct scheduler *scheduler() {
  static struct scheduler state;
  return &state;
}

static void enter_coroutine();

static void enqueue_ready(struct ready *item) {
  item->next = nullptr;
  if (scheduler()->ready_tail == nullptr) {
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

static struct ready *dequeue_ready() {
  struct ready *item = scheduler()->ready_head;
  if (item == nullptr) {
    return nullptr;
  }
  scheduler()->ready_head = item->next;
  item->next = nullptr;
  if (scheduler()->ready_head == nullptr) {
    scheduler()->ready_tail = nullptr;
  }
  return item;
}

static void free_deferrals(struct stc_coroutine *coroutine) {
  while (coroutine->deferrals != nullptr) {
    struct deferral *deferral = coroutine->deferrals;
    coroutine->deferrals = deferral->next;
    free(deferral);
  }
}

static void destroy_coroutine(struct stc_coroutine *coroutine) {
  if (coroutine->join_head != nullptr || coroutine->joining != nullptr ||
      coroutine->queue_wait != nullptr) {
    unreachable();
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
  __sanitizer_finish_switch_fiber(fake_stack_save, nullptr, nullptr);
#else
  (void)fake_stack_save;
#endif
}

static void prepare_coroutine(struct stc_coroutine *coroutine, void *stack_top, void (*entry)()) {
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
  note_stack_switch(&scheduler()->fake_stack, target->stack, target->stack_size);
  swap_from_scheduler(target);
  resume_stack_tracking(scheduler()->fake_stack);
  scheduler()->current = nullptr;
}

static void yield_to_scheduler() {
  struct stc_coroutine *self = scheduler()->current;
  note_stack_switch(&self->fake_stack, scheduler()->stack, scheduler()->stack_size);
  scheduler()->current = nullptr;
  swap_to_scheduler(self);
  resume_stack_tracking(self->fake_stack);
}

static void clear_wait_deadline(struct stc_coroutine *coroutine);

static void unlink_joiner(struct stc_coroutine *joiner) {
  struct stc_coroutine *target = joiner->joining;
  if (target == nullptr) {
    return;
  }
  struct stc_coroutine **link = &target->join_head;
  while (*link != nullptr) {
    if (*link == joiner) {
      *link = joiner->join_next;
      joiner->join_next = nullptr;
      joiner->joining = nullptr;
      if (scheduler()->join_count == 0) {
        unreachable();
      }
      scheduler()->join_count--;
      return;
    }
    link = &(*link)->join_next;
  }
  unreachable();
}

static void wake_joiners(struct stc_coroutine *coroutine) {
  while (coroutine->join_head != nullptr) {
    struct stc_coroutine *joiner = coroutine->join_head;
    coroutine->join_head = joiner->join_next;
    joiner->join_next = nullptr;
    joiner->joining = nullptr;
    if (scheduler()->join_count == 0) {
      unreachable();
    }
    scheduler()->join_count--;
    clear_wait_deadline(joiner);
    if (joiner != scheduler()->current) {
      enqueue_coroutine(joiner);
    }
  }
}

static void detach_join(struct stc_coroutine *coroutine) {
  unlink_joiner(coroutine);
  wake_joiners(coroutine);
}

[[noreturn]] static void finish_to_scheduler() {
  struct stc_coroutine *self = scheduler()->current;
  self->finished = true;
  detach_join(self);
  note_stack_switch(nullptr, scheduler()->stack, scheduler()->stack_size);
  scheduler()->current = nullptr;
  swap_to_scheduler(self);
  unreachable();
}

static void run_defers(struct stc_coroutine *coroutine) {
  bool nested = scheduler()->running_defers;
  scheduler()->running_defers = true;
  while (coroutine->deferrals != nullptr) {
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
  coroutine->fake_stack = nullptr;
  note_stack_switch(nullptr, coroutine->stack, coroutine->stack_size);
  resume_stack_tracking(nullptr);
}

static void enter_coroutine() {
  resume_stack_tracking(nullptr);
  struct stc_coroutine *self = scheduler()->current;
  self->entered = true;
  self->function(self->argument);
  run_defers(self);
  finish_to_scheduler();
}

[[noreturn]] static void enter_cleanup() {
  struct stc_coroutine *self = scheduler()->current;
  struct stc_coroutine *killer = scheduler()->resumer;
  discard_suspended_stack(self);
  run_defers(self);
  scheduler()->resumer = nullptr;
  if (killer == nullptr) {
    note_stack_switch(nullptr, scheduler()->stack, scheduler()->stack_size);
    scheduler()->current = nullptr;
    swap_to_scheduler(self);
    unreachable();
  }
  note_stack_switch(nullptr, killer->stack, killer->stack_size);
  scheduler()->current = killer;
  swap_between(self, killer);
  unreachable();
}

static void remove_ready(struct ready *item) {
  struct ready *previous = nullptr;
  struct ready *queued = scheduler()->ready_head;
  while (queued != nullptr) {
    if (queued == item) {
      if (previous == nullptr) {
        scheduler()->ready_head = item->next;
      } else {
        previous->next = item->next;
      }
      if (scheduler()->ready_tail == item) {
        scheduler()->ready_tail = previous;
      }
      item->next = nullptr;
      return;
    }
    previous = queued;
    queued = queued->next;
  }
  unreachable();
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
    if (memory == nullptr) {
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

static struct stc_coroutine *sleep_pop() {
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

static void timer_sooner(uint32_t index) {
  struct stc_timer **heap = scheduler()->timer_heap;
  while (index > 1) {
    uint32_t parent = index / 2;
    if (heap[parent]->deadline <= heap[index]->deadline) {
      break;
    }
    struct stc_timer *swapped = heap[parent];
    heap[parent] = heap[index];
    heap[index] = swapped;
    heap[parent]->index = parent;
    heap[index]->index = index;
    index = parent;
  }
}

static void timer_later(uint32_t index) {
  struct stc_timer **heap = scheduler()->timer_heap;
  uint32_t count = scheduler()->timer_count;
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
    struct stc_timer *swapped = heap[index];
    heap[index] = heap[soonest];
    heap[soonest] = swapped;
    heap[index]->index = index;
    heap[soonest]->index = soonest;
    index = soonest;
  }
}

static int timer_insert(struct stc_timer *timer) {
  if (scheduler()->timer_count + 1 >= scheduler()->timer_capacity) {
    if (scheduler()->timer_capacity > UINT32_MAX / 2) {
      return -1;
    }
    uint32_t capacity =
        scheduler()->timer_capacity == 0 ? initial_sleep_capacity : scheduler()->timer_capacity * 2;
    void *memory =
        realloc((void *)scheduler()->timer_heap, (size_t)capacity * sizeof(struct stc_timer *));
    if (memory == nullptr) {
      return -1;
    }
    scheduler()->timer_heap = (struct stc_timer **)memory;
    scheduler()->timer_capacity = capacity;
  }
  uint32_t index = scheduler()->timer_count + 1;
  scheduler()->timer_heap[index] = timer;
  timer->index = index;
  scheduler()->timer_count = index;
  timer_sooner(index);
  return 0;
}

static void timer_remove(struct stc_timer *timer) {
  uint32_t index = timer->index;
  uint32_t last = scheduler()->timer_count;
  timer->index = 0;
  scheduler()->timer_count = last - 1;
  if (index == last) {
    return;
  }
  scheduler()->timer_heap[index] = scheduler()->timer_heap[last];
  scheduler()->timer_heap[index]->index = index;
  timer_sooner(index);
  timer_later(index);
}

static struct stc_timer *timer_pop() {
  struct stc_timer *root = scheduler()->timer_heap[1];
  uint32_t last = scheduler()->timer_count;
  root->index = 0;
  scheduler()->timer_count = last - 1;
  if (last == 1) {
    return root;
  }
  scheduler()->timer_heap[1] = scheduler()->timer_heap[last];
  scheduler()->timer_heap[1]->index = 1;
  timer_later(1);
  return root;
}

static int next_deadline(uint64_t *deadline) {
  int found = 0;
  if (scheduler()->sleep_count > 0) {
    *deadline = scheduler()->sleep_heap[1]->deadline;
    found = 1;
  }
  if (scheduler()->timer_count > 0) {
    uint64_t when = scheduler()->timer_heap[1]->deadline;
    if (found == 0 || when < *deadline) {
      *deadline = when;
    }
    found = 1;
  }
  return found;
}

static void rearm_timer() {
  uint64_t deadline = 0;
  if (next_deadline(&deadline) == 0) {
    disarm_timer(&scheduler()->platform);
    return;
  }
  if (arm_timer(&scheduler()->platform, deadline) != 0) {
    unreachable();
  }
}

static int arm_earliest() {
  uint64_t deadline = 0;
  if (next_deadline(&deadline) == 0) {
    unreachable();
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

static void wake_due() {
  uint64_t now = monotonic_now();
  while (scheduler()->sleep_count > 0 && scheduler()->sleep_heap[1]->deadline <= now) {
    struct stc_coroutine *coroutine = sleep_pop();
    if ((coroutine->park != nullptr && !coroutine->park->resumed) ||
        coroutine->joining != nullptr || coroutine->queue_wait != nullptr) {
      coroutine->timed_out = true;
    }
    enqueue_coroutine(coroutine);
  }
  while (scheduler()->timer_count > 0 && scheduler()->timer_heap[1]->deadline <= now) {
    struct stc_timer *timer = timer_pop();
    timer->queued = true;
    enqueue_ready(&timer->ready);
  }
  rearm_timer();
}

int stc_initialize() {
  if (scheduler()->initialized) {
    unreachable();
  }
  if (read_scheduler_stack(&scheduler()->stack, &scheduler()->stack_size) != 0 ||
      read_stack_limit(&scheduler()->stack_limit) != 0 ||
      open_platform(&scheduler()->platform) != 0) {
    return -1;
  }
  scheduler()->initialized = true;
  return 0;
}

struct stc_coroutine *stc_submit(void (*function)(void *), void *argument) {
  if (!scheduler()->initialized || function == nullptr || scheduler()->running_defers) {
    unreachable();
  }

  size_t page = page_size();
  if (page == 0) {
    return nullptr;
  }
  size_t usable = align_up(scheduler()->stack_limit, page);
  if (usable == 0 || usable > SIZE_MAX - page) {
    return nullptr;
  }

  size_t mapping_size = usable + page;
  void *mapping = create_stack(mapping_size);
  if (mapping == nullptr) {
    return nullptr;
  }

  struct stc_coroutine *coroutine = malloc(sizeof(*coroutine));
  if (coroutine == nullptr) {
    release_stack(mapping, mapping_size);
    return nullptr;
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
  coroutine->ready.next = nullptr;
  coroutine->deferrals = nullptr;
  coroutine->fake_stack = nullptr;
  coroutine->park = nullptr;
  coroutine->park_next = nullptr;
  coroutine->join_head = nullptr;
  coroutine->join_next = nullptr;
  coroutine->joining = nullptr;
  coroutine->queue_wait = nullptr;
  coroutine->queue_next = nullptr;
  coroutine->condemned_next = nullptr;
  coroutine->queue_value = nullptr;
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
  while (*link != nullptr) {
    if (*link == coroutine) {
      *link = coroutine->park_next;
      coroutine->park_next = nullptr;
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

static void cancel_queue_waits();

void stc_stop() {
  if (!scheduler()->running || scheduler()->running_defers) {
    unreachable();
  }
  scheduler()->stopping = true;
  while (scheduler()->sleep_count > 0) {
    struct stc_coroutine *coroutine = sleep_pop();
    coroutine->canceled = true;
    coroutine->timed_out = false;
    enqueue_coroutine(coroutine);
  }
  rearm_timer();
  while (scheduler()->park_head != nullptr) {
    struct stc_coroutine *coroutine = scheduler()->park_head;
    struct io_park *park = coroutine->park;
    unlink_parked(coroutine);
    if (park != nullptr) {
      for (size_t index = 0; index < park->count; index++) {
        struct stc_watcher *watcher = park->slots[index].watcher;
        park->slots[index].watcher = nullptr;
        if (watcher != nullptr) {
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

int stc_stopping() {
  if (!scheduler()->initialized) {
    unreachable();
  }
  return scheduler()->stopping ? 1 : 0;
}

struct stc_coroutine *stc_self() {
  if (!scheduler()->initialized) {
    unreachable();
  }
  return scheduler()->current;
}

void stc_yield() {
  if (scheduler()->current == nullptr || scheduler()->running_defers) {
    unreachable();
  }
  enqueue_coroutine(scheduler()->current);
  yield_to_scheduler();
}

int stc_sleep(uint64_t nanoseconds) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == nullptr || scheduler()->running_defers) {
    unreachable();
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
  if (self == nullptr || function == nullptr) {
    unreachable();
  }
  struct deferral *deferral = malloc(sizeof(*deferral));
  if (deferral == nullptr) {
    return -1;
  }
  deferral->function = function;
  deferral->argument = argument;
  deferral->next = self->deferrals;
  self->deferrals = deferral;
  return 0;
}

[[noreturn]] void stc_finish() {
  struct stc_coroutine *self = scheduler()->current;
  if (self == nullptr || scheduler()->running_defers) {
    unreachable();
  }
  run_defers(self);
  finish_to_scheduler();
}

static void cancel_park(struct stc_coroutine *coroutine);
static void leave_queue(struct stc_coroutine *coroutine);

static void condemn(struct stc_coroutine *coroutine) {
  if (coroutine->condemned) {
    unreachable();
  }
  unlink_joiner(coroutine);
  coroutine->condemned = true;
  coroutine->condemned_next = scheduler()->condemned_head;
  scheduler()->condemned_head = coroutine;
}

void stc_kill(struct stc_coroutine *coroutine) {
  struct stc_coroutine *killer = scheduler()->current;
  if (!scheduler()->initialized || coroutine == nullptr || coroutine == killer ||
      coroutine->condemned) {
    unreachable();
  }
  if (coroutine->park != nullptr) {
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
  if (killer == nullptr) {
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
  scheduler()->resumer = nullptr;
  detach_join(coroutine);
  destroy_coroutine(coroutine);
}

static int join_until(struct stc_coroutine *coroutine, const uint64_t *deadline);

void stc_join(struct stc_coroutine *coroutine) {
  (void)join_until(coroutine, nullptr);
}

static unsigned event_mask() {
  return stc_readable | stc_priority | stc_writable | stc_error | stc_hangup | stc_read_normal |
         stc_read_band | stc_write_normal | stc_write_band | stc_message | stc_read_hangup;
}

static unsigned behavior_mask() {
  return stc_exclusive | stc_wakeup | stc_once | stc_edge;
}

static void require_readiness(unsigned readiness) {
  unsigned known = event_mask() | behavior_mask();
  if ((readiness & ~known) != 0 || (readiness & event_mask()) == 0) {
    unreachable();
  }
}

static unsigned terminal_conditions(unsigned occurred) {
  return occurred & (stc_error | stc_hangup | stc_read_hangup);
}

static void release_edges(bool complete) {
  struct stc_watcher *watcher = scheduler()->watchers;
  while (watcher != nullptr) {
    if (complete && (watcher->readiness & stc_edge) != 0) {
      watcher->latched &= watcher->seen;
    }
    watcher->seen = 0;
    watcher = watcher->registered;
  }
}

static void dispatch_ready(int count, int capacity, struct watch_event *events) {
  bool timer_fired = false;
  for (int index = 0; index < count; index++) {
    struct wait_source *source = events[index].source;
    if (source->timer) {
      timer_fired = true;
      continue;
    }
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
  }
  release_edges(count < capacity);
  if (timer_fired) {
    clear_timer(&scheduler()->platform);
    wake_due();
  }
}

static void accept_blocked() {
  struct watch_event events[ready_batch_capacity];
  int count = wait_ready(&scheduler()->platform, events, ready_batch_capacity);
  dispatch_ready(count, ready_batch_capacity, events);
}

static void accept_polled() {
  struct watch_event events[ready_batch_capacity];
  int count = poll_ready(&scheduler()->platform, events, ready_batch_capacity);
  dispatch_ready(count, ready_batch_capacity, events);
}

static struct stc_watcher *find_watcher(intptr_t descriptor) {
  struct stc_watcher *watcher = scheduler()->watchers;
  while (watcher != nullptr) {
    if (watcher->descriptor == descriptor) {
      return watcher;
    }
    watcher = watcher->registered;
  }
  return nullptr;
}

static void unregister_watcher(struct stc_watcher *watcher) {
  struct stc_watcher *previous = nullptr;
  struct stc_watcher *current = scheduler()->watchers;
  while (current != nullptr) {
    if (current == watcher) {
      if (previous == nullptr) {
        scheduler()->watchers = watcher->registered;
      } else {
        previous->registered = watcher->registered;
      }
      watcher->registered = nullptr;
      scheduler()->watcher_count--;
      return;
    }
    previous = current;
    current = current->registered;
  }
  unreachable();
}

struct stc_watcher *stc_watch(intptr_t descriptor, unsigned readiness,
                              void (*function)(unsigned readiness, void *argument),
                              void (*cleanup)(void *argument), void *argument) {
  if (!scheduler()->initialized || function == nullptr) {
    unreachable();
  }
  require_readiness(readiness);
  if (scheduler()->watcher_count == UINT32_MAX || find_watcher(descriptor) != nullptr) {
    return nullptr;
  }
  struct stc_watcher *watcher = malloc(sizeof(*watcher));
  if (watcher == nullptr) {
    return nullptr;
  }
  watcher->ready.kind = ready_watcher;
  watcher->ready.next = nullptr;
  watcher->source.timer = false;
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
  struct watch_request request = {
      .source = &watcher->source,
      .descriptor = descriptor,
      .readiness = readiness,
  };
  if (add_watch(&scheduler()->platform, &request) != 0) {
    free(watcher);
    return nullptr;
  }
  watcher->registered = scheduler()->watchers;
  scheduler()->watchers = watcher;
  scheduler()->watcher_count++;
  return watcher;
}

void stc_modify(struct stc_watcher *watcher, unsigned readiness) {
  if (!scheduler()->initialized || watcher == nullptr || watcher->cleaning) {
    unreachable();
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
  struct watch_request request = {
      .source = &watcher->source,
      .descriptor = watcher->descriptor,
      .readiness = readiness,
  };
  modify_watch(&scheduler()->platform, &request);
  watcher->silenced = false;
}

void stc_unwatch(struct stc_watcher *watcher) {
  if (!scheduler()->initialized || watcher == nullptr || watcher->cleaning) {
    unreachable();
  }
  watcher->cleaning = true;
  if (watcher->queued) {
    remove_ready(&watcher->ready);
    watcher->queued = false;
  }
  remove_watch(&scheduler()->platform, watcher->descriptor);
  unregister_watcher(watcher);
  void (*cleanup)(void *) = watcher->cleanup;
  void *argument = watcher->argument;
  if (cleanup != nullptr) {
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
    if (watcher == nullptr) {
      continue;
    }
    if (watcher->queued) {
      other->occurred |= watcher->pending;
    }
    other->watcher = nullptr;
    stc_unwatch(watcher);
  }
  enqueue_coroutine(park->coroutine);
}

static void cancel_park(struct stc_coroutine *coroutine) {
  struct io_park *park = coroutine->park;
  if (park == nullptr) {
    return;
  }
  coroutine->park = nullptr;
  unlink_parked(coroutine);
  for (size_t index = 0; index < park->count; index++) {
    struct stc_watcher *watcher = park->slots[index].watcher;
    park->slots[index].watcher = nullptr;
    if (watcher != nullptr) {
      stc_unwatch(watcher);
    }
  }
  free(park->slots);
  free(park);
}

static struct stc_coroutine *require_current() {
  struct stc_coroutine *self = scheduler()->current;
  if (self == nullptr || scheduler()->running_defers) {
    unreachable();
  }
  return self;
}

static struct io_park *create_park(size_t count) {
  struct stc_coroutine *self = require_current();
  struct io_park *park = calloc(1, sizeof(*park));
  if (park == nullptr) {
    return nullptr;
  }
  park->slots = calloc(count, sizeof(*park->slots));
  if (park->slots == nullptr) {
    free(park);
    return nullptr;
  }
  park->coroutine = self;
  park->count = count;
  for (size_t index = 0; index < count; index++) {
    park->slots[index].park = park;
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
  bool ready = self->park != nullptr && self->park->resumed;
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
  if (deadline == nullptr) {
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
  if (self == nullptr || scheduler()->running_defers || coroutine == nullptr || coroutine == self) {
    unreachable();
  }
  self->joining = coroutine;
  self->join_next = nullptr;
  struct stc_coroutine **link = &coroutine->join_head;
  while (*link != nullptr) {
    link = &(*link)->join_next;
  }
  *link = self;
  if (scheduler()->join_count == UINT32_MAX) {
    unreachable();
  }
  scheduler()->join_count++;
  if (deadline != nullptr && arm_park_deadline(self, deadline) != 0) {
    unlink_joiner(self);
    return -1;
  }
  yield_to_scheduler();
  if (wait_canceled(self) != 0) {
    self->timed_out = false;
    clear_wait_deadline(self);
    if (self->joining != nullptr) {
      unlink_joiner(self);
    }
    return -1;
  }
  if (self->joining == nullptr) {
    self->timed_out = false;
    clear_wait_deadline(self);
    return 0;
  }
  bool timed_out = self->timed_out;
  self->timed_out = false;
  clear_wait_deadline(self);
  if (!timed_out) {
    unreachable();
  }
  unlink_joiner(self);
  errno = ETIMEDOUT;
  return -1;
}

int stc_join_for(struct stc_coroutine *coroutine, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  struct stc_coroutine *self = scheduler()->current;
  if (self == nullptr || scheduler()->running_defers || coroutine == nullptr || coroutine == self) {
    unreachable();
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
  if (park == nullptr) {
    return -1;
  }
  park->slots[0].watcher = stc_watch(descriptor, readiness, resume_io, nullptr, &park->slots[0]);
  if (park->slots[0].watcher == nullptr) {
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
  if (length > 0 && buffer == nullptr) {
    unreachable();
  }
  return await_read(descriptor, buffer, length, nullptr);
}

intptr_t stc_yield_read_for(intptr_t descriptor, void *buffer, size_t length,
                            uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (length > 0 && buffer == nullptr) {
    unreachable();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return await_read(descriptor, buffer, length, &deadline);
}

intptr_t stc_yield_write(intptr_t descriptor, const void *buffer, size_t length) {
  require_current();
  if (length > 0 && buffer == nullptr) {
    unreachable();
  }
  return await_write(descriptor, buffer, length, nullptr);
}

intptr_t stc_yield_write_for(intptr_t descriptor, const void *buffer, size_t length,
                             uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (length > 0 && buffer == nullptr) {
    unreachable();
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
  return await_accept(descriptor, nullptr);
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
  if (address == nullptr || length == 0) {
    unreachable();
  }
  if (wait_canceled(scheduler()->current) != 0 || enable_nonblocking(descriptor) != 0) {
    return -1;
  }
  int started = transfer_connect(descriptor, address, length);
  if (started == 0) {
    return 0;
  }
  if (started < 0 || park_for(descriptor, stc_writable, nullptr) != 0) {
    return -1;
  }
  return transfer_connected(descriptor);
}

int stc_yield_connect_for(intptr_t descriptor, const void *address, size_t length,
                          uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (address == nullptr || length == 0) {
    unreachable();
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
  if (polls == nullptr || count > INT_MAX) {
    unreachable();
  }
  for (size_t index = 0; index < count; index++) {
    require_readiness(polls[index].readiness);
    polls[index].occurred = 0;
  }
  struct io_park *park = create_park(count);
  if (park == nullptr) {
    return -1;
  }
  for (size_t index = 0; index < count; index++) {
    park->slots[index].watcher = stc_watch(polls[index].descriptor, polls[index].readiness,
                                           resume_io, nullptr, &park->slots[index]);
    if (park->slots[index].watcher == nullptr) {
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
  return await_poll(polls, count, nullptr);
}

int stc_yield_poll_for(struct stc_poll *polls, size_t count, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return await_poll(polls, count, &deadline);
}

struct timer_request {
  uint64_t nanoseconds;
  uint64_t interval;
  void (*function)(void *);
  void (*cleanup)(void *);
  void *argument;
};

static struct stc_timer *schedule(const struct timer_request *request) {
  if (!scheduler()->initialized || scheduler()->running_defers || request == nullptr ||
      request->function == nullptr) {
    unreachable();
  }
  uint64_t now = monotonic_now();
  if (request->nanoseconds > UINT64_MAX - now) {
    return nullptr;
  }
  struct stc_timer *timer = calloc(1, sizeof(*timer));
  if (timer == nullptr) {
    return nullptr;
  }
  timer->ready.kind = ready_timer;
  timer->function = request->function;
  timer->cleanup = request->cleanup;
  timer->argument = request->argument;
  timer->interval = request->interval;
  timer->deadline = now + request->nanoseconds;
  if (timer_insert(timer) != 0) {
    free(timer);
    return nullptr;
  }
  if (timer->index == 1) {
    rearm_timer();
  }
  return timer;
}

struct stc_timer *stc_after(uint64_t nanoseconds, void (*function)(void *argument),
                            void (*cleanup)(void *argument), void *argument) {
  struct timer_request request = {
      .nanoseconds = nanoseconds,
      .function = function,
      .cleanup = cleanup,
      .argument = argument,
  };
  return schedule(&request);
}

struct stc_timer *stc_every(uint64_t nanoseconds, void (*function)(void *argument),
                            void (*cleanup)(void *argument), void *argument) {
  if (nanoseconds == 0) {
    unreachable();
  }
  struct timer_request request = {
      .nanoseconds = nanoseconds,
      .interval = nanoseconds,
      .function = function,
      .cleanup = cleanup,
      .argument = argument,
  };
  return schedule(&request);
}

void stc_untimer(struct stc_timer *timer) {
  if (!scheduler()->initialized || timer == nullptr || timer->cleaning) {
    unreachable();
  }
  timer->cleaning = true;
  if (timer->queued) {
    remove_ready(&timer->ready);
    timer->queued = false;
  }
  if (timer->index != 0) {
    bool root = timer->index == 1;
    timer_remove(timer);
    if (root) {
      rearm_timer();
    }
  }
  void (*cleanup)(void *) = timer->cleanup;
  void *argument = timer->argument;
  if (cleanup != nullptr) {
    cleanup(argument);
  }
  if (timer != scheduler()->firing) {
    free(timer);
  }
}

static void run_timer(struct stc_timer *timer) {
  timer->queued = false;
  if (timer->interval != 0) {
    uint64_t now = monotonic_now();
    if (now > UINT64_MAX - timer->interval) {
      stc_untimer(timer);
      return;
    }
    timer->deadline = now + timer->interval;
    if (timer_insert(timer) != 0) {
      stc_untimer(timer);
      return;
    }
    if (timer->index == 1) {
      rearm_timer();
    }
  }
  scheduler()->firing = timer;
  timer->function(timer->argument);
  struct stc_timer *done = scheduler()->firing;
  scheduler()->firing = nullptr;
  if (done->cleaning) {
    free(done);
    return;
  }
  if (done->interval == 0) {
    stc_untimer(done);
  }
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
  coroutine->queue_next = nullptr;
  while (*head != nullptr) {
    head = &(*head)->queue_next;
  }
  *head = coroutine;
}

static struct stc_coroutine *take_waiter(struct stc_coroutine **head) {
  struct stc_coroutine *coroutine = *head;
  *head = coroutine->queue_next;
  coroutine->queue_next = nullptr;
  coroutine->queue_wait = nullptr;
  if (scheduler()->queue_count == 0) {
    unreachable();
  }
  scheduler()->queue_count--;
  clear_wait_deadline(coroutine);
  return coroutine;
}

static void leave_queue(struct stc_coroutine *coroutine) {
  struct stc_queue *queue = coroutine->queue_wait;
  if (queue == nullptr) {
    return;
  }
  struct stc_coroutine **link = coroutine->pushing ? &queue->pushers : &queue->pullers;
  while (*link != nullptr) {
    if (*link == coroutine) {
      *link = coroutine->queue_next;
      coroutine->queue_next = nullptr;
      coroutine->queue_wait = nullptr;
      if (scheduler()->queue_count == 0) {
        unreachable();
      }
      scheduler()->queue_count--;
      clear_wait_deadline(coroutine);
      return;
    }
    link = &(*link)->queue_next;
  }
  unreachable();
}

static void cancel_queue_waits() {
  struct stc_queue *queue = scheduler()->queues;
  while (queue != nullptr) {
    while (queue->pushers != nullptr) {
      struct stc_coroutine *coroutine = take_waiter(&queue->pushers);
      coroutine->accepted = false;
      coroutine->canceled = true;
      enqueue_coroutine(coroutine);
    }
    while (queue->pullers != nullptr) {
      struct stc_coroutine *coroutine = take_waiter(&queue->pullers);
      coroutine->accepted = false;
      coroutine->canceled = true;
      enqueue_coroutine(coroutine);
    }
    queue = queue->next;
  }
}

static void release_waiters(struct stc_coroutine **head) {
  while (*head != nullptr) {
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
  if (queue->pushers == nullptr || !room_for_another(queue)) {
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
  if (slots == nullptr) {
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
  if (queue->pullers == nullptr) {
    return false;
  }
  if (queue->count != 0) {
    unreachable();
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
    unreachable();
  }
  self->queue_wait = queue;
  self->queue_value = value;
  self->pushing = pushing;
  self->accepted = false;
  append_waiter(pushing ? &queue->pushers : &queue->pullers, self);
  scheduler()->queue_count++;
  if (deadline != nullptr && arm_park_deadline(self, deadline) != 0) {
    leave_queue(self);
    return -1;
  }
  yield_to_scheduler();
  return 0;
}

struct stc_queue *stc_queue() {
  if (!scheduler()->initialized || scheduler()->running_defers) {
    unreachable();
  }
  struct stc_queue *queue = calloc(1, sizeof(*queue));
  if (queue == nullptr) {
    return nullptr;
  }
  queue->next = scheduler()->queues;
  scheduler()->queues = queue;
  return queue;
}

static int push_until(struct stc_queue *queue, void *value, const uint64_t *deadline) {
  struct stc_coroutine *self = require_current();
  if (queue == nullptr) {
    unreachable();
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
  return push_until(queue, value, nullptr);
}

int stc_push_for(struct stc_queue *queue, void *value, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (queue == nullptr) {
    unreachable();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return push_until(queue, value, &deadline);
}

static int pull_until(struct stc_queue *queue, void **value, const uint64_t *deadline) {
  struct stc_coroutine *self = require_current();
  if (queue == nullptr || value == nullptr) {
    unreachable();
  }
  for (;;) {
    if (queue->count > 0) {
      *value = take_stored(queue);
      self->timed_out = false;
      wake_next_pusher(queue);
      return 0;
    }
    if (queue->pushers != nullptr) {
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
    if (park_on_queue(queue, self, false, nullptr, deadline) != 0) {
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
  return pull_until(queue, value, nullptr);
}

int stc_pull_for(struct stc_queue *queue, void **value, uint64_t nanoseconds) {
  uint64_t deadline = 0;
  require_current();
  if (queue == nullptr || value == nullptr) {
    unreachable();
  }
  if (absolute_deadline(nanoseconds, &deadline) != 0) {
    return -1;
  }
  return pull_until(queue, value, &deadline);
}

void stc_limit(struct stc_queue *queue, size_t count) {
  if (!scheduler()->initialized || scheduler()->running_defers || queue == nullptr) {
    unreachable();
  }
  queue->limited = true;
  queue->limit = count;
  wake_next_pusher(queue);
}

void stc_unlimit(struct stc_queue *queue) {
  if (!scheduler()->initialized || scheduler()->running_defers || queue == nullptr) {
    unreachable();
  }
  queue->limited = false;
  wake_next_pusher(queue);
}

void stc_close(struct stc_queue *queue) {
  if (!scheduler()->initialized || scheduler()->running_defers || queue == nullptr) {
    unreachable();
  }
  queue->closed = true;
  release_waiters(&queue->pushers);
  if (queue->count == 0) {
    release_waiters(&queue->pullers);
  }
}

void stc_discard(struct stc_queue *queue) {
  if (!scheduler()->initialized || queue == nullptr || queue->pushers != nullptr ||
      queue->pullers != nullptr) {
    unreachable();
  }
  struct stc_queue **link = &scheduler()->queues;
  while (*link != nullptr) {
    if (*link == queue) {
      *link = queue->next;
      free((void *)queue->slots);
      free(queue);
      return;
    }
    link = &(*link)->next;
  }
  unreachable();
}

static void kill_from_scheduler(struct stc_coroutine *coroutine) {
  unsigned char *top = coroutine->stack;
  prepare_coroutine(coroutine, top + coroutine->stack_size, enter_cleanup);
  scheduler()->resumer = nullptr;
  scheduler()->current = coroutine;
  note_stack_switch(&scheduler()->fake_stack, coroutine->stack, coroutine->stack_size);
  swap_from_scheduler(coroutine);
  resume_stack_tracking(scheduler()->fake_stack);
  scheduler()->current = nullptr;
  scheduler()->resumer = nullptr;
  detach_join(coroutine);
  destroy_coroutine(coroutine);
}

static void reap_condemned() {
  while (scheduler()->condemned_head != nullptr) {
    struct stc_coroutine *coroutine = scheduler()->condemned_head;
    scheduler()->condemned_head = coroutine->condemned_next;
    coroutine->condemned_next = nullptr;
    kill_from_scheduler(coroutine);
  }
}

static bool run_can_return() {
  if (scheduler()->condemned_head != nullptr) {
    unreachable();
  }
  if (scheduler()->sleep_count != 0 || scheduler()->watcher_count != 0 ||
      scheduler()->timer_count != 0) {
    return false;
  }
  if (scheduler()->join_count != 0 || scheduler()->queue_count != 0) {
    unreachable();
  }
  return true;
}

void stc_run() {
  if (!scheduler()->initialized || scheduler()->current != nullptr) {
    unreachable();
  }
  scheduler()->running = true;
  scheduler()->stopping = false;
  for (;;) {
    reap_condemned();
    if (scheduler()->sleep_count > 0 || scheduler()->watcher_count > 0 ||
        scheduler()->timer_count > 0) {
      if (scheduler()->ready_head == nullptr) {
        accept_blocked();
      } else {
        accept_polled();
      }
    }
    struct ready *next = dequeue_ready();
    if (next == nullptr) {
      if (run_can_return()) {
        break;
      }
      continue;
    }
    if (next->kind == ready_coroutine) {
      struct stc_coroutine *coroutine = (struct stc_coroutine *)next;
      coroutine->listed = false;
      switch_from_scheduler(coroutine);
      if (coroutine->finished) {
        destroy_coroutine(coroutine);
      }
      continue;
    }
    if (next->kind == ready_timer) {
      run_timer((struct stc_timer *)next);
      continue;
    }
    struct stc_watcher *watcher = (struct stc_watcher *)next;
    unsigned readiness = watcher->pending;
    watcher->pending = 0;
    watcher->queued = false;
    watcher->function(readiness, watcher->argument);
  }
  scheduler()->running = false;
  scheduler()->stopping = false;
}
