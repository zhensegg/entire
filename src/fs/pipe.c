#include "pipe.h"
#include "../lib/lib.h"
#include "../kernel/kernel.h"
#include "../memory/memory.h"
#include "../kernel/task.h"

static int read_pipe(void* state, char* buf, size_t size, int blocking) {
    pipe_t* p = state;
    if (!p) return -1;
    if (!size) return 0;

    unsigned int flags = irq_save();
    while (!p->bytes_available) {
        if (!p->writers || !blocking) {
            int result = p->writers ? FS_IO_WOULD_BLOCK : 0;
            irq_restore(flags);
            return result;
        }
        if (task_interrupted()) {
            irq_restore(flags);
            return -1;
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

static int write_pipe(void* state, const char* data, size_t size, int blocking,
                      unsigned* progress) {
    pipe_t* p = state;
    if (!p) return -1;
    if (!size) return 0;

    // A suspended stream write resumes on the same pipe. Keep the original
    // length for the atomicity decision, even for the final small tail.
    unsigned int written = progress ? *progress : 0;
    unsigned int required = size <= PIPE_BUF_SIZE ? size : 1;
    while (written < size) {
        unsigned int flags = irq_save();
        unsigned int space = PIPE_BUF_SIZE - p->bytes_available;
        if (!p->readers || task_interrupted()) {
            irq_restore(flags);
            return written ? (int)written : -1;
        }
        if (space < required) {
            if (blocking) sleep_on_io(p);
            irq_restore(flags);
            if (!blocking) {
                if (progress) *progress = written;
                return !progress && written ? (int)written : FS_IO_WOULD_BLOCK;
            }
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

struct fs_driver pipe_fs_driver = {
    .read_state = read_pipe,
    .write_state = write_pipe,
    .close = pipe_close_wrapper,
};
