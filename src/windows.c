#include "platform.h"

#include <stdint.h>
#include <string.h>

enum { nanoseconds_per_timer_tick = 100 };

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

int open_platform(struct platform_state *platform) {
  platform->timer_source.timer = true;
  platform->timer_armed = false;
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

bool wait_until_timer(struct platform_state *platform) {
  DWORD result = WaitForSingleObject(platform->timer, INFINITE);
  if (result != WAIT_OBJECT_0) {
    unreachable();
  }
  return true;
}

bool poll_timer(struct platform_state *platform) {
  DWORD result = WaitForSingleObject(platform->timer, 0);
  if (result == WAIT_TIMEOUT) {
    return false;
  }
  if (result != WAIT_OBJECT_0) {
    unreachable();
  }
  return true;
}
