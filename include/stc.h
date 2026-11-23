#ifndef STC_H
#define STC_H

#include <stddef.h>
#include <stdint.h>

struct stc_coroutine;
struct stc_watcher;
struct stc_timer;
struct stc_queue;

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

/** Run until every coroutine has finished and no watcher or timer remains. */
void stc_run();

/**
 * Fail parked sleeps, descriptor waits, and queue waits for the rest of this run.
 * A parked sleep, descriptor wait, queue push or pull, or timed join returns -1 and sets errno
 * to ECANCELED. A sleep, descriptor wait, queue push or pull, or timed join started after this
 * does the same without blocking. A pull of a value already stored still returns it.
 * stc_yield still yields. Watchers keep running.
 */
void stc_stop();

/** @return 1 after stc_stop until stc_run returns, otherwise 0. */
int stc_stopping();

/** @return The running coroutine, or nullptr on the scheduler stack. */
struct stc_coroutine *stc_self();

/**
 * Queue a coroutine. It starts when stc_run reaches it.
 * The stack is the size a new thread would get.
 * @return The coroutine, or nullptr if its stack cannot be created.
 */
struct stc_coroutine *stc_submit(void (*function)(void *), void *argument);

/** Let another queued coroutine run. The caller's locals stay. */
void stc_yield();

struct stc_poll {
  intptr_t descriptor;
  unsigned readiness;
  unsigned occurred;
};

/**
 * Park the running coroutine for a duration in nanoseconds.
 * Zero resumes on the next turn.
 * @return 0, or -1 if the sleep cannot be stored or the run is stopping.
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
 * A watcher or timer may call this. Destruction finishes before another coroutine runs.
 */
void stc_kill(struct stc_coroutine *coroutine);

/**
 * Park until the coroutine finishes or is killed. The handle is then invalid.
 */
void stc_join(struct stc_coroutine *coroutine);

/**
 * Park until the coroutine finishes or is killed, waiting up to nanoseconds.
 * Zero does not block. The time running out leaves it running and sets errno to ETIMEDOUT.
 * @return 0, or -1 if the time runs out or the run is stopping.
 */
int stc_join_for(struct stc_coroutine *coroutine, uint64_t nanoseconds);

/**
 * @return The queue, or nullptr if it cannot be stored.
 */
struct stc_queue *stc_queue();

/**
 * Store a value. Parks while the queue is at its limit.
 * A limit of zero parks until a pull takes the value.
 * @return 0, or -1 if it cannot be stored. A closed queue sets errno to EPIPE.
 * Stopping sets errno to ECANCELED. Allocation failure sets errno to ENOMEM.
 */
int stc_push(struct stc_queue *queue, void *value);

/**
 * Store a value, waiting up to nanoseconds while the queue is at its limit.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * @return 0, or -1 if it cannot be stored.
 */
int stc_push_for(struct stc_queue *queue, void *value, uint64_t nanoseconds);

/**
 * Take the next value. Parks while the queue is empty.
 * A value already stored is returned even after stc_stop.
 * @return 0, or -1 if the queue is closed and empty or the run is stopping.
 * A closed queue sets errno to EPIPE. Stopping sets errno to ECANCELED.
 */
int stc_pull(struct stc_queue *queue, void **value);

/**
 * Take the next value, waiting up to nanoseconds while the queue is empty.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * A value already stored is returned even after stc_stop.
 * @return 0, or -1 if the queue is closed and empty, the time runs out, or the run is stopping.
 */
int stc_pull_for(struct stc_queue *queue, void **value, uint64_t nanoseconds);

/**
 * Store at most count values. Zero parks a push until a pull takes the value.
 * Raising the limit wakes a parked push.
 */
void stc_limit(struct stc_queue *queue, size_t count);

/** Remove the limit and wake a parked push. */
void stc_unlimit(struct stc_queue *queue);

/** Reject further pushes. A pull returns values already stored, then fails. */
void stc_close(struct stc_queue *queue);

/**
 * Free a queue. A parked push or pull is a programming error.
 * The handle is then invalid.
 */
void stc_discard(struct stc_queue *queue);

/**
 * Run function for the requested readiness. Combine conditions such as
 * stc_readable, stc_priority, stc_writable, stc_read_normal, stc_read_band,
 * stc_write_normal, stc_write_band, stc_message, stc_error, stc_hangup, and
 * stc_read_hangup. stc_edge reports a condition when it begins. stc_once reports
 * one time. stc_exclusive and stc_wakeup are Linux only.
 * Error and hangup are reported when they happen. The function receives the
 * conditions that occurred and returns before another coroutine runs.
 * It may kill a coroutine.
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

/**
 * Run function once after a duration in nanoseconds.
 * Zero runs on the next turn. The function returns before another coroutine
 * runs, and it must not wait. It may kill a coroutine. cleanup runs when the timer
 * fires or is stopped.
 * @return The timer, or nullptr if it cannot be stored.
 */
struct stc_timer *stc_after(uint64_t nanoseconds, void (*function)(void *argument),
                            void (*cleanup)(void *argument), void *argument);

/**
 * Run function every duration until stc_untimer. Zero is a programming error.
 * The function returns before another coroutine runs, and it must not wait.
 * It may kill a coroutine.
 * @return The timer, or nullptr if it cannot be stored.
 */
struct stc_timer *stc_every(uint64_t nanoseconds, void (*function)(void *argument),
                            void (*cleanup)(void *argument), void *argument);

/** Stop a timer. The handle is then invalid. */
void stc_untimer(struct stc_timer *timer);

/**
 * Read once the descriptor can return bytes. A short read is returned.
 * The caller's locals stay. The descriptor is made non-blocking.
 * On Windows the descriptor is a socket.
 * @return The byte count, 0 at the end, or -1 if the read fails.
 */
intptr_t stc_yield_read(intptr_t descriptor, void *buffer, size_t length);

/**
 * Read once the descriptor can return bytes, waiting up to nanoseconds.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * @return The byte count, 0 at the end, or -1 if the read fails.
 */
intptr_t stc_yield_read_for(intptr_t descriptor, void *buffer, size_t length, uint64_t nanoseconds);

/**
 * Write once the descriptor can accept bytes. A short write is returned.
 * The caller's locals stay. The descriptor is made non-blocking.
 * On Windows the descriptor is a socket.
 * @return The byte count, or -1 if the write fails.
 */
intptr_t stc_yield_write(intptr_t descriptor, const void *buffer, size_t length);

/**
 * Write once the descriptor can accept bytes, waiting up to nanoseconds.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * @return The byte count, or -1 if the write fails.
 */
intptr_t stc_yield_write_for(intptr_t descriptor, const void *buffer, size_t length,
                             uint64_t nanoseconds);

/**
 * Accept one connection once the listener has one waiting.
 * The listener is made non-blocking. On Windows the descriptor is a socket.
 * @return The accepted descriptor, or -1 if accept fails.
 */
intptr_t stc_yield_accept(intptr_t descriptor);

/**
 * Accept one connection, waiting up to nanoseconds.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * @return The accepted descriptor, or -1 if accept fails.
 */
intptr_t stc_yield_accept_for(intptr_t descriptor, uint64_t nanoseconds);

/**
 * Connect, waiting until the connection completes.
 * The descriptor is made non-blocking. address points at the platform address.
 * On Windows the descriptor is a socket.
 * @return 0, or -1 if the connection fails.
 */
int stc_yield_connect(intptr_t descriptor, const void *address, size_t length);

/**
 * Connect, waiting up to nanoseconds for the connection to complete.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * The connection may still be in progress.
 * @return 0, or -1 if the connection fails.
 */
int stc_yield_connect_for(intptr_t descriptor, const void *address, size_t length,
                          uint64_t nanoseconds);

/**
 * Wait until any descriptor is ready. stc_poll.readiness selects the
 * conditions, and stc_poll.occurred receives the ones that happened.
 * @return The number that became ready, or -1 if the wait cannot be stored.
 */
int stc_yield_poll(struct stc_poll *polls, size_t count);

/**
 * Wait until any descriptor is ready, for up to nanoseconds.
 * Zero does not block. The time running out sets errno to ETIMEDOUT.
 * @return The number that became ready, or -1 if the wait cannot be stored.
 */
int stc_yield_poll_for(struct stc_poll *polls, size_t count, uint64_t nanoseconds);

#endif /* STC_H */
