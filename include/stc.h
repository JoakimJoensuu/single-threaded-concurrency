#ifndef STC_H
#define STC_H

struct stc;

/** @return 0, or -1 if setup fails. */
int stc_init();

/** Run queued coroutines until each one has returned. */
void stc_run();

/**
 * Queue a coroutine. It starts when stc_run reaches it.
 * The stack is the size a new thread would get.
 * @return The coroutine, or nullptr if its stack cannot be created.
 */
struct stc *stc_spawn(void (*function)(void *), void *argument);

/** Let another queued coroutine run. The caller's locals stay. */
void stc_yield();

#endif /* STC_H */
