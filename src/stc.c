#include "stc.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#elifdef __APPLE__
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#elifdef __linux__
#include <stdio.h>
#include <sys/mman.h>
#include <sys/resource.h>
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
  bool entered;
  bool finished;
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
  size_t stack_limit;
  bool running_defers;
  bool initialized;
};

static struct scheduler *scheduler() {
  static struct scheduler state;
  return &state;
}

static void enter();

#ifndef _WIN32
void stc_switch(void **origin, void **target);
void *stc_prepare(void *stack_top, void (*entry)());
#endif

static void enqueue(struct stc_coroutine *coroutine) {
  coroutine->next = nullptr;
  if (scheduler()->ready_tail == nullptr) {
    scheduler()->ready_head = coroutine;
    scheduler()->ready_tail = coroutine;
    return;
  }
  scheduler()->ready_tail->next = coroutine;
  scheduler()->ready_tail = coroutine;
}

static struct stc_coroutine *dequeue() {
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

static void release(void *mapping, size_t mapping_size) {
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

static void destroy(struct stc_coroutine *coroutine) {
  free_deferrals(coroutine);
  release(coroutine->mapping, coroutine->mapping_size);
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
    release(mapping, mapping_size);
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
    release(mapping, mapping_size);
    return nullptr;
  }
  return mapping;
#endif
}

static void start_fiber(void **fake_stack_save, const void *bottom, size_t size) {
#ifdef __SANITIZE_ADDRESS__
  __sanitizer_start_switch_fiber(fake_stack_save, bottom, size);
#else
  (void)fake_stack_save;
  (void)bottom;
  (void)size;
#endif
}

static void finish_fiber(void *fake_stack_save) {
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

static void prepare(struct stc_coroutine *coroutine, void *stack_top, void (*entry)()) {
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

static void swap(struct stc_frame *origin, struct stc_frame *target, void *stack,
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
  swap(&scheduler()->frame, &target->frame, target->stack, target->stack_size);
}

static void swap_to_scheduler(struct stc_coroutine *self) {
  swap(&self->frame, &scheduler()->frame, scheduler()->stack, scheduler()->stack_size);
}
#elifdef __APPLE__
static int capture_stack_limit() {
  pthread_attr_t attribute;
  if (pthread_attr_init(&attribute) != 0) {
    return -1;
  }
  size_t size = 0;
  int result = pthread_attr_getstacksize(&attribute, &size);
  pthread_attr_destroy(&attribute);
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
static void prepare(struct stc_coroutine *coroutine, void *stack_top, void (*entry)()) {
  coroutine->stack_pointer = stc_prepare(stack_top, entry);
}

static void swap_from_scheduler(struct stc_coroutine *target) {
  stc_switch(&scheduler()->stack_pointer, &target->stack_pointer);
}

static void swap_to_scheduler(struct stc_coroutine *self) {
  stc_switch(&self->stack_pointer, &scheduler()->stack_pointer);
}
#endif

static void swap_between(struct stc_coroutine *origin, struct stc_coroutine *target) {
#ifdef _WIN32
  swap(&origin->frame, &target->frame, target->stack, target->stack_size);
#else
  stc_switch(&origin->stack_pointer, &target->stack_pointer);
#endif
}

static void switch_from_scheduler(struct stc_coroutine *target) {
  scheduler()->current = target;
  start_fiber(&scheduler()->fake_stack, target->stack, target->stack_size);
  swap_from_scheduler(target);
  finish_fiber(scheduler()->fake_stack);
  scheduler()->current = nullptr;
}

static void yield_to_scheduler() {
  struct stc_coroutine *self = scheduler()->current;
  start_fiber(&self->fake_stack, scheduler()->stack, scheduler()->stack_size);
  scheduler()->current = nullptr;
  swap_to_scheduler(self);
  finish_fiber(self->fake_stack);
}

[[noreturn]] static void finish_to_scheduler() {
  struct stc_coroutine *self = scheduler()->current;
  self->finished = true;
  start_fiber(nullptr, scheduler()->stack, scheduler()->stack_size);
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

static void drop_suspended_fiber(struct stc_coroutine *coroutine) {
  finish_fiber(coroutine->fake_stack);
  coroutine->fake_stack = nullptr;
  start_fiber(nullptr, coroutine->stack, coroutine->stack_size);
  finish_fiber(nullptr);
}

static void enter() {
  finish_fiber(nullptr);
  struct stc_coroutine *self = scheduler()->current;
  self->entered = true;
  self->function(self->argument);
  run_defers(self);
  finish_to_scheduler();
}

[[noreturn]] static void enter_cleanup() {
  struct stc_coroutine *self = scheduler()->current;
  struct stc_coroutine *killer = scheduler()->resumer;
  drop_suspended_fiber(self);
  run_defers(self);
  start_fiber(nullptr, killer->stack, killer->stack_size);
  scheduler()->current = killer;
  scheduler()->resumer = nullptr;
  swap_between(self, killer);
  unreachable();
}

static void detach(struct stc_coroutine *coroutine) {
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

int stc_initialize() {
  if (scheduler()->initialized) {
    unreachable();
  }
  if (capture_scheduler_stack() != 0 || capture_stack_limit() != 0) {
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
    release(mapping, mapping_size);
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
  prepare(coroutine, stack + usable, enter);
  coroutine->next = nullptr;
  coroutine->deferrals = nullptr;
  coroutine->fake_stack = nullptr;
  coroutine->entered = false;
  coroutine->finished = false;
  enqueue(coroutine);
  return coroutine;
}

void stc_yield() {
  if (scheduler()->current == nullptr || scheduler()->running_defers) {
    unreachable();
  }
  enqueue(scheduler()->current);
  yield_to_scheduler();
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
  detach(coroutine);
  if (!coroutine->entered) {
    destroy(coroutine);
    return;
  }
  if (killer == nullptr) {
    unreachable();
  }
  unsigned char *top = coroutine->stack;
  prepare(coroutine, top + coroutine->stack_size, enter_cleanup);
  scheduler()->resumer = killer;
  scheduler()->current = coroutine;
  start_fiber(&killer->fake_stack, coroutine->stack, coroutine->stack_size);
  swap_between(killer, coroutine);
  finish_fiber(killer->fake_stack);
  scheduler()->current = killer;
  scheduler()->resumer = nullptr;
  destroy(coroutine);
}

void stc_run() {
  if (!scheduler()->initialized || scheduler()->current != nullptr) {
    unreachable();
  }
  for (;;) {
    struct stc_coroutine *next = dequeue();
    if (next == nullptr) {
      return;
    }
    switch_from_scheduler(next);
    if (next->finished) {
      destroy(next);
    }
  }
}
