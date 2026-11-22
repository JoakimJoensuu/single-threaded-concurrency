#include "platform.h"

#include <asm-generic/errno-base.h>
#include <bits/time.h>
#include <bits/types/struct_itimerspec.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

enum : size_t { default_stack_size = 2 * 1024 * 1024 };
enum { map_line_length = 256, hexadecimal = 16 };

static void *address_from(uintptr_t value) {
  void *address = nullptr;
  memcpy((void *)&address, (const void *)&value, sizeof address);
  return address;
}

static bool wait_for_timer(struct platform_state *platform, int timeout) {
  for (;;) {
    struct epoll_event event;
    int ready = epoll_wait(platform->wait_fd, &event, 1, timeout);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      unreachable();
    }
    if (ready == 0) {
      return false;
    }
    struct wait_source *source = event.data.ptr;
    if (source == nullptr || !source->timer) {
      unreachable();
    }
    return true;
  }
}

size_t page_size() {
  long value = sysconf(_SC_PAGESIZE);
  if (value <= 0) {
    return 0;
  }
  return (size_t)value;
}

void release_stack(void *mapping, size_t mapping_size) {
  if (munmap(mapping, mapping_size) != 0) {
    unreachable();
  }
}

void *create_stack(size_t mapping_size) {
  size_t page = page_size();
  if (page == 0 || mapping_size < page) {
    return nullptr;
  }
  void *mapping =
      mmap(nullptr, mapping_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    return nullptr;
  }
  if (mprotect(mapping, page, PROT_NONE) != 0) {
    release_stack(mapping, mapping_size);
    return nullptr;
  }
  return mapping;
}

int read_stack_limit(size_t *limit) {
  struct rlimit bounds;
  if (getrlimit(RLIMIT_STACK, &bounds) != 0) {
    return -1;
  }
  if (bounds.rlim_cur == RLIM_INFINITY) {
    *limit = default_stack_size;
    return 0;
  }
  *limit = bounds.rlim_cur;
  return 0;
}

int read_scheduler_stack(void **low, size_t *size) {
  FILE *maps = fopen("/proc/self/maps", "re");
  if (maps == nullptr) {
    return -1;
  }

  bool found = false;
  char line[map_line_length];
  while (fgets(line, map_line_length, maps) != nullptr) {
    errno = 0;
    char *end = nullptr;
    unsigned long start = strtoul(line, &end, hexadecimal);
    if (end == line || *end != '-' || errno != 0) {
      continue;
    }
    char *high_start = end + 1;
    errno = 0;
    unsigned long high = strtoul(high_start, &end, hexadecimal);
    size_t length = strlen(line);
    if (end == high_start || errno != 0 || high <= start) {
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
    *low = address_from(start);
    *size = high - start;
    found = true;
    break;
  }

  if (fclose(maps) != 0 || !found) {
    return -1;
  }
  return 0;
}

void prepare_context(struct switch_context *context, void *stack_top, void (*entry)()) {
  context->stack_pointer = prepare_entry(stack_top, entry);
}

void swap_context(struct switch_context *origin, struct switch_context *target, void *stack,
                  size_t stack_size) {
  (void)stack;
  (void)stack_size;
  swap_stacks(&origin->stack_pointer, &target->stack_pointer);
}

uint64_t monotonic_now() {
  struct timespec time;
  if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
    unreachable();
  }
  return ((uint64_t)time.tv_sec * nanoseconds_per_second) + (uint64_t)time.tv_nsec;
}

int open_platform(struct platform_state *platform) {
  platform->timer_source.timer = true;
  platform->timer_armed = false;
  platform->wait_fd = epoll_create1(EPOLL_CLOEXEC);
  platform->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (platform->wait_fd == -1 || platform->timer_fd == -1) {
    return -1;
  }
  struct epoll_event event = {0};
  event.events = EPOLLIN;
  event.data.ptr = &platform->timer_source;
  if (epoll_ctl(platform->wait_fd, EPOLL_CTL_ADD, platform->timer_fd, &event) != 0) {
    return -1;
  }
  return 0;
}

int arm_timer(struct platform_state *platform, uint64_t deadline) {
  struct itimerspec specification = {0};
  specification.it_value.tv_sec = (time_t)(deadline / nanoseconds_per_second);
  specification.it_value.tv_nsec = (long)(deadline % nanoseconds_per_second);
  if (timerfd_settime(platform->timer_fd, TFD_TIMER_ABSTIME, &specification, nullptr) != 0) {
    return -1;
  }
  platform->timer_armed = true;
  return 0;
}

void disarm_timer(struct platform_state *platform) {
  if (!platform->timer_armed) {
    return;
  }
  struct itimerspec specification = {0};
  if (timerfd_settime(platform->timer_fd, 0, &specification, nullptr) != 0) {
    unreachable();
  }
  platform->timer_armed = false;
}

void clear_timer(struct platform_state *platform) {
  uint64_t expirations = 0;
  ssize_t result = read(platform->timer_fd, &expirations, sizeof expirations);
  if (result < 0 && errno != EAGAIN) {
    unreachable();
  }
}

bool wait_until_timer(struct platform_state *platform) {
  return wait_for_timer(platform, -1);
}

bool poll_timer(struct platform_state *platform) {
  return wait_for_timer(platform, 0);
}
