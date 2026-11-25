#include "stc.h"

#include <errno.h>
#ifdef __linux__
#include <asm-generic/errno.h>
#endif
#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

/* timeout
 */

enum {
  nanoseconds_per_millisecond = 1000000,
  pause_milliseconds          = 20,
};

static int open_pair(intptr_t ends[2]) {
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
  if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
      listen(listener, 1) != 0) {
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
  if (connect(client, (struct sockaddr *)&address, sizeof(address)) != 0) {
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

static void *read_briefly(void *argument) {
  intptr_t *descriptor = argument;
  char byte = 0;
  intptr_t count = stc_yield_read_for(*descriptor, &byte, 1,
                                      pause_milliseconds * 1ULL * nanoseconds_per_millisecond);
  if (count < 0 && errno == ETIMEDOUT) {
    printf("timeout\n");
    *descriptor = 0;
  }
  return NULL;
}

int main(void) {
  intptr_t ends[2];
  if (stc_initialize() != 0 || open_pair(ends) != 0) {
    return 1;
  }
  if (stc_submit(read_briefly, &ends[0]) == NULL) {
    return 1;
  }
  stc_run();
  return ends[0] == 0 ? 0 : 1;
}
