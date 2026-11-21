#ifndef STC_H
#define STC_H

struct stc_coroutine;

/** @return 0, or -1 if setup fails. */
int stc_initialize();

/** Run queued coroutines until none remain. */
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
 * Register cleanup for the running coroutine. The latest defer runs first.
 * @return 0, or -1 if it cannot be stored.
 */
int stc_defer(void (*function)(void *), void *argument);

/** Finish the running coroutine. Defers run, and this call does not return. */
[[noreturn]] void stc_finish();

/**
 * Destroy a queued coroutine. Defers run on its stack.
 * The rest of its function does not run, and the handle is then invalid.
 */
void stc_kill(struct stc_coroutine *coroutine);

#endif /* STC_H */
