#include "platform.h"

#include "stc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static int descriptor_of(intptr_t descriptor) {
  if (descriptor < 0 || INT_MAX < descriptor) {
    return -1;
  }
  return (int)descriptor;
}

static int collect_ready(struct platform_state *platform, struct watch_event *ready, int capacity,
                         const struct timespec *timeout) {
  if (capacity <= 0 || ready_batch_capacity < capacity) {
    abort();
  }
  struct kevent events[ready_batch_capacity];
  for (;;) {
    int count = kevent(platform->wait_fd, NULL, 0, events, capacity, timeout);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      abort();
    }
    for (int index = 0; index < count; index++) {
      struct wait_source *source = events[index].udata;
      if (source == NULL) {
        abort();
      }
      ready[index].source = source;
      ready[index].occurred = 0;
      if (events[index].filter == EVFILT_TIMER) {
        ready[index].occurred = stc_readable;
        continue;
      }
      unsigned occurred = 0;
      if ((events[index].flags & EV_ERROR) != 0) {
        occurred |= stc_error;
      }
      if (events[index].filter == EVFILT_READ) {
        if (events[index].data > 0) {
          occurred |= stc_readable | stc_read_normal;
        }
        if ((events[index].flags & EV_EOF) != 0) {
          occurred |= stc_hangup | stc_read_hangup;
        }
#ifdef EV_OOBAND
        if ((events[index].fflags & EV_OOBAND) != 0) {
          occurred |= stc_priority | stc_read_band;
        }
#endif
      } else if (events[index].filter == EVFILT_WRITE) {
        occurred |= stc_writable | stc_write_normal;
        if ((events[index].flags & EV_EOF) != 0) {
          occurred |= stc_hangup;
        }
      } else {
        abort();
      }
      ready[index].occurred = occurred;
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
  if (high == NULL || stack_size == 0) {
    return -1;
  }
  unsigned char *top = high;
  *low = top - stack_size;
  *size = stack_size;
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

int open_platform(struct platform_state *platform, struct wait_source *timer) {
  platform->timer_watch = timer;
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
         (intptr_t)remaining, platform->timer_watch);
  if (kevent(platform->wait_fd, &change, 1, NULL, 0, NULL) == -1) {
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
  EV_SET(&change, 1, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
  if (kevent(platform->wait_fd, &change, 1, NULL, 0, NULL) == -1 && errno != ENOENT) {
    abort();
  }
  platform->timer_armed = false;
}

void clear_timer(struct platform_state *platform) {
  platform->timer_armed = false;
}

int wait_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  return collect_ready(platform, ready, capacity, NULL);
}

int poll_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  struct timespec immediate = {0};
  return collect_ready(platform, ready, capacity, &immediate);
}

static int update_filter(struct platform_state *platform, uintptr_t ident, int filter, bool enabled,
                         struct wait_source *source) {
  struct kevent change;
  EV_SET(&change, ident, filter, enabled ? EV_ADD | EV_ENABLE : EV_DELETE, 0, 0,
         enabled ? source : NULL);
  if (kevent(platform->wait_fd, &change, 1, NULL, 0, NULL) == -1) {
    if (!enabled && errno == ENOENT) {
      return 0;
    }
    return -1;
  }
  return 0;
}

static unsigned unsupported_readiness(void) {
  return stc_message | stc_write_band | stc_exclusive | stc_wakeup;
}

static bool needs_read(unsigned readiness) {
  return (readiness & (stc_readable | stc_priority | stc_read_normal | stc_read_band | stc_error |
                       stc_hangup | stc_read_hangup)) != 0;
}

static bool needs_write(unsigned readiness) {
  return (readiness & (stc_writable | stc_write_normal)) != 0;
}

static int set_filters(struct platform_state *platform, uintptr_t ident, struct wait_source *source,
                       unsigned readiness) {
  if (update_filter(platform, ident, EVFILT_READ, needs_read(readiness), source) != 0 ||
      update_filter(platform, ident, EVFILT_WRITE, needs_write(readiness), source) != 0) {
    return -1;
  }
  return 0;
}

int add_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == NULL || request->source == NULL) {
    return -1;
  }
  int watched = descriptor_of(request->descriptor);
  if (watched < 0 || (request->readiness & unsupported_readiness()) != 0) {
    return -1;
  }
  return set_filters(platform, (uintptr_t)watched, request->source, request->readiness);
}

void modify_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == NULL || request->source == NULL) {
    abort();
  }
  int watched = descriptor_of(request->descriptor);
  if (watched < 0 || (request->readiness & unsupported_readiness()) != 0 ||
      set_filters(platform, (uintptr_t)watched, request->source, request->readiness) != 0) {
    abort();
  }
}

void silence_watch(struct platform_state *platform, intptr_t descriptor) {
  remove_watch(platform, descriptor);
}

void remove_watch(struct platform_state *platform, intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    abort();
  }
  uintptr_t ident = (uintptr_t)watched;
  if (update_filter(platform, ident, EVFILT_READ, false, NULL) != 0 ||
      update_filter(platform, ident, EVFILT_WRITE, false, NULL) != 0) {
    abort();
  }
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

intptr_t transfer_accept(intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    errno = EBADF;
    return -1;
  }
  for (;;) {
    int accepted = accept(watched, NULL, NULL);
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
