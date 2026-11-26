#include "stc.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <windows.h>
#else
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

/* Fixed scheduler throughput sample.
 * One hundred sockets and one hundred zero-length sleeps, repeated.
 * Zero-length sleeps wake on the next turn, so the clock does not set the rate.
 * perf record -- ./bench
 */

enum {
  socket_count           = 100,
  sleeper_count          = 100,
  round_count            = 400,
  trial_count            = 11,
  regression_percent     = 10,
  percent_scale          = 100,
  path_capacity          = 512,
  text_capacity          = 32,
  decimal_base           = 10,
  nanoseconds_per_second = 1000000000,
  byte_length            = 1,
  listen_backlog         = 128,
};

struct transfer {
  intptr_t incoming;
  intptr_t outgoing;
  int *failed;
};

struct pause {
  int *failed;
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

static int open_pair(intptr_t ends[2]) {
#ifdef _WIN32
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  struct sockaddr_in address = {0};
  if (listener == INVALID_SOCKET) {
    return -1;
  }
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
  ends[0] = (intptr_t)(uintptr_t)server;
  ends[1] = (intptr_t)(uintptr_t)client;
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

static void *write_rounds(void *argument) {
  struct transfer *transfer = argument;
  char byte = 'b';
  for (int round = 0; round < round_count; round++) {
    if (stc_yield_write(transfer->outgoing, &byte, byte_length) != byte_length) {
      *transfer->failed = 1;
      return NULL;
    }
  }
  return NULL;
}

static void *read_rounds(void *argument) {
  struct transfer *transfer = argument;
  for (int round = 0; round < round_count; round++) {
    char byte = 0;
    if (stc_yield_read(transfer->incoming, &byte, byte_length) != byte_length) {
      *transfer->failed = 1;
      return NULL;
    }
  }
  return NULL;
}

static void *sleep_rounds(void *argument) {
  struct pause *pause = argument;
  for (int round = 0; round < round_count; round++) {
    if (stc_sleep(0) != 0) {
      *pause->failed = 1;
      return NULL;
    }
  }
  return NULL;
}

static void close_transfers(struct transfer *transfers, int count) {
  for (int index = 0; index < count; index++) {
    close_descriptor(transfers[index].incoming);
    close_descriptor(transfers[index].outgoing);
    transfers[index].incoming = -1;
    transfers[index].outgoing = -1;
  }
}

static int prepare_transfers(struct transfer *transfers, int *failed) {
  for (int index = 0; index < socket_count; index++) {
    intptr_t ends[2] = {-1, -1};
    if (open_pair(ends) != 0) {
      close_transfers(transfers, index);
      return -1;
    }
    transfers[index].incoming = ends[0];
    transfers[index].outgoing = ends[1];
    transfers[index].failed = failed;
  }
  return 0;
}

static int submit_work(struct transfer *transfers, struct pause *pause) {
  for (int index = 0; index < socket_count; index++) {
    if (stc_submit(read_rounds, &transfers[index]) == NULL) {
      return -1;
    }
  }
  for (int index = 0; index < sleeper_count; index++) {
    if (stc_submit(sleep_rounds, pause) == NULL) {
      return -1;
    }
  }
  for (int index = 0; index < socket_count; index++) {
    if (stc_submit(write_rounds, &transfers[index]) == NULL) {
      return -1;
    }
  }
  return 0;
}

static uint64_t operations_per_trial(void) {
  return (uint64_t)round_count *
         ((uint64_t)socket_count + (uint64_t)socket_count + (uint64_t)sleeper_count);
}

static int run_trial(struct transfer *transfers, struct pause *pause, uint64_t *per_second) {
  uint64_t started = 0;
  uint64_t elapsed = 0;
  if (submit_work(transfers, pause) != 0) {
    return -1;
  }
  started = clock_nanoseconds();
  stc_run();
  elapsed = clock_nanoseconds() - started;
  if (*pause->failed != 0 || elapsed == 0) {
    return -1;
  }
  *per_second = operations_per_trial() * (uint64_t)nanoseconds_per_second / elapsed;
  return 0;
}

static void sort_rates(uint64_t *rates, int count) {
  for (int index = 1; index < count; index++) {
    uint64_t value = rates[index];
    int place = index;
    while (place > 0 && rates[place - 1] > value) {
      rates[place] = rates[place - 1];
      place--;
    }
    rates[place] = value;
  }
}

static const char *platform_name(void) {
#if defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
  return "windows-arm64";
#elif defined(_WIN32)
  return "windows-x64";
#elif defined(__APPLE__) && defined(__aarch64__)
  return "darwin-arm64";
#elif defined(__APPLE__)
  return "darwin-x64";
#elif defined(__aarch64__)
  return "linux-arm64";
#else
  return "linux-x64";
#endif
}

static int read_baseline(uint64_t *baseline) {
  char path[path_capacity];
  char text[text_capacity];
  FILE *file = NULL;
  char *end = NULL;
  unsigned long long value = 0;
  int length = snprintf(path, sizeof(path), "%s/%s", STC_BENCH_BASELINES, platform_name());
  if (length < 0 || (size_t)length >= sizeof(path)) {
    return -1;
  }
#ifdef __linux__
  file = fopen(path, "re");
#elif defined(_WIN32)
  if (fopen_s(&file, path, "r") != 0) {
    return 1;
  }
#else
  file = fopen(path, "r");
#endif
  if (file == NULL) {
    return 1;
  }
  if (fgets(text, (int)sizeof(text), file) == NULL) {
    (void)fclose(file);
    return -1;
  }
  (void)fclose(file);
  value = strtoull(text, &end, decimal_base);
  if (end == text) {
    return -1;
  }
  *baseline = (uint64_t)value;
  return 0;
}

static int write_result(uint64_t per_second) {
  FILE *file = NULL;
#ifdef __linux__
  file = fopen("bench-result.txt", "we");
#elif defined(_WIN32)
  if (fopen_s(&file, "bench-result.txt", "w") != 0) {
    return -1;
  }
#else
  file = fopen("bench-result.txt", "w");
#endif
  if (file == NULL) {
    return -1;
  }
  (void)fprintf(file, "%llu\n", (unsigned long long)per_second);
  (void)fclose(file);
  return 0;
}

struct rates {
  uint64_t measured;
  uint64_t baseline;
};

static int regressed(struct rates rates) {
  uint64_t limit =
      rates.baseline - ((rates.baseline * (uint64_t)regression_percent) / (uint64_t)percent_scale);
  return rates.measured < limit;
}

int main(void) {
  struct transfer transfers[socket_count];
  struct pause pause;
  uint64_t rates[trial_count];
  uint64_t baseline = 0;
  int failed = 0;
  int baseline_state = 0;
#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return 1;
  }
#else
  (void)signal(SIGPIPE, SIG_IGN);
#endif
  if (stc_initialize() != 0) {
    return 1;
  }
  pause.failed = &failed;
  for (int index = 0; index < socket_count; index++) {
    transfers[index].incoming = -1;
    transfers[index].outgoing = -1;
    transfers[index].failed = &failed;
  }
  failed = 0;
  if (prepare_transfers(transfers, &failed) != 0) {
    return 1;
  }
  if (run_trial(transfers, &pause, &rates[0]) != 0) {
    close_transfers(transfers, socket_count);
    return 1;
  }
  close_transfers(transfers, socket_count);
  for (int trial = 0; trial < trial_count; trial++) {
    failed = 0;
    if (prepare_transfers(transfers, &failed) != 0) {
      return 1;
    }
    if (run_trial(transfers, &pause, &rates[trial]) != 0) {
      close_transfers(transfers, socket_count);
      return 1;
    }
    close_transfers(transfers, socket_count);
  }
  sort_rates(rates, trial_count);
  uint64_t per_second = rates[trial_count / 2];
  if (write_result(per_second) != 0) {
    return 1;
  }
  printf("per_second %llu\n", (unsigned long long)per_second);
  baseline_state = read_baseline(&baseline);
  if (baseline_state < 0) {
    return 1;
  }
  if (baseline_state > 0) {
    printf("baseline missing\n");
    return 0;
  }
  printf("baseline %llu\n", (unsigned long long)baseline);
  if (regressed((struct rates){.measured = per_second, .baseline = baseline}) != 0) {
    printf("below baseline by more than %d percent\n", regression_percent);
  }
  return 0;
}
