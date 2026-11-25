#ifndef STC_PLATFORM_H
#define STC_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <Windows.h>
#endif

enum {
  nanoseconds_per_second = 1000000000,
  ready_batch_capacity   = 64,
};

struct wait_source {
  bool reserved;
};

struct watch_event {
  struct wait_source *source;
  unsigned occurred;
};

struct watch_request {
  struct wait_source *source;
  intptr_t descriptor;
  unsigned readiness;
};

#ifdef _WIN32
struct switch_context {
  _Alignas(16) CONTEXT registers;
  volatile bool captured;
};

struct platform_state {
  struct wait_source *timer_watch;
  HANDLE timer;
  bool timer_armed;
  uint64_t timer_deadline;
  struct wait_source **watch_sources;
  WSAPOLLFD *watch_polls;
  WSAEVENT *watch_events;
  uint8_t *watch_active;
  uint32_t watch_count;
  uint32_t watch_capacity;
};
#else
struct switch_context {
  void *stack_pointer;
};

struct platform_state {
#ifndef __linux__
  struct wait_source *timer_watch;
#endif
  int wait_fd;
#ifdef __linux__
  int timer_fd;
#endif
  bool timer_armed;
};
#endif

#ifndef _WIN32
void swap_stacks(void **origin, void **target);
void *prepare_entry(void *stack_top, void (*entry)(void));
#endif

int open_platform(struct platform_state *platform, struct wait_source *timer);
uint64_t monotonic_now(void);
int arm_timer(struct platform_state *platform, uint64_t deadline);
void disarm_timer(struct platform_state *platform);
void clear_timer(struct platform_state *platform);
int wait_ready(struct platform_state *platform, struct watch_event *ready, int capacity);
int poll_ready(struct platform_state *platform, struct watch_event *ready, int capacity);
int add_watch(struct platform_state *platform, const struct watch_request *request);
void modify_watch(struct platform_state *platform, const struct watch_request *request);
void silence_watch(struct platform_state *platform, intptr_t descriptor);
void remove_watch(struct platform_state *platform, intptr_t descriptor);
int enable_nonblocking(intptr_t descriptor);
bool transfer_blocked(void);
intptr_t transfer_read(intptr_t descriptor, void *buffer, size_t length);
intptr_t transfer_write(intptr_t descriptor, const void *buffer, size_t length);
intptr_t transfer_accept(intptr_t descriptor);
int transfer_connect(intptr_t descriptor, const void *address, size_t length);
int transfer_connected(intptr_t descriptor);

size_t page_size(void);
void *create_stack(size_t mapping_size);
void release_stack(void *mapping, size_t mapping_size);
int read_stack_limit(size_t *limit);
int read_scheduler_stack(void **low, size_t *size);

void prepare_context(struct switch_context *context, void *stack_top, void (*entry)(void));
void swap_context(struct switch_context *origin, struct switch_context *target, void *stack,
                  size_t stack_size);

#endif
