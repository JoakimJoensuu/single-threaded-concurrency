#include "stc.h"

#include <errno.h>
#ifdef __linux__
#include <asm-generic/errno.h>
#endif
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <windows.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

/* Loopback echo for profiling.
 * The repeated path is connect, accept, queue, poll, read, and write.
 * A final pass uses the remaining calls and every removal between them.
 */

enum {
  default_rounds              = 100,
  bound_milliseconds          = 1000,
  nanoseconds_per_millisecond = 1000000,
  nanoseconds_per_second      = 1000000000,
  listen_backlog              = 128,
  party_count                 = 3,
  expected_timeouts           = 3,
  poll_count                  = 1,
  byte_length                 = 1,
  echo_byte                   = 'q',
  decimal                     = 10,
  crossing_count              = 3,
  pair_cleanup_count          = 2,
  pair_run_count              = 1,
};

struct connection {
  intptr_t descriptor;
};

struct profile {
  int rounds;
  int echoed;
  int failed;
  int acceptor_done;
  int worker_done;
  int client_done;
  int watched;
  int cleaned;
  int deferred;
  int killed;
  int stopped;
  int timed_out;
  int handed;
  int crossings;
  intptr_t listener;
  intptr_t signal_reader;
  intptr_t signal_writer;
  intptr_t idle_reader;
  intptr_t idle_writer;
  intptr_t idle_listener;
  struct sockaddr_in address;
  size_t length;
  uint64_t bound;
  uint64_t started;
  struct stc_queue *pending;
  struct stc_queue *side;
  struct connection *connections;
  struct stc_watcher *watcher;
};

struct victim {
  struct stc_coroutine *coroutine;
  int deferred;
  uint64_t bound;
};

static uint64_t clock_nanoseconds(void) {
#ifdef _WIN32
  LARGE_INTEGER counter;
  LARGE_INTEGER frequency;
  QueryPerformanceCounter(&counter);
  QueryPerformanceFrequency(&frequency);
  return (uint64_t)counter.QuadPart * (uint64_t)nanoseconds_per_second /
         (uint64_t)frequency.QuadPart;
#else
  struct timespec time;
  if (timespec_get(&time, TIME_UTC) != TIME_UTC) {
    return 0;
  }
  return ((uint64_t)time.tv_sec * (uint64_t)nanoseconds_per_second) + (uint64_t)time.tv_nsec;
#endif
}

static void close_descriptor(intptr_t descriptor) {
  if (descriptor < 0) {
    return;
  }
#ifdef _WIN32
  closesocket((SOCKET)(uintptr_t)descriptor);
#else
  close((int)descriptor);
#endif
}

static intptr_t open_socket(void) {
#ifdef _WIN32
  SOCKET descriptor = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (descriptor == INVALID_SOCKET) {
    return -1;
  }
  return (intptr_t)descriptor;
#else
  int descriptor = socket(AF_INET, SOCK_STREAM, 0);
  if (descriptor < 0) {
    return -1;
  }
  return descriptor;
#endif
}

static int tune_socket(intptr_t descriptor) {
  int enabled = 1;
#ifdef _WIN32
  return setsockopt((SOCKET)(uintptr_t)descriptor, IPPROTO_TCP, TCP_NODELAY, (char *)&enabled,
                    (int)sizeof(enabled));
#else
#ifdef __APPLE__
  if (setsockopt((int)descriptor, SOL_SOCKET, SO_NOSIGPIPE, &enabled, (socklen_t)sizeof(enabled)) !=
      0) {
    return -1;
  }
#endif
  return setsockopt((int)descriptor, IPPROTO_TCP, TCP_NODELAY, &enabled,
                    (socklen_t)sizeof(enabled));
#endif
}

static int open_listener(intptr_t *listener, struct sockaddr_in *address, size_t *length) {
  intptr_t descriptor = open_socket();
  if (descriptor < 0) {
    return -1;
  }
  struct sockaddr_in bound = {0};
  bound.sin_family = AF_INET;
  bound.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bound.sin_port = 0;
#ifdef _WIN32
  SOCKET socket_descriptor = (SOCKET)(uintptr_t)descriptor;
  int stored = (int)sizeof(bound);
  if (bind(socket_descriptor, (struct sockaddr *)&bound, (int)sizeof(bound)) != 0 ||
      listen(socket_descriptor, listen_backlog) != 0 ||
      getsockname(socket_descriptor, (struct sockaddr *)&bound, &stored) != 0) {
    close_descriptor(descriptor);
    return -1;
  }
  *length = (size_t)stored;
#else
  int socket_descriptor = (int)descriptor;
  socklen_t stored = (socklen_t)sizeof(bound);
  if (bind(socket_descriptor, (struct sockaddr *)&bound, stored) != 0 ||
      listen(socket_descriptor, listen_backlog) != 0 ||
      getsockname(socket_descriptor, (struct sockaddr *)&bound, &stored) != 0) {
    close_descriptor(descriptor);
    return -1;
  }
  *length = stored;
#endif
  *listener = descriptor;
  *address = bound;
  return 0;
}

static int open_pair(intptr_t ends[2]) {
#ifdef _WIN32
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    return -1;
  }
  struct sockaddr_in address = {0};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (bind(listener, (struct sockaddr *)&address, (int)sizeof(address)) != 0 ||
      listen(listener, listen_backlog) != 0) {
    closesocket(listener);
    return -1;
  }
  int length = (int)sizeof(address);
  if (getsockname(listener, (struct sockaddr *)&address, &length) != 0) {
    closesocket(listener);
    return -1;
  }
  SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (client == INVALID_SOCKET) {
    closesocket(listener);
    return -1;
  }
  if (connect(client, (struct sockaddr *)&address, (int)sizeof(address)) != 0) {
    closesocket(client);
    closesocket(listener);
    return -1;
  }
  SOCKET server = accept(listener, NULL, NULL);
  closesocket(listener);
  if (server == INVALID_SOCKET) {
    closesocket(client);
    return -1;
  }
  ends[0] = (intptr_t)server;
  ends[1] = (intptr_t)client;
  return 0;
#else
  int descriptors[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, descriptors) != 0) {
    return -1;
  }
  ends[0] = descriptors[0];
  ends[1] = descriptors[1];
  return 0;
#endif
}

static void fail(struct profile *profile) {
  profile->failed = 1;
  if (stc_stopping() == 0) {
    stc_stop();
  }
}

static void *accept_connections(void *argument) {
  struct profile *profile = argument;
  for (int index = 0; index < profile->rounds; index++) {
    if (profile->failed != 0 || stc_stopping() != 0) {
      break;
    }
    int timed = index % 2;
    intptr_t descriptor = timed != 0 ? stc_yield_accept_for(profile->listener, profile->bound)
                                     : stc_yield_accept(profile->listener);
    if (descriptor < 0 || tune_socket(descriptor) != 0) {
      fail(profile);
      break;
    }
    profile->connections[index].descriptor = descriptor;
    int stored = timed != 0
                     ? stc_push_for(profile->pending, &profile->connections[index], profile->bound)
                     : stc_push(profile->pending, &profile->connections[index]);
    if (stored != 0) {
      close_descriptor(descriptor);
      fail(profile);
      break;
    }
  }
  profile->acceptor_done = 1;
  return NULL;
}

static int read_echo(struct profile *profile, intptr_t descriptor, int timed, char *byte) {
  struct stc_poll poll = {
      .descriptor = descriptor,
      .readiness = stc_readable,
  };
  int ready = timed != 0 ? stc_yield_poll_for(&poll, poll_count, profile->bound)
                         : stc_yield_poll(&poll, poll_count);
  if (ready != poll_count) {
    return -1;
  }
  intptr_t count = timed != 0 ? stc_yield_read_for(descriptor, byte, byte_length, profile->bound)
                              : stc_yield_read(descriptor, byte, byte_length);
  if (count != byte_length) {
    return -1;
  }
  return 0;
}

static void *echo_connections(void *argument) {
  struct profile *profile = argument;
  for (int index = 0; index < profile->rounds; index++) {
    if (profile->failed != 0 || stc_stopping() != 0) {
      break;
    }
    int timed = index % 2;
    void *value = NULL;
    int pulled = timed != 0 ? stc_pull_for(profile->pending, &value, profile->bound)
                            : stc_pull(profile->pending, &value);
    if (pulled != 0) {
      fail(profile);
      break;
    }
    struct connection *connection = value;
    char byte = 0;
    if (read_echo(profile, connection->descriptor, timed, &byte) != 0) {
      close_descriptor(connection->descriptor);
      fail(profile);
      break;
    }
    intptr_t written =
        timed != 0 ? stc_yield_write_for(connection->descriptor, &byte, byte_length, profile->bound)
                   : stc_yield_write(connection->descriptor, &byte, byte_length);
    close_descriptor(connection->descriptor);
    if (written != byte_length) {
      fail(profile);
      break;
    }
  }
  profile->worker_done = 1;
  return NULL;
}

static void *request_echoes(void *argument) {
  struct profile *profile = argument;
  char request = (char)echo_byte;
  for (int index = 0; index < profile->rounds; index++) {
    if (profile->failed != 0 || stc_stopping() != 0) {
      break;
    }
    if (stc_self() == NULL) {
      fail(profile);
      break;
    }
    stc_yield();
    intptr_t descriptor = open_socket();
    if (descriptor < 0 || tune_socket(descriptor) != 0) {
      fail(profile);
      break;
    }
    int timed = index % 2;
    int connected = timed != 0 ? stc_yield_connect_for(descriptor, &profile->address,
                                                       profile->length, profile->bound)
                               : stc_yield_connect(descriptor, &profile->address, profile->length);
    if (connected != 0) {
      close_descriptor(descriptor);
      fail(profile);
      break;
    }
    intptr_t written = timed != 0
                           ? stc_yield_write_for(descriptor, &request, byte_length, profile->bound)
                           : stc_yield_write(descriptor, &request, byte_length);
    char response = 0;
    intptr_t count = timed != 0
                         ? stc_yield_read_for(descriptor, &response, byte_length, profile->bound)
                         : stc_yield_read(descriptor, &response, byte_length);
    close_descriptor(descriptor);
    if (written != byte_length || count != byte_length || response != request) {
      fail(profile);
      break;
    }
    profile->echoed++;
  }
  profile->client_done = 1;
  return NULL;
}

static void note_watch(unsigned readiness, void *argument) {
  struct profile *profile = argument;
  (void)readiness;
  profile->watched++;
}

static void note_cleanup(void *argument) {
  struct profile *profile = argument;
  profile->cleaned = 1;
}

static void note_deferred(void *argument) {
  struct profile *profile = argument;
  profile->deferred = 1;
}

static void *finish_with_defer(void *argument) {
  struct profile *profile = argument;
  if (stc_defer(note_deferred, profile) != 0) {
    fail(profile);
    return NULL;
  }
  stc_finish();
}

static void *step(void *argument) {
  (void)argument;
  stc_yield();
  return NULL;
}

static void note_killed(void *argument) {
  struct victim *victim = argument;
  victim->deferred = 1;
}

static void *pause_until_killed(void *argument) {
  struct victim *victim = argument;
  if (stc_defer(note_killed, victim) != 0) {
    return NULL;
  }
  stc_sleep(victim->bound);
  return NULL;
}

static void *kill_paused(void *argument) {
  struct victim *victim = argument;
  stc_yield();
  stc_kill(victim->coroutine);
  return NULL;
}

struct side_wait {
  struct stc_queue *queue;
  struct profile *profile;
};

static void *take_side(void *argument) {
  struct side_wait *wait = argument;
  void *value = NULL;
  if (stc_pull_for(wait->queue, &value, wait->profile->bound) == 0 && value == wait->profile) {
    wait->profile->handed = 1;
  }
  return NULL;
}

static void *sleep_until_stopped(void *argument) {
  struct profile *profile = argument;
  stc_sleep(profile->bound);
  profile->stopped = stc_stopping();
  return NULL;
}

static int send_one(intptr_t writer) {
  char byte = (char)echo_byte;
#ifdef _WIN32
  return send((SOCKET)(uintptr_t)writer, &byte, byte_length, 0) == byte_length ? 0 : -1;
#else
  return send((int)writer, &byte, byte_length, 0) == byte_length ? 0 : -1;
#endif
}

static int send_signal(struct profile *profile) {
  return send_one(profile->signal_writer);
}

static void release_background(struct profile *profile) {
  if (profile->watcher != NULL) {
    stc_unwatch(profile->watcher);
    profile->watcher = NULL;
  }
}

static int hand_off(struct profile *profile, struct stc_queue *side) {
  void *value = NULL;
  struct side_wait wait = {side, profile};
  stc_limit(side, 0);
  if (stc_submit(take_side, &wait) == NULL || stc_push_for(side, profile, profile->bound) != 0 ||
      profile->handed == 0) {
    return -1;
  }
  stc_unlimit(side);
  if (stc_push(side, profile) != 0 || stc_pull(side, &value) != 0 || value != profile) {
    return -1;
  }
  stc_close(side);
  return stc_pull(side, &value) == 0 ? -1 : 0;
}

static int expect_timeouts(struct profile *profile, struct stc_queue *empty) {
  void *value = NULL;
  char byte = 0;
  if (stc_pull_for(empty, &value, 0) != -1 || errno != ETIMEDOUT) {
    return -1;
  }
  profile->timed_out++;
  if (stc_yield_read_for(profile->idle_reader, &byte, byte_length, 0) != -1 || errno != ETIMEDOUT) {
    return -1;
  }
  profile->timed_out++;
  if (stc_yield_accept_for(profile->idle_listener, 0) != -1 || errno != ETIMEDOUT) {
    return -1;
  }
  profile->timed_out++;
  return 0;
}

struct crossings {
  struct profile *profile;
  struct stc_coroutine *sleeping;
  struct stc_watcher *killer;
  struct stc_watcher *left;
  struct stc_watcher *right;
  int ready;
  int deferred;
  int pending_ran;
  int pair_ran;
  int pair_cleaned;
  intptr_t left_reader;
  intptr_t left_writer;
  intptr_t right_reader;
  intptr_t right_writer;
};

static void mark_deferred(void *argument) {
  struct crossings *crossings = argument;
  crossings->deferred = 1;
}

static void *sleep_marked(void *argument) {
  struct crossings *crossings = argument;
  if (stc_defer(mark_deferred, crossings) != 0) {
    crossings->ready = -1;
    return NULL;
  }
  crossings->ready = 1;
  stc_sleep(crossings->profile->bound);
  crossings->ready = -1;
  return NULL;
}

static void *pending_runs(void *argument) {
  struct crossings *crossings = argument;
  crossings->pending_ran = 1;
  return NULL;
}

static void kill_marked(struct crossings *crossings) {
  struct stc_coroutine *pending = stc_submit(pending_runs, crossings);
  if (pending == NULL) {
    crossings->pending_ran = -1;
  } else {
    stc_kill(pending);
  }
  stc_kill(crossings->sleeping);
}

static void watcher_kills(unsigned readiness, void *argument) {
  struct crossings *crossings = argument;
  (void)readiness;
  struct stc_watcher *watcher = crossings->killer;
  crossings->killer = NULL;
  kill_marked(crossings);
  stc_unwatch(watcher);
}

static int wait_until_asleep(struct crossings *crossings) {
  while (crossings->ready == 0) {
    stc_yield();
  }
  if (crossings->ready != 1) {
    crossings->sleeping = NULL;
    return -1;
  }
  return 0;
}

static int wait_until_deferred(struct crossings *crossings) {
  while (crossings->deferred == 0 && crossings->ready == 1) {
    stc_yield();
  }
  int failed = crossings->deferred == 0 || crossings->pending_ran != 0;
  if (crossings->deferred != 0 || crossings->ready != 1) {
    crossings->sleeping = NULL;
  }
  if (failed != 0) {
    return -1;
  }
  crossings->ready = 0;
  crossings->deferred = 0;
  crossings->pending_ran = 0;
  crossings->profile->crossings++;
  return 0;
}

static int cross_watcher_kills(struct crossings *crossings) {
  crossings->sleeping = stc_submit(sleep_marked, crossings);
  if (crossings->sleeping == NULL || wait_until_asleep(crossings) != 0) {
    return -1;
  }
  crossings->killer =
      stc_watch(crossings->left_reader, stc_readable, watcher_kills, NULL, crossings);
  if (crossings->killer == NULL || send_one(crossings->left_writer) != 0) {
    return -1;
  }
  return wait_until_deferred(crossings);
}

static void note_pair(void *argument) {
  struct crossings *crossings = argument;
  crossings->pair_cleaned++;
}

static void drop_pair(unsigned readiness, void *argument) {
  struct crossings *crossings = argument;
  (void)readiness;
  crossings->pair_ran++;
  struct stc_watcher *left = crossings->left;
  struct stc_watcher *right = crossings->right;
  crossings->left = NULL;
  crossings->right = NULL;
  if (left != NULL) {
    stc_unwatch(left);
  }
  if (right != NULL) {
    stc_unwatch(right);
  }
}

static int cross_watchers_drop(struct crossings *crossings) {
  crossings->left =
      stc_watch(crossings->left_reader, stc_readable, drop_pair, note_pair, crossings);
  crossings->right =
      stc_watch(crossings->right_reader, stc_readable, drop_pair, note_pair, crossings);
  if (crossings->left == NULL || crossings->right == NULL ||
      send_one(crossings->right_writer) != 0) {
    return -1;
  }
  while (crossings->pair_cleaned < pair_cleanup_count) {
    stc_yield();
  }
  if (crossings->pair_ran != pair_run_count) {
    return -1;
  }
  crossings->profile->crossings += pair_cleanup_count;
  return 0;
}

static void release_crossings(struct crossings *crossings) {
  if (crossings->killer != NULL) {
    stc_unwatch(crossings->killer);
    crossings->killer = NULL;
  }
  if (crossings->left != NULL) {
    stc_unwatch(crossings->left);
    crossings->left = NULL;
  }
  if (crossings->right != NULL) {
    stc_unwatch(crossings->right);
    crossings->right = NULL;
  }
  if (crossings->ready == 1 && crossings->sleeping != NULL) {
    stc_kill(crossings->sleeping);
    crossings->sleeping = NULL;
  }
  close_descriptor(crossings->left_reader);
  close_descriptor(crossings->left_writer);
  close_descriptor(crossings->right_reader);
  close_descriptor(crossings->right_writer);
  crossings->left_reader = -1;
  crossings->left_writer = -1;
  crossings->right_reader = -1;
  crossings->right_writer = -1;
}

static int cross_removals(struct profile *profile) {
  struct crossings crossings = {
      .profile = profile,
      .left_reader = -1,
      .left_writer = -1,
      .right_reader = -1,
      .right_writer = -1,
  };
  intptr_t left[2] = {-1, -1};
  intptr_t right[2] = {-1, -1};
  if (open_pair(left) != 0) {
    return -1;
  }
  crossings.left_reader = left[0];
  crossings.left_writer = left[1];
  if (open_pair(right) != 0) {
    release_crossings(&crossings);
    return -1;
  }
  crossings.right_reader = right[0];
  crossings.right_writer = right[1];
  int result = cross_watcher_kills(&crossings);
  if (result == 0) {
    result = cross_watchers_drop(&crossings);
  }
  release_crossings(&crossings);
  return result;
}

static int finish_exercise(struct profile *profile, struct stc_queue *side,
                           struct stc_queue *empty) {
  if (profile->cleaned == 0 || cross_removals(profile) != 0 || hand_off(profile, side) != 0 ||
      expect_timeouts(profile, empty) != 0) {
    stc_discard(empty);
    return -1;
  }
  stc_discard(empty);
  stc_discard(side);
  profile->side = NULL;
  if (stc_submit(sleep_until_stopped, profile) == NULL) {
    return -1;
  }
  stc_yield();
  stc_stop();
  while (profile->stopped == 0) {
    stc_yield();
  }
  return profile->timed_out == expected_timeouts ? 0 : -1;
}

static int exercise_remaining(struct profile *profile) {
  struct stc_queue *side = stc_queue();
  struct stc_queue *empty = stc_queue();
  struct sockaddr_in ignored = {0};
  size_t ignored_length = 0;
  struct victim victim = {NULL, 0, profile->bound};
  profile->side = side;
  if (side == NULL || empty == NULL ||
      open_listener(&profile->idle_listener, &ignored, &ignored_length) != 0) {
    if (empty != NULL) {
      stc_discard(empty);
    }
    return -1;
  }
  if (stc_submit(finish_with_defer, profile) == NULL) {
    stc_discard(empty);
    return -1;
  }
  stc_yield();
  while (profile->deferred == 0) {
    stc_yield();
  }
  if (stc_sleep(0) != 0) {
    return -1;
  }
  struct stc_coroutine *stepper = stc_submit(step, NULL);
  if (stepper == NULL) {
    return -1;
  }
  stc_join(stepper);
  stepper = stc_submit(step, NULL);
  if (stepper == NULL || stc_join_for(stepper, profile->bound) != 0) {
    return -1;
  }
  victim.coroutine = stc_submit(pause_until_killed, &victim);
  if (victim.coroutine == NULL || stc_submit(kill_paused, &victim) == NULL) {
    return -1;
  }
  while (victim.deferred == 0) {
    stc_yield();
  }
  profile->killed = 1;
  profile->watcher = stc_watch(profile->signal_reader, stc_readable | stc_edge | stc_once,
                               note_watch, note_cleanup, profile);
  if (profile->watcher == NULL || send_signal(profile) != 0) {
    return -1;
  }
  while (profile->watched == 0) {
    stc_yield();
  }
  stc_modify(profile->watcher, stc_writable | stc_edge);
  stc_yield();
  stc_unwatch(profile->watcher);
  profile->watcher = NULL;
  return finish_exercise(profile, side, empty);
}

static void *coordinate(void *argument) {
  struct profile *profile = argument;
  if (stc_submit(accept_connections, profile) == NULL ||
      stc_submit(echo_connections, profile) == NULL ||
      stc_submit(request_echoes, profile) == NULL) {
    fail(profile);
    return NULL;
  }
  while (profile->acceptor_done + profile->worker_done + profile->client_done < party_count) {
    stc_yield();
  }
  if (profile->failed != 0) {
    return NULL;
  }
  if (exercise_remaining(profile) != 0) {
    release_background(profile);
    fail(profile);
  }
  return NULL;
}

static int parse_rounds(const char *text, int *rounds) {
  char *end = NULL;
  long value = strtol(text, &end, decimal);
  if (end == text || *end != '\0' || value <= 0 || value > INT_MAX) {
    return -1;
  }
  *rounds = (int)value;
  return 0;
}

static void close_profile(struct profile *profile, int initialized) {
  close_descriptor(profile->listener);
  close_descriptor(profile->signal_reader);
  close_descriptor(profile->signal_writer);
  close_descriptor(profile->idle_reader);
  close_descriptor(profile->idle_writer);
  close_descriptor(profile->idle_listener);
  if (initialized && profile->pending != NULL) {
    stc_discard(profile->pending);
  }
  if (initialized && profile->side != NULL) {
    stc_discard(profile->side);
  }
  free(profile->connections);
}

int main(int argc, char **argv) {
  struct profile profile = {
      .rounds = default_rounds,
      .listener = -1,
      .signal_reader = -1,
      .signal_writer = -1,
      .idle_reader = -1,
      .idle_writer = -1,
      .idle_listener = -1,
      .bound = bound_milliseconds * 1ULL * nanoseconds_per_millisecond,
  };
  intptr_t ends[2] = {-1, -1};
  if (argc > 2 || (argc == 2 && parse_rounds(argv[1], &profile.rounds) != 0)) {
    return 1;
  }
#ifndef _WIN32
  (void)signal(SIGPIPE, SIG_IGN);
#else
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return 1;
  }
#endif
  if (stc_initialize() != 0) {
    return 1;
  }
  profile.connections = calloc((size_t)profile.rounds, sizeof(*profile.connections));
  profile.pending = stc_queue();
  if (profile.connections == NULL || profile.pending == NULL ||
      open_listener(&profile.listener, &profile.address, &profile.length) != 0 ||
      open_pair(ends) != 0) {
    close_profile(&profile, 1);
    return 1;
  }
  profile.signal_reader = ends[0];
  profile.signal_writer = ends[1];
  if (open_pair(ends) != 0) {
    close_profile(&profile, 1);
    return 1;
  }
  profile.idle_reader = ends[0];
  profile.idle_writer = ends[1];
  profile.started = clock_nanoseconds();
  if (stc_submit(coordinate, &profile) == NULL) {
    close_profile(&profile, 1);
    return 1;
  }
  stc_run();
  uint64_t elapsed = clock_nanoseconds() - profile.started;
  int succeeded = profile.failed == 0 && profile.echoed == profile.rounds && profile.watched > 0 &&
                  profile.cleaned == 1 && profile.deferred == 1 && profile.killed == 1 &&
                  profile.stopped == 1 && profile.handed == 1 &&
                  profile.timed_out == expected_timeouts && profile.crossings == crossing_count;
  printf("echoed %d\nnanoseconds %llu\n", profile.echoed, (unsigned long long)elapsed);
  close_profile(&profile, 1);
  return succeeded != 0 ? 0 : 1;
}
