#include "stc.h"

#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

/* x
 */

struct transferred {
  intptr_t reader;
  intptr_t writer;
  int saw;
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

static void *send_byte(void *argument) {
  struct transferred *transferred = argument;
  char byte = 'x';
  if (stc_yield_write(transferred->writer, &byte, 1) != 1) {
    return NULL;
  }
  return NULL;
}

static void *print_byte(void *argument) {
  struct transferred *transferred = argument;
  char byte = 0;
  if (stc_yield_read(transferred->reader, &byte, 1) != 1) {
    return NULL;
  }
  printf("%c\n", byte);
  transferred->saw = 1;
  return NULL;
}

int main(void) {
  intptr_t ends[2];
  struct transferred transferred = {0};
  if (stc_initialize() != 0 || open_pair(ends) != 0) {
    return 1;
  }
  transferred.reader = ends[0];
  transferred.writer = ends[1];
  if (stc_submit(print_byte, &transferred) == NULL || stc_submit(send_byte, &transferred) == NULL) {
    return 1;
  }
  stc_run();
  return transferred.saw == 1 ? 0 : 1;
}
