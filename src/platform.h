#ifndef STC_PLATFORM_H
#define STC_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

enum { nanoseconds_per_second = 1000000000 };

struct wait_source {
  bool timer;
};

#ifdef _WIN32
struct switch_context {
  alignas(16) CONTEXT registers;
  volatile bool captured;
};

struct platform_state {
  struct wait_source timer_source;
  HANDLE timer;
  bool timer_armed;
};
#else
struct switch_context {
  void *stack_pointer;
};

struct platform_state {
  struct wait_source timer_source;
  int wait_fd;
#ifdef __linux__
  int timer_fd;
#endif
  bool timer_armed;
};
#endif

#ifndef _WIN32
void swap_stacks(void **origin, void **target);
void *prepare_entry(void *stack_top, void (*entry)());
#endif

int open_platform(struct platform_state *platform);
uint64_t monotonic_now();
int arm_timer(struct platform_state *platform, uint64_t deadline);
void disarm_timer(struct platform_state *platform);
void clear_timer(struct platform_state *platform);
bool wait_until_timer(struct platform_state *platform);
bool poll_timer(struct platform_state *platform);

size_t page_size();
void *create_stack(size_t mapping_size);
void release_stack(void *mapping, size_t mapping_size);
int read_stack_limit(size_t *limit);
int read_scheduler_stack(void **low, size_t *size);

void prepare_context(struct switch_context *context, void *stack_top, void (*entry)());
void swap_context(struct switch_context *origin, struct switch_context *target, void *stack,
                  size_t stack_size);

#endif
