#include "platform.h"

#include "stc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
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
    unreachable();
  }
  struct kevent events[ready_batch_capacity];
  for (;;) {
    int count = kevent(platform->wait_fd, nullptr, 0, events, capacity, timeout);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      unreachable();
    }
    for (int index = 0; index < count; index++) {
      struct wait_source *source = events[index].udata;
      if (source == nullptr) {
        unreachable();
      }
      ready[index].source = source;
      ready[index].occurred = 0;
      if (source->timer) {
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
        unreachable();
      }
      ready[index].occurred = occurred;
    }
    return count;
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

int wait_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  return collect_ready(platform, ready, capacity, nullptr);
}

int poll_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  struct timespec immediate = {0};
  return collect_ready(platform, ready, capacity, &immediate);
}

static int update_filter(struct platform_state *platform, uintptr_t ident, int filter, bool enabled,
                         struct wait_source *source) {
  struct kevent change;
  EV_SET(&change, ident, filter, enabled ? EV_ADD | EV_ENABLE : EV_DELETE, 0, 0,
         enabled ? source : nullptr);
  if (kevent(platform->wait_fd, &change, 1, nullptr, 0, nullptr) == -1) {
    if (!enabled && errno == ENOENT) {
      return 0;
    }
    return -1;
  }
  return 0;
}

static unsigned unsupported_readiness() {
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
  if (request == nullptr || request->source == nullptr) {
    return -1;
  }
  int watched = descriptor_of(request->descriptor);
  if (watched < 0 || (request->readiness & unsupported_readiness()) != 0) {
    return -1;
  }
  return set_filters(platform, (uintptr_t)watched, request->source, request->readiness);
}

void modify_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == nullptr || request->source == nullptr) {
    unreachable();
  }
  int watched = descriptor_of(request->descriptor);
  if (watched < 0 || (request->readiness & unsupported_readiness()) != 0 ||
      set_filters(platform, (uintptr_t)watched, request->source, request->readiness) != 0) {
    unreachable();
  }
}

void silence_watch(struct platform_state *platform, intptr_t descriptor) {
  remove_watch(platform, descriptor);
}

void remove_watch(struct platform_state *platform, intptr_t descriptor) {
  int watched = descriptor_of(descriptor);
  if (watched < 0) {
    unreachable();
  }
  uintptr_t ident = (uintptr_t)watched;
  if (update_filter(platform, ident, EVFILT_READ, false, nullptr) != 0 ||
      update_filter(platform, ident, EVFILT_WRITE, false, nullptr) != 0) {
    unreachable();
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

bool transfer_blocked() {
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
    int accepted = accept(watched, nullptr, nullptr);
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
  if (watched < 0 || address == nullptr || length == 0 || length > INT_MAX) {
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
