#include "stc.h"

#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <Windows.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <errno.h>

#include <cgreen/assertions.h>
#include <cgreen/constraint_syntax_helpers.h>
#include <cgreen/reporter.h>
#include <cgreen/runner.h>
#include <cgreen/suite.h>
#include <cgreen/text_reporter.h>
#include <cgreen/unit.h>
#include <stddef.h>

enum {
  step_count                  = 3,
  trace_capacity              = 6,
  nanoseconds_per_millisecond = 1000000,
  pause_milliseconds          = 20,
  deadline_milliseconds       = 200,
  held_milliseconds           = 10000,
};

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

static void require_initialize() {
  assert_that(stc_initialize(), is_equal_to(0));
}

Ensure(initialize_returns_success) {
  require_initialize();
}

Ensure(run_with_no_coroutines) {
  require_initialize();
  stc_run();
}

Ensure(locals_survive_a_yield) {
  require_initialize();
  assert_that(stc_submit(keep_local, nullptr), is_non_null);
  assert_that(stc_submit(occupy_stack, nullptr), is_non_null);
  stc_run();
  assert_that(trace()->kept_value, is_equal_to(2));
}

Ensure(coroutines_take_turns) {
  require_initialize();
  assert_that(stc_submit(record_steps, "one"), is_non_null);
  assert_that(stc_submit(record_steps, "two"), is_non_null);
  stc_run();
  const char *names[] = {"one", "two", "one", "two", "one", "two"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(a_coroutine_finishes_before_the_next) {
  require_initialize();
  assert_that(stc_submit(record_twice, "one"), is_non_null);
  assert_that(stc_submit(record_once, "two"), is_non_null);
  stc_run();
  const char *names[] = {"one", "one", "two"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(defers_run_latest_first) {
  require_initialize();
  assert_that(stc_submit(finish_with_defers, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"body", "second", "first"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(finish_runs_defers_and_does_not_continue) {
  require_initialize();
  assert_that(stc_submit(leave_early, nullptr), is_non_null);
  assert_that(stc_submit(record_once, "next"), is_non_null);
  stc_run();
  const char *names[] = {"before", "defer", "next"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(kill_runs_defers_and_does_not_resume) {
  require_initialize();
  struct target target = {nullptr};
  target.coroutine = stc_submit(pause_for_kill, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_submit(kill_target, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "defer", "killed"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(kill_before_start_does_not_run_the_coroutine) {
  require_initialize();
  struct target target = {nullptr};
  assert_that(stc_submit(kill_target, &target), is_non_null);
  target.coroutine = stc_submit(record_ran, nullptr);
  assert_that(target.coroutine, is_non_null);
  stc_run();
  const char *names[] = {"killed"};
  expect(names, 1);
}

static void sleep_briefly(void *argument) {
  (void)argument;
  remember("before");
  assert_that(stc_sleep(20ULL * nanoseconds_per_millisecond), is_equal_to(0));
  remember("after");
}

static void sleep_short(void *argument) {
  (void)argument;
  remember("short");
  assert_that(stc_sleep(30ULL * nanoseconds_per_millisecond), is_equal_to(0));
  remember("short-done");
}

static void sleep_long(void *argument) {
  (void)argument;
  remember("long");
  assert_that(stc_sleep(70ULL * nanoseconds_per_millisecond), is_equal_to(0));
  remember("long-done");
}

static void sleep_until_killed(void *argument) {
  (void)argument;
  assert_that(stc_defer(remember_argument, "defer"), is_equal_to(0));
  remember("before");
  stc_sleep(held_milliseconds * 1ULL * nanoseconds_per_millisecond);
  remember("after");
}

Ensure(sleep_lets_another_coroutine_run) {
  require_initialize();
  assert_that(stc_submit(sleep_briefly, nullptr), is_non_null);
  assert_that(stc_submit(record_once, "during"), is_non_null);
  stc_run();
  const char *names[] = {"before", "during", "after"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(sleeps_wake_in_deadline_order) {
  require_initialize();
  assert_that(stc_submit(sleep_short, nullptr), is_non_null);
  assert_that(stc_submit(sleep_long, nullptr), is_non_null);
  assert_that(stc_submit(record_once, "middle"), is_non_null);
  stc_run();
  const char *names[] = {"short", "long", "middle", "short-done", "long-done"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

Ensure(kill_of_a_sleeper_does_not_resume) {
  require_initialize();
  struct target target = {nullptr};
  target.coroutine = stc_submit(sleep_until_killed, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_submit(kill_target, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "defer", "killed"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

struct watch_fixture {
  intptr_t readable_end;
  intptr_t writable_end;
  struct stc_watcher *watcher;
  int ticks;
};

static struct watch_fixture *fixture() {
  static struct watch_fixture current;
  return &current;
}

static int open_pair() {
#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return -1;
  }
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    return -1;
  }
  struct sockaddr_in address = {0};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (bind(listener, (struct sockaddr *)&address, sizeof address) != 0 ||
      listen(listener, 1) != 0) {
    closesocket(listener);
    return -1;
  }
  int length = (int)sizeof address;
  if (getsockname(listener, (struct sockaddr *)&address, &length) != 0) {
    closesocket(listener);
    return -1;
  }
  SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (client == INVALID_SOCKET) {
    closesocket(listener);
    return -1;
  }
  DWORD timeout = 2000;
  int timeout_size = (int)sizeof timeout;
  setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, timeout_size);
  if (connect(client, (struct sockaddr *)&address, sizeof address) != 0) {
    closesocket(client);
    closesocket(listener);
    return -1;
  }
  timeout = 0;
  setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, timeout_size);
  SOCKET server = accept(listener, nullptr, nullptr);
  closesocket(listener);
  if (server == INVALID_SOCKET) {
    closesocket(client);
    return -1;
  }
  fixture()->readable_end = (intptr_t)(uintptr_t)server;
  fixture()->writable_end = (intptr_t)(uintptr_t)client;
  return 0;
#else
  int descriptors[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, descriptors) != 0) {
    return -1;
  }
  fixture()->readable_end = descriptors[0];
  fixture()->writable_end = descriptors[1];
  return 0;
#endif
}

static void close_pair() {
#ifdef _WIN32
  closesocket((SOCKET)(uintptr_t)fixture()->readable_end);
  closesocket((SOCKET)(uintptr_t)fixture()->writable_end);
#else
  close((int)fixture()->readable_end);
  close((int)fixture()->writable_end);
#endif
}

static int send_byte() {
  char byte = 'x';
#ifdef _WIN32
  return send((SOCKET)(uintptr_t)fixture()->writable_end, &byte, 1, 0) == 1 ? 0 : -1;
#else
  return send((int)fixture()->writable_end, &byte, 1, 0) == 1 ? 0 : -1;
#endif
}

static int read_byte() {
  char byte = 0;
#ifdef _WIN32
  return recv((SOCKET)(uintptr_t)fixture()->readable_end, &byte, 1, 0) == 1 ? 0 : -1;
#else
  return recv((int)fixture()->readable_end, &byte, 1, 0) == 1 ? 0 : -1;
#endif
}

static void note_watch(unsigned readiness, void *argument) {
  (void)readiness;
  (void)argument;
  remember("watch");
}

static void consume_watch(unsigned readiness, void *argument) {
  (void)readiness;
  (void)argument;
  assert_that(read_byte(), is_equal_to(0));
  remember("watch");
  stc_unwatch(fixture()->watcher);
}

static void unwatch_and_finish(void *argument) {
  (void)argument;
  remember("ran");
  stc_unwatch(fixture()->watcher);
}

static void write_after_sleep(void *argument) {
  (void)argument;
  assert_that(stc_sleep(20ULL * nanoseconds_per_millisecond), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  remember("wrote");
}

static void tick(void *argument) {
  (void)argument;
  for (;;) {
    remember("tick");
    fixture()->ticks++;
    if (fixture()->ticks == 2) {
      stc_unwatch(fixture()->watcher);
      return;
    }
    stc_yield();
  }
}

Ensure(watcher_runs_when_the_descriptor_is_readable) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, consume_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(send_byte(), is_equal_to(0));
  stc_run();
  const char *names[] = {"watch"};
  expect(names, 1);
  close_pair();
}

Ensure(watcher_waits_until_the_descriptor_is_readable) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(write_after_sleep, nullptr), is_non_null);
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, consume_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  stc_run();
  const char *names[] = {"wrote", "watch"};
  expect(names, 2);
  close_pair();
}

Ensure(unwatch_before_readiness_does_not_run) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, note_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(stc_submit(unwatch_and_finish, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"ran"};
  expect(names, 1);
  close_pair();
}

Ensure(a_second_watch_of_a_descriptor_fails) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, note_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(stc_watch(fixture()->readable_end, stc_readable, note_watch, nullptr, nullptr),
              is_null);
  stc_unwatch(fixture()->watcher);
  stc_run();
  assert_that(trace()->count, is_equal_to(0));
  close_pair();
}

Ensure(a_readable_watcher_does_not_skip_a_coroutine) {
  require_initialize();
  fixture()->ticks = 0;
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(tick, nullptr), is_non_null);
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, note_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(send_byte(), is_equal_to(0));
  stc_run();
  const char *names[] = {"tick", "watch", "tick"};
  expect(names, 3);
  close_pair();
}

static void remember_readiness(unsigned readiness, void *argument) {
  (void)argument;
  if ((readiness & stc_readable) != 0 && (readiness & stc_writable) != 0) {
    remember("both");
  } else if ((readiness & stc_writable) != 0) {
    remember("writable");
  } else {
    remember("readable");
  }
  stc_unwatch(fixture()->watcher);
}

static void modify_to_writable(void *argument) {
  (void)argument;
  stc_modify(fixture()->watcher, stc_writable);
  remember("modified");
}

static void note_once(unsigned readiness, void *argument) {
  (void)readiness;
  (void)argument;
  remember("once");
}

static void yield_twice(void *argument) {
  (void)argument;
  remember("tick");
  stc_yield();
  remember("tick");
  stc_yield();
  remember("tick");
  stc_unwatch(fixture()->watcher);
}

static void tick_past_edge(void *argument) {
  (void)argument;
  for (;;) {
    remember("tick");
    fixture()->ticks++;
    if (fixture()->ticks == 3) {
      stc_unwatch(fixture()->watcher);
      return;
    }
    stc_yield();
  }
}

Ensure(an_edge_watcher_runs_once_while_data_remains) {
  require_initialize();
  fixture()->ticks = 0;
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(tick_past_edge, nullptr), is_non_null);
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable | stc_edge, note_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(send_byte(), is_equal_to(0));
  stc_run();
  const char *names[] = {"tick", "watch", "tick", "tick"};
  expect(names, 4);
  close_pair();
}

Ensure(a_oneshot_watcher_runs_once) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(yield_twice, nullptr), is_non_null);
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable | stc_once, note_once, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(send_byte(), is_equal_to(0));
  stc_run();
  const char *names[] = {"tick", "once", "tick", "tick"};
  expect(names, 4);
  close_pair();
}

Ensure(modify_changes_the_watcher_to_writable) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(modify_to_writable, nullptr), is_non_null);
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, remember_readiness, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  stc_run();
  const char *names[] = {"modified", "writable"};
  expect(names, 2);
  close_pair();
}

Ensure(a_watcher_reports_read_and_write_together) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher = stc_watch(fixture()->readable_end, stc_readable | stc_writable,
                                 remember_readiness, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(send_byte(), is_equal_to(0));
  stc_run();
  const char *names[] = {"both"};
  expect(names, 1);
  close_pair();
}

static void remember_cleanup(void *argument) {
  (void)argument;
  remember("cleanup");
}

static void unwatch_from_event(unsigned readiness, void *argument) {
  (void)readiness;
  (void)argument;
  remember("watch");
  stc_unwatch(fixture()->watcher);
}

Ensure(unwatch_runs_cleanup) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, note_watch, remember_cleanup, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  stc_unwatch(fixture()->watcher);
  stc_run();
  const char *names[] = {"cleanup"};
  expect(names, 1);
  close_pair();
}

Ensure(cleanup_runs_after_the_event) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher = stc_watch(fixture()->readable_end, stc_readable, unwatch_from_event,
                                 remember_cleanup, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(send_byte(), is_equal_to(0));
  stc_run();
  const char *names[] = {"watch", "cleanup"};
  expect(names, 2);
  close_pair();
}

static void read_yielding(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count = stc_yield_read(fixture()->readable_end, &byte, 1);
  remember(count == 1 && byte == 'x' ? "read" : "failed");
}

static void write_after_pause(void *argument) {
  (void)argument;
  assert_that(stc_sleep(20ULL * nanoseconds_per_millisecond), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  remember("wrote");
}

Ensure(yield_read_returns_a_waiting_byte) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  assert_that(stc_submit(read_yielding, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"read"};
  expect(names, 1);
  close_pair();
}

Ensure(yield_read_waits_for_the_byte) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(read_yielding, nullptr), is_non_null);
  assert_that(stc_submit(write_after_pause, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"wrote", "read"};
  expect(names, 2);
  close_pair();
}

static void read_a_watched_descriptor(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count = stc_yield_read(fixture()->readable_end, &byte, 1);
  remember(count == -1 ? "failed" : "read");
  stc_unwatch(fixture()->watcher);
}

Ensure(yield_read_fails_while_a_watcher_owns_the_descriptor) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, note_watch, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(stc_submit(read_a_watched_descriptor, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"failed"};
  expect(names, 1);
  close_pair();
}

struct link {
  intptr_t listener;
  intptr_t client;
  intptr_t accepted;
  struct sockaddr_in address;
  int connected;
  intptr_t written;
  intptr_t read_count;
  char byte;
};

static int open_listener(struct link *link) {
#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return -1;
  }
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    return -1;
  }
#else
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) {
    return -1;
  }
#endif
  struct sockaddr_in address = {0};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
      listen(listener, 1) != 0) {
#ifdef _WIN32
    closesocket(listener);
#else
    close(listener);
#endif
    return -1;
  }
#ifdef _WIN32
  int length = (int)sizeof(address);
#else
  socklen_t length = sizeof(address);
#endif
  if (getsockname(listener, (struct sockaddr *)&address, &length) != 0) {
#ifdef _WIN32
    closesocket(listener);
#else
    close(listener);
#endif
    return -1;
  }
#ifdef _WIN32
  SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (client == INVALID_SOCKET) {
    closesocket(listener);
    return -1;
  }
  link->listener = (intptr_t)(uintptr_t)listener;
  link->client = (intptr_t)(uintptr_t)client;
#else
  int client = socket(AF_INET, SOCK_STREAM, 0);
  if (client < 0) {
    close(listener);
    return -1;
  }
  link->listener = listener;
  link->client = client;
#endif
  link->address = address;
  link->accepted = -1;
  link->connected = -1;
  return 0;
}

static void close_link(struct link *link) {
#ifdef _WIN32
  closesocket((SOCKET)(uintptr_t)link->listener);
  closesocket((SOCKET)(uintptr_t)link->client);
  if (link->accepted >= 0) {
    closesocket((SOCKET)(uintptr_t)link->accepted);
  }
#else
  close((int)link->listener);
  close((int)link->client);
  if (link->accepted >= 0) {
    close((int)link->accepted);
  }
#endif
}

static void accept_and_read(void *argument) {
  struct link *link = argument;
  link->accepted = stc_yield_accept(link->listener);
  if (link->accepted < 0) {
    remember("failed");
    return;
  }
  link->read_count = stc_yield_read(link->accepted, &link->byte, 1);
  remember("read");
}

static void connect_and_write(void *argument) {
  struct link *link = argument;
  link->connected = stc_yield_connect(link->client, &link->address, sizeof(link->address));
  char byte = 'z';
  link->written = stc_yield_write(link->client, &byte, 1);
  remember("wrote");
}

Ensure(yield_accept_connect_and_transfer_a_byte) {
  require_initialize();
  struct link link = {0};
  assert_that(open_listener(&link), is_equal_to(0));
  assert_that(stc_submit(accept_and_read, &link), is_non_null);
  assert_that(stc_submit(connect_and_write, &link), is_non_null);
  stc_run();
  assert_that(link.connected, is_equal_to(0));
  assert_that(link.written, is_equal_to(1));
  assert_that(link.read_count, is_equal_to(1));
  assert_that(link.byte, is_equal_to('z'));
  close_link(&link);
}

static void poll_the_pair(void *argument) {
  (void)argument;
  struct stc_poll polls[2] = {
      {.descriptor = fixture()->readable_end, .readiness = stc_readable},
      {.descriptor = fixture()->writable_end, .readiness = stc_readable},
  };
  int ready = stc_yield_poll(polls, 2);
  remember(ready == 1 && (polls[0].occurred & stc_readable) != 0 && polls[1].occurred == 0
               ? "ready"
               : "failed");
}

Ensure(yield_poll_reports_the_readable_descriptor) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  assert_that(stc_submit(poll_the_pair, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"ready"};
  expect(names, 1);
  close_pair();
}

struct parked_read {
  struct stc_coroutine *coroutine;
};

static void read_until_killed(void *argument) {
  (void)argument;
  assert_that(stc_defer(remember_argument, "defer"), is_equal_to(0));
  remember("before");
  char byte = 0;
  stc_yield_read(fixture()->readable_end, &byte, 1);
  remember("after");
}

static void kill_parked_reader(void *argument) {
  struct parked_read *target = argument;
  assert_that(stc_sleep(20ULL * nanoseconds_per_millisecond), is_equal_to(0));
  stc_kill(target->coroutine);
  remember("killed");
}

Ensure(kill_of_a_parked_reader_does_not_resume) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  struct parked_read target = {nullptr};
  target.coroutine = stc_submit(read_until_killed, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_submit(kill_parked_reader, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "defer", "killed"};
  expect(names, 3);
  close_pair();
}

struct callback_kill {
  struct stc_coroutine *coroutine;
  struct stc_watcher *watcher;
};

static void watcher_kills_sleeper(unsigned readiness, void *argument) {
  struct callback_kill *target = argument;
  (void)readiness;
  struct stc_coroutine *pending = stc_submit(record_ran, nullptr);
  assert_that(pending, is_non_null);
  stc_kill(pending);
  stc_kill(target->coroutine);
  struct stc_watcher *watcher = target->watcher;
  target->watcher = nullptr;
  stc_unwatch(watcher);
  remember("killed");
}

Ensure(watcher_kills_a_sleeping_coroutine) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  struct callback_kill target = {nullptr, nullptr};
  target.coroutine = stc_submit(sleep_until_killed, nullptr);
  assert_that(target.coroutine, is_non_null);
  target.watcher =
      stc_watch(fixture()->readable_end, stc_readable, watcher_kills_sleeper, nullptr, &target);
  assert_that(target.watcher, is_non_null);
  stc_run();
  const char *names[] = {"before", "killed", "defer"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
  close_pair();
}

static void timer_kills_the_reader(void *argument) {
  struct parked_read *target = argument;
  stc_kill(target->coroutine);
  remember("killed");
}

Ensure(timer_kills_a_parked_reader) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  struct parked_read target = {nullptr};
  target.coroutine = stc_submit(read_until_killed, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_after(0, timer_kills_the_reader, nullptr, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "killed", "defer"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
  close_pair();
}

static int was_canceled(int result) {
#ifdef ECANCELED
  return result == -1 && errno == ECANCELED ? 1 : 0;
#else
  return result == -1 ? 1 : 0;
#endif
}

static int was_timed_out(int result) {
#ifdef ETIMEDOUT
  return result == -1 && errno == ETIMEDOUT ? 1 : 0;
#else
  return result == -1 ? 1 : 0;
#endif
}

static void sleep_until_stopped(void *argument) {
  (void)argument;
  remember(was_canceled(stc_sleep(pause_milliseconds * 1ULL * nanoseconds_per_millisecond)) != 0
               ? "canceled"
               : "slept");
}

static void stop_the_run(void *argument) {
  (void)argument;
  remember(stc_stopping() == 0 ? "running" : "already");
  stc_stop();
  remember(stc_stopping() == 1 ? "stopping" : "missed");
}

Ensure(stop_cancels_a_parked_sleep) {
  require_initialize();
  assert_that(stc_submit(sleep_until_stopped, nullptr), is_non_null);
  assert_that(stc_submit(stop_the_run, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"running", "stopping", "canceled"};
  expect(names, 3);
  assert_that(stc_stopping(), is_equal_to(0));
}

static void sleep_after_stop(void *argument) {
  (void)argument;
  stc_stop();
  remember(was_canceled(stc_sleep(pause_milliseconds * 1ULL * nanoseconds_per_millisecond)) != 0
               ? "canceled"
               : "slept");
}

Ensure(stop_rejects_a_new_sleep) {
  require_initialize();
  assert_that(stc_submit(sleep_after_stop, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"canceled"};
  expect(names, 1);
}

static void stop_then_yield(void *argument) {
  (void)argument;
  stc_stop();
  remember("stopped");
  stc_yield();
  remember("resumed");
}

Ensure(yield_still_switches_after_stop) {
  require_initialize();
  assert_that(stc_submit(stop_then_yield, nullptr), is_non_null);
  assert_that(stc_submit(record_once, "other"), is_non_null);
  stc_run();
  const char *names[] = {"stopped", "other", "resumed"};
  expect(names, 3);
}

static void read_until_stopped(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count = stc_yield_read(fixture()->readable_end, &byte, 1);
  remember(was_canceled((int)count) != 0 ? "canceled" : "read");
}

Ensure(stop_cancels_a_parked_read) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(read_until_stopped, nullptr), is_non_null);
  assert_that(stc_submit(stop_the_run, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"running", "stopping", "canceled"};
  expect(names, 3);
  close_pair();
}

static void watch_after_stop(unsigned readiness, void *argument) {
  (void)readiness;
  (void)argument;
  remember("watch");
  stc_unwatch(fixture()->watcher);
}

static void stop_without_waiting(void *argument) {
  (void)argument;
  stc_stop();
  remember("stopped");
}

Ensure(a_watcher_still_runs_after_stop) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  fixture()->watcher =
      stc_watch(fixture()->readable_end, stc_readable, watch_after_stop, nullptr, nullptr);
  assert_that(fixture()->watcher, is_non_null);
  assert_that(stc_submit(stop_without_waiting, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"stopped", "watch"};
  expect(names, 2);
  close_pair();
}

struct self_check {
  struct stc_coroutine *coroutine;
};

static void remember_self(void *argument) {
  struct self_check *check = argument;
  remember(stc_self() == check->coroutine ? "self" : "other");
}

Ensure(self_is_the_running_coroutine) {
  require_initialize();
  struct self_check check = {nullptr};
  check.coroutine = stc_submit(remember_self, &check);
  assert_that(check.coroutine, is_non_null);
  stc_run();
  const char *names[] = {"self"};
  expect(names, 1);
  assert_that(stc_self(), is_null);
}

static void remember_fired(void *argument) {
  (void)argument;
  remember("fired");
}

Ensure(after_runs_once) {
  require_initialize();
  assert_that(stc_after(0, remember_fired, nullptr, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"fired"};
  expect(names, 1);
}

static void remember_cleanup_argument(void *argument) {
  remember(argument);
}

Ensure(untimer_runs_cleanup_without_firing) {
  require_initialize();
  struct stc_timer *timer = stc_after(pause_milliseconds * 1ULL * nanoseconds_per_millisecond,
                                      remember_fired, remember_cleanup_argument, "cleanup");
  assert_that(timer, is_non_null);
  stc_untimer(timer);
  stc_run();
  const char *names[] = {"cleanup"};
  expect(names, 1);
}

struct beats {
  struct stc_timer *timer;
  int heard;
};

static void hear_two(void *argument) {
  struct beats *beats = argument;
  beats->heard++;
  remember("tick");
  if (beats->heard == 2) {
    stc_untimer(beats->timer);
  }
}

Ensure(every_runs_until_untimer) {
  require_initialize();
  struct beats beats = {nullptr, 0};
  beats.timer =
      stc_every(pause_milliseconds * 1ULL * nanoseconds_per_millisecond, hear_two, nullptr, &beats);
  assert_that(beats.timer, is_non_null);
  stc_run();
  const char *names[] = {"tick", "tick"};
  expect(names, 2);
  assert_that(beats.heard, is_equal_to(2));
}

static void stop_and_remember(void *argument) {
  (void)argument;
  stc_stop();
  remember("stopped");
}

Ensure(a_timer_still_runs_after_stop) {
  require_initialize();
  assert_that(stc_submit(stop_and_remember, nullptr), is_non_null);
  assert_that(stc_after(pause_milliseconds * 1ULL * nanoseconds_per_millisecond, remember_fired,
                        nullptr, nullptr),
              is_non_null);
  stc_run();
  const char *names[] = {"stopped", "fired"};
  expect(names, 2);
}

static uint64_t milliseconds(int count) {
  return (uint64_t)count * (uint64_t)nanoseconds_per_millisecond;
}

static void remember_read_for(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count = stc_yield_read_for(fixture()->readable_end, &byte, 1, milliseconds(0));
  remember(count == 1 && byte == 'x' ? "read" : "failed");
}

Ensure(yield_read_for_returns_a_waiting_byte) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  assert_that(stc_submit(remember_read_for, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"read"};
  expect(names, 1);
  close_pair();
}

static void read_until_timed_out(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count =
      stc_yield_read_for(fixture()->readable_end, &byte, 1, milliseconds(pause_milliseconds));
  remember(was_timed_out((int)count) != 0 ? "timed" : "read");
}

Ensure(yield_read_for_times_out) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(read_until_timed_out, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"timed"};
  expect(names, 1);
  close_pair();
}

static void read_within_the_deadline(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count =
      stc_yield_read_for(fixture()->readable_end, &byte, 1, milliseconds(deadline_milliseconds));
  remember(count == 1 && byte == 'x' ? "read" : "failed");
}

Ensure(yield_read_for_waits_until_the_byte_arrives) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(read_within_the_deadline, nullptr), is_non_null);
  assert_that(stc_submit(write_after_pause, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"wrote", "read"};
  expect(names, 2);
  close_pair();
}

static void read_until_stopped_for(void *argument) {
  (void)argument;
  char byte = 0;
  intptr_t count =
      stc_yield_read_for(fixture()->readable_end, &byte, 1, milliseconds(deadline_milliseconds));
  remember(was_canceled((int)count) != 0 ? "canceled" : "other");
}

Ensure(stop_cancels_a_timed_read) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(read_until_stopped_for, nullptr), is_non_null);
  assert_that(stc_submit(stop_the_run, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"running", "stopping", "canceled"};
  expect(names, 3);
  close_pair();
}

static void poll_until_timed_out(void *argument) {
  (void)argument;
  struct stc_poll polls[1] = {
      {.descriptor = fixture()->readable_end, .readiness = stc_readable},
  };
  int ready = stc_yield_poll_for(polls, 1, milliseconds(pause_milliseconds));
  remember(was_timed_out(ready) != 0 ? "timed" : "ready");
}

Ensure(yield_poll_for_times_out) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(poll_until_timed_out, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"timed"};
  expect(names, 1);
  close_pair();
}

static void accept_until_timed_out(void *argument) {
  struct link *link = argument;
  link->accepted = stc_yield_accept_for(link->listener, milliseconds(pause_milliseconds));
  remember(was_timed_out((int)link->accepted) != 0 ? "timed" : "accepted");
}

Ensure(yield_accept_for_times_out) {
  require_initialize();
  struct link link = {0};
  assert_that(open_listener(&link), is_equal_to(0));
  assert_that(stc_submit(accept_until_timed_out, &link), is_non_null);
  stc_run();
  const char *names[] = {"timed"};
  expect(names, 1);
  close_link(&link);
}

static void write_without_waiting(void *argument) {
  (void)argument;
  char byte = 'x';
  intptr_t count = stc_yield_write_for(fixture()->writable_end, &byte, 1, milliseconds(0));
  remember(count == 1 ? "wrote" : "failed");
}

Ensure(yield_write_for_returns_when_the_socket_is_writable) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(write_without_waiting, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"wrote"};
  expect(names, 1);
  close_pair();
}

static void poll_without_waiting(void *argument) {
  (void)argument;
  struct stc_poll polls[1] = {
      {.descriptor = fixture()->readable_end, .readiness = stc_readable},
  };
  int ready = stc_yield_poll_for(polls, 1, milliseconds(0));
  remember(ready == 1 && (polls[0].occurred & stc_readable) != 0 ? "ready" : "failed");
}

Ensure(yield_poll_for_returns_a_waiting_descriptor) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(send_byte(), is_equal_to(0));
  assert_that(stc_submit(poll_without_waiting, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"ready"};
  expect(names, 1);
  close_pair();
}

static void read_while_a_timer_fires(void *argument) {
  (void)argument;
  char byte = 0;
  assert_that(stc_after(milliseconds(pause_milliseconds), remember_fired, nullptr, nullptr),
              is_non_null);
  intptr_t count =
      stc_yield_read_for(fixture()->readable_end, &byte, 1, milliseconds(deadline_milliseconds));
  remember(was_timed_out((int)count) != 0 ? "timed" : "read");
}

Ensure(a_timer_runs_during_a_timed_read) {
  require_initialize();
  assert_that(open_pair(), is_equal_to(0));
  assert_that(stc_submit(read_while_a_timer_fires, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"fired", "timed"};
  expect(names, 2);
  close_pair();
}

static void yield_then_finish(void *argument) {
  (void)argument;
  remember("work");
  stc_yield();
  remember("done");
}

static void join_worker(void *argument) {
  struct stc_coroutine *worker = argument;
  remember("waiting");
  stc_join(worker);
  remember("joined");
}

Ensure(join_waits_until_the_coroutine_finishes) {
  require_initialize();
  struct stc_coroutine *worker = stc_submit(yield_then_finish, nullptr);
  assert_that(worker, is_non_null);
  assert_that(stc_submit(join_worker, worker), is_non_null);
  stc_run();
  const char *names[] = {"work", "waiting", "done", "joined"};
  expect(names, 4);
}

static void submit_then_join(void *argument) {
  (void)argument;
  struct stc_coroutine *worker = stc_submit(record_once, "done");
  assert_that(worker, is_non_null);
  remember("waiting");
  stc_join(worker);
  remember("joined");
}

Ensure(join_waits_for_a_queued_coroutine) {
  require_initialize();
  assert_that(stc_submit(submit_then_join, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"waiting", "done", "joined"};
  expect(names, 3);
}

struct join_request {
  struct stc_coroutine *coroutine;
  const char *waiting;
  const char *joined;
};

static void join_named(void *argument) {
  struct join_request *request = argument;
  remember(request->waiting);
  stc_join(request->coroutine);
  remember(request->joined);
}

Ensure(join_wakes_every_waiter) {
  require_initialize();
  struct stc_coroutine *worker = stc_submit(yield_then_finish, nullptr);
  assert_that(worker, is_non_null);
  struct join_request first = {worker, "first", "first-joined"};
  struct join_request second = {worker, "second", "second-joined"};
  assert_that(stc_submit(join_named, &first), is_non_null);
  assert_that(stc_submit(join_named, &second), is_non_null);
  stc_run();
  const char *names[] = {"work", "first", "second", "done", "first-joined", "second-joined"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

static void yield_for_kill(void *argument) {
  (void)argument;
  assert_that(stc_defer(remember_argument, "defer"), is_equal_to(0));
  remember("before");
  stc_yield();
  remember("after");
}

static void kill_joined(void *argument) {
  struct target *target = argument;
  stc_kill(target->coroutine);
  remember("killed");
}

Ensure(kill_wakes_a_joiner) {
  require_initialize();
  struct target target = {nullptr};
  target.coroutine = stc_submit(yield_for_kill, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_submit(join_worker, target.coroutine), is_non_null);
  assert_that(stc_submit(kill_joined, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "waiting", "defer", "killed", "joined"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

static void join_the_target(void *argument) {
  struct target *target = argument;
  remember("waiting");
  stc_join(target->coroutine);
  remember("joined");
}

static void timer_kills_the_target(void *argument) {
  struct target *target = argument;
  stc_kill(target->coroutine);
  remember("killed");
}

Ensure(timer_kills_a_sleeping_coroutine) {
  require_initialize();
  struct target target = {nullptr};
  target.coroutine = stc_submit(sleep_until_killed, nullptr);
  assert_that(target.coroutine, is_non_null);
  assert_that(stc_submit(join_the_target, &target), is_non_null);
  assert_that(stc_after(0, timer_kills_the_target, nullptr, &target), is_non_null);
  stc_run();
  const char *names[] = {"before", "waiting", "killed", "defer", "joined"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

struct joined_worker {
  struct stc_coroutine *worker;
};

static void kill_after_yield(void *argument) {
  struct joined_worker *joined = argument;
  stc_yield();
  stc_kill(joined->worker);
  remember("killed");
}

static void submit_join_and_wait(void *argument) {
  struct joined_worker *joined = argument;
  joined->worker = stc_submit(record_ran, nullptr);
  assert_that(joined->worker, is_non_null);
  remember("waiting");
  stc_join(joined->worker);
  remember("joined");
}

Ensure(kill_before_start_wakes_a_joiner) {
  require_initialize();
  struct joined_worker joined = {nullptr};
  assert_that(stc_submit(kill_after_yield, &joined), is_non_null);
  assert_that(stc_submit(submit_join_and_wait, &joined), is_non_null);
  stc_run();
  const char *names[] = {"waiting", "killed", "joined"};
  expect(names, 3);
}

static void sleep_until_canceled(void *argument) {
  (void)argument;
  remember("working");
  remember(was_canceled(stc_sleep(pause_milliseconds * 1ULL * nanoseconds_per_millisecond)) != 0
               ? "canceled"
               : "slept");
}

static void remember_stop(void *argument) {
  (void)argument;
  stc_stop();
  remember("stopping");
}

Ensure(stop_leaves_a_join_until_the_coroutine_finishes) {
  require_initialize();
  struct stc_coroutine *worker = stc_submit(sleep_until_canceled, nullptr);
  assert_that(worker, is_non_null);
  assert_that(stc_submit(join_worker, worker), is_non_null);
  assert_that(stc_submit(remember_stop, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"working", "waiting", "stopping", "canceled", "joined"};
  expect(names, (int)(sizeof(names) / sizeof(names[0])));
}

static int was_closed(int result) {
#ifdef EPIPE
  return result == -1 && errno == EPIPE ? 1 : 0;
#else
  return result == -1 ? 1 : 0;
#endif
}

static const char *const words[] = {"a", "b", "c", "d", "e", "f", "g", "h", "i"};

enum { word_count = sizeof(words) / sizeof(words[0]) };

static void push_words(void *argument) {
  struct stc_queue *queue = argument;
  for (int index = 0; index < word_count; index++) {
    assert_that(stc_push(queue, (void *)words[index]), is_equal_to(0));
  }
}

static void pull_words(void *argument) {
  struct stc_queue *queue = argument;
  for (int index = 0; index < word_count; index++) {
    void *value = nullptr;
    assert_that(stc_pull(queue, &value), is_equal_to(0));
    assert_that(value, is_equal_to_string(words[index]));
  }
  remember("ordered");
}

Ensure(pushes_keep_order) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_words, queue), is_non_null);
  assert_that(stc_submit(pull_words, queue), is_non_null);
  stc_run();
  const char *names[] = {"ordered"};
  expect(names, 1);
  stc_discard(queue);
}

static void pull_one(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  remember("pulling");
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
}

static void push_one(void *argument) {
  struct stc_queue *queue = argument;
  assert_that(stc_push(queue, "got"), is_equal_to(0));
  remember("pushed");
}

Ensure(pull_waits_until_a_value_is_pushed) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(pull_one, queue), is_non_null);
  assert_that(stc_submit(push_one, queue), is_non_null);
  stc_run();
  const char *names[] = {"pulling", "pushed", "got"};
  expect(names, 3);
  stc_discard(queue);
}

static void push_two_with_limit(void *argument) {
  struct stc_queue *queue = argument;
  stc_limit(queue, 1);
  assert_that(stc_push(queue, "one"), is_equal_to(0));
  remember("pushed-one");
  assert_that(stc_push(queue, "two"), is_equal_to(0));
  remember("pushed-two");
}

static void pull_two(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
}

Ensure(limit_parks_a_push_until_a_pull) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_two_with_limit, queue), is_non_null);
  assert_that(stc_submit(pull_two, queue), is_non_null);
  stc_run();
  const char *names[] = {"pushed-one", "one", "pushed-two", "two"};
  expect(names, 4);
  stc_discard(queue);
}

static void push_directly(void *argument) {
  struct stc_queue *queue = argument;
  stc_limit(queue, 0);
  remember("pushing");
  assert_that(stc_push(queue, "value"), is_equal_to(0));
  remember("pushed");
}

static void pull_directly(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  remember("pulling");
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
}

Ensure(a_zero_limit_hands_the_value_to_a_pull) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_directly, queue), is_non_null);
  assert_that(stc_submit(pull_directly, queue), is_non_null);
  stc_run();
  const char *names[] = {"pushing", "pulling", "value", "pushed"};
  expect(names, 4);
  stc_discard(queue);
}

static void push_and_close(void *argument) {
  struct stc_queue *queue = argument;
  assert_that(stc_push(queue, "kept"), is_equal_to(0));
  stc_close(queue);
  remember(was_closed(stc_push(queue, "late")) != 0 ? "closed" : "open");
}

static void pull_until_closed(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
  remember(was_closed(stc_pull(queue, &value)) != 0 ? "ended" : "open");
}

Ensure(close_returns_stored_values_then_ends) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_and_close, queue), is_non_null);
  assert_that(stc_submit(pull_until_closed, queue), is_non_null);
  stc_run();
  const char *names[] = {"closed", "kept", "ended"};
  expect(names, 3);
  stc_discard(queue);
}

static void pull_until_stopped(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  remember("pulling");
  remember(was_canceled(stc_pull(queue, &value)) != 0 ? "canceled" : "pulled");
}

Ensure(stop_cancels_a_parked_pull) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(pull_until_stopped, queue), is_non_null);
  assert_that(stc_submit(remember_stop, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"pulling", "stopping", "canceled"};
  expect(names, 3);
  stc_discard(queue);
}

static void push_kept(void *argument) {
  struct stc_queue *queue = argument;
  assert_that(stc_push(queue, "kept"), is_equal_to(0));
}

static void pull_kept_then_stop(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
  remember(was_canceled(stc_pull(queue, &value)) != 0 ? "canceled" : "pulled");
}

Ensure(stop_leaves_a_stored_value) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_kept, queue), is_non_null);
  assert_that(stc_submit(pull_kept_then_stop, queue), is_non_null);
  assert_that(stc_submit(remember_stop, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"kept", "stopping", "canceled"};
  expect(names, 3);
  stc_discard(queue);
}

static void push_at_zero_until_unlimited(void *argument) {
  struct stc_queue *queue = argument;
  stc_limit(queue, 0);
  assert_that(stc_push(queue, "later"), is_equal_to(0));
  remember("pushed");
}

static void remove_the_limit(void *argument) {
  struct stc_queue *queue = argument;
  stc_unlimit(queue);
  remember("unlimited");
}

static void pull_later(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  assert_that(stc_pull(queue, &value), is_equal_to(0));
  remember(value);
}

Ensure(unlimit_wakes_a_parked_push) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_at_zero_until_unlimited, queue), is_non_null);
  assert_that(stc_submit(remove_the_limit, queue), is_non_null);
  assert_that(stc_submit(pull_later, queue), is_non_null);
  stc_run();
  const char *names[] = {"unlimited", "pushed", "later"};
  expect(names, 3);
  stc_discard(queue);
}

static void finish_soon(void *argument) {
  (void)argument;
  remember("work");
}

static void submit_and_join_for(void *argument) {
  (void)argument;
  struct stc_coroutine *worker = stc_submit(finish_soon, nullptr);
  assert_that(worker, is_non_null);
  remember(stc_join_for(worker, milliseconds(deadline_milliseconds)) == 0 ? "joined" : "timed");
}

Ensure(join_for_waits_until_the_coroutine_finishes) {
  require_initialize();
  assert_that(stc_submit(submit_and_join_for, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"work", "joined"};
  expect(names, 2);
}

static void sleep_while_joined(void *argument) {
  (void)argument;
  remember("working");
  assert_that(stc_sleep(milliseconds(deadline_milliseconds)), is_equal_to(0));
  remember("done");
}

static void join_briefly(void *argument) {
  struct stc_coroutine *worker = argument;
  remember(was_timed_out(stc_join_for(worker, milliseconds(pause_milliseconds))) != 0 ? "timed"
                                                                                      : "joined");
}

Ensure(join_for_times_out) {
  require_initialize();
  struct stc_coroutine *worker = stc_submit(sleep_while_joined, nullptr);
  assert_that(worker, is_non_null);
  assert_that(stc_submit(join_briefly, worker), is_non_null);
  stc_run();
  const char *names[] = {"working", "timed", "done"};
  expect(names, 3);
}

static void submit_and_join_immediately(void *argument) {
  (void)argument;
  struct stc_coroutine *worker = stc_submit(finish_soon, nullptr);
  assert_that(worker, is_non_null);
  remember(stc_join_for(worker, milliseconds(0)) == 0 ? "joined" : "timed");
}

Ensure(join_for_zero_lets_a_queued_coroutine_finish) {
  require_initialize();
  assert_that(stc_submit(submit_and_join_immediately, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"work", "joined"};
  expect(names, 2);
}

static void sleep_until_the_join_stops(void *argument) {
  (void)argument;
  remember("working");
  stc_sleep(milliseconds(deadline_milliseconds));
}

static void join_until_stopped(void *argument) {
  struct stc_coroutine *worker = argument;
  remember("joining");
  remember(was_canceled(stc_join_for(worker, milliseconds(deadline_milliseconds))) != 0 ? "canceled"
                                                                                        : "joined");
}

Ensure(stop_cancels_a_timed_join) {
  require_initialize();
  struct stc_coroutine *worker = stc_submit(sleep_until_the_join_stops, nullptr);
  assert_that(worker, is_non_null);
  assert_that(stc_submit(join_until_stopped, worker), is_non_null);
  assert_that(stc_submit(remember_stop, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"working", "joining", "stopping", "canceled"};
  expect(names, 4);
}

static void push_for_nothing(void *argument) {
  struct stc_queue *queue = argument;
  stc_limit(queue, 0);
  remember(was_timed_out(stc_push_for(queue, "held", milliseconds(pause_milliseconds))) != 0
               ? "timed"
               : "pushed");
}

Ensure(push_for_times_out) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_for_nothing, queue), is_non_null);
  stc_run();
  const char *names[] = {"timed"};
  expect(names, 1);
  stc_discard(queue);
}

static void push_kept_value(void *argument) {
  struct stc_queue *queue = argument;
  assert_that(stc_push(queue, "kept"), is_equal_to(0));
}

static void pull_kept_immediately(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  assert_that(stc_pull_for(queue, &value, milliseconds(0)), is_equal_to(0));
  remember(value);
}

Ensure(pull_for_returns_a_stored_value) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(push_kept_value, queue), is_non_null);
  assert_that(stc_submit(pull_kept_immediately, queue), is_non_null);
  stc_run();
  const char *names[] = {"kept"};
  expect(names, 1);
  stc_discard(queue);
}

static void push_after_a_pause(void *argument) {
  struct stc_queue *queue = argument;
  assert_that(stc_sleep(milliseconds(pause_milliseconds)), is_equal_to(0));
  assert_that(stc_push(queue, "got"), is_equal_to(0));
  remember("pushed");
}

static void pull_within_the_deadline(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  if (stc_pull_for(queue, &value, milliseconds(deadline_milliseconds)) == 0) {
    remember(value);
    return;
  }
  remember("timed");
}

Ensure(pull_for_waits_until_the_value_arrives) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(pull_within_the_deadline, queue), is_non_null);
  assert_that(stc_submit(push_after_a_pause, queue), is_non_null);
  stc_run();
  const char *names[] = {"pushed", "got"};
  expect(names, 2);
  stc_discard(queue);
}

static void pull_for_a_while(void *argument) {
  struct stc_queue *queue = argument;
  void *value = nullptr;
  remember("pulling");
  remember(was_canceled(stc_pull_for(queue, &value, milliseconds(deadline_milliseconds))) != 0
               ? "canceled"
               : "pulled");
}

Ensure(stop_cancels_a_timed_pull) {
  require_initialize();
  struct stc_queue *queue = stc_queue();
  assert_that(queue, is_non_null);
  assert_that(stc_submit(pull_for_a_while, queue), is_non_null);
  assert_that(stc_submit(remember_stop, nullptr), is_non_null);
  stc_run();
  const char *names[] = {"pulling", "stopping", "canceled"};
  expect(names, 3);
  stc_discard(queue);
}

#ifdef _WIN32
/* cgreen's test process does not inherit SystemRoot, which Winsock requires. */
static void ensure_system_root(void) {
  char existing[2];
  if (GetEnvironmentVariableA("SystemRoot", existing, (DWORD)sizeof existing) > 0) {
    return;
  }
  char directory[MAX_PATH];
  UINT length = GetWindowsDirectoryA(directory, MAX_PATH);
  if (length == 0 || MAX_PATH <= length) {
    return;
  }
  SetEnvironmentVariableA("SystemRoot", directory);
}
#endif

int main() {
#ifdef _WIN32
  ensure_system_root();
#endif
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
  add_test(suite, sleep_lets_another_coroutine_run);
  add_test(suite, sleeps_wake_in_deadline_order);
  add_test(suite, kill_of_a_sleeper_does_not_resume);
  add_test(suite, watcher_runs_when_the_descriptor_is_readable);
  add_test(suite, watcher_waits_until_the_descriptor_is_readable);
  add_test(suite, unwatch_before_readiness_does_not_run);
  add_test(suite, a_second_watch_of_a_descriptor_fails);
  add_test(suite, a_readable_watcher_does_not_skip_a_coroutine);
  add_test(suite, an_edge_watcher_runs_once_while_data_remains);
  add_test(suite, a_oneshot_watcher_runs_once);
  add_test(suite, modify_changes_the_watcher_to_writable);
  add_test(suite, a_watcher_reports_read_and_write_together);
  add_test(suite, unwatch_runs_cleanup);
  add_test(suite, cleanup_runs_after_the_event);
  add_test(suite, yield_read_returns_a_waiting_byte);
  add_test(suite, yield_read_waits_for_the_byte);
  add_test(suite, yield_read_fails_while_a_watcher_owns_the_descriptor);
  add_test(suite, yield_accept_connect_and_transfer_a_byte);
  add_test(suite, yield_poll_reports_the_readable_descriptor);
  add_test(suite, kill_of_a_parked_reader_does_not_resume);
  add_test(suite, watcher_kills_a_sleeping_coroutine);
  add_test(suite, timer_kills_a_parked_reader);
  add_test(suite, stop_cancels_a_parked_sleep);
  add_test(suite, stop_rejects_a_new_sleep);
  add_test(suite, yield_still_switches_after_stop);
  add_test(suite, stop_cancels_a_parked_read);
  add_test(suite, a_watcher_still_runs_after_stop);
  add_test(suite, self_is_the_running_coroutine);
  add_test(suite, after_runs_once);
  add_test(suite, untimer_runs_cleanup_without_firing);
  add_test(suite, every_runs_until_untimer);
  add_test(suite, a_timer_still_runs_after_stop);
  add_test(suite, yield_read_for_returns_a_waiting_byte);
  add_test(suite, yield_read_for_times_out);
  add_test(suite, yield_read_for_waits_until_the_byte_arrives);
  add_test(suite, stop_cancels_a_timed_read);
  add_test(suite, yield_poll_for_times_out);
  add_test(suite, yield_accept_for_times_out);
  add_test(suite, yield_write_for_returns_when_the_socket_is_writable);
  add_test(suite, yield_poll_for_returns_a_waiting_descriptor);
  add_test(suite, a_timer_runs_during_a_timed_read);
  add_test(suite, join_waits_until_the_coroutine_finishes);
  add_test(suite, join_waits_for_a_queued_coroutine);
  add_test(suite, join_wakes_every_waiter);
  add_test(suite, kill_wakes_a_joiner);
  add_test(suite, timer_kills_a_sleeping_coroutine);
  add_test(suite, kill_before_start_wakes_a_joiner);
  add_test(suite, stop_leaves_a_join_until_the_coroutine_finishes);
  add_test(suite, pushes_keep_order);
  add_test(suite, pull_waits_until_a_value_is_pushed);
  add_test(suite, limit_parks_a_push_until_a_pull);
  add_test(suite, a_zero_limit_hands_the_value_to_a_pull);
  add_test(suite, close_returns_stored_values_then_ends);
  add_test(suite, stop_cancels_a_parked_pull);
  add_test(suite, stop_leaves_a_stored_value);
  add_test(suite, unlimit_wakes_a_parked_push);
  add_test(suite, join_for_waits_until_the_coroutine_finishes);
  add_test(suite, join_for_times_out);
  add_test(suite, join_for_zero_lets_a_queued_coroutine_finish);
  add_test(suite, stop_cancels_a_timed_join);
  add_test(suite, push_for_times_out);
  add_test(suite, pull_for_returns_a_stored_value);
  add_test(suite, pull_for_waits_until_the_value_arrives);
  add_test(suite, stop_cancels_a_timed_pull);
  auto reporter = create_text_reporter();
  int result = run_test_suite(suite, reporter);
  destroy_test_suite(suite);
  destroy_reporter(reporter);
  return result;
}
