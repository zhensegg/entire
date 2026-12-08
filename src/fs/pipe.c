#include "pipe.h"
#include "../kernel/kernel.h"
#include "../memory/memory.h"
#include "../kernel/task.h"

static int pipe_read(const char* path, char* buf, size_t size, unsigned int offset) {
    (void)path;
    pipe_t* p = (pipe_t*)offset;
    if (!p) return -1;
    
    int bytes_read = 0;
    while (bytes_read < (int)size) {
        unsigned int irq_flags = irq_save();
        if (p->bytes_available == 0) {
            if (p->writers == 0) {
                irq_restore(irq_flags);
                break; // EOF
            }
            
            // Release the lock before sleeping, then retry after wakeup.
            irq_restore(irq_flags);
            sleep_on_io(p);
            continue;
        }
        
        buf[bytes_read++] = p->buffer[p->read_pos];
        p->read_pos = (p->read_pos + 1) % PIPE_BUF_SIZE;
        p->bytes_available--;
        irq_restore(irq_flags);
        
        // Wake up any writers blocked on full pipe.
        wakeup_tasks_waiting_for_io(p);
    }
    return bytes_read;
}

static int pipe_write(const char* path, const char* data, size_t size, unsigned int offset) {
    (void)path;
    pipe_t* p = (pipe_t*)offset;
    if (!p) return -1;
    
    int bytes_written = 0;
    while (bytes_written < (int)size) {
        unsigned int irq_flags = irq_save();
        if (p->readers == 0) {
            irq_restore(irq_flags);
            return -1; // Broken pipe
        }
        
        if (p->bytes_available == PIPE_BUF_SIZE) {
            // Release the lock before sleeping, then retry after wakeup.
            irq_restore(irq_flags);
            sleep_on_io(p);
            continue;
        }
        
        p->buffer[p->write_pos] = data[bytes_written++];
        p->write_pos = (p->write_pos + 1) % PIPE_BUF_SIZE;
        p->bytes_available++;
        irq_restore(irq_flags);
        
        // Wake up any readers blocked on empty pipe.
        wakeup_tasks_waiting_for_io(p);
    }
    return bytes_written;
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

static void pipe_poll(const char* path, void* internal_data, int* can_read, int* can_write) {
    (void)path;
    pipe_t* p = (pipe_t*)internal_data;
    if (p) {
        if (can_read) *can_read = (p->bytes_available > 0 || p->writers == 0);
        if (can_write) *can_write = (p->bytes_available < PIPE_BUF_SIZE && p->readers > 0);
    }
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
    .poll = pipe_poll
};
