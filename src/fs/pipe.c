#include "pipe.h"
#include "../kernel/kernel.h"
#include "../memory/memory.h"
#include "../kernel/task.h"

static int read_pipe(pipe_t* p, char* buf, size_t size, int blocking) {
    if (!p) return -1;
    
    int bytes_read = 0;
    while (bytes_read < (int)size) {
        unsigned int irq_flags = irq_save();
        if (p->bytes_available == 0) {
            if (p->writers == 0) {
                irq_restore(irq_flags);
                break; // EOF
            }
            
            if (blocking) sleep_on_io(p);
            irq_restore(irq_flags);
            if (!blocking) return bytes_read ? bytes_read : FS_IO_WOULD_BLOCK;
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

static int write_pipe(pipe_t* p, const char* data, size_t size, int blocking) {
    if (!p) return -1;
    
    int bytes_written = 0;
    while (bytes_written < (int)size) {
        unsigned int irq_flags = irq_save();
        if (p->readers == 0) {
            irq_restore(irq_flags);
            return -1; // Broken pipe
        }
        
        if (p->bytes_available == PIPE_BUF_SIZE) {
            if (blocking) sleep_on_io(p);
            irq_restore(irq_flags);
            if (!blocking) return bytes_written ? bytes_written : FS_IO_WOULD_BLOCK;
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
