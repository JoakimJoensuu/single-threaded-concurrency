#include "stc.h"

#include <cgreen/assertions.h>
#include <cgreen/constraint_syntax_helpers.h>
#include <cgreen/reporter.h>
#include <cgreen/runner.h>
#include <cgreen/suite.h>
#include <cgreen/text_reporter.h>
#include <cgreen/unit.h>
#include <stddef.h>

enum { step_count = 3, trace_capacity = 6 };

struct trace {
  const char *names[trace_capacity];
  int count;
  int kept_value;
};

static struct trace *trace() {
  static struct trace current;
  return &current;
}

static void remember(const char *name) {
  struct trace *current = trace();
  if (trace_capacity <= current->count) {
    unreachable();
  }
  current->names[current->count] = name;
  current->count++;
}

static void expect(const char *const *names, int count) {
  struct trace *current = trace();
  assert_that(current->count, is_equal_to(count));
  for (int step = 0; step < count; step++) {
    assert_that(current->names[step], is_equal_to_string(names[step]));
  }
}

static void record_steps(void *argument) {
  const char *name = argument;
  for (int step = 0; step < step_count; step++) {
    remember(name);
    stc_yield();
  }
}

static void record_twice(void *argument) {
  remember(argument);
  remember(argument);
}

static void record_once(void *argument) {
  remember(argument);
}

static void keep_local(void *argument) {
  (void)argument;
  int value = 1;
  stc_yield();
  value++;
  trace()->kept_value = value;
}

static void occupy_stack(void *argument) {
  (void)argument;
  int scratch = 0;
  scratch++;
  stc_yield();
  (void)scratch;
}

static void remember_argument(void *argument) {
  remember(argument);
}

static void finish_with_defers(void *argument) {
  (void)argument;
  assert_that(stc_defer(remember_argument, "first"), is_equal_to(0));
  assert_that(stc_defer(remember_argument, "second"), is_equal_to(0));
  remember("body");
}

static void leave_early(void *argument) {
  (void)argument;
  assert_that(stc_defer(remember_argument, "defer"), is_equal_to(0));
  remember("before");
  stc_finish();
}

static void pause_for_kill(void *argument) {
  (void)argument;
  assert_that(stc_defer(remember_argument, "defer"), is_equal_to(0));
  remember("before");
  stc_yield();
  remember("after");
}

struct target {
  struct stc_coroutine *coroutine;
};

static void kill_target(void *argument) {
  struct target *target = argument;
  stc_kill(target->coroutine);
  remember("killed");
}

static void record_ran(void *argument) {
  (void)argument;
  remember("ran");
}

static void require_init() {
  assert_that(stc_initialize(), is_equal_to(0));
}

Ensure(initialize_returns_success) {
  require_init();
}

Ensure(run_with_no_coroutines) {
  require_init();
  stc_run();
}

Ensure(locals_survive_a_yield) {
  require_init();
  assert_that(stc_submit(keep_local, nullptr), is_non_null);
  assert_that(stc_submit(occupy_stack, nullptr), is_non_null);
  stc_run();
  assert_that(trace()->kept_value, is_equal_to(2));
}

Ensure(coroutines_take_turns) {
  require_init();
  assert_that(stc_submit(record_steps, "one"), is_non_null);
  assert_that(stc_submit(record_steps, "two"), is_non_null);
  stc_run();
  const char *names[] = {"one", "two", "one", "two", "one", "two"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(a_coroutine_finishes_before_the_next) {
  require_init();
  assert_that(stc_submit(record_twice, "one"), is_non_null);
  assert_that(stc_submit(record_once, "two"), is_non_null);
  stc_run();
  const char *names[] = {"one", "one", "two"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(defers_run_latest_first) {
  require_init();
  assert_that(stc_submit(finish_with_defers, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"body", "second", "first"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(finish_runs_defers_and_does_not_continue) {
  require_init();
  assert_that(stc_submit(leave_early, nullptr), is_non_null);
  assert_that(stc_submit(record_once, "next"), is_non_null);
  stc_run();
  const char *names[] = {"before", "defer", "next"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(kill_runs_defers_and_does_not_resume) {
  require_init();
  struct target target = {nullptr};
  target.coroutine = stc_submit(pause_for_kill, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_submit(kill_target, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "defer", "killed"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(kill_before_start_does_not_run_the_coroutine) {
  require_init();
  struct target target = {nullptr};
  assert_that(stc_submit(kill_target, &target), is_non_null);
  target.coroutine = stc_submit(record_ran, nullptr);
  assert_that(target.coroutine, is_non_null);
  stc_run();
  const char *names[] = {"killed"};
  expect(names, 1);
}

int main() {
  auto suite = create_test_suite();
  add_test(suite, initialize_returns_success);
  add_test(suite, run_with_no_coroutines);
  add_test(suite, locals_survive_a_yield);
  add_test(suite, coroutines_take_turns);
  add_test(suite, a_coroutine_finishes_before_the_next);
  add_test(suite, defers_run_latest_first);
  add_test(suite, finish_runs_defers_and_does_not_continue);
  add_test(suite, kill_runs_defers_and_does_not_resume);
  add_test(suite, kill_before_start_does_not_run_the_coroutine);
  auto reporter = create_text_reporter();
  int result = run_test_suite(suite, reporter);
  destroy_test_suite(suite);
  destroy_reporter(reporter);
  return result;
}
