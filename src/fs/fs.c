#include "fs.h"
#include "../lib/lib.h"
#include "fat32/fat32.h"
#include "../memory/memory.h"
#include "pipe.h"
#include "../kernel/task.h"

#define MAX_OPEN_FILES 16

struct fs_file {
    int used;
    int refcount;
    char path[FS_PATH_MAX];
    unsigned int offset;
    struct fs_driver* driver;
    void* internal_data;
    int mode; // 0 = read/write, 1 = read-only, 2 = write-only
};

static struct fs_file global_fd_table[MAX_OPEN_FILES];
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
    int file_size = fat32_get_file_size(path);
    if (file_size < 0) file_size = 0;
    
    unsigned int new_size = file_size;
    if (offset + size < offset || offset + size > 0x7fffffffu) return -1;
    if (offset + size > (unsigned int)file_size) new_size = offset + size;
    
    unsigned char* temp_buf = (unsigned char*)kmalloc(new_size + 512);
    if (!temp_buf) return -1;
    
    if (file_size > 0 && fat32_read_file(path, temp_buf) != file_size) {
        kfree(temp_buf);
        return -1;
    }
    if (offset > (unsigned int)file_size) memset(temp_buf + file_size, 0, offset - file_size);
    
    for(size_t i = 0; i < size; i++) temp_buf[offset + i] = data[i];
    
    int written = fat32_write_file(path, temp_buf, new_size);
    kfree(temp_buf);
    
    if (written >= 0) return size;
    return -1;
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
extern void ext2_init(void);

void fs_init(void) {
    int fat_mounted = fat32_init() == 0;
    ext2_init();
    
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) mount_points[i].used = 0;
    
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        global_fd_table[i].used = 0;
        global_fd_table[i].refcount = 0;
        global_fd_table[i].internal_data = 0;
        global_fd_table[i].mode = 0;
    }
    
    fs_mount("/", &ext2_fs_driver);
    if (fat_mounted) fs_mount("/fat32", &fat32_fs_driver);
    devfs_init();
}

int fs_pipe(int fd_array[2]) {
    extern struct fs_driver pipe_fs_driver;
    
    pipe_t* p = (pipe_t*)kmalloc(sizeof(pipe_t));
    if (!p) return -1;
    
    // All four slot allocations plus table updates form one critical section,
    // so concurrent pipe() calls cannot interleave and corrupt the tables.
    unsigned int irq_flags = irq_save();
    
    int g_r = -1, g_w = -1;
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (!global_fd_table[i].used) {
            if (g_r == -1) g_r = i;
            else if (g_w == -1) { g_w = i; break; }
        }
    }
    if (g_r == -1 || g_w == -1) {
        irq_restore(irq_flags);
        kfree(p);
        return -1;
    }
    
    int l_r = -1, l_w = -1;
    for (int i = 0; i < FS_FD_LIMIT; i++) {
        if (!current_task->fd_table[i]) {
            if (l_r == -1) l_r = i;
            else if (l_w == -1) { l_w = i; break; }
        }
    }
    if (l_r == -1 || l_w == -1) {
        irq_restore(irq_flags);
        kfree(p);
        return -1;
    }
    
    p->read_pos = 0;
    p->write_pos = 0;
    p->bytes_available = 0;
    p->readers = 1;
    p->writers = 1;
    
    global_fd_table[g_r].used = 1;
    global_fd_table[g_r].refcount = 1;
    global_fd_table[g_r].offset = (unsigned int)p;
    global_fd_table[g_r].driver = &pipe_fs_driver;
    global_fd_table[g_r].internal_data = p;
    global_fd_table[g_r].mode = 1; // read-only
    strcpy(global_fd_table[g_r].path, "pipe");
    
    global_fd_table[g_w].used = 1;
    global_fd_table[g_w].refcount = 1;
    global_fd_table[g_w].offset = (unsigned int)p;
    global_fd_table[g_w].driver = &pipe_fs_driver;
    global_fd_table[g_w].internal_data = p;
    global_fd_table[g_w].mode = 2; // write-only
    strcpy(global_fd_table[g_w].path, "pipe");
    
    current_task->fd_table[l_r] = &global_fd_table[g_r];
    current_task->fd_table[l_w] = &global_fd_table[g_w];
    
    irq_restore(irq_flags);
    
    fd_array[0] = l_r;
    fd_array[1] = l_w;
    
    return 0;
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
    for (int i = 0; i < FS_FD_LIMIT; i++) {
        struct fs_file* file = current_task->fd_table[i];
        if (file && file->internal_data == state) return 1;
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
    
    // Slot allocation in both tables must be atomic, otherwise two
    // concurrently opening tasks can grab the same descriptor slot.
    unsigned int irq_flags = irq_save();
    int l_fd = -1;
    for (int i = 0; i < FS_FD_LIMIT; i++) {
        if (!current_task->fd_table[i]) {
            l_fd = i;
            break;
        }
    }
    if (l_fd == -1) {
        irq_restore(irq_flags);
        return -1;
    }
    
    int g_fd = -1;
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (!global_fd_table[i].used) {
            g_fd = i;
            break;
        }
    }
    if (g_fd == -1) {
        irq_restore(irq_flags);
        return -1;
    }
    
    global_fd_table[g_fd].used = 1;
    global_fd_table[g_fd].refcount = 1;
    strcpy(global_fd_table[g_fd].path, rel_path);
    global_fd_table[g_fd].offset = 0;
    global_fd_table[g_fd].driver = driver;
    global_fd_table[g_fd].internal_data = 0;
    global_fd_table[g_fd].mode = 0;
    
    struct fs_file* file = &global_fd_table[g_fd];
    if (driver->bind_file && driver->bind_file(file->path, &file->internal_data) < 0) {
        file->used = 0;
        irq_restore(irq_flags);
        return -1;
    }
    current_task->fd_table[l_fd] = file;
    irq_restore(irq_flags);
    return l_fd;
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

static struct fs_file* file_for_fd(int fd) {
    if (fd < 0 || fd >= FS_FD_LIMIT) return NULL;
    return current_task->fd_table[fd];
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

// Called with interrupts disabled. Detach the descriptor before dropping its reference.
static void put_file(struct fs_file* file) {
    if (--file->refcount != 0) return;
    if (file->driver->close) {
        file->driver->close(file->offset, file->internal_data, file->mode);
    }
    file->used = 0;
}

void fs_release_file(struct fs_file* file) {
    unsigned int flags = irq_save();
    put_file(file);
    irq_restore(flags);
}

static int close_task_fd(struct task* task, int fd) {
    if (fd < 0 || fd >= FS_FD_LIMIT) return -1;

    unsigned int flags = irq_save();
    struct fs_file* file = task->fd_table[fd];
    if (file) {
        task->fd_table[fd] = NULL;
        put_file(file);
    }
    irq_restore(flags);
    return file ? 0 : -1;
}

void fs_init_task_files(struct task* task, const struct task* parent) {
    unsigned int flags = irq_save();
    for (int fd = 0; fd < FS_FD_LIMIT; fd++) {
        struct fs_file* file = parent ? parent->fd_table[fd] : NULL;
        task->fd_table[fd] = file;
        if (file) file->refcount++;
    }
    irq_restore(flags);
}

void fs_close_task_files(struct task* task) {
    for (int fd = 0; fd < FS_FD_LIMIT; fd++) {
        close_task_fd(task, fd);
    }
}

int fs_close(int fd) {
    return close_task_fd(current_task, fd);
}

int fs_dup2(int oldfd, int newfd) {
    if (oldfd < 0 || oldfd >= FS_FD_LIMIT || newfd < 0 || newfd >= FS_FD_LIMIT) return -1;

    unsigned int flags = irq_save();
    struct fs_file* file = current_task->fd_table[oldfd];
    if (file && oldfd != newfd) {
        struct fs_file* replaced = current_task->fd_table[newfd];
        file->refcount++;
        current_task->fd_table[newfd] = file;
        if (replaced) put_file(replaced);
    }
    irq_restore(flags);
    return file ? newfd : -1;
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
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    
    output[0] = '\0';
    
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    
    if (strcmp(abs_path, "/") == 0) {
        if (detailed) {
            strcat(output, "2026-01-01 00:00  0  /dev\n");
        } else {
            strcat(output, "/dev ");
        }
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
