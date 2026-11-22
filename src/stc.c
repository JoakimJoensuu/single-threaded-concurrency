#include "stc.h"

#include "platform.h"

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

struct stc_coroutine {
  void (*function)(void *);
  void *argument;
  struct switch_context context;
  void *mapping;
  size_t mapping_size;
  void *stack;
  size_t stack_size;
  struct stc_coroutine *next;
  struct deferral *deferrals;
  void *fake_stack;
  uint64_t deadline;
  uint32_t sleep_index;
  bool entered;
  bool finished;
};

struct scheduler {
  struct stc_coroutine *ready_head;
  struct stc_coroutine *ready_tail;
  struct stc_coroutine *current;
  struct switch_context context;
  void *stack;
  size_t stack_size;
  void *fake_stack;
  struct stc_coroutine *resumer;
  struct stc_coroutine **sleep_heap;
  struct platform_state platform;
  size_t stack_limit;
  uint32_t sleep_count;
  uint32_t sleep_capacity;
  bool running_defers;
  bool initialized;
};

static struct scheduler *scheduler() {
  static struct scheduler state;
  return &state;
}

static void enter_coroutine();

static void enqueue_ready(struct stc_coroutine *coroutine) {
  coroutine->next = nullptr;
  if (scheduler()->ready_tail == nullptr) {
    scheduler()->ready_head = coroutine;
    scheduler()->ready_tail = coroutine;
    return;
  }
  scheduler()->ready_tail->next = coroutine;
  scheduler()->ready_tail = coroutine;
}

static struct stc_coroutine *dequeue_ready() {
  struct stc_coroutine *coroutine = scheduler()->ready_head;
  if (coroutine == nullptr) {
    return nullptr;
  }
  scheduler()->ready_head = coroutine->next;
  coroutine->next = nullptr;
  if (scheduler()->ready_head == nullptr) {
    scheduler()->ready_tail = nullptr;
  }
  return coroutine;
}

static void free_deferrals(struct stc_coroutine *coroutine) {
  while (coroutine->deferrals != nullptr) {
    struct deferral *deferral = coroutine->deferrals;
    coroutine->deferrals = deferral->next;
    free(deferral);
  }
}

static void destroy_coroutine(struct stc_coroutine *coroutine) {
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

[[noreturn]] static void finish_to_scheduler() {
  struct stc_coroutine *self = scheduler()->current;
  self->finished = true;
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
  note_stack_switch(nullptr, killer->stack, killer->stack_size);
  scheduler()->current = killer;
  scheduler()->resumer = nullptr;
  swap_between(self, killer);
  unreachable();
}

static void remove_from_ready(struct stc_coroutine *coroutine) {
  struct stc_coroutine *previous = nullptr;
  struct stc_coroutine *queued = scheduler()->ready_head;
  while (queued != nullptr) {
    if (queued == coroutine) {
      if (previous == nullptr) {
        scheduler()->ready_head = coroutine->next;
      } else {
        previous->next = coroutine->next;
      }
      if (scheduler()->ready_tail == coroutine) {
        scheduler()->ready_tail = previous;
      }
      coroutine->next = nullptr;
      return;
    }
    previous = queued;
    queued = queued->next;
  }
  unreachable();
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

static void rearm_timer() {
  if (scheduler()->sleep_count == 0) {
    disarm_timer(&scheduler()->platform);
    return;
  }
  if (arm_timer(&scheduler()->platform, scheduler()->sleep_heap[1]->deadline) != 0) {
    unreachable();
  }
}

static void wake_due() {
  uint64_t now = monotonic_now();
  while (scheduler()->sleep_count > 0 && scheduler()->sleep_heap[1]->deadline <= now) {
    enqueue_ready(sleep_pop());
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
  coroutine->next = nullptr;
  coroutine->deferrals = nullptr;
  coroutine->fake_stack = nullptr;
  coroutine->sleep_index = 0;
  coroutine->entered = false;
  coroutine->finished = false;
  enqueue_ready(coroutine);
  return coroutine;
}

void stc_yield() {
  if (scheduler()->current == nullptr || scheduler()->running_defers) {
    unreachable();
  }
  enqueue_ready(scheduler()->current);
  yield_to_scheduler();
}

int stc_sleep(uint64_t nanoseconds) {
  struct stc_coroutine *self = scheduler()->current;
  if (self == nullptr || scheduler()->running_defers) {
    unreachable();
  }
  if (nanoseconds == 0) {
    enqueue_ready(self);
    yield_to_scheduler();
    return 0;
  }
  uint64_t now = monotonic_now();
  if (now > UINT64_MAX - nanoseconds) {
    return -1;
  }
  self->deadline = now + nanoseconds;
  if (sleep_insert(self) != 0) {
    return -1;
  }
  if (self->sleep_index == 1 && arm_timer(&scheduler()->platform, self->deadline) != 0) {
    sleep_remove(self);
    return -1;
  }
  yield_to_scheduler();
  return 0;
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

void stc_kill(struct stc_coroutine *coroutine) {
  struct stc_coroutine *killer = scheduler()->current;
  if (!scheduler()->initialized || coroutine == nullptr || coroutine == killer) {
    unreachable();
  }
  if (coroutine->sleep_index != 0) {
    bool root = coroutine->sleep_index == 1;
    sleep_remove(coroutine);
    if (root) {
      rearm_timer();
    }
  } else {
    remove_from_ready(coroutine);
  }
  if (!coroutine->entered) {
    destroy_coroutine(coroutine);
    return;
  }
  if (killer == nullptr) {
    unreachable();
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
  destroy_coroutine(coroutine);
}

void stc_run() {
  if (!scheduler()->initialized || scheduler()->current != nullptr) {
    unreachable();
  }
  for (;;) {
    if (scheduler()->sleep_count > 0) {
      bool block = scheduler()->ready_head == nullptr;
      bool fired = false;
      if (block) {
        fired = wait_until_timer(&scheduler()->platform);
      } else {
        fired = poll_timer(&scheduler()->platform);
      }
      if (fired) {
        clear_timer(&scheduler()->platform);
        wake_due();
      }
    }
    struct stc_coroutine *next = dequeue_ready();
    if (next == nullptr) {
      if (scheduler()->sleep_count == 0) {
        return;
      }
      continue;
    }
    switch_from_scheduler(next);
    if (next->finished) {
      destroy_coroutine(next);
    }
  }
}
