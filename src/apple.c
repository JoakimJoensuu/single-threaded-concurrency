#include "platform.h"

#include <errno.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static bool wait_for_timer(struct platform_state *platform, const struct timespec *timeout) {
  for (;;) {
    struct kevent event;
    int ready = kevent(platform->wait_fd, nullptr, 0, &event, 1, timeout);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      unreachable();
    }
    if (ready == 0) {
      return false;
    }
    struct wait_source *source = event.udata;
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
  *limit = size;
  return 0;
}

int read_scheduler_stack(void **low, size_t *size) {
  void *high = pthread_get_stackaddr_np(pthread_self());
  size_t stack_size = pthread_get_stacksize_np(pthread_self());
  if (high == nullptr || stack_size == 0) {
    return -1;
  }
  unsigned char *top = high;
  *low = top - stack_size;
  *size = stack_size;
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
  platform->wait_fd = kqueue();
  if (platform->wait_fd == -1) {
    return -1;
  }
  return 0;
}

int arm_timer(struct platform_state *platform, uint64_t deadline) {
  uint64_t now = monotonic_now();
  uint64_t remaining = deadline > now ? deadline - now : 1;
  struct kevent change;
  EV_SET(&change, 1, EVFILT_TIMER, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_NSECONDS,
         (intptr_t)remaining, &platform->timer_source);
  if (kevent(platform->wait_fd, &change, 1, nullptr, 0, nullptr) == -1) {
    return -1;
  }
  platform->timer_armed = true;
  return 0;
}

void disarm_timer(struct platform_state *platform) {
  if (!platform->timer_armed) {
    return;
  }
  struct kevent change;
  EV_SET(&change, 1, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
  if (kevent(platform->wait_fd, &change, 1, nullptr, 0, nullptr) == -1 && errno != ENOENT) {
    unreachable();
  }
  platform->timer_armed = false;
}

void clear_timer(struct platform_state *platform) {
  platform->timer_armed = false;
}

bool wait_until_timer(struct platform_state *platform) {
  return wait_for_timer(platform, nullptr);
}

bool poll_timer(struct platform_state *platform) {
  struct timespec immediate = {0};
  return wait_for_timer(platform, &immediate);
}
