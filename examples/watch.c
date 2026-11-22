#include "stc.h"

#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

/* ready
 */

struct watched_pipe {
  intptr_t reader;
  struct stc_watcher *watcher;
};

static int read_byte(intptr_t descriptor, char *byte) {
#ifdef _WIN32
  return recv((SOCKET)(uintptr_t)descriptor, byte, 1, 0) == 1 ? 0 : -1;
#else
  return recv((int)descriptor, byte, 1, 0) == 1 ? 0 : -1;
#endif
}

static int send_byte(intptr_t descriptor) {
  char byte = 'x';
#ifdef _WIN32
  return send((SOCKET)(uintptr_t)descriptor, &byte, 1, 0) == 1 ? 0 : -1;
#else
  return send((int)descriptor, &byte, 1, 0) == 1 ? 0 : -1;
#endif
}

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
  WSAEVENT connected = WSACreateEvent();
  if (connected == WSA_INVALID_EVENT ||
      WSAEventSelect(listener, connected, FD_ACCEPT) != 0 ||
      WSAEventSelect(client, connected, FD_CONNECT) != 0) {
    WSACloseEvent(connected);
    closesocket(client);
    closesocket(listener);
    return -1;
  }
  if (connect(client, (struct sockaddr *)&address, sizeof address) != 0 &&
      WSAGetLastError() != WSAEWOULDBLOCK) {
    WSACloseEvent(connected);
    closesocket(client);
    closesocket(listener);
    return -1;
  }
  if (WaitForSingleObject(connected, 2000) != WAIT_OBJECT_0) {
    WSACloseEvent(connected);
    closesocket(client);
    closesocket(listener);
    return -1;
  }
  SOCKET server = accept(listener, nullptr, nullptr);
  WSAEventSelect(listener, nullptr, 0);
  WSAEventSelect(client, nullptr, 0);
  if (server != INVALID_SOCKET) {
    WSAEventSelect(server, nullptr, 0);
  }
  WSACloseEvent(connected);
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

static void print_ready(unsigned readiness, void *argument) {
  (void)readiness;
  struct watched_pipe *pipe = argument;
  char byte = 0;
  if (read_byte(pipe->reader, &byte) != 0) {
    stc_unwatch(pipe->watcher);
    return;
  }
  printf("ready\n");
  stc_unwatch(pipe->watcher);
}

int main() {
  intptr_t ends[2];
  struct watched_pipe pipe;
  if (stc_initialize() != 0 || open_pair(ends) != 0) {
    return 1;
  }
  pipe.reader = ends[0];
  pipe.watcher = stc_watch(pipe.reader, stc_readable, print_ready, nullptr, &pipe);
  if (pipe.watcher == nullptr || send_byte(ends[1]) != 0) {
    return 1;
  }
  stc_run();
  return 0;
}
