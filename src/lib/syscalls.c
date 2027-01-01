#include "syscalls.h"
#include "syscall_raw.h"
#include "abi/stack.h"
#include "abi/vfs.h"

extern uint64_t st_current(void) __attribute__((weak));

int rename(const char* old_path, const char* new_path) {
    return raw_syscall2(SYS_RENAME, (uintptr_t)old_path, (uintptr_t)new_path);
}

int seek(int fd, unsigned int offset) {
    return raw_syscall2(9, fd, offset);
}

int fsync(int fd) {
    return raw_syscall1(SYS_FSYNC, fd);
}

int pread(int fd, void* buf, unsigned int size, uint64_t offset) {
    return raw_syscall4(SYS_PREAD, fd, (uintptr_t)buf, size, offset);
}

int pwrite(int fd, const void* buf, unsigned int size, uint64_t offset) {
    return raw_syscall4(SYS_PWRITE, fd, (uintptr_t)buf, size, offset);
}

int tcp_try_accept(int fd) {
    return raw_syscall4(SYS_TCP_TRY, fd, TCP_TRY_ACCEPT, 0, 0);
}

int tcp_try_read(int fd, void* buf, unsigned len) {
    return raw_syscall4(SYS_TCP_TRY, fd, TCP_TRY_READ, (uintptr_t)buf, len);
}

int tcp_try_write(int fd, const void* buf, unsigned len) {
    return raw_syscall4(SYS_TCP_TRY, fd, TCP_TRY_WRITE, (uintptr_t)buf, len);
}

int network_control(unsigned op, struct network_info* info) {
    return raw_syscall2(SYS_NETWORK, op, (uintptr_t)info);
}

int fw_control(unsigned op, void* buffer, unsigned size) {
    return raw_syscall3(SYS_FIREWALL, op, (uintptr_t)buffer, size);
}

int log_info(unsigned index, struct log_info* info) {
    return raw_syscall2(SYS_LOG_INFO, index, (uintptr_t)info);
}

int log_sync(void) {
    return raw_syscall0(SYS_LOG_SYNC);
}

int service_stopping(void) {
    return raw_syscall0(SYS_SERVICE_STOPPING);
}

int service_ready(void) {
    return raw_syscall0(SYS_SERVICE_READY);
}

int service_info(unsigned index, struct service_info* info) {
    return raw_syscall2(SYS_SERVICE_INFO, index, (uintptr_t)info);
}

int service_control(const char* name, unsigned action) {
    return raw_syscall2(SYS_SERVICE_CONTROL, (uintptr_t)name, action);
}

int get_service_usage(struct service_usage* usage) {
    return raw_syscall1(SYS_SERVICE_USAGE, (uintptr_t)usage);
}

static uint64_t spring_id(void) {
    return st_current ? st_current() : 0;
}

// Keep native programs independent of the runtime. Only a running Spring
// handles the call, including errors such as a full ring pool.
extern int st_libc_io(int, int, void*, int, int*) __attribute__((weak));

int write(int fd, const char* data, int size) {
    int result;
    if (st_libc_io && st_libc_io(URING_OP_WRITE, fd, (void*)data, size, &result)) return result;
    return raw_syscall3(7, fd, (uintptr_t)data, size);
}

void print(const char* str) {
    int len = 0;
    while(str[len]) len++;
    write(1, str, len);
}

void exit(int status) {
    raw_syscall1(2, status);
}

int read(int fd, char* buf, int count) {
    int result;
    if (st_libc_io && st_libc_io(URING_OP_READ, fd, buf, count, &result)) return result;
    return raw_syscall3(3, fd, (uintptr_t)buf, count);
}

extern void st_after_fork(void) __attribute__((weak));

static int fork_with_flags(unsigned syscall) {
    int pid = raw_syscall0(syscall);
    if (!pid && st_after_fork) st_after_fork();
    return pid;
}

int fork(void) {
    return fork_with_flags(18);
}

int fork_foreground(void) {
    return fork_with_flags(34);
}

int exec(const char* path, const char* args) {
    return raw_syscall2(19, (uintptr_t)path, (uintptr_t)args);
}

int spawn(const char* path, const char* args) {
    int pid = fork();
    if (pid == 0) {
        if (exec(path, args) < 0) {
            print("\033[91m");
            print(path);
            print(": command not found\033[0m\n");
            exit(1);
        }
    }
    return pid;
}

int wait(int pid) {
    return raw_syscall1(5, pid);
}

int pipe(int fd[2]) {
    uint64_t id = spring_id();
    return raw_syscall2(id ? SYS_SPRING_PIPE : 17, (uintptr_t)fd, id);
}

// st_sleep declines calls outside a Spring, including on an idle worker.
extern int st_sleep(unsigned int ms) __attribute__((weak));

void sleep(unsigned int ms) {
    if (st_sleep && st_sleep(ms) != -1) return;
    raw_syscall1(22, ms);
}

int dup2(int oldfd, int newfd) {
    uint64_t id = spring_id();
    return raw_syscall3(id ? SYS_SPRING_DUP2 : 21, oldfd, newfd, id);
}

int open(const char* path) {
    uint64_t id = spring_id();
    return raw_syscall2(id ? SYS_SPRING_OPEN : 6, (uintptr_t)path, id);
}

int create_file(const char* path) {
    return raw_syscall1(15, (uintptr_t)path);
}

int close(int fd) {
    return raw_syscall1(8, fd);
}

int mkdir(const char* path) {
    return raw_syscall1(10, (uintptr_t)path);
}

int listdir(const char* path, char* buf, int size, int detailed) {
    return raw_syscall4(11, (uintptr_t)path, (uintptr_t)buf, size, detailed);
}

int unlink(const char* path) {
    return raw_syscall1(12, (uintptr_t)path);
}

int chdir(const char* path) {
    return raw_syscall1(13, (uintptr_t)path);
}

int getcwd(char* buf, int size) {
    return raw_syscall2(14, (uintptr_t)buf, size);
}

int gettime(int* time_arr) {
    return raw_syscall1(16, (uintptr_t)time_arr);
}

int kill(unsigned int pid, int signal) {
    return raw_syscall2(23, pid, signal);
}

int get_processes(void* buffer, int max_count) {
    return raw_syscall2(24, (uintptr_t)buffer, max_count);
}

int getuid(void) {
    return raw_syscall0(25);
}

int setuid(unsigned int uid) {
    return raw_syscall1(26, uid);
}

int getgid(void) {
    return raw_syscall0(27);
}

int setgid(unsigned int gid) {
    return raw_syscall1(28, gid);
}

int chown(const char* path, int uid, int gid) {
    return raw_syscall3(29, (uintptr_t)path, uid, gid);
}

int chmod(const char* path, int mode) {
    return raw_syscall2(30, (uintptr_t)path, mode);
}

int umask(int mask) {
    return raw_syscall1(31, mask);
}

int stat(const char* path, struct fs_stat* st) {
    return raw_syscall2(32, (uintptr_t)path, (uintptr_t)st);
}

int geteuid(void) {
    return raw_syscall0(33);
}

// Weak links keep programs that do not use Springs independent of the
// runtime. A pending wait has one consumer on its native ring owner.
extern int st_uring_wait(int, struct uring_cqe*, int, unsigned) __attribute__((weak));
extern int st_uring_reserved(int) __attribute__((weak));

extern void st_ring_acquired(int ring) __attribute__((weak));
extern void st_ring_released(int ring) __attribute__((weak));

int uring_create(unsigned int entries) {
    int ring = raw_syscall1(SYS_URING_CREATE, entries);
    if (ring >= 0 && st_ring_acquired) st_ring_acquired(ring);
    return ring;
}

int uring_submit(int ring, const struct uring_sqe* sqe) {
    if (st_uring_reserved && st_uring_reserved(ring)) return -1;
    uint64_t id = spring_id();
    return raw_syscall3(id ? SYS_URING_SUBMIT_SPRING : SYS_URING_SUBMIT, ring, (uintptr_t)sqe, id);
}

int uring_wait(int ring, struct uring_cqe* cqes, int max, unsigned int timeout_ms) {
    if (st_uring_wait) return st_uring_wait(ring, cqes, max, timeout_ms);
    return raw_syscall4(SYS_URING_WAIT, ring, (uintptr_t)cqes, max, timeout_ms);
}

int uring_free(int ring) {
    if (st_uring_reserved && st_uring_reserved(ring)) return -1;
    int result = raw_syscall1(SYS_URING_FREE, ring);
    if (!result && st_ring_released) st_ring_released(ring);
    return result;
}

int get_system_info(struct system_info* info) {
    return raw_syscall1(35, (uintptr_t)info);
}

int replace_file(const char* path, const char* expected, unsigned int old_size,
                 const char* data, unsigned int size) {
    return raw_syscall5(36, (uintptr_t)path, (uintptr_t)expected, old_size, (uintptr_t)data, size);
}
