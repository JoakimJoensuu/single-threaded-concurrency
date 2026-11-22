#include "platform.h"

#include "stc.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
  nanoseconds_per_timer_tick = 100,
  initial_watch_capacity     = 8,
  maximum_wait_handles       = 64,
};

static void *address_from(uintptr_t value) {
  void *address = nullptr;
  memcpy((void *)&address, (const void *)&value, sizeof address);
  return address;
}

static uintptr_t entry_bits(void (*entry)()) {
  uintptr_t bits = 0;
  memcpy((void *)&bits, (const void *)&entry, sizeof bits);
  return bits;
}

#if defined(_M_ARM64) || defined(__aarch64__)
static void keep_teb(CONTEXT *registers) {
  registers->X18 = (DWORD64)NtCurrentTeb();
}
#endif

size_t page_size() {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwPageSize;
}

void release_stack(void *mapping, size_t mapping_size) {
  (void)mapping_size;
  if (VirtualFree(mapping, 0, MEM_RELEASE) == 0) {
    unreachable();
  }
}

void *create_stack(size_t mapping_size) {
  size_t page = page_size();
  if (page == 0 || mapping_size < page) {
    return nullptr;
  }
  void *mapping = VirtualAlloc(nullptr, mapping_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (mapping == nullptr) {
    return nullptr;
  }
  DWORD previous = 0;
  if (VirtualProtect(mapping, page, PAGE_NOACCESS, &previous) == 0) {
    release_stack(mapping, mapping_size);
    return nullptr;
  }
  return mapping;
}

int read_stack_limit(size_t *limit) {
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
  *limit = headers.OptionalHeader.SizeOfStackReserve;
  return 0;
}

int read_scheduler_stack(void **low, size_t *size) {
  ULONG_PTR bottom = 0;
  ULONG_PTR top = 0;
  GetCurrentThreadStackLimits(&bottom, &top);
  if (top <= bottom) {
    return -1;
  }
  *low = address_from(bottom);
  *size = (size_t)(top - bottom);
  return 0;
}

void prepare_context(struct switch_context *context, void *stack_top, void (*entry)()) {
  alignas(16) CONTEXT current;
  RtlCaptureContext(&current);
  context->registers = current;
  context->captured = false;
  uintptr_t top = (uintptr_t)stack_top & ~((uintptr_t)16 - 1);
#if defined(_M_ARM64) || defined(__aarch64__)
  keep_teb(&context->registers);
  context->registers.Sp = top;
  context->registers.Pc = (DWORD64)entry_bits(entry);
  context->registers.Lr = 0;
#elif defined(_M_X64) || defined(__x86_64__)
  top -= sizeof(void *);
  context->registers.Rsp = top;
  context->registers.Rip = (DWORD64)entry_bits(entry);
#else
#error stc supports Windows x64 and arm64
#endif
}

void swap_context(struct switch_context *origin, struct switch_context *target, void *stack,
                  size_t stack_size) {
  RtlCaptureContext(&origin->registers);
#if defined(_M_ARM64) || defined(__aarch64__)
  keep_teb(&origin->registers);
  keep_teb(&target->registers);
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
    RtlRestoreContext(&target->registers, nullptr);
    unreachable();
  }
  origin->captured = false;
}

uint64_t monotonic_now() {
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
  return whole * (uint64_t)nanoseconds_per_second +
         remainder * (uint64_t)nanoseconds_per_second / per_second;
}

static int ensure_sockets() {
  static bool started = false;
  if (started) {
    return 0;
  }
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return -1;
  }
  started = true;
  return 0;
}

static int grow_watches(struct platform_state *platform) {
  if (platform->watch_capacity > UINT32_MAX / 2) {
    return -1;
  }
  uint32_t capacity =
      platform->watch_capacity == 0 ? initial_watch_capacity : platform->watch_capacity * 2;
  void *sources =
      realloc((void *)platform->watch_sources, (size_t)capacity * sizeof(struct wait_source *));
  if (sources == nullptr) {
    return -1;
  }
  platform->watch_sources = (struct wait_source **)sources;
  void *polls = realloc((void *)platform->watch_polls, (size_t)capacity * sizeof(WSAPOLLFD));
  if (polls == nullptr) {
    return -1;
  }
  platform->watch_polls = (WSAPOLLFD *)polls;
  void *events = realloc((void *)platform->watch_events, (size_t)capacity * sizeof(WSAEVENT));
  if (events == nullptr) {
    return -1;
  }
  platform->watch_events = (WSAEVENT *)events;
  void *active = realloc((void *)platform->watch_active, (size_t)capacity * sizeof(uint8_t));
  if (active == nullptr) {
    return -1;
  }
  platform->watch_active = (uint8_t *)active;
  platform->watch_capacity = capacity;
  return 0;
}

static unsigned unsupported_readiness() {
  return stc_message | stc_read_hangup | stc_exclusive | stc_wakeup;
}

static long network_events(unsigned readiness) {
  long events = FD_CLOSE;
  if ((readiness & (stc_readable | stc_read_normal | stc_error | stc_hangup | stc_read_hangup)) !=
      0) {
    events |= FD_READ;
  }
  if ((readiness & (stc_priority | stc_read_band)) != 0) {
    events |= FD_OOB;
  }
  if ((readiness & (stc_writable | stc_write_normal | stc_write_band)) != 0) {
    events |= FD_WRITE;
  }
  return events;
}

static short poll_events(unsigned readiness) {
  short events = 0;
  if ((readiness & (stc_readable | stc_read_normal)) != 0) {
    events |= POLLIN;
  }
  if ((readiness & (stc_priority | stc_read_band)) != 0) {
    events |= POLLPRI;
  }
  if ((readiness & (stc_writable | stc_write_normal | stc_write_band)) != 0) {
    events |= POLLOUT;
  }
  if ((readiness & stc_read_normal) != 0) {
    events |= POLLRDNORM;
  }
  if ((readiness & stc_read_band) != 0) {
    events |= POLLRDBAND;
  }
  if ((readiness & stc_write_normal) != 0) {
    events |= POLLWRNORM;
  }
  if ((readiness & stc_write_band) != 0) {
    events |= POLLWRBAND;
  }
  if (events == 0) {
    events = POLLIN;
  }
  return events;
}

static unsigned occurred_from_poll(short flags) {
  unsigned occurred = 0;
  if ((flags & POLLIN) != 0) {
    occurred |= stc_readable;
  }
  if ((flags & POLLPRI) != 0) {
    occurred |= stc_priority;
  }
  if ((flags & POLLOUT) != 0) {
    occurred |= stc_writable;
  }
  if ((flags & (POLLERR | POLLNVAL)) != 0) {
    occurred |= stc_error;
  }
  if ((flags & POLLHUP) != 0) {
    occurred |= stc_hangup;
  }
  if ((flags & POLLRDNORM) != 0) {
    occurred |= stc_read_normal;
  }
  if ((flags & POLLRDBAND) != 0) {
    occurred |= stc_read_band;
  }
  if ((flags & POLLWRNORM) != 0) {
    occurred |= stc_write_normal;
  }
  if ((flags & POLLWRBAND) != 0) {
    occurred |= stc_write_band;
  }
  return occurred;
}

static short relevant_events(short revents, short interest) {
  short happened = 0;
  if ((revents & POLLIN) != 0 && (interest & POLLIN) != 0) {
    happened |= POLLIN;
  }
  if ((revents & POLLPRI) != 0 && (interest & POLLPRI) != 0) {
    happened |= POLLPRI;
  }
  if ((revents & POLLOUT) != 0 && (interest & POLLOUT) != 0) {
    happened |= POLLOUT;
  }
  if ((revents & POLLRDNORM) != 0 && (interest & POLLRDNORM) != 0) {
    happened |= POLLRDNORM;
  }
  if ((revents & POLLRDBAND) != 0 && (interest & POLLRDBAND) != 0) {
    happened |= POLLRDBAND;
  }
  if ((revents & POLLWRNORM) != 0 && (interest & POLLWRNORM) != 0) {
    happened |= POLLWRNORM;
  }
  if ((revents & POLLWRBAND) != 0 && (interest & POLLWRBAND) != 0) {
    happened |= POLLWRBAND;
  }
  if ((revents & POLLERR) != 0) {
    happened |= POLLERR;
  }
  if ((revents & POLLHUP) != 0) {
    happened |= POLLHUP;
  }
  if ((revents & POLLNVAL) != 0) {
    happened |= POLLNVAL;
  }
  return happened;
}

static int find_watch(struct platform_state *platform, intptr_t descriptor) {
  SOCKET socket = (SOCKET)(uintptr_t)descriptor;
  for (uint32_t index = 0; index < platform->watch_count; index++) {
    if (platform->watch_polls[index].fd == socket) {
      return (int)index;
    }
  }
  return -1;
}

/* WSAEventSelect reports a condition's edge. WSAPoll reports whether it still holds. */
static int collect_sockets(struct platform_state *platform, struct watch_event *ready, int capacity,
                           int written) {
  WSAPOLLFD polls[maximum_wait_handles];
  uint32_t slots[maximum_wait_handles];
  ULONG count = 0;
  for (uint32_t index = 0; index < platform->watch_count && count < maximum_wait_handles; index++) {
    if (platform->watch_active[index] == 0) {
      continue;
    }
    polls[count] = platform->watch_polls[index];
    polls[count].revents = 0;
    slots[count] = index;
    count++;
  }
  if (count == 0) {
    return written;
  }
  int result = SOCKET_ERROR;
  for (;;) {
    result = WSAPoll(polls, count, 0);
    if (result != SOCKET_ERROR || WSAGetLastError() != WSAEINTR) {
      break;
    }
  }
  if (result == SOCKET_ERROR) {
    unreachable();
  }
  for (ULONG index = 0; index < count && written < capacity; index++) {
    short happened = relevant_events(polls[index].revents, polls[index].events);
    if (happened == 0) {
      continue;
    }
    ready[written].source = platform->watch_sources[slots[index]];
    ready[written].occurred = occurred_from_poll(happened);
    written++;
  }
  return written;
}

static bool consume_timer(struct platform_state *platform) {
  if (!platform->timer_armed) {
    return false;
  }
  return WaitForSingleObject(platform->timer, 0) == WAIT_OBJECT_0;
}

static int collect_available(struct platform_state *platform, struct watch_event *ready,
                             int capacity, bool timer_fired) {
  int written = 0;
  if (!timer_fired) {
    timer_fired = consume_timer(platform);
  }
  if (timer_fired && written < capacity) {
    ready[written].source = &platform->timer_source;
    ready[written].occurred = 0;
    written++;
  }
  return collect_sockets(platform, ready, capacity, written);
}

static void discard_signaled_watches(struct platform_state *platform) {
  for (uint32_t index = 0; index < platform->watch_count; index++) {
    if (platform->watch_active[index] == 0) {
      continue;
    }
    if (WaitForSingleObject(platform->watch_events[index], 0) != WAIT_OBJECT_0) {
      continue;
    }
    WSANETWORKEVENTS network;
    memset(&network, 0, sizeof network);
    if (WSAEnumNetworkEvents(platform->watch_polls[index].fd, platform->watch_events[index],
                             &network) != 0 &&
        WSAResetEvent(platform->watch_events[index]) == FALSE) {
      unreachable();
    }
  }
}

static bool wait_for_activity(struct platform_state *platform) {
  HANDLE handles[maximum_wait_handles];
  DWORD count = 0;
  int timer_at = -1;
  if (platform->timer_armed) {
    handles[count] = platform->timer;
    timer_at = (int)count;
    count++;
  }
  for (uint32_t index = 0; index < platform->watch_count && count < maximum_wait_handles; index++) {
    if (platform->watch_active[index] == 0) {
      continue;
    }
    handles[count] = platform->watch_events[index];
    count++;
  }
  if (count == 0) {
    WaitForSingleObject(platform->timer, INFINITE);
    return false;
  }
  DWORD result = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
  if (result < WAIT_OBJECT_0 || result >= WAIT_OBJECT_0 + count) {
    unreachable();
  }
  return timer_at >= 0 && result == WAIT_OBJECT_0 + (DWORD)timer_at;
}

int open_platform(struct platform_state *platform) {
  platform->timer_source.timer = true;
  platform->timer_armed = false;
  platform->timer_deadline = 0;
  platform->watch_sources = nullptr;
  platform->watch_polls = nullptr;
  platform->watch_events = nullptr;
  platform->watch_active = nullptr;
  platform->watch_count = 0;
  platform->watch_capacity = 0;
  DWORD flags = 0;
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
  flags = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
  platform->timer =
      CreateWaitableTimerExW(nullptr, nullptr, flags, TIMER_MODIFY_STATE | SYNCHRONIZE);
  if (platform->timer == nullptr) {
    return -1;
  }
  return 0;
}

int arm_timer(struct platform_state *platform, uint64_t deadline) {
  uint64_t now = monotonic_now();
  uint64_t remaining = deadline > now ? deadline - now : 1;
  uint64_t ticks = remaining / nanoseconds_per_timer_tick;
  if (ticks == 0) {
    ticks = 1;
  }
  LARGE_INTEGER due;
  due.QuadPart = -(LONGLONG)ticks;
  if (SetWaitableTimer(platform->timer, &due, 0, nullptr, nullptr, FALSE) == 0) {
    return -1;
  }
  platform->timer_deadline = deadline;
  platform->timer_armed = true;
  return 0;
}

void disarm_timer(struct platform_state *platform) {
  if (!platform->timer_armed) {
    return;
  }
  if (CancelWaitableTimer(platform->timer) == 0) {
    unreachable();
  }
  platform->timer_armed = false;
}

void clear_timer(struct platform_state *platform) {
  platform->timer_armed = false;
}

static int collect_timer(struct platform_state *platform, struct watch_event *ready,
                         DWORD timeout) {
  DWORD result = WaitForSingleObject(platform->timer, timeout);
  if (result == WAIT_TIMEOUT) {
    return 0;
  }
  if (result != WAIT_OBJECT_0) {
    unreachable();
  }
  ready[0].source = &platform->timer_source;
  ready[0].occurred = 0;
  return 1;
}

int wait_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  if (capacity <= 0 || ready_batch_capacity < capacity) {
    unreachable();
  }
  if (platform->watch_count == 0) {
    return collect_timer(platform, ready, INFINITE);
  }
  int written = collect_available(platform, ready, capacity, false);
  if (written > 0) {
    return written;
  }
  discard_signaled_watches(platform);
  written = collect_available(platform, ready, capacity, false);
  if (written > 0) {
    return written;
  }
  bool timer_fired = wait_for_activity(platform);
  return collect_available(platform, ready, capacity, timer_fired);
}

int poll_ready(struct platform_state *platform, struct watch_event *ready, int capacity) {
  if (capacity <= 0 || ready_batch_capacity < capacity) {
    unreachable();
  }
  if (platform->watch_count == 0) {
    return collect_timer(platform, ready, 0);
  }
  return collect_available(platform, ready, capacity, false);
}

int add_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == nullptr || request->source == nullptr || request->descriptor < 0 ||
      (request->readiness & unsupported_readiness()) != 0 || ensure_sockets() != 0) {
    return -1;
  }
  if (platform->watch_count == platform->watch_capacity && grow_watches(platform) != 0) {
    return -1;
  }
  WSAEVENT event = WSACreateEvent();
  if (event == WSA_INVALID_EVENT) {
    return -1;
  }
  SOCKET socket = (SOCKET)(uintptr_t)request->descriptor;
  if (WSAEventSelect(socket, event, network_events(request->readiness)) != 0) {
    WSACloseEvent(event);
    return -1;
  }
  uint32_t index = platform->watch_count;
  platform->watch_sources[index] = request->source;
  platform->watch_polls[index].fd = socket;
  platform->watch_polls[index].events = poll_events(request->readiness);
  platform->watch_polls[index].revents = 0;
  platform->watch_events[index] = event;
  platform->watch_active[index] = 1;
  platform->watch_count = index + 1;
  return 0;
}

void modify_watch(struct platform_state *platform, const struct watch_request *request) {
  if (request == nullptr || request->source == nullptr ||
      (request->readiness & unsupported_readiness()) != 0) {
    unreachable();
  }
  int index = find_watch(platform, request->descriptor);
  if (index < 0 || WSAEventSelect(platform->watch_polls[index].fd, platform->watch_events[index],
                                  network_events(request->readiness)) != 0) {
    unreachable();
  }
  platform->watch_sources[index] = request->source;
  platform->watch_polls[index].events = poll_events(request->readiness);
  platform->watch_polls[index].revents = 0;
  platform->watch_active[index] = 1;
}

void silence_watch(struct platform_state *platform, intptr_t descriptor) {
  int index = find_watch(platform, descriptor);
  if (index < 0 || WSAEventSelect(platform->watch_polls[index].fd, nullptr, 0) != 0) {
    unreachable();
  }
  platform->watch_active[index] = 0;
}

void remove_watch(struct platform_state *platform, intptr_t descriptor) {
  int index = find_watch(platform, descriptor);
  if (index < 0) {
    unreachable();
  }
  WSAEventSelect(platform->watch_polls[index].fd, nullptr, 0);
  WSACloseEvent(platform->watch_events[index]);
  uint32_t last = platform->watch_count - 1;
  uint32_t slot = (uint32_t)index;
  platform->watch_sources[slot] = platform->watch_sources[last];
  platform->watch_polls[slot] = platform->watch_polls[last];
  platform->watch_events[slot] = platform->watch_events[last];
  platform->watch_active[slot] = platform->watch_active[last];
  platform->watch_count = last;
}

static int transfer_length(size_t length) {
  if (length > INT_MAX) {
    return -1;
  }
  return (int)length;
}

static SOCKET socket_of(intptr_t descriptor) {
  if (descriptor < 0) {
    return INVALID_SOCKET;
  }
  return (SOCKET)(uintptr_t)descriptor;
}

int enable_nonblocking(intptr_t descriptor) {
  SOCKET socket = socket_of(descriptor);
  if (socket == INVALID_SOCKET || ensure_sockets() != 0) {
    return -1;
  }
  u_long enabled = 1;
  /* FIONBIO does not survive -Wsign-conversion. This is that bit pattern. */
  if (ioctlsocket(socket, (long)0x8004667EU, &enabled) != 0) {
    return -1;
  }
  return 0;
}

bool transfer_blocked() {
  int error = WSAGetLastError();
  return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

intptr_t transfer_read(intptr_t descriptor, void *buffer, size_t length) {
  SOCKET socket = socket_of(descriptor);
  int count = transfer_length(length);
  if (socket == INVALID_SOCKET || count < 0) {
    return -1;
  }
  for (;;) {
    int result = recv(socket, buffer, count, 0);
    if (result != SOCKET_ERROR) {
      return result;
    }
    if (WSAGetLastError() != WSAEINTR) {
      return -1;
    }
  }
}

intptr_t transfer_write(intptr_t descriptor, const void *buffer, size_t length) {
  SOCKET socket = socket_of(descriptor);
  int count = transfer_length(length);
  if (socket == INVALID_SOCKET || count < 0) {
    return -1;
  }
  for (;;) {
    int result = send(socket, buffer, count, 0);
    if (result != SOCKET_ERROR) {
      return result;
    }
    if (WSAGetLastError() != WSAEINTR) {
      return -1;
    }
  }
}

intptr_t transfer_accept(intptr_t descriptor) {
  SOCKET socket = socket_of(descriptor);
  if (socket == INVALID_SOCKET) {
    return -1;
  }
  for (;;) {
    SOCKET accepted = accept(socket, nullptr, nullptr);
    if (accepted != INVALID_SOCKET) {
      return (intptr_t)(uintptr_t)accepted;
    }
    if (WSAGetLastError() != WSAEINTR) {
      return -1;
    }
  }
}

int transfer_connect(intptr_t descriptor, const void *address, size_t length) {
  SOCKET socket = socket_of(descriptor);
  if (socket == INVALID_SOCKET || address == nullptr || length == 0 || length > INT_MAX) {
    return -1;
  }
  int address_length = (int)length;
  if (connect(socket, address, address_length) == 0) {
    return 0;
  }
  int error = WSAGetLastError();
  if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY) {
    return 1;
  }
  return -1;
}

int transfer_connected(intptr_t descriptor) {
  SOCKET socket = socket_of(descriptor);
  if (socket == INVALID_SOCKET) {
    return -1;
  }
  int error = 0;
  int length = (int)sizeof(error);
  if (getsockopt(socket, SOL_SOCKET, SO_ERROR, (char *)&error, &length) != 0) {
    return -1;
  }
  if (error != 0) {
    WSASetLastError(error);
    return -1;
  }
  return 0;
}
