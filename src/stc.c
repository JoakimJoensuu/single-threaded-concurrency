#include "stc.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#elifdef __APPLE__
#include <pthread.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <unistd.h>
#elifdef __linux__
#include <asm-generic/errno-base.h>
#include <bits/time.h>
#include <bits/types/struct_itimerspec.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include <unistd.h>
#else
#error stc supports Linux, macOS, and Windows
#endif

#ifndef _WIN32
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/common_interface_defs.h>
#endif

#ifdef __linux__
enum : size_t { default_stack_size = 2 * 1024 * 1024 };
enum { map_line_length = 256, hexadecimal = 16 };
#endif

#ifdef _WIN32
struct stc_frame {
  alignas(16) CONTEXT context;
  volatile bool captured;
};
#endif

struct deferral {
  void (*function)(void *);
  void *argument;
  struct deferral *next;
};

struct stc_coroutine {
  void (*function)(void *);
  void *argument;
#ifdef _WIN32
  struct stc_frame frame;
#else
  void *stack_pointer;
#endif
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

struct wait_source {
  bool timer;
};

struct scheduler {
  struct stc_coroutine *ready_head;
  struct stc_coroutine *ready_tail;
  struct stc_coroutine *current;
#ifdef _WIN32
  struct stc_frame frame;
#else
  void *stack_pointer;
#endif
  void *stack;
  size_t stack_size;
  void *fake_stack;
  struct stc_coroutine *resumer;
  struct stc_coroutine **sleep_heap;
  struct wait_source timer_source;
  size_t stack_limit;
  uint32_t sleep_count;
  uint32_t sleep_capacity;
  bool running_defers;
  bool timer_armed;
  bool initialized;
#ifdef _WIN32
  HANDLE timer;
#else
  int wait_fd;
#ifdef __linux__
  int timer_fd;
#endif
#endif
};

static struct scheduler *scheduler() {
  static struct scheduler state;
  return &state;
}

static void enter_coroutine();

#ifndef _WIN32
void stc_swap_stacks(void **origin, void **target);
void *stc_prepare_entry(void *stack_top, void (*entry)());
#endif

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

static void release_mapping(void *mapping, size_t mapping_size) {
#ifdef _WIN32
  (void)mapping_size;
  if (VirtualFree(mapping, 0, MEM_RELEASE) == 0) {
    unreachable();
  }
#else
  if (munmap(mapping, mapping_size) != 0) {
    unreachable();
  }
#endif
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
  release_mapping(coroutine->mapping, coroutine->mapping_size);
  free(coroutine);
}

static size_t system_page_size() {
#ifdef _WIN32
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwPageSize;
#else
  long value = sysconf(_SC_PAGESIZE);
  if (value <= 0) {
    return 0;
  }
  return (size_t)value;
#endif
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

static void *create_mapping(size_t mapping_size) {
  size_t page = system_page_size();
  if (page == 0 || mapping_size < page) {
    return nullptr;
  }
#ifdef _WIN32
  void *mapping = VirtualAlloc(nullptr, mapping_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (mapping == nullptr) {
    return nullptr;
  }
  DWORD previous = 0;
  if (VirtualProtect(mapping, page, PAGE_NOACCESS, &previous) == 0) {
    release_mapping(mapping, mapping_size);
    return nullptr;
  }
  return mapping;
#else
  void *mapping =
      mmap(nullptr, mapping_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    return nullptr;
  }
  if (mprotect(mapping, page, PROT_NONE) != 0) {
    release_mapping(mapping, mapping_size);
    return nullptr;
  }
  return mapping;
#endif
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

#if defined(_WIN32) || defined(__linux__)
static void *address_from(uintptr_t value) {
  uintptr_t bits = value;
  void *address = nullptr;
  memcpy((void *)&address, (const void *)&bits, sizeof address);
  return address;
}
#endif

#ifdef _WIN32
static int capture_stack_limit() {
  void *image = GetModuleHandleW(nullptr);
  if (image == nullptr) {
    return -1;
  }
  IMAGE_DOS_HEADER dos;
  memcpy(&dos, image, sizeof dos);
  if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
    return -1;
  }
  unsigned char *base = image;
  IMAGE_NT_HEADERS headers;
  memcpy(&headers, base + (size_t)dos.e_lfanew, sizeof headers);
  if (headers.Signature != IMAGE_NT_SIGNATURE || headers.OptionalHeader.SizeOfStackReserve == 0) {
    return -1;
  }
  scheduler()->stack_limit = headers.OptionalHeader.SizeOfStackReserve;
  return 0;
}

static int capture_scheduler_stack() {
  ULONG_PTR low = 0;
  ULONG_PTR high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  if (high <= low) {
    return -1;
  }
  scheduler()->stack = address_from(low);
  scheduler()->stack_size = (size_t)(high - low);
  return 0;
}

static uintptr_t entry_bits(void (*entry)()) {
  uintptr_t bits = 0;
  memcpy(&bits, (const void *)&entry, sizeof bits);
  return bits;
}

#if defined(_M_ARM64) || defined(__aarch64__)
static void keep_teb(CONTEXT *context) {
  context->X18 = (DWORD64)NtCurrentTeb();
}
#endif

static void prepare_coroutine(struct stc_coroutine *coroutine, void *stack_top, void (*entry)()) {
  alignas(16) CONTEXT current;
  RtlCaptureContext(&current);
  coroutine->frame.context = current;
  coroutine->frame.captured = false;
  uintptr_t top = (uintptr_t)stack_top & ~((uintptr_t)16 - 1);
#if defined(_M_ARM64) || defined(__aarch64__)
  keep_teb(&coroutine->frame.context);
  coroutine->frame.context.Sp = top;
  coroutine->frame.context.Pc = (DWORD64)entry_bits(entry);
  coroutine->frame.context.Lr = 0;
#elif defined(_M_X64) || defined(__x86_64__)
  top -= sizeof(void *);
  coroutine->frame.context.Rsp = top;
  coroutine->frame.context.Rip = (DWORD64)entry_bits(entry);
#else
#error stc supports Windows x64 and arm64
#endif
}

static void swap_contexts(struct stc_frame *origin, struct stc_frame *target, void *stack,
                          size_t stack_size) {
  RtlCaptureContext(&origin->context);
#if defined(_M_ARM64) || defined(__aarch64__)
  keep_teb(&origin->context);
  keep_teb(&target->context);
#endif
  if (!origin->captured) {
    origin->captured = true;
#if defined(_M_ARM64) || defined(__aarch64__)
    unsigned char *low = stack;
    struct _TEB *teb = NtCurrentTeb();
    NT_TIB *tib = nullptr;
    memcpy(&tib, &teb, sizeof tib);
    tib->StackLimit = low;
    tib->StackBase = low + stack_size;
#else
    (void)stack;
    (void)stack_size;
#endif
    RtlRestoreContext(&target->context, nullptr);
    unreachable();
  }
  origin->captured = false;
}

static void swap_from_scheduler(struct stc_coroutine *target) {
  swap_contexts(&scheduler()->frame, &target->frame, target->stack, target->stack_size);
}

static void swap_to_scheduler(struct stc_coroutine *self) {
  swap_contexts(&self->frame, &scheduler()->frame, scheduler()->stack, scheduler()->stack_size);
}
#elifdef __APPLE__
static int capture_stack_limit() {
  pthread_attr_t attribute;
  if (pthread_attr_init(&attribute) != 0) {
    return -1;
  }
  size_t size = 0;
  int result = pthread_attr_getstacksize(&attribute, &size);
  pthread_attr_destroy_coroutine(&attribute);
  if (result != 0 || size == 0) {
    return -1;
  }
  scheduler()->stack_limit = size;
  return 0;
}

static int capture_scheduler_stack() {
  void *high = pthread_get_stackaddr_np(pthread_self());
  size_t size = pthread_get_stacksize_np(pthread_self());
  if (high == nullptr || size == 0) {
    return -1;
  }
  unsigned char *top = high;
  scheduler()->stack = top - size;
  scheduler()->stack_size = size;
  return 0;
}
#elifdef __linux__
static int capture_stack_limit() {
  struct rlimit limit;
  if (getrlimit(RLIMIT_STACK, &limit) != 0) {
    return -1;
  }
  if (limit.rlim_cur == RLIM_INFINITY) {
    scheduler()->stack_limit = default_stack_size;
    return 0;
  }
  scheduler()->stack_limit = limit.rlim_cur;
  return 0;
}

static int capture_scheduler_stack() {
  FILE *maps = fopen("/proc/self/maps", "re");
  if (maps == nullptr) {
    return -1;
  }

  bool found = false;
  char line[map_line_length];
  while (fgets(line, map_line_length, maps) != nullptr) {
    errno = 0;
    char *end = nullptr;
    unsigned long low = strtoul(line, &end, hexadecimal);
    if (end == line || *end != '-' || errno != 0) {
      continue;
    }
    char *high_start = end + 1;
    errno = 0;
    unsigned long high = strtoul(high_start, &end, hexadecimal);
    size_t length = strlen(line);
    if (end == high_start || errno != 0 || high <= low) {
      continue;
    }
    if (length > 0 && line[length - 1] == '\n') {
      line[length - 1] = '\0';
      length--;
    }
    size_t mark_length = sizeof "[stack]" - 1;
    if (length < mark_length || strcmp(line + (length - mark_length), "[stack]") != 0) {
      continue;
    }
    scheduler()->stack = address_from(low);
    scheduler()->stack_size = high - low;
    found = true;
    break;
  }

  if (fclose(maps) != 0 || !found) {
    return -1;
  }
  return 0;
}
#endif

#ifndef _WIN32
static void prepare_coroutine(struct stc_coroutine *coroutine, void *stack_top, void (*entry)()) {
  coroutine->stack_pointer = stc_prepare_entry(stack_top, entry);
}

static void swap_from_scheduler(struct stc_coroutine *target) {
  stc_swap_stacks(&scheduler()->stack_pointer, &target->stack_pointer);
}

static void swap_to_scheduler(struct stc_coroutine *self) {
  stc_swap_stacks(&self->stack_pointer, &scheduler()->stack_pointer);
}
#endif

static void swap_between(struct stc_coroutine *origin, struct stc_coroutine *target) {
#ifdef _WIN32
  swap_contexts(&origin->frame, &target->frame, target->stack, target->stack_size);
#else
  stc_swap_stacks(&origin->stack_pointer, &target->stack_pointer);
#endif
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

enum {
  initial_sleep_capacity = 8,
  nanoseconds_per_second = 1000000000,
};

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

static uint64_t monotonic_now() {
#ifdef _WIN32
  static LARGE_INTEGER frequency;
  static bool ready = false;
  if (!ready) {
    QueryPerformanceFrequency(&frequency);
    ready = true;
  }
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  uint64_t ticks = (uint64_t)counter.QuadPart;
  uint64_t per_second = (uint64_t)frequency.QuadPart;
  uint64_t whole = ticks / per_second;
  uint64_t remainder = ticks % per_second;
  return whole * 1000000000ULL + remainder * 1000000000ULL / per_second;
#else
  struct timespec time;
  if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
    unreachable();
  }
  return ((uint64_t)time.tv_sec * nanoseconds_per_second) + (uint64_t)time.tv_nsec;
#endif
}

static int arm_timer(uint64_t deadline) {
#ifdef _WIN32
  uint64_t now = monotonic_now();
  uint64_t remaining = deadline > now ? deadline - now : 1;
  uint64_t hundred_nanoseconds = remaining / 100;
  if (hundred_nanoseconds == 0) {
    hundred_nanoseconds = 1;
  }
  LARGE_INTEGER due;
  due.QuadPart = -(LONGLONG)hundred_nanoseconds;
  if (SetWaitableTimer(scheduler()->timer, &due, 0, nullptr, nullptr, FALSE) == 0) {
    return -1;
  }
#elifdef __linux__
  struct itimerspec specification = {0};
  specification.it_value.tv_sec = (time_t)(deadline / nanoseconds_per_second);
  specification.it_value.tv_nsec = (long)(deadline % nanoseconds_per_second);
  if (timerfd_settime(scheduler()->timer_fd, TFD_TIMER_ABSTIME, &specification, nullptr) != 0) {
    return -1;
  }
#elifdef __APPLE__
  uint64_t now = monotonic_now();
  uint64_t remaining = deadline > now ? deadline - now : 1;
  struct kevent change;
  EV_SET(&change, 1, EVFILT_TIMER, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_NSECONDS,
         (intptr_t)remaining, &scheduler()->timer_source);
  if (kevent(scheduler()->wait_fd, &change, 1, nullptr, 0, nullptr) == -1) {
    return -1;
  }
#endif
  scheduler()->timer_armed = true;
  return 0;
}

static void disarm_timer() {
  if (!scheduler()->timer_armed) {
    return;
  }
#ifdef _WIN32
  if (CancelWaitableTimer(scheduler()->timer) == 0) {
    unreachable();
  }
#elifdef __linux__
  struct itimerspec specification = {0};
  if (timerfd_settime(scheduler()->timer_fd, 0, &specification, nullptr) != 0) {
    unreachable();
  }
#elifdef __APPLE__
  struct kevent change;
  EV_SET(&change, 1, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
  if (kevent(scheduler()->wait_fd, &change, 1, nullptr, 0, nullptr) == -1 && errno != ENOENT) {
    unreachable();
  }
#endif
  scheduler()->timer_armed = false;
}

static void rearm_timer() {
  if (scheduler()->sleep_count == 0) {
    disarm_timer();
    return;
  }
  if (arm_timer(scheduler()->sleep_heap[1]->deadline) != 0) {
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

static void clear_timer() {
#ifdef __linux__
  uint64_t expirations = 0;
  ssize_t result = read(scheduler()->timer_fd, &expirations, sizeof expirations);
  if (result < 0 && errno != EAGAIN) {
    unreachable();
  }
#else
  scheduler()->timer_armed = false;
#endif
}

static bool wait_for_timer(bool block) {
#ifdef _WIN32
  DWORD result = WaitForSingleObject(scheduler()->timer, block ? INFINITE : 0);
  if (result == WAIT_TIMEOUT) {
    return false;
  }
  if (result != WAIT_OBJECT_0) {
    unreachable();
  }
  return true;
#else
  for (;;) {
#ifdef __linux__
    struct epoll_event event;
    int ready = epoll_wait(scheduler()->wait_fd, &event, 1, block ? -1 : 0);
#elifdef __APPLE__
    struct kevent event;
    struct timespec immediate = {0};
    int ready = kevent(scheduler()->wait_fd, nullptr, 0, &event, 1, block ? nullptr : &immediate);
#endif
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      unreachable();
    }
    if (ready == 0) {
      return false;
    }
#ifdef __linux__
    struct wait_source *source = event.data.ptr;
#elifdef __APPLE__
    struct wait_source *source = event.udata;
#endif
    if (source == nullptr || !source->timer) {
      unreachable();
    }
    return true;
  }
#endif
}

static int open_wait() {
  scheduler()->timer_source.timer = true;
#ifdef _WIN32
  DWORD flags = 0;
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
  flags = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
  scheduler()->timer =
      CreateWaitableTimerExW(nullptr, nullptr, flags, TIMER_MODIFY_STATE | SYNCHRONIZE);
  if (scheduler()->timer == nullptr) {
    return -1;
  }
  return 0;
#elifdef __linux__
  scheduler()->wait_fd = epoll_create1(EPOLL_CLOEXEC);
  scheduler()->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (scheduler()->wait_fd == -1 || scheduler()->timer_fd == -1) {
    return -1;
  }
  struct epoll_event event = {0};
  event.events = EPOLLIN;
  event.data.ptr = &scheduler()->timer_source;
  if (epoll_ctl(scheduler()->wait_fd, EPOLL_CTL_ADD, scheduler()->timer_fd, &event) != 0) {
    return -1;
  }
  return 0;
#elifdef __APPLE__
  scheduler()->wait_fd = kqueue();
  if (scheduler()->wait_fd == -1) {
    return -1;
  }
  return 0;
#endif
}

int stc_initialize() {
  if (scheduler()->initialized) {
    unreachable();
  }
  if (capture_scheduler_stack() != 0 || capture_stack_limit() != 0 || open_wait() != 0) {
    return -1;
  }
  scheduler()->initialized = true;
  return 0;
}

struct stc_coroutine *stc_submit(void (*function)(void *), void *argument) {
  if (!scheduler()->initialized || function == nullptr || scheduler()->running_defers) {
    unreachable();
  }

  size_t page = system_page_size();
  if (page == 0) {
    return nullptr;
  }
  size_t usable = align_up(scheduler()->stack_limit, page);
  if (usable == 0 || usable > SIZE_MAX - page) {
    return nullptr;
  }

  size_t mapping_size = usable + page;
  void *mapping = create_mapping(mapping_size);
  if (mapping == nullptr) {
    return nullptr;
  }

  struct stc_coroutine *coroutine = malloc(sizeof(*coroutine));
  if (coroutine == nullptr) {
    release_mapping(mapping, mapping_size);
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
  if (self->sleep_index == 1 && arm_timer(self->deadline) != 0) {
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
      if (wait_for_timer(block)) {
        clear_timer();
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
