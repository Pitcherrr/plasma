// Tiny single-threaded static-file HTTP/1.0 server used only by tests/smoke.sh to exercise
// network URLs without any external runtime. Usage: http_serve DIR [PORT] (PORT 0 = ephemeral;
// prints the bound port on stdout, one request at a time).
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void send_all(int fd, const char *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, buf + off, len - off, 0);
    if (n <= 0) break;
    off += (size_t)n;
  }
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: http_serve DIR [PORT]\n");
    return 2;
  }
  if (chdir(argv[1]) != 0) {
    perror("chdir");
    return 1;
  }
  int port = argc > 2 ? atoi(argv[2]) : 0;
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) return 1;
  int one = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((uint16_t)port);
  if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    perror("bind");
    return 1;
  }
  socklen_t alen = sizeof(addr);
  if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) return 1;
  if (listen(srv, 16) != 0) return 1;
  printf("%u\n", (unsigned)ntohs(addr.sin_port));
  fflush(stdout);
  for (;;) {
    int fd = accept(srv, NULL, NULL);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    char req[4096];
    size_t used = 0;
    while (used + 1 < sizeof(req)) {
      ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
      if (n <= 0) break;
      used += (size_t)n;
      req[used] = '\0';
      if (strstr(req, "\r\n\r\n")) break;
    }
    req[used] = '\0';
    char method[16] = "", path[2048] = "";
    if (sscanf(req, "%15s %2047s", method, path) == 2 && strcmp(method, "GET") == 0) {
      char *q = strchr(path, '?');
      if (q) *q = '\0';
      const char *rel = path[0] == '/' ? path + 1 : path;
      if (strstr(rel, "..") || !*rel) {
        const char *notfound = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        send_all(fd, notfound, strlen(notfound));
      } else {
        FILE *f = fopen(rel, "rb");
        if (!f) {
          const char *notfound = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n";
          send_all(fd, notfound, strlen(notfound));
        } else {
          fseek(f, 0, SEEK_END);
          long sz = ftell(f);
          rewind(f);
          if (sz < 0) sz = 0;
          char hdr[256];
          int hl = snprintf(hdr, sizeof(hdr),
                            "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n"
                            "Content-Length: %ld\r\nConnection: close\r\n\r\n",
                            sz);
          send_all(fd, hdr, (size_t)hl);
          char buf[65536];
          size_t n;
          while ((n = fread(buf, 1, sizeof(buf), f)) > 0) send_all(fd, buf, n);
          fclose(f);
        }
      }
    }
    close(fd);
  }
  close(srv);
  return 0;
}
