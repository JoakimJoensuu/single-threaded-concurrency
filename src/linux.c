#include "platform.h"

#include "stc.h"

#include <asm-generic/errno-base.h>
#include <asm-generic/errno.h>
#include <bits/time.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

/*
 * x86_64 and arm64 values. A libc can hide them when _POSIX_C_SOURCE is set.
 */
#ifndef MAP_ANONYMOUS
#ifdef MAP_ANON
#define MAP_ANONYMOUS MAP_ANON
#else
#define MAP_ANONYMOUS 0x20
#endif
#endif

#ifndef EPOLLEXCLUSIVE
#define EPOLLEXCLUSIVE (1U << 28)
#endif

#ifndef EPOLLWAKEUP
#define EPOLLWAKEUP (1U << 29)
#endif

enum { default_stack_size = 2 * 1024 * 1024 };
enum { map_line_length = 256, hexadecimal = 16 };

static void *address_from(uintptr_t value) {
  void *address = NULL;
  memcpy((void *)&address, (const void *)&value, sizeof address);
  return address;
}

static unsigned occurred_from_epoll(uint32_t flags);

static int descriptor_of(intptr_t descriptor) {
  if (descriptor < 0 || INT_MAX < descriptor) {
    return -1;
  }
  return (int)descriptor;
}

static int collect_ready(struct platform_state *platform, struct watch_event *ready, int capacity,
                         int timeout) {
  if (capacity <= 0 || ready_batch_capacity < capacity) {
    abort();
  }
  struct epoll_event events[ready_batch_capacity];
  for (;;) {
    int count = epoll_wait(platform->wait_fd, events, capacity, timeout);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      abort();
    }
    for (int index = 0; index < count; index++) {
      struct wait_source *source = events[index].data.ptr;
      if (source == NULL) {
        abort();
      }
      ready[index].source = source;
      ready[index].occurred = source->timer ? 0 : occurred_from_epoll(events[index].events);
    }
    return count;
  }
}

size_t page_size(void) {
  long value = sysconf(_SC_PAGESIZE);
  if (value <= 0) {
    return 0;
  }
  return (size_t)value;
}

void release_stack(void *mapping, size_t mapping_size) {
  if (munmap(mapping, mapping_size) != 0) {
    abort();
  }
}

void *create_stack(size_t mapping_size) {
  size_t page = page_size();
  if (page == 0 || mapping_size < page) {
    return NULL;
  }
  void *mapping =
      mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    return NULL;
  }
  if (mprotect(mapping, page, PROT_NONE) != 0) {
    release_stack(mapping, mapping_size);
    return NULL;
  }
  return mapping;
}

int read_stack_limit(size_t *limit) {
  struct rlimit bounds;
  if (getrlimit(RLIMIT_STACK, &bounds) != 0) {
    return -1;
  }
  if (bounds.rlim_cur == RLIM_INFINITY) {
    *limit = (size_t)default_stack_size;
    return 0;
  }
  *limit = bounds.rlim_cur;
  return 0;
}

int read_scheduler_stack(void **low, size_t *size) {
  FILE *maps = fopen("/proc/self/maps", "re");
  if (maps == NULL) {
    return -1;
  }

  bool found = false;
  char line[map_line_length];
  while (fgets(line, map_line_length, maps) != NULL) {
    errno = 0;
    char *end = NULL;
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

void prepare_context(struct switch_context *context, void *stack_top, void (*entry)(void)) {
  context->stack_pointer = prepare_entry(stack_top, entry);
}

void swap_context(struct switch_context *origin, struct switch_context *target, void *stack,
                  size_t stack_size) {
  (void)stack;
  (void)stack_size;
  swap_stacks(&origin->stack_pointer, &target->stack_pointer);
}

uint64_t monotonic_now(void) {
  struct timespec time;
  if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
    abort();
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
  if (timerfd_settime(platform->timer_fd, TFD_TIMER_ABSTIME, &specification, NULL) != 0) {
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
  if (timerfd_settime(platform->timer_fd, 0, &specification, NULL) != 0) {
    abort();
  }
  platform->timer_armed = false;
}

void clear_timer(struct platform_state *platform) {
  uint64_t expirations = 0;
  ssize_t result = read(platform->timer_fd, &expirations, sizeof expirations);
  if (result < 0 && errno != EAGAIN) {
    abort();
  }
}

int wait_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  return collect_ready(platform, ready, capacity, -1);
}

int poll_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  return collect_ready(platform, ready, capacity, 0);
}

static unsigned occurred_from_epoll(uint32_t flags) {
  unsigned occurred = 0;
  if ((flags & EPOLLIN) != 0) {
    occurred |= stc_readable;
  }
  if ((flags & EPOLLPRI) != 0) {
    occurred |= stc_priority;
  }
  if ((flags & EPOLLOUT) != 0) {
    occurred |= stc_writable;
  }
  if ((flags & EPOLLERR) != 0) {
    occurred |= stc_error;
  }
  if ((flags & EPOLLHUP) != 0) {
    occurred |= stc_hangup;
  }
  if ((flags & EPOLLRDNORM) != 0) {
    occurred |= stc_read_normal;
  }
  if ((flags & EPOLLRDBAND) != 0) {
    occurred |= stc_read_band;
  }
  if ((flags & EPOLLWRNORM) != 0) {
    occurred |= stc_write_normal;
  }
  if ((flags & EPOLLWRBAND) != 0) {
    occurred |= stc_write_band;
  }
  if ((flags & EPOLLMSG) != 0) {
    occurred |= stc_message;
  }
  if ((flags & EPOLLRDHUP) != 0) {
    occurred |= stc_read_hangup;
  }
  return occurred;
}

static uint32_t epoll_events(unsigned readiness) {
  uint32_t events = 0;
  if ((readiness & stc_readable) != 0) {
    events |= EPOLLIN;
  }
  if ((readiness & stc_priority) != 0) {
    events |= EPOLLPRI;
  }
  if ((readiness & stc_writable) != 0) {
    events |= EPOLLOUT;
  }
  if ((readiness & stc_read_normal) != 0) {
    events |= EPOLLRDNORM;
  }
  if ((readiness & stc_read_band) != 0) {
    events |= EPOLLRDBAND;
  }
  if ((readiness & stc_write_normal) != 0) {
    events |= EPOLLWRNORM;
  }
  if ((readiness & stc_write_band) != 0) {
    events |= EPOLLWRBAND;
  }
  if ((readiness & stc_message) != 0) {
    events |= EPOLLMSG;
  }
  if ((readiness & stc_read_hangup) != 0) {
    events |= EPOLLRDHUP;
  }
  if ((readiness & stc_exclusive) != 0) {
    events |= EPOLLEXCLUSIVE;
  }
  if ((readiness & stc_wakeup) != 0) {
    events |= EPOLLWAKEUP;
  }
  if (events == 0) {
    events = EPOLLIN;
  }
  return events;
}

static int control_watch(struct platform_state *platform, int operation,
                         const struct watch_request *request, int watched) {
  struct epoll_event event = {0};
  event.events = epoll_events(request->readiness);
  event.data.ptr = request->source;
  return epoll_ctl(platform->wait_fd, operation, watched, &event) == 0 ? 0 : -1;
}

int add_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == NULL || request->source == NULL) {
    return -1;
  }
  int watched = descriptor_of(request->descriptor);
  if (watched < 0) {
    return -1;
  }
  return control_watch(platform, EPOLL_CTL_ADD, request, watched);
}

void modify_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == NULL || request->source == NULL) {
    abort();
  }
  int watched = descriptor_of(request->descriptor);
  if (watched < 0) {
    abort();
  }
  if (control_watch(platform, EPOLL_CTL_MOD, request, watched) == 0) {
    return;
  }
  if (errno != ENOENT && errno != EINVAL) {
    abort();
  }
  struct epoll_event event = {0};
  if (epoll_ctl(platform->wait_fd, EPOLL_CTL_DEL, watched, &event) != 0 && errno != ENOENT) {
    abort();
  }
  if (control_watch(platform, EPOLL_CTL_ADD, request, watched) != 0) {
    abort();
  }
}

void silence_watch(struct platform_state *platform, intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    abort();
  }
  struct epoll_event event = {0};
  if (epoll_ctl(platform->wait_fd, EPOLL_CTL_DEL, watched, &event) != 0 && errno != ENOENT) {
    abort();
  }
}

void remove_watch(struct platform_state *platform, intptr_t descriptor) {
  silence_watch(platform, descriptor);
}

static int transfer_length(size_t length) {
  if (length > INT_MAX) {
    return -1;
  }
  return (int)length;
}

int enable_nonblocking(intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    return -1;
  }
  int current = fcntl(watched, F_GETFL);
  if (current < 0) {
    return -1;
  }
  unsigned flags = (unsigned)current;
  unsigned nonblocking = (unsigned)O_NONBLOCK;
  if ((flags & nonblocking) != 0) {
    return 0;
  }
  return fcntl(watched, F_SETFL, (int)(flags | nonblocking)) == -1 ? -1 : 0;
}

bool transfer_blocked(void) {
  return errno == EAGAIN || errno == EWOULDBLOCK;
}

intptr_t transfer_read(intptr_t descriptor, void *buffer, size_t length) {
  int watched = descriptor_of(descriptor);
  int count = transfer_length(length);
  if (watched < 0 || count < 0) {
    errno = watched < 0 ? EBADF : EINVAL;
    return -1;
  }
  for (;;) {
    ssize_t result = read(watched, buffer, (size_t)count);
    if (result >= 0) {
      return (intptr_t)result;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

intptr_t transfer_write(intptr_t descriptor, const void *buffer, size_t length) {
  int watched = descriptor_of(descriptor);
  int count = transfer_length(length);
  if (watched < 0 || count < 0) {
    errno = watched < 0 ? EBADF : EINVAL;
    return -1;
  }
  for (;;) {
    ssize_t result = write(watched, buffer, (size_t)count);
    if (result >= 0) {
      return (intptr_t)result;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

extern int accept4(int descriptor, struct sockaddr *address, socklen_t *length, int flags);

intptr_t transfer_accept(intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    errno = EBADF;
    return -1;
  }
  for (;;) {
    int accepted = accept4(watched, NULL, NULL, SOCK_CLOEXEC);
    if (accepted >= 0) {
      return accepted;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

int transfer_connect(intptr_t descriptor, const void *address, size_t length) {
  int watched = descriptor_of(descriptor);
  if (watched < 0 || address == NULL || length == 0 || length > INT_MAX) {
    errno = EINVAL;
    return -1;
  }
  int address_length = (int)length;
  if (connect(watched, address, (socklen_t)address_length) == 0) {
    return 0;
  }
  if (errno == EINPROGRESS || errno == EINTR) {
    return 1;
  }
  return -1;
}

int transfer_connected(intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    errno = EBADF;
    return -1;
  }
  int error = 0;
  socklen_t length = sizeof(error);
  if (getsockopt(watched, SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
    return -1;
  }
  if (error != 0) {
    errno = error;
    return -1;
  }
  return 0;
}
