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

static void require_init() {
  assert_that(stc_init(), is_equal_to(0));
}

Ensure(init_returns_success) {
  require_init();
}

Ensure(run_with_no_coroutines) {
  require_init();
  stc_run();
}

Ensure(locals_survive_a_yield) {
  require_init();
  assert_that(stc_spawn(keep_local, nullptr), is_non_null);
  assert_that(stc_spawn(occupy_stack, nullptr), is_non_null);
  stc_run();
  assert_that(trace()->kept_value, is_equal_to(2));
}

Ensure(coroutines_take_turns) {
  require_init();
  assert_that(stc_spawn(record_steps, "one"), is_non_null);
  assert_that(stc_spawn(record_steps, "two"), is_non_null);
  stc_run();
  const char *names[] = {"one", "two", "one", "two", "one", "two"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(a_coroutine_finishes_before_the_next) {
  require_init();
  assert_that(stc_spawn(record_twice, "one"), is_non_null);
  assert_that(stc_spawn(record_once, "two"), is_non_null);
  stc_run();
  const char *names[] = {"one", "one", "two"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

int main() {
  auto suite = create_test_suite();
  add_test(suite, init_returns_success);
  add_test(suite, run_with_no_coroutines);
  add_test(suite, locals_survive_a_yield);
  add_test(suite, coroutines_take_turns);
  add_test(suite, a_coroutine_finishes_before_the_next);
  auto reporter = create_text_reporter();
  int result = run_test_suite(suite, reporter);
  destroy_test_suite(suite);
  destroy_reporter(reporter);
  return result;
}
