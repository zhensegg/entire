#include "fs.h"
#include "../lib/lib.h"
#include "fat32/fat32.h"
#include "ext2/ext2.h"
#include "../memory/memory.h"
#include "pipe.h"
#include "../kernel/task.h"

struct fs_file {
    int refcount;
    char path[FS_PATH_MAX];
    unsigned int offset;
    struct fs_driver* driver;
    void* internal_data;
    int mode; // 0 = read/write, 1 = read-only, 2 = write-only
};

// Called with interrupts disabled.
static void put_file(struct fs_file* file) {
    if (--file->refcount != 0) return;
    if (file->driver->close) {
        file->driver->close(file->offset, file->internal_data, file->mode);
    }
    kfree(file);
}

// Keep blocks in descriptor order. A high dup2 target needs only one block.
#define FD_BLOCK_SIZE 32u

struct fd_block {
    struct fd_block* next;
    unsigned int base;
    unsigned int occupied;
    struct fs_file* files[FD_BLOCK_SIZE];
};

static struct fd_block** fd_block_link(struct task* task, unsigned int base) {
    struct fd_block** link = &task->fd_blocks;
    while (*link && (*link)->base < base) link = &(*link)->next;
    return link;
}

static int lowest_free_fd(const struct task* task) {
    unsigned int base = 0;
    for (const struct fd_block* block = task->fd_blocks;
         block && block->base == base; block = block->next) {
        if (block->occupied != ~0u) return base + __builtin_ctz(~block->occupied);
        base += FD_BLOCK_SIZE;
    }
    return base <= __INT_MAX__ ? (int)base : -1;
}

static struct fs_file* file_for_fd(int fd) {
    if (fd < 0) return NULL;
    unsigned int base = (unsigned int)fd & ~(FD_BLOCK_SIZE - 1);
    struct fd_block* block = *fd_block_link(current_task, base);
    if (!block || block->base != base) return NULL;
    return block->files[fd - base];
}

// The caller owns a file reference. Successful installation transfers it to
// the descriptor and drops any replaced reference with interrupts disabled.
static int install_fd(struct task* task, int fd, struct fs_file* file) {
    if (fd < 0) return -1;
    unsigned int base = (unsigned int)fd & ~(FD_BLOCK_SIZE - 1);
    struct fd_block** link = fd_block_link(task, base);
    struct fd_block* block = *link;
    if (!block || block->base != base) {
        block = kmalloc(sizeof(*block));
        if (!block) return -1;
        *block = (struct fd_block){ .next = *link, .base = base };
        *link = block;
    }
    unsigned int index = fd - base;
    struct fs_file* replaced = block->files[index];
    block->files[index] = file;
    block->occupied |= 1u << index;
    if (replaced) put_file(replaced);
    return 0;
}

// Detach first, so closing the file cannot observe a stale descriptor.
static struct fs_file* take_fd(struct task* task, int fd) {
    if (fd < 0) return NULL;
    unsigned int base = (unsigned int)fd & ~(FD_BLOCK_SIZE - 1);
    struct fd_block** link = fd_block_link(task, base);
    struct fd_block* block = *link;
    if (!block || block->base != base) return NULL;
    unsigned int index = fd - base;
    struct fs_file* file = block->files[index];
    if (!file) return NULL;

    block->files[index] = NULL;
    block->occupied &= ~(1u << index);
    if (!block->occupied) {
        *link = block->next;
        kfree(block);
    }
    return file;
}

static struct mount_point mount_points[MAX_MOUNT_POINTS];

static struct fs_driver fat32_fs_driver;
extern struct fs_driver ext2_fs_driver;
static int disk_fs_busy;
static struct task* disk_fs_owner;
static unsigned int disk_fs_depth;

static int is_disk_fs(const struct fs_driver* driver) {
    return driver == &ext2_fs_driver || driver == &fat32_fs_driver;
}

void fs_lock_disk(void) {
    if (disk_fs_busy && disk_fs_owner == current_task) {
        disk_fs_depth++;
        return;
    }
    while (__sync_lock_test_and_set(&disk_fs_busy, 1)) yield();
    disk_fs_owner = current_task;
    disk_fs_depth = 1;
}

void fs_unlock_disk(void) {
    if (--disk_fs_depth) return;
    disk_fs_owner = NULL;
    __sync_lock_release(&disk_fs_busy);
}

// Serialize complete filesystem operations across the disk worker and callers.
#define FS_CALL(driver, expression) ({            \
    int disk = is_disk_fs(driver);               \
    if (disk) fs_lock_disk();                     \
    int result = (expression);                   \
    if (disk) fs_unlock_disk();                   \
    result;                                      \
})

int fs_file_is_disk(const struct fs_file* file) {
    return is_disk_fs(file->driver);
}

int fs_mount(const char* prefix, struct fs_driver* driver) {
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!mount_points[i].used) {
            mount_points[i].used = 1;
            strcpy(mount_points[i].prefix, prefix);
            mount_points[i].driver = driver;
            return 0;
        }
    }
    return -1;
}

struct fs_driver* fs_get_driver(const char* path, const char** out_relative_path) {
    int best_match = -1;
    int best_match_len = -1;
    
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (mount_points[i].used) {
            int len = strlen(mount_points[i].prefix);
            if (strncmp(path, mount_points[i].prefix, len) == 0) {
                if (path[len] == '/' || path[len] == '\0' || len == 1) {
                    if (len > best_match_len) {
                        best_match = i;
                        best_match_len = len;
                    }
                }
            }
        }
    }
    
    if (best_match >= 0) {
        if (out_relative_path) {
            *out_relative_path = path + best_match_len;
            if (**out_relative_path == '/') (*out_relative_path)++;
        }
        return mount_points[best_match].driver;
    }
    
    return NULL;
}


static int fat_open(const char* path) {
    if (fat32_get_file_size(path) >= 0) return 0;
    return -1;
}
static int fat_read(const char* path, char* buf, size_t size, unsigned int offset) {
    int file_size = fat32_get_file_size(path);
    if (file_size < 0) return -1;
    
    int to_read = size;
    if (offset >= (unsigned int)file_size) to_read = 0;
    else if (offset + size > (unsigned int)file_size) to_read = file_size - offset;
    
    if (to_read <= 0) return 0;
    
    int read = fat32_read_file_ex(path, (unsigned char*)buf, to_read, offset);
    if (read < 0) return -1;
    return read;
}
static int fat_write(const char* path, const char* data, size_t size, unsigned int offset) {
    if (offset + size < offset || offset + size > 0x7fffffffu) return -1;
    return fat32_write_file_ex(path, (const unsigned char*)data, size, offset);
}
static int fat_create_file(const char* path) { return fat32_create_file(path, 0); }
static int fat_create_dir(const char* path) { return fat32_create_file(path, 0x10); }
static int fat_delete_file(const char* path) { return fat32_delete_file(path); }
static int fat_list(const char* path, char* output, unsigned int output_size, int detailed) {
    return fat32_list_dir(path, output, output_size, detailed);
}
static int fat_get_size(const char* path) { return fat32_get_file_size(path); }
static int fat_is_dir(const char* path) { return fat32_is_dir(path); }

static struct fs_driver fat32_fs_driver = {
    .open = fat_open,
    .read = fat_read,
    .write = fat_write,
    .create_file = fat_create_file,
    .create_dir = fat_create_dir,
    .delete_file = fat_delete_file,
    .list_dir = fat_list,
    .get_size = fat_get_size,
    .is_dir = fat_is_dir
};

extern void devfs_init(void);

void fs_init(void) {
    int fat_mounted = fat32_init() == 0;
    int ext_mounted = ext2_init() == 0;
    
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) mount_points[i].used = 0;
    
    if (ext_mounted) fs_mount("/", &ext2_fs_driver);
    if (fat_mounted) fs_mount("/fat32", &fat32_fs_driver);
    devfs_init();
}

int fs_pipe(int fd_array[2]) {
    extern struct fs_driver pipe_fs_driver;
    
    pipe_t* p = (pipe_t*)kmalloc(sizeof(pipe_t));
    if (!p) return -1;
    
    struct fs_file* reader = kmalloc(sizeof(*reader));
    struct fs_file* writer = kmalloc(sizeof(*writer));
    if (!reader || !writer) goto fail;

    *p = (pipe_t){ .readers = 1, .writers = 1 };
    *reader = (struct fs_file){ .refcount = 1, .path = "pipe", .offset = (unsigned int)p,
                               .driver = &pipe_fs_driver, .internal_data = p, .mode = 1 };
    *writer = (struct fs_file){ .refcount = 1, .path = "pipe", .offset = (unsigned int)p,
                               .driver = &pipe_fs_driver, .internal_data = p, .mode = 2 };

    unsigned int flags = irq_save();
    int read_fd = lowest_free_fd(current_task);
    if (install_fd(current_task, read_fd, reader) < 0) {
        irq_restore(flags);
        goto fail;
    }
    int write_fd = lowest_free_fd(current_task);
    if (install_fd(current_task, write_fd, writer) < 0) {
        take_fd(current_task, read_fd);
        irq_restore(flags);
        goto fail;
    }
    irq_restore(flags);

    fd_array[0] = read_fd;
    fd_array[1] = write_fd;
    return 0;

fail:
    kfree(reader);
    kfree(writer);
    kfree(p);
    return -1;
}

// Resolves a path against the current working directory.
// Returns 0 on success, -1 if the path is malformed or too long.
// The output buffer must hold at least FS_PATH_MAX bytes.
int fs_resolve_path(const char* input_path, char* absolute_path) {
    char temp[FS_PATH_MAX];
    int t_idx;

    if (!input_path || strlen(input_path) >= FS_PATH_MAX) return -1;

    if (input_path[0] == '/') {
        strcpy(absolute_path, input_path);
    } else {
        const char* cwd = fs_get_cwd();
        size_t cwd_len = strlen(cwd);
        if (cwd_len + 1 + strlen(input_path) >= FS_PATH_MAX) return -1;
        strcpy(absolute_path, cwd);
        if (cwd_len > 0 && absolute_path[cwd_len - 1] != '/') {
            absolute_path[cwd_len++] = '/';
        }
        strcpy(absolute_path + cwd_len, input_path);
    }
    
    // Normalize the absolute path to handle . and .. directories.
    temp[0] = '/';
    temp[1] = '\0';
    t_idx = 1;
    
    int i = 0;
    while (absolute_path[i] != '\0') {
        if (absolute_path[i] == '/') {
            i++;
            continue;
        }
        
        char token[64];
        int tok_idx = 0;
        while (absolute_path[i] != '\0' && absolute_path[i] != '/') {
            if (tok_idx >= 63) return -1; // Path component too long
            token[tok_idx++] = absolute_path[i++];
        }
        token[tok_idx] = '\0';
        
        if (strcmp(token, ".") == 0) {
            continue;
        } else if (strcmp(token, "..") == 0) {
            if (t_idx > 1) {
                t_idx--;
                while (t_idx > 0 && temp[t_idx-1] != '/') t_idx--;
            }
        } else {
            if (t_idx + tok_idx + 2 >= FS_PATH_MAX) return -1; // Result too long
            for(int k=0; k<tok_idx; k++) {
                temp[t_idx++] = token[k];
            }
            temp[t_idx++] = '/';
        }
    }
    
    if (t_idx > 1) {
        temp[t_idx-1] = '\0'; // Remove trailing slash unless it is just the root directory.
    } else {
        temp[1] = '\0';
    }
    
    strcpy(absolute_path, temp);
    return 0;
}

int fs_has_file_state(const void* state) {
    for (const struct fd_block* block = current_task->fd_blocks; block; block = block->next) {
        for (unsigned int bits = block->occupied; bits; bits &= bits - 1) {
            if (block->files[__builtin_ctz(bits)]->internal_data == state) return 1;
        }
    }
    return 0;
}

int fs_open(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    
    int open_err = driver->open ? FS_CALL(driver, driver->open(rel_path)) : 0;
    if (open_err < 0) return open_err;
    
    struct fs_file* file = kmalloc(sizeof(*file));
    if (!file) return -1;
    *file = (struct fs_file){ .refcount = 1, .driver = driver };
    strcpy(file->path, rel_path);

    unsigned int irq_flags = irq_save();
    int fd = lowest_free_fd(current_task);
    if (install_fd(current_task, fd, file) < 0) {
        irq_restore(irq_flags);
        kfree(file);
        return -1;
    }
    if (driver->bind_file && driver->bind_file(file->path, &file->internal_data) < 0) {
        take_fd(current_task, fd);
        irq_restore(irq_flags);
        kfree(file);
        return -1;
    }
    irq_restore(irq_flags);
    return fd;
}

static int read_file(struct fs_file* file, char* buf, size_t size, int try_only) {
    if (!file || file->mode == 2 || !file->driver->read) return -1;

    int bytes = try_only
        ? file->driver->try_read(file->path, buf, size, file->offset)
        : file->driver->read(file->path, buf, size, file->offset);
    extern struct fs_driver pipe_fs_driver;
    if (bytes > 0 && file->driver != &pipe_fs_driver) file->offset += bytes;
    return bytes;
}

static int write_file(struct fs_file* file, const char* data, size_t size, int try_only) {
    if (!file || file->mode == 1 || !file->driver->write) return -1;

    int bytes = try_only
        ? file->driver->try_write(file->path, data, size, file->offset)
        : file->driver->write(file->path, data, size, file->offset);
    extern struct fs_driver pipe_fs_driver;
    if (bytes > 0 && file->driver != &pipe_fs_driver) file->offset += bytes;
    return bytes;
}

int fs_read(int fd, char* buf, size_t size) {
    struct fs_file* file = file_for_fd(fd);
    if (!file) return -1;
    return FS_CALL(file->driver, read_file(file, buf, size, 0));
}

int fs_write(int fd, const char* data, size_t size) {
    struct fs_file* file = file_for_fd(fd);
    if (!file) return -1;
    return FS_CALL(file->driver, write_file(file, data, size, 0));
}

int fs_try_read_file(struct fs_file* file, char* buf, size_t size) {
    if (!file->driver->try_read) return -1;
    return read_file(file, buf, size, 1);
}

int fs_try_write_file(struct fs_file* file, const char* data, size_t size) {
    if (!file->driver->try_write) return -1;
    return write_file(file, data, size, 1);
}

int fs_disk_read_file(struct fs_file* file, char* buf, size_t size) {
    return FS_CALL(file->driver, read_file(file, buf, size, 0));
}

int fs_disk_write_file(struct fs_file* file, const char* buf, size_t size) {
    return FS_CALL(file->driver, write_file(file, buf, size, 0));
}

int fs_seek(int fd, unsigned int offset) {
    struct fs_file* file = file_for_fd(fd);
    extern struct fs_driver pipe_fs_driver;
    if (!file || file->driver == &pipe_fs_driver) return -1;
    FS_CALL(file->driver, file->offset = offset);
    return 0;
}

struct fs_file* fs_retain_file(int fd) {
    unsigned int flags = irq_save();
    struct fs_file* file = file_for_fd(fd);
    if (file) file->refcount++;
    irq_restore(flags);
    return file;
}

void fs_release_file(struct fs_file* file) {
    unsigned int flags = irq_save();
    put_file(file);
    irq_restore(flags);
}

int fs_init_task_files(struct task* task, const struct task* parent) {
    task->fd_blocks = NULL;
    if (!parent) return 0;

    // The parent is the calling task. It cannot change its own descriptor
    // table here, though other tasks can drop references to shared files.
    struct fd_block** link = &task->fd_blocks;
    for (const struct fd_block* source = parent->fd_blocks; source; source = source->next) {
        struct fd_block* block = kmalloc(sizeof(*block));
        if (!block) {
            fs_close_task_files(task);
            return -1;
        }
        *block = *source;
        block->next = NULL;

        unsigned int flags = irq_save();
        for (unsigned int bits = block->occupied; bits; bits &= bits - 1)
            block->files[__builtin_ctz(bits)]->refcount++;
        irq_restore(flags);

        *link = block;
        link = &block->next;
    }
    return 0;
}

void fs_close_task_files(struct task* task) {
    unsigned int flags = irq_save();
    struct fd_block* block = task->fd_blocks;
    task->fd_blocks = NULL;
    irq_restore(flags);

    while (block) {
        struct fd_block* next = block->next;
        flags = irq_save();
        for (unsigned int bits = block->occupied; bits; bits &= bits - 1)
            put_file(block->files[__builtin_ctz(bits)]);
        irq_restore(flags);
        kfree(block);
        block = next;
    }
}

int fs_close(int fd) {
    unsigned int flags = irq_save();
    struct fs_file* file = take_fd(current_task, fd);
    if (!file) {
        irq_restore(flags);
        return -1;
    }
    put_file(file);
    irq_restore(flags);
    return 0;
}

int fs_dup2(int oldfd, int newfd) {
    unsigned int flags = irq_save();
    struct fs_file* file = file_for_fd(oldfd);
    if (!file || newfd < 0) {
        irq_restore(flags);
        return -1;
    }
    if (oldfd != newfd) {
        file->refcount++;
        if (install_fd(current_task, newfd, file) < 0) {
            put_file(file);
            newfd = -1;
        }
    }
    irq_restore(flags);
    return newfd;
}

int fs_create_file(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    return FS_CALL(driver, driver->create_file(rel_path));
}

int fs_create_dir(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    return FS_CALL(driver, driver->create_dir(rel_path));
}

int fs_delete(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    return FS_CALL(driver, driver->delete_file(rel_path));
}

int fs_list(const char* path, char* output, unsigned int output_size, int detailed) {
    if (!output_size) return -1;
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    
    output[0] = '\0';
    
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    
    if (strcmp(abs_path, "/") == 0) {
        const char* dev = detailed ? "2026-01-01 00:00  0  /dev\n" : "/dev ";
        if (strlen(dev) < output_size) strcpy(output, dev);
    }
    
    if (driver == &ext2_fs_driver) {
        unsigned int prefix = strlen(output);
        int result = FS_CALL(driver, driver->list_dir(rel_path, output + prefix,
                                                    output_size - prefix, detailed));
        return result >= 0 || prefix ? 0 : -1;
    }

    if (driver && driver->list_dir) {
        // A kernel task stack is only one page, so a 2KB scratch buffer
        // cannot live on the stack; use the heap instead.
        char* drv_out = (char*)kmalloc(2048);
        if (!drv_out) return -1;
        drv_out[0] = '\0';
        int res = FS_CALL(driver, driver->list_dir(rel_path, drv_out, 2048, detailed));
        if (res >= 0) {
            if (strlen(output) + strlen(drv_out) < output_size) {
                strcat(output, drv_out);
            }
            kfree(drv_out);
            return 0;
        }
        kfree(drv_out);
    }
    
    if (output[0] != '\0') return 0;
    return -1;
}

int fs_change_dir(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    
    if (current_task && FS_CALL(driver, driver->is_dir(rel_path)) == 1) {
        strcpy(current_task->cwd, abs_path);
        return 0;
    }
    return -1;
}

const char* fs_get_cwd(void) {
    return current_task ? current_task->cwd : "/";
}

int fs_exists(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    return (FS_CALL(driver, driver->get_size(rel_path)) >= 0);
}

int fs_chown(const char* path, int uid, int gid) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver || !driver->chown) return -1;
    return FS_CALL(driver, driver->chown(rel_path, uid, gid));
}

int fs_chmod(const char* path, int mode) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver || !driver->chmod) return -1;
    return FS_CALL(driver, driver->chmod(rel_path, mode));
}

int fs_stat(const char* path, struct fs_stat* st) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver || !driver->stat) return -1;
    return FS_CALL(driver, driver->stat(rel_path, st));
}
