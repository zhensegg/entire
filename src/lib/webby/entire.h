#ifndef ENTIRE_WEBBY_PLATFORM_H
#define ENTIRE_WEBBY_PLATFORM_H
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "abi/stack.h"
#include "lib/format.h"

typedef int webby_socket_t;
#define WB_ALIGN(n) __attribute__((aligned(n)))
#define WB_INVALID_SOCKET (-1)
#define assert(expr) do { if (!(expr)) exit(1); } while (0)

static inline int tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static inline int isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int isxdigit(int c) { return isdigit(c) || (tolower(c) >= 'a' && tolower(c) <= 'f'); }
static inline uint64_t wb_now(void) { return raw_syscall0(SYS_MONOTONIC_MS); }
static inline int wb_valid_socket(int fd) { return fd >= 0; }
static inline void wb_close_socket(int fd) { if (fd >= 0) close(fd); }
static inline int wb_set_blocking(int fd, int blocking) {
    (void)fd;
    (void)blocking;
    // The Entire profile uses only nonblocking operations and bounded bodies.
    return 0;
}
static inline int wb_config_incoming_socket(int fd) { (void)fd; return 0; }
static inline int send(int fd, const char* data, int len, int flags) {
    (void)flags;
    return tcp_try_write(fd, data, len);
}
static inline int recv(int fd, char* data, int len, int flags) {
    (void)flags;
    return tcp_try_read(fd, data, len);
}
static inline int wb_listen(unsigned port) {
    char command[] = "listen 00000 64";
    if (!port || port > 65535) return -1;
    // Netfs accepts a decimal port with leading zeroes.
    for (int i = 11; i >= 7; i--, port /= 10) command[i] = '0' + port % 10;
    int fd = open("/net/tcp/ctl");
    if (fd >= 0 && write(fd, command, sizeof(command)-1) != sizeof(command)-1) {
        close(fd);
        return -1;
    }
    return fd;
}
#endif
