#include "pipe.h"
#include "../lib/lib.h"
#include "../kernel/kernel.h"
#include "../memory/memory.h"
#include "../kernel/task.h"

static int read_pipe(pipe_t* p, char* buf, size_t size, int blocking) {
    if (!p) return -1;
    if (!size) return 0;

    unsigned int flags = irq_save();
    while (!p->bytes_available) {
        if (!p->writers || !blocking) {
            int result = p->writers ? FS_IO_WOULD_BLOCK : 0;
            irq_restore(flags);
            return result;
        }
        sleep_on_io(p);
    }

    unsigned int count = size < p->bytes_available ? size : p->bytes_available;
    unsigned int first = PIPE_BUF_SIZE - p->read_pos;
    if (first > count) first = count;
    memcpy(buf, p->buffer + p->read_pos, first);
    memcpy(buf + first, p->buffer, count - first);
    p->read_pos = (p->read_pos + count) % PIPE_BUF_SIZE;
    p->bytes_available -= count;
    wakeup_tasks_waiting_for_io(p);
    irq_restore(flags);
    return count;
}

static int write_pipe(pipe_t* p, const char* data, size_t size, int blocking) {
    if (!p) return -1;
    if (!size) return 0;

    unsigned int written = 0;
    unsigned int required = size <= PIPE_BUF_SIZE ? size : 1;
    while (written < size) {
        unsigned int flags = irq_save();
        unsigned int space = PIPE_BUF_SIZE - p->bytes_available;
        if (!p->readers) {
            irq_restore(flags);
            return written ? (int)written : -1;
        }
        if (space < required) {
            if (blocking) sleep_on_io(p);
            irq_restore(flags);
            if (!blocking) return written ? (int)written : FS_IO_WOULD_BLOCK;
            continue;
        }

        unsigned int count = size - written;
        if (count > space) count = space;
        unsigned int first = PIPE_BUF_SIZE - p->write_pos;
        if (first > count) first = count;
        memcpy(p->buffer + p->write_pos, data + written, first);
        memcpy(p->buffer, data + written + first, count - first);
        p->write_pos = (p->write_pos + count) % PIPE_BUF_SIZE;
        p->bytes_available += count;
        written += count;
        wakeup_tasks_waiting_for_io(p);
        irq_restore(flags);
    }
    return written;
}

static int pipe_close(pipe_t* p, int mode) {
    unsigned int irq_flags = irq_save();
    if (mode == 1) { // read-only
        p->readers--;
    } else if (mode == 2) { // write-only
        p->writers--;
    }
    int dead = (p->readers == 0 && p->writers == 0);
    irq_restore(irq_flags);
    
    wakeup_tasks_waiting_for_io(p); // wake up anyone waiting on this pipe
    
    if (dead) {
        kfree(p);
    }
    return 0;
}
static int pipe_close_wrapper(unsigned int offset, void* internal_data, int mode) {
    (void)offset;
    return pipe_close((pipe_t*)internal_data, mode);
}

static int pipe_read(const char* path, char* buf, size_t size, unsigned int offset) {
    (void)path;
    return read_pipe((pipe_t*)offset, buf, size, 1);
}

static int pipe_write(const char* path, const char* data, size_t size, unsigned int offset) {
    (void)path;
    return write_pipe((pipe_t*)offset, data, size, 1);
}

static int pipe_try_read(const char* path, char* buf, size_t size, unsigned int offset) {
    (void)path;
    return read_pipe((pipe_t*)offset, buf, size, 0);
}

static int pipe_try_write(const char* path, const char* data, size_t size, unsigned int offset) {
    (void)path;
    return write_pipe((pipe_t*)offset, data, size, 0);
}

struct fs_driver pipe_fs_driver = {
    .open = 0,
    .read = pipe_read,
    .write = pipe_write,
    .close = pipe_close_wrapper,
    .create_file = 0,
    .create_dir = 0,
    .delete_file = 0,
    .list_dir = 0,
    .get_size = 0,
    .is_dir = 0,
    .try_read = pipe_try_read,
    .try_write = pipe_try_write
};
