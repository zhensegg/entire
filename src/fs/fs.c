#include "fs.h"
#include "abi/network.h"
#include "../lib/lib.h"
#include "fat32/fat32.h"
#include "ext2/ext2.h"
#include "ext4/ext4.h"
#include "drivers/block/block.h"
#include "../memory/memory.h"
#include "pipe.h"
#include "kernel/net/net.h"
#include "../kernel/task.h"
#include "kernel/log.h"

struct fs_file {
    int refcount;
    unsigned int socket_key; // One-based netfs binding, zero for other files.
    char path[FS_PATH_MAX];
    // Disk and network operations also hold their driver lock. Inherited
    // character devices can update this accounting from multiple CPUs.
    _Atomic unsigned int offset;
    struct fs_driver* driver;
    void* internal_data;
    int log_stream; // 1 stdout, 2 stderr. Travels with dup, fork and retained SQEs.
    int write_error; // Disk lock; consumed by fsync on this open description.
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

// A signed descriptor has 31 usable bits. Consume five at a time, with
// only two legal children at the root. Allocate paths only for occupied fds.
#define FD_ROOT_SHIFT 30
#define FD_BITS 5
#define FD_FANOUT (1u << FD_BITS)
#define FD_MASK (FD_FANOUT - 1)

struct fd_node {
    unsigned int used;
    unsigned int full; // Set for an occupied leaf slot or a full child subtree.
    union {
        struct fd_node* children[FD_FANOUT];
        struct fs_file* files[FD_FANOUT];
    };
    // Only leaves carry tags. Ownership follows a descriptor installation,
    // independently of the open file, which can have several aliases.
    uint64_t owners[];
};

static size_t node_bytes(int shift) {
    return sizeof(struct fd_node) + (shift ? 0 : FD_FANOUT * sizeof(uint64_t));
}

static int lowest_free_fd(const struct fs_context* files) {
    const struct fd_node* node = files->fd_root;
    unsigned int fd = 0;
    for (int shift = FD_ROOT_SHIFT; node; shift -= FD_BITS) {
        unsigned int available = ~node->full;
        if (shift == FD_ROOT_SHIFT) available &= 3u;
        if (!available) return -1;
        unsigned int slot = __builtin_ctz(available);
        fd |= slot << shift;
        if (!shift) break;
        node = node->children[slot];
    }
    return fd;
}

static struct fd_node* leaf_for_fd(int fd) {
    if (fd < 0) return NULL;
    struct fd_node* node = current_task->files->fd_root;
    for (int shift = FD_ROOT_SHIFT; node && shift; shift -= FD_BITS)
        node = node->children[((unsigned int)fd >> shift) & FD_MASK];
    return node;
}

static struct fs_file* file_for_fd(int fd) {
    struct fd_node* node = leaf_for_fd(fd);
    return node ? node->files[fd & FD_MASK] : NULL;
}

// Replace one slot and return its old reference. NULL removes a slot.
// On allocation failure, unwind any empty nodes created for this path.
static int replace_slot(struct fs_context* files, struct fd_node** link, unsigned int fd, int shift,
                        struct fs_file* file, struct fs_file** old, uint64_t owner) {
    struct fd_node* node = *link;
    if (!node) {
        if (!file) return -1;
        node = kmalloc_owned(node_bytes(shift), files->quota);
        if (!node) return -1;
        memset(node, 0, node_bytes(shift));
        *link = node;
    }

    unsigned int slot = (fd >> shift) & FD_MASK;
    unsigned int bit = 1u << slot;
    int result = 0;
    if (shift) {
        struct fd_node** child = &node->children[slot];
        int existed = *child != NULL;
        result = replace_slot(files, child, fd, shift - FD_BITS, file, old, owner);
        node->used += (*child != NULL) - existed;
        if (*child && (*child)->full == ~0u) node->full |= bit;
        else node->full &= ~bit;
    } else if (file && !node->files[slot] && !quota_take_fds(files->quota, 1)) {
        result = -1; // Unwind any new nodes on this path.
    } else {
        *old = node->files[slot];
        if (file && !*old) files->fd_count++;
        if (!file && *old) {
            files->fd_count--;
            if (files->quota) files->quota->usage.fds--;
        }
        node->files[slot] = file;
        node->owners[slot] = owner;
        node->used += (file != NULL) - (*old != NULL);
        if (file) node->full |= bit;
        else node->full &= ~bit;
    }
    if (!node->used) {
        *link = NULL;
        kfree(node);
    }
    return result;
}

static int install_fd(struct fs_context* files, int fd, struct fs_file* file, uint64_t owner) {
    struct fs_file* old = NULL;
    if (fd < 0 || replace_slot(files, &files->fd_root, fd, FD_ROOT_SHIFT, file, &old, owner) < 0) return -1;
    if (file->socket_key) files->socket_fds[file->socket_key - 1]++;
    if (old) {
        if (old->socket_key) files->socket_fds[old->socket_key - 1]--;
        put_file(old);
    }
    return 0;
}

static struct fs_file* take_fd(struct fs_context* files, int fd) {
    struct fs_file* old = NULL;
    if (fd >= 0) replace_slot(files, &files->fd_root, fd, FD_ROOT_SHIFT, NULL, &old, 0);
    if (old && old->socket_key) files->socket_fds[old->socket_key - 1]--;
    return old;
}

static struct mount_point mount_points[MAX_MOUNT_POINTS];
static struct fs_context* cwd_contexts;

static struct fs_driver fat32_fs_driver;
extern struct fs_driver netfs_fs_driver;
static struct task* disk_fs_owner;
static unsigned int disk_fs_depth;

static int is_disk_fs(const struct fs_driver* driver) {
    return driver == &ext2_fs_driver || driver == &ext4_fs_driver || driver == &fat32_fs_driver;
}

// A signal can wake a waiter, but cannot retire a suspended syscall.
// Complete the FIFO handoff before unwinding so that cancellation never
// leaves a dangling queue entry. The scheduler lock guards all transitions.
static struct task *disk_head, *disk_tail;

void fs_lock_disk(void) {
    uintptr_t flags = irq_save();
    struct task* self = current_task;
    if (disk_fs_owner == self) {
        disk_fs_depth++;
    } else if (!disk_fs_owner) {
        disk_fs_owner = self;
        disk_fs_depth = 1;
    } else {
        self->disk_next = NULL;
        if (disk_tail) disk_tail->disk_next = self;
        else disk_head = self;
        disk_tail = self;
        while (disk_fs_owner != self) {
            self->state = WAITING;
            yield();
        }
    }
    irq_restore(flags);
}

void fs_unlock_disk(void) {
    uintptr_t flags = irq_save();
    if (!--disk_fs_depth) {
        disk_fs_owner = NULL;
        if (disk_head) {
            disk_fs_owner = disk_head;
            disk_head = disk_head->disk_next;
            disk_fs_owner->disk_next = NULL;
            if (!disk_head) disk_tail = NULL;
            disk_fs_depth = 1;
            disk_fs_owner->state = RUNNABLE;
        }
    }
    irq_restore(flags);
}

// Disk operations may block. Network tables are shared with NIC polling
// and uring, which access the same bindings with interrupts disabled.
#define FS_CALL(driver, expression) ({                     \
    int disk = is_disk_fs(driver);                        \
    int net = (driver) == &netfs_fs_driver;               \
    uintptr_t saved = net ? irq_save() : 0;               \
    if (disk) fs_lock_disk();                              \
    int result = (expression);                            \
    if (disk) fs_unlock_disk();                            \
    if (net) irq_restore(saved);                           \
    result;                                               \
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

static const struct mount_point* find_mount(const char* path, const char** out_relative_path) {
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
        return &mount_points[best_match];
    }
    
    return NULL;
}


struct fs_driver* fs_get_driver(const char* path, const char** out_relative_path) {
    const struct mount_point* mount = find_mount(path, out_relative_path);
    return mount ? mount->driver : NULL;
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

int fs_init(void) {
    uint32_t sector[128];
    if (block_read_sector(2, (void*)sector) < 0) return -1;
    int journaled = sector[92 / 4] & 4;
    if ((journaled ? ext4_init() : ext2_init()) < 0) return -1;
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) mount_points[i].used = 0;
    if (fs_mount("/", journaled ? &ext4_fs_driver : &ext2_fs_driver) < 0) return -1;
    if (fat32_init() == 0) fs_mount("/fat32", &fat32_fs_driver);
    devfs_init();
    return 0;
}

int fs_pipe(int fd_array[2]) {
    return fs_pipe_owned(fd_array, 0);
}

int fs_pipe_owned(int fd_array[2], uint64_t owner) {
    extern struct fs_driver pipe_fs_driver;
    
    struct service_quota* quota = current_task->quota;
    pipe_t* p = kmalloc_owned(sizeof(*p), quota);
    if (!p) return -1;
    
    struct fs_file* reader = kmalloc_owned(sizeof(*reader), quota);
    struct fs_file* writer = kmalloc_owned(sizeof(*writer), quota);
    if (!reader || !writer) goto fail;

    *p = (pipe_t){ .readers = 1, .writers = 1 };
    *reader = (struct fs_file){ .refcount = 1, .path = "pipe",
                               .driver = &pipe_fs_driver, .internal_data = p, .mode = 1 };
    *writer = (struct fs_file){ .refcount = 1, .path = "pipe",
                               .driver = &pipe_fs_driver, .internal_data = p, .mode = 2 };

    unsigned int flags = irq_save();
    int read_fd = lowest_free_fd(current_task->files);
    if (install_fd(current_task->files, read_fd, reader, owner) < 0) {
        irq_restore(flags);
        goto fail;
    }
    int write_fd = lowest_free_fd(current_task->files);
    if (install_fd(current_task->files, write_fd, writer, owner) < 0) {
        take_fd(current_task->files, read_fd);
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
static int resolve_from(const char* input_path, char* absolute_path, const char* cwd) {
    char temp[FS_PATH_MAX];
    int t_idx;

    if (!input_path || strlen(input_path) >= FS_PATH_MAX) return -1;

    if (input_path[0] == '/') {
        strcpy(absolute_path, input_path);
    } else {
        if (cwd) strcpy(absolute_path, cwd);
        else fs_copy_cwd(absolute_path);
        size_t cwd_len = strlen(absolute_path);
        if (cwd_len + 1 + strlen(input_path) >= FS_PATH_MAX) return -1;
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

int fs_resolve_path(const char* input_path, char* absolute_path) {
    return resolve_from(input_path, absolute_path, NULL);
}

static int reserve_socket_fds(struct fs_context* files, unsigned int needed) {
    if (needed <= files->socket_capacity) return 0;
    unsigned int count = files->socket_capacity ? files->socket_capacity : 16;
    while (count < needed) count *= 2;
    unsigned int* counts = kmalloc_owned(count * sizeof(*counts), files->quota);
    if (!counts) return -1;
    unsigned int old = files->socket_capacity;
    if (old) memcpy(counts, files->socket_fds, old * sizeof(*counts));
    memset(counts + old, 0, (count - old) * sizeof(*counts));
    kfree(files->socket_fds);
    files->socket_fds = counts;
    files->socket_capacity = count;
    return 0;
}

int fs_tcp_try(int fd, unsigned operation, void* buffer, unsigned size) {
    uintptr_t flags = irq_save();
    struct fs_file* file = file_for_fd(fd);
    int result = -1;
    if (file && fs_tcp_socket(file)) {
        if (operation == TCP_TRY_ACCEPT) {
            struct fs_file* child;
            result = fs_try_accept(file, &child);
            if (!result) result = fs_install_accepted(child, 0);
        } else {
            const char* kind = strrchr(file->path, '/');
            struct socket_binding* socket = file->internal_data;
            if (kind && !strcmp(kind, "/data")) {
                if (operation == TCP_TRY_WRITE) result = tcp_try_send(socket->id, buffer, size);
                else if (operation == TCP_TRY_READ)
                    result = tcp_rd_ready(socket->id) ? tcp_recv(socket->id, buffer, size) : TCP_PENDING;
            }
        }
    }
    irq_restore(flags);
    return result;
}

int fs_tcp_socket(const struct fs_file* file) {
    if (file->driver != &netfs_fs_driver || !file->socket_key) return 0;
    struct socket_binding* socket = file->internal_data;
    return socket->tcp && !socket->closed;
}

// Give the completion its own file reference. No descriptor is visible
// before the consumer actually collects that CQE.
int fs_try_accept(struct fs_file* listener, struct fs_file** child) {
    if (!fs_tcp_socket(listener)) return -1;
    struct socket_binding* socket = listener->internal_data;
    int id = tcp_accept(socket->id);
    if (id < 0) return id;
    struct fs_file* file = kmalloc_owned(sizeof(*file), socket->quota);
    if (!file) {
        tcp_release(id);
        return -1;
    }
    struct socket_binding* binding = tcp_binding(id);
    binding->refs++;
    *file = (struct fs_file){.refcount = 1, .driver = &netfs_fs_driver,
                             .internal_data = binding, .socket_key = 2u * id + 2};
    sprintf(file->path, "tcp/%d/data", id);
    *child = file;
    return 0;
}

int fs_install_accepted(struct fs_file* child, uint64_t owner) {
    struct fs_context* files = current_task->files;
    int fd = lowest_free_fd(files);
    if (reserve_socket_fds(files, child->socket_key) < 0 ||
        install_fd(files, fd, child, owner) < 0) {
        put_file(child);
        return -1;
    }
    return fd;
}

// Set up an otherwise empty supervisor descriptor table before spawning.
// Two distinct descriptions preserve stderr even if a service swaps 1 and 2.
int fs_service_console(void) {
    if (fs_open("/dev/null") != 0) return -1;
    for (int i = 1; i <= 2; i++) {
        if (fs_open("/dev/ttyS0") != i) return -1;
        file_for_fd(i)->log_stream = i;
    }
    return 0;
}

int fs_open(const char* path) {
    return fs_open_owned(path, 0);
}

int fs_open_owned(const char* path, uint64_t owner) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    
    struct fs_file* file = kmalloc_owned(sizeof(*file), current_task->quota);
    if (!file) return -1;
    *file = (struct fs_file){ .refcount = 1, .driver = driver };
    strcpy(file->path, rel_path);
    int open_err = FS_CALL(driver, driver->open_inode ? driver->open_inode(rel_path, &file->internal_data) :
                                    driver->open ? driver->open(rel_path) : 0);
    if (open_err < 0) { kfree(file); return open_err; }

    unsigned int irq_flags = irq_save();
    int fd = lowest_free_fd(current_task->files);
    if (install_fd(current_task->files, fd, file, owner) < 0) {
        put_file(file);
        irq_restore(irq_flags);
        return -1;
    }
    if (driver->bind_file) {
        int key = driver->bind_file(file->path, &file->internal_data, &file->driver);
        if (key < 0) {
            take_fd(current_task->files, fd);
            irq_restore(irq_flags);
            kfree(file);
            return -1;
        }
        if (reserve_socket_fds(current_task->files, key) < 0) {
            take_fd(current_task->files, fd);
            put_file(file);
            irq_restore(irq_flags);
            return -1;
        }
        file->socket_key = key;
        if (key) current_task->files->socket_fds[key - 1]++;
    }
    irq_restore(irq_flags);
    return fd;
}

int fs_file_allows(const struct fs_file* file, int writing) {
    return file && file->mode != (writing ? 1 : 2);
}

static int read_at(struct fs_file* file, char* buf, size_t size, unsigned offset) {
    if (!fs_file_allows(file, 0)) return -1;
    if (file->driver->read_at) return file->driver->read_at(file->internal_data, buf, size, offset);
    return file->driver->read ? file->driver->read(file->path, buf, size, offset) : -1;
}

static int write_at(struct fs_file* file, const char* buf, size_t size, unsigned offset) {
    if (!fs_file_allows(file, 1)) return -1;
    int n = file->driver->write_at ? file->driver->write_at(file->internal_data, buf, size, offset) :
            file->driver->write ? file->driver->write(file->path, buf, size, offset) : -1;
    if (is_disk_fs(file->driver) && size && (n < 0 || (size_t)n < size)) file->write_error = 1;
    return n;
}

static int read_file(struct fs_file* file, char* buf, size_t size, int try_only) {
    if (!fs_file_allows(file, 0)) return -1;
    if (file->driver->read_state)
        return file->driver->read_state(file->internal_data, buf, size, !try_only);
    int bytes = try_only
        ? (file->driver->try_read ? file->driver->try_read(file->path, buf, size, file->offset) : -1)
        : read_at(file, buf, size, file->offset);
    if (bytes > 0) file->offset += bytes;
    return bytes;
}

static int write_file(struct fs_file* file, const char* data, size_t size, int try_only) {
    if (!fs_file_allows(file, 1)) return -1;
    if (file->driver->write_state)
        return file->driver->write_state(file->internal_data, data, size, !try_only, NULL);
    int bytes = try_only
        ? (file->driver->try_write ? file->driver->try_write(file->path, data, size, file->offset) : -1)
        : write_at(file, data, size, file->offset);
    if (bytes > 0) file->offset += bytes;
    return bytes;
}

int fs_read(int fd, char* buf, size_t size) {
    struct fs_file* file = fs_retain_file(fd);
    if (!file) return -1;
    int bytes = FS_CALL(file->driver, read_file(file, buf, size, 0));
    fs_release_file(file);
    return bytes;
}

int fs_write(int fd, const char* data, size_t size) {
    struct fs_file* file = fs_retain_file(fd);
    if (!file) return -1;
    int bytes = FS_CALL(file->driver, write_file(file, data, size, 0));
    if (file->log_stream && bytes > 0)
        journal_output(current_task, file->log_stream == 2, data, bytes);
    fs_release_file(file);
    return bytes;
}

int fs_try_io(struct fs_file* file, const struct task* owner, int writing,
              char* buf, unsigned size, unsigned* progress, int stream) {
    if (!fs_file_allows(file, writing)) return -1;
    if (file->driver->poll_device) {
        unsigned start = *progress;
        int n = file->driver->poll_device(file->path, owner, writing, buf, size, progress);
        if (writing && file->log_stream && *progress > start)
            journal_output(owner, file->log_stream == 2, buf + start, *progress - start);
        if (n > 0) file->offset += n;
        return n;
    }
    // Cancellable control operations also need a token for raw SQEs.
    if (writing && file->driver->write_state && (stream || file->driver->cancel_write))
        return file->driver->write_state(file->internal_data, buf, size, 0, progress);
    return writing ? write_file(file, buf, size, 1) : read_file(file, buf, size, 1);
}

void fs_cancel_write(struct fs_file* file, unsigned token) {
    if (token && file->driver->cancel_write)
        file->driver->cancel_write(file->internal_data, token);
}

int fs_disk_read_file(struct fs_file* file, char* buf, size_t size) {
    return FS_CALL(file->driver, read_file(file, buf, size, 0));
}

int fs_disk_write_file(struct fs_file* file, const char* buf, size_t size) {
    return FS_CALL(file->driver, write_file(file, buf, size, 0));
}

static int positional(int fd, char* buf, size_t size, unsigned offset, int writing) {
    if (offset > __INT_MAX__ || size > __INT_MAX__ - offset) return -1;
    struct fs_file* file = fs_retain_file(fd);
    if (!file) return -1;
    int result = -1;
    if (is_disk_fs(file->driver)) {
        fs_lock_disk();
        result = writing ? write_at(file, buf, size, offset) : read_at(file, buf, size, offset);
        fs_unlock_disk();
    }
    fs_release_file(file);
    return result;
}

int fs_pread(int fd, char* buf, size_t size, unsigned offset) {
    return positional(fd, buf, size, offset, 0);
}

int fs_pwrite(int fd, const char* buf, size_t size, unsigned offset) {
    return positional(fd, (char*)buf, size, offset, 1);
}

int fs_sync(int fd) {
    struct fs_file* file = fs_retain_file(fd);
    if (!file) return -1;
    int result = -1;
    if (is_disk_fs(file->driver)) {
        fs_lock_disk();
        // Successful writes already include the device persistence barrier.
        result = file->driver->sync ? file->driver->sync() : 0;
        if (!result && file->write_error) {
            file->write_error = 0;
            result = -1;
        }
        fs_unlock_disk();
    }
    fs_release_file(file);
    return result;
}

int fs_seek(int fd, unsigned int offset) {
    struct fs_file* file = fs_retain_file(fd);
    if (!file) return -1;
    extern struct fs_driver pipe_fs_driver;
    int seekable = file->driver != &pipe_fs_driver;
    if (seekable) FS_CALL(file->driver, file->offset = offset);
    fs_release_file(file);
    return seekable ? 0 : -1;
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

static void free_fd_tree(struct fd_node* node, int shift) {
    if (!node) return;
    if (shift) {
        for (unsigned int i = 0; i < FD_FANOUT; i++)
            free_fd_tree(node->children[i], shift - FD_BITS);
    } else {
        unsigned int flags = irq_save();
        for (unsigned int bits = node->full; bits; bits &= bits - 1)
            put_file(node->files[__builtin_ctz(bits)]);
        irq_restore(flags);
    }
    kfree(node);
}

static struct fd_node* copy_fd_tree(const struct fd_node* source, int shift, struct service_quota* quota) {
    struct fd_node* copy = kmalloc_owned(node_bytes(shift), quota);
    if (!copy) return NULL;
    memcpy(copy, source, node_bytes(shift));
    if (shift) {
        memset(copy->children, 0, sizeof(copy->children));
        for (unsigned int i = 0; i < FD_FANOUT; i++) {
            if (!source->children[i]) continue;
            copy->children[i] = copy_fd_tree(source->children[i], shift - FD_BITS, quota);
            if (!copy->children[i]) {
                free_fd_tree(copy, shift);
                return NULL;
            }
        }
    } else {
        unsigned int flags = irq_save();
        for (unsigned int bits = copy->full; bits; bits &= bits - 1)
            copy->files[__builtin_ctz(bits)]->refcount++;
        irq_restore(flags);
    }
    return copy;
}

int fs_init_context(struct fs_context* files, const struct fs_context* parent,
                    struct service_quota* quota) {
    files->quota = quota;
    files->fd_count = 0;
    files->fd_root = NULL;
    files->socket_fds = NULL;
    files->socket_capacity = 0;
    uintptr_t saved = irq_save();
    strcpy(files->cwd, parent ? parent->cwd : "/");
    files->cwd_next = cwd_contexts;
    cwd_contexts = files;
    irq_restore(saved);
    if (!parent || !parent->fd_root) return 0;
    // Only single-threaded callers can clone the table. Reserve the entire
    // inherited set atomically, then allow preemption during the tree copy.
    uintptr_t flags = irq_save();
    int reserved = quota_take_fds(quota, parent->fd_count);
    irq_restore(flags);
    if (!reserved) { fs_close_context(files); return -1; }
    files->fd_count = parent->fd_count;
    files->fd_root = copy_fd_tree(parent->fd_root, FD_ROOT_SHIFT, quota);
    if (!files->fd_root || reserve_socket_fds(files, parent->socket_capacity) < 0) {
        fs_close_context(files);
        return -1;
    }
    if (parent->socket_capacity)
        memcpy(files->socket_fds, parent->socket_fds, parent->socket_capacity * sizeof(*files->socket_fds));
    return 0;
}

void fs_close_context(struct fs_context* files) {
    unsigned int flags = irq_save();
    struct fs_context** link = &cwd_contexts;
    while (*link && *link != files) link = &(*link)->cwd_next;
    if (*link) *link = files->cwd_next;
    files->cwd_next = NULL;
    if (files->quota) files->quota->usage.fds -= files->fd_count;
    files->fd_count = 0;
    struct fd_node* root = files->fd_root;
    files->fd_root = NULL;
    kfree(files->socket_fds);
    files->socket_fds = NULL;
    files->socket_capacity = 0;
    irq_restore(flags);
    free_fd_tree(root, FD_ROOT_SHIFT);
}

int fs_share_fd(int fd, uint64_t owner) {
    if (!owner) return -1;
    uintptr_t flags = irq_save();
    struct fd_node* leaf = leaf_for_fd(fd);
    int match = leaf && leaf->owners[fd & FD_MASK] == owner;
    if (match) leaf->owners[fd & FD_MASK] = 0;
    irq_restore(flags);
    return match ? 0 : -1;
}

// Resume a sparse traversal by descriptor number. No node pointers
// survive dropping the IRQ lock, or removal of the last fd in a leaf.
static struct fd_node* next_leaf(struct fd_node* node, int shift, unsigned* cursor) {
    if (!node || !shift) return node;
    unsigned first = (*cursor >> shift) & FD_MASK;
    unsigned base = *cursor & ~((1u << shift) - 1u) & ~(FD_MASK << shift);
    for (unsigned i = first; i < FD_FANOUT; i++) {
        if (!node->children[i]) continue;
        if (i != first) *cursor = base | (i << shift);
        struct fd_node* leaf = next_leaf(node->children[i], shift - FD_BITS, cursor);
        if (leaf) return leaf;
    }
    return NULL;
}

// Process at most one leaf per critical section. No live Spring can
// install a new descriptor for this owner once its stack is retired.
static unsigned sweep_fds(struct fs_context* files, uint64_t owner) {
    unsigned count = 0;
    for (unsigned base = 0; base <= __INT_MAX__; base += FD_FANOUT) {
        uintptr_t flags = irq_save();
        struct fd_node* leaf = next_leaf(files->fd_root, FD_ROOT_SHIFT, &base);
        if (!leaf) {
            irq_restore(flags);
            break;
        }
        unsigned close_mask = 0;
        for (unsigned bits = leaf->full; bits; bits &= bits - 1) {
            unsigned i = __builtin_ctz(bits);
            if (!owner) leaf->owners[i] = 0;
            else if (leaf->owners[i] == owner) close_mask |= 1u << i;
        }
        while (close_mask) {
            int fd = base + __builtin_ctz(close_mask);
            put_file(take_fd(files, fd));
            close_mask &= close_mask - 1;
            count++;
        }
        irq_restore(flags);
    }
    return count;
}

unsigned fs_reap_spring(uint64_t owner) {
    return owner ? sweep_fds(current_task->files, owner) : 0;
}

// Exec preserves descriptors but starts a new Spring ID namespace.
void fs_forget_springs(struct fs_context* files) {
    sweep_fds(files, 0);
}

int fs_close(int fd) {
    unsigned int flags = irq_save();
    struct fs_file* file = take_fd(current_task->files, fd);
    if (!file) {
        irq_restore(flags);
        return -1;
    }
    put_file(file);
    irq_restore(flags);
    return 0;
}

int fs_dup2(int oldfd, int newfd) {
    return fs_dup2_owned(oldfd, newfd, 0);
}

int fs_dup2_owned(int oldfd, int newfd, uint64_t owner) {
    unsigned int flags = irq_save();
    struct fs_file* file = file_for_fd(oldfd);
    if (!file || newfd < 0) {
        irq_restore(flags);
        return -1;
    }
    if (oldfd != newfd) {
        file->refcount++;
        if (install_fd(current_task->files, newfd, file, owner) < 0) {
            put_file(file);
            newfd = -1;
        }
    }
    irq_restore(flags);
    return newfd;
}

int fs_replace_file(const char* path, const char* expected, unsigned int old_size,
                    const char* data, unsigned int size) {
    if (current_task->euid != 0) return -1;
    char absolute[FS_PATH_MAX];
    if (fs_resolve_path(path, absolute) < 0) return -1;
    const char* relative;
    struct fs_driver* driver = fs_get_driver(absolute, &relative);
    if (!driver || !driver->replace_file) return -1;
    return FS_CALL(driver, driver->replace_file(relative, expected, old_size, data, size));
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

// CWDs still store paths. Refuse to detach their directory or an ancestor.
static int cwd_busy(const char* path) {
    unsigned len = strlen(path);
    uintptr_t saved = irq_save();
    int busy = 0;
    for (struct fs_context* c = cwd_contexts; c; c = c->cwd_next) {
        if (!strncmp(c->cwd, path, len) && (!c->cwd[len] || c->cwd[len] == '/')) {
            busy = 1;
            break;
        }
    }
    irq_restore(saved);
    return busy;
}

static int final_name(const char* path) {
    unsigned end = strlen(path);
    while (end && path[end-1] == '/') end--;
    unsigned start = end;
    while (start && path[start-1] != '/') start--;
    unsigned len = end - start;
    return len && !(len == 1 && path[start] == '.') &&
           !(len == 2 && path[start] == '.' && path[start+1] == '.');
}

int fs_rename(const char* old_path, const char* new_path) {
    if (!final_name(old_path) || !final_name(new_path)) return -1;
    char old_absolute[FS_PATH_MAX], new_absolute[FS_PATH_MAX], cwd[FS_PATH_MAX];
    const char *old_relative, *new_relative;
    fs_lock_disk();
    int result = -1;
    fs_copy_cwd(cwd);
    if (resolve_from(old_path, old_absolute, cwd) < 0 || resolve_from(new_path, new_absolute, cwd) < 0)
        goto done;
    const struct mount_point* mount = find_mount(old_absolute, &old_relative);
    if (!mount || !mount->driver->rename || !*old_relative ||
        mount != find_mount(new_absolute, &new_relative) || !*new_relative) goto done;
    struct fs_driver* driver = mount->driver;
    size_t old_len = strlen(old_absolute), new_len = strlen(new_absolute);
    for (unsigned i = 0; i < MAX_MOUNT_POINTS; i++) {
        const struct mount_point* child = &mount_points[i];
        if (child->used &&
            ((!strncmp(child->prefix, old_absolute, old_len) && child->prefix[old_len] == '/') ||
             (!strncmp(child->prefix, new_absolute, new_len) && child->prefix[new_len] == '/')))
            goto done;
    }
    if (old_path[strlen(old_path)-1] == '/' || new_path[strlen(new_path)-1] == '/') {
        if (!driver->is_dir || driver->is_dir(old_relative) != 1) goto done;
    }
    if (strcmp(old_absolute, new_absolute) && (cwd_busy(old_absolute) || cwd_busy(new_absolute)))
        goto done;
    result = driver->rename(old_relative, new_relative);
done:
    fs_unlock_disk();
    return result;
}

int fs_delete(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    return FS_CALL(driver, cwd_busy(abs_path) || !driver->delete_file ? -1 : driver->delete_file(rel_path));
}

int fs_list(const char* path, char* output, unsigned int output_size, int detailed) {
    if (!output_size) return -1;
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    
    output[0] = '\0';
    
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    
    // Never derive lengths from an output buffer another CPU can edit.
    unsigned int prefix = 0;
    if (strcmp(abs_path, "/") == 0) {
        const char* dev = detailed ? "2026-01-01 00:00  0  /dev\n" : "/dev ";
        if (strlen(dev) < output_size) {
            prefix = strlen(dev);
            memcpy(output, dev, prefix + 1);
        }
    }
    
    if (driver == &ext2_fs_driver || driver == &ext4_fs_driver || driver == &netfs_fs_driver) {
        int result = FS_CALL(driver, driver->list_dir(rel_path, output + prefix,
                                                    output_size - prefix, detailed));
        // The synthetic /dev entry must not hide a failed root directory read.
        if (result < 0) output[0] = '\0';
        return result < 0 ? -1 : 0;
    }

    if (driver && driver->list_dir) {
        // A kernel task stack is only one page, so a 2KB scratch buffer
        // cannot live on the stack; use the heap instead.
        char* drv_out = (char*)kmalloc(2048);
        if (!drv_out) return -1;
        drv_out[0] = '\0';
        int res = FS_CALL(driver, driver->list_dir(rel_path, drv_out, 2048, detailed));
        if (res >= 0) {
            size_t length = strlen(drv_out);
            if (length < output_size - prefix) memcpy(output + prefix, drv_out, length + 1);
            kfree(drv_out);
            return 0;
        }
        kfree(drv_out);
    }
    
    if (prefix) return 0;
    return -1;
}

int fs_change_dir(const char* path) {
    char abs_path[FS_PATH_MAX];
    if (fs_resolve_path(path, abs_path) < 0) return -1;
    const char* rel_path;
    struct fs_driver* driver = fs_get_driver(abs_path, &rel_path);
    if (!driver) return -1;
    
    int disk = is_disk_fs(driver);
    if (disk) fs_lock_disk();
    int result = current_task && driver->is_dir && FS_CALL(driver, driver->is_dir(rel_path)) == 1;
    if (result) {
        uintptr_t flags = irq_save();
        strcpy(current_task->files->cwd, abs_path);
        irq_restore(flags);
    }
    if (disk) fs_unlock_disk();
    return result ? 0 : -1;
}

void fs_copy_cwd(char* dst) {
    uintptr_t flags = irq_save();
    strcpy(dst, current_task ? current_task->files->cwd : "/");
    irq_restore(flags);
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
