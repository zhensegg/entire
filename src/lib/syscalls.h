#ifndef SYSCALLS_H
#define SYSCALLS_H

#include "../kernel/stddef.h"

#include "../abi/uring.h"
#include "../abi/system.h"
#include "../abi/log.h"
#include "../abi/firewall.h"
#include "../abi/network.h"
int tcp_try_accept(int fd);
int tcp_try_read(int fd, void* buf, unsigned len);
int tcp_try_write(int fd, const void* buf, unsigned len);
int network_control(unsigned op, struct network_info* info);

int write(int fd, const char* data, int size);
void print(const char* str);
void exit(int status);
int read(int fd, char* buf, int count);
// Process management
int fork(void);
int fork_foreground(void);
int exec(const char* filename, const char* args);
int spawn(const char* path, const char* args);
int wait(int pid);
int pipe(int fd[2]);
int dup2(int oldfd, int newfd);
int open(const char* path);
int create_file(const char* path);
int close(int fd);
int mkdir(const char* path);
int listdir(const char* path, char* buf, int size, int detailed);
int unlink(const char* path);
int rename(const char* old_path, const char* new_path);
int fsync(int fd);
int seek(int fd, unsigned int offset);
int pread(int fd, void* buf, unsigned int size, uint64_t offset);
int pwrite(int fd, const void* buf, unsigned int size, uint64_t offset);
int chdir(const char* path);
int getcwd(char* buf, int size);
int gettime(int* time_arr);
void sleep(unsigned int ms);
int kill(unsigned int pid, int signal);
int get_processes(void* buffer, int max_count);
int fw_control(unsigned op, void* buffer, unsigned size);
int log_info(unsigned index, struct log_info* info);
int log_sync(void);
int service_ready(void);
// Returns 1 when draining, 0 while running, or -1 outside a supervised service.
int service_stopping(void);
int service_info(unsigned index, struct service_info* info);
int service_control(const char* name, unsigned action);
int get_service_usage(struct service_usage* usage);
int getuid(void);
int setuid(unsigned int uid);
int getgid(void);
int setgid(unsigned int gid);
int chown(const char* path, int uid, int gid);
int chmod(const char* path, int mode);
int umask(int mask);

#ifndef FS_STAT_DEFINED
#define FS_STAT_DEFINED
struct fs_stat {
    unsigned int mode;
    unsigned int uid;
    unsigned int gid;
    unsigned int size;
};
int replace_file(const char* path, const char* expected, unsigned int old_size,
                 const char* data, unsigned int size);

#endif

int stat(const char* path, struct fs_stat* st);
int geteuid(void);
int get_system_info(struct system_info* info);

// Async I/O (mini io_uring)
int uring_create(unsigned int entries);
int uring_submit(int ring, const struct uring_sqe* sqe);
int uring_wait(int ring, struct uring_cqe* cqes, int max, unsigned int timeout_ms);
int uring_free(int ring);

int replace_file(const char* path, const char* expected, unsigned int old_size,
                 const char* data, unsigned int size);

#endif
