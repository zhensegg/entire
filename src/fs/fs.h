#ifndef FS_H
#define FS_H

#include "../kernel/kernel.h"

#define FS_TYPE_FILE 1
#define FS_TYPE_DIRECTORY 2

#define FS_PATH_MAX 256

struct fs_file;
struct task;

// Owned by a process, shared by all its native threads.
struct fs_context {
    struct service_quota* quota;
    struct fs_context* cwd_next;
    unsigned fd_count;
    struct fd_node* fd_root;
    unsigned int* socket_fds;
    unsigned int socket_capacity;
    char cwd[FS_PATH_MAX];
    _Atomic unsigned int umask;
};

#ifndef FS_STAT_DEFINED
#define FS_STAT_DEFINED
struct fs_stat {
    unsigned int mode;
    unsigned int uid;
    unsigned int gid;
    unsigned int size;
};
#endif

struct fs_driver {
    int (*open)(const char* path);
    // Disk drivers with stable identity bind under the disk lock, before
    // publishing the descriptor. close must never sleep.
    int (*open_inode)(const char* path, void** state);
    int (*read_at)(void* state, char* buf, size_t size, unsigned offset);
    int (*write_at)(void* state, const char* data, size_t size, unsigned offset);
    int (*sync)(void);
    int (*rename)(const char* old_path, const char* new_path);
    // Socket bindings return their one-based ownership key, other files return zero.
    // A control file can select its own operations for the opened instance.
    int (*bind_file)(char* path, void** state, struct fs_driver** operations);
    int (*read)(const char* path, char* buf, size_t size, unsigned int offset);
    int (*write)(const char* path, const char* data, size_t size, unsigned int offset);
    int (*replace_file)(const char* path, const char* expected, unsigned int old_size,
                        const char* data, unsigned int size);
    int (*create_file)(const char* path);
    int (*create_dir)(const char* path);
    int (*delete_file)(const char* path);
    int (*list_dir)(const char* path, char* output, unsigned int output_size, int detailed);
    int (*get_size)(const char* path);
    int (*is_dir)(const char* path);
    int (*chown)(const char* path, int uid, int gid);
    int (*chmod)(const char* path, int mode);
    int (*stat)(const char* path, struct fs_stat* st);
    int (*close)(unsigned int offset, void* internal_data, int mode);
    int (*read_state)(void* state, char* buf, size_t size, int blocking);
    int (*write_state)(void* state, const char* data, size_t size, int blocking,
                       unsigned* progress);
    // A cancellable write returns a nonzero request token in progress.
    void (*cancel_write)(void* state, unsigned token);
    int (*poll_device)(const char* path, const struct task* owner, int writing,
                       char* buf, unsigned size, unsigned* progress);
    int (*try_read)(const char* path, char* buf, size_t size, unsigned int offset);
    int (*try_write)(const char* path, const char* data, size_t size, unsigned int offset);
};

#define MAX_MOUNT_POINTS 8

struct mount_point {
    int used;
    char prefix[64];
    struct fs_driver* driver;
};

int fs_mount(const char* prefix, struct fs_driver* driver);
struct fs_driver* fs_get_driver(const char* path, const char** out_relative_path);

int fs_init(void);
int fs_init_context(struct fs_context* files, const struct fs_context* parent,
                    struct service_quota* quota);
void fs_close_context(struct fs_context* files);

// uring holds the scheduler lock across each call. Installation consumes
// the accepted file even if the descriptor table cannot grow.
int fs_tcp_socket(const struct fs_file* file);
int fs_tcp_try(int fd, unsigned operation, void* buffer, unsigned size);
int fs_try_accept(struct fs_file* listener, struct fs_file** child);
int fs_install_accepted(struct fs_file* child, uint64_t owner);
int fs_service_console(void);
int fs_open(const char* path);
int fs_open_owned(const char* path, uint64_t owner);
int fs_pipe_owned(int fd[2], uint64_t owner);
int fs_dup2_owned(int oldfd, int newfd, uint64_t owner);
int fs_share_fd(int fd, uint64_t owner);
unsigned fs_reap_spring(uint64_t owner);
void fs_forget_springs(struct fs_context* files);
int fs_read(int fd, char* buf, size_t size);
int fs_write(int fd, const char* data, size_t size);
int fs_pread(int fd, char* buf, size_t size, unsigned offset);
int fs_pwrite(int fd, const char* buf, size_t size, unsigned offset);
int fs_sync(int fd);
int fs_rename(const char* old_path, const char* new_path);
int fs_seek(int fd, unsigned int offset);
int fs_close(int fd);
int fs_pipe(int fd[2]);
int fs_dup2(int oldfd, int newfd);

int fs_replace_file(const char* path, const char* expected, unsigned int old_size,
                    const char* data, unsigned int size);
int fs_create_file(const char* path);
int fs_create_dir(const char* path);
int fs_delete(const char* path);
int fs_list(const char* path, char* output, unsigned int output_size, int detailed);
int fs_resolve_path(const char* input_path, char* abs_path);
int fs_change_dir(const char* path);
void fs_copy_cwd(char* dst);
int fs_exists(const char* path);
int fs_chown(const char* path, int uid, int gid);
int fs_chmod(const char* path, int mode);
int fs_get_file_size(const char* path);
int fs_stat(const char* path, struct fs_stat* st);
// A retained file remains valid after its descriptor is closed or reused.
struct fs_file* fs_retain_file(int fd);
void fs_release_file(struct fs_file* file);
void fs_cancel_write(struct fs_file* file, unsigned token);

#define FS_IO_WOULD_BLOCK (-2)
void fs_lock_disk(void);
void fs_unlock_disk(void);
int fs_file_is_disk(const struct fs_file* file);
int fs_disk_read_file(struct fs_file* file, char* buf, size_t size);
int fs_disk_write_file(struct fs_file* file, const char* buf, size_t size);
int fs_file_allows(const struct fs_file* file, int writing);
int fs_try_io(struct fs_file* file, const struct task* owner, int writing,
              char* buf, unsigned size, unsigned* progress, int stream);

#endif
