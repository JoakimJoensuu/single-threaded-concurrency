#ifndef STC_H
#define STC_H

#include <stdint.h>

struct stc_coroutine;
struct stc_watcher;

enum stc_readiness : unsigned {
  stc_readable     = 0x001,
  stc_priority     = 0x002,
  stc_writable     = 0x004,
  stc_error        = 0x008,
  stc_hangup       = 0x010,
  stc_read_normal  = 0x040,
  stc_read_band    = 0x080,
  stc_write_normal = 0x100,
  stc_write_band   = 0x200,
  stc_message      = 0x400,
  stc_read_hangup  = 0x2000,
  stc_exclusive    = 1U << 28U,
  stc_wakeup       = 1U << 29U,
  stc_once         = 1U << 30U,
  stc_edge         = 1U << 31U,
};

/** @return 0, or -1 if setup fails. */
int stc_initialize();

/** Run until every coroutine has finished and no watcher remains. */
void stc_run();

/**
 * Queue a coroutine. It starts when stc_run reaches it.
 * The stack is the size a new thread would get.
 * @return The coroutine, or nullptr if its stack cannot be created.
 */
struct stc_coroutine *stc_submit(void (*function)(void *), void *argument);

/** Let another queued coroutine run. The caller's locals stay. */
void stc_yield();

/**
 * Park the running coroutine for a duration in nanoseconds.
 * Zero resumes on the next turn.
 * @return 0, or -1 if the sleep cannot be stored.
 */
int stc_sleep(uint64_t nanoseconds);

/**
 * Register cleanup for the running coroutine. The latest defer runs first.
 * @return 0, or -1 if it cannot be stored.
 */
int stc_defer(void (*function)(void *), void *argument);

/** Finish the running coroutine. Defers run, and this call does not return. */
[[noreturn]] void stc_finish();

/**
 * Destroy a coroutine. Defers run on its stack.
 * The rest of its function does not run, and the handle is then invalid.
 */
void stc_kill(struct stc_coroutine *coroutine);

/**
 * Run function for the requested readiness. Combine conditions such as
 * stc_readable, stc_priority, stc_writable, stc_read_normal, stc_read_band,
 * stc_write_normal, stc_write_band, stc_message, stc_error, stc_hangup, and
 * stc_read_hangup. stc_edge reports a condition when it begins. stc_once reports
 * one time. stc_exclusive and stc_wakeup are Linux only.
 * Error and hangup are reported when they happen. The function receives the
 * conditions that occurred and returns before another coroutine runs.
 * One watcher per descriptor. cleanup runs when the watcher is unwatched.
 * On Windows the descriptor is a socket. Unwatch before closing it.
 * @return The watcher, or nullptr if it cannot be stored.
 */
struct stc_watcher *stc_watch(intptr_t descriptor, unsigned readiness,
                              void (*function)(unsigned readiness, void *argument),
                              void (*cleanup)(void *argument), void *argument);

/** Change the readiness a watcher reports. */
void stc_modify(struct stc_watcher *watcher, unsigned readiness);

/** Stop a watcher. The handle is then invalid. */
void stc_unwatch(struct stc_watcher *watcher);

#endif /* STC_H */
