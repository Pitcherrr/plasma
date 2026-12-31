// Unix-domain control socket glue for the agent protocol. Request/response JSON lives in Blood;
// this file only moves bytes and owns listening/accept/client descriptors.
#include "bp_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static void sock_error(const char *what) { bp_set_error("%s: %s", what, strerror(errno)); }

BP_EXPORT int64_t bloodplayer_pid(void) { return (int64_t)getpid(); }

BP_EXPORT int64_t bloodplayer_ctl_listen(const uint8_t *path, uint64_t len) {
  bp_clear_error();
  char *p = bp_strdup_slice(path, len, "socket path");
  if (!p) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(p) >= sizeof(addr.sun_path)) {
    bp_set_error("socket path too long: %s", p);
    free(p);
    return -1;
  }
  strcpy(addr.sun_path, p);
  unlink(p);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    sock_error("socket");
    free(p);
    return -1;
  }
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    sock_error("bind");
    close(fd);
    free(p);
    return -1;
  }
  if (listen(fd, 16) < 0) {
    sock_error("listen");
    close(fd);
    free(p);
    return -1;
  }
  free(p);
  return (int64_t)fd;
}

BP_EXPORT int64_t bloodplayer_ctl_accept(int64_t listener) {
  if (listener < 0) return -1;
  int fd = accept4((int)listener, NULL, NULL, SOCK_CLOEXEC);
  if (fd < 0) return -1;
  struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  return (int64_t)fd;
}

BP_EXPORT int64_t bloodplayer_ctl_read(int64_t fd, uint8_t *out, uint64_t cap) {
  if (fd < 0 || !out || cap == 0) return -1;
  ssize_t n = read((int)fd, out, (size_t)cap);
  if (n < 0) return -1;
  return (int64_t)n;
}

BP_EXPORT int64_t bloodplayer_ctl_write(int64_t fd, const uint8_t *bytes, uint64_t len) {
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < len) {
    ssize_t n = write((int)fd, bytes + off, (size_t)(len - off));
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    off += (size_t)n;
  }
  return 0;
}

BP_EXPORT int64_t bloodplayer_ctl_close(int64_t fd) {
  if (fd >= 0) close((int)fd);
  return 0;
}

BP_EXPORT int64_t bloodplayer_ctl_connect(const uint8_t *path, uint64_t len) {
  bp_clear_error();
  char *p = bp_strdup_slice(path, len, "socket path");
  if (!p) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(p) >= sizeof(addr.sun_path)) {
    bp_set_error("socket path too long: %s", p);
    free(p);
    return -1;
  }
  strcpy(addr.sun_path, p);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    sock_error("socket");
    free(p);
    return -1;
  }
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    sock_error("connect");
    close(fd);
    free(p);
    return -1;
  }
  struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  free(p);
  return (int64_t)fd;
}

BP_EXPORT int64_t bloodplayer_unlink(const uint8_t *path, uint64_t len) {
  char *p = bp_strdup_slice(path, len, "path");
  if (!p) return -1;
  int r = unlink(p);
  free(p);
  return r == 0 ? 0 : -1;
}
