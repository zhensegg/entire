#include "devfs.h"
#include "../../lib/lib.h"
#include "../../drivers/vga/vga.h"
#include "../../drivers/serial/serial.h"
#include "../../drivers/keyboard/keyboard.h"
#include "../../kernel/task.h"

static int devfs_open(const char* path) {
    if (strcmp(path, "tty0") == 0) return 0;
    if (strcmp(path, "null") == 0) return 0;
    if (strcmp(path, "ttyS0") == 0) return 0;
    return -1;
}

static int devfs_read(const char* path, char* buf, size_t size, unsigned int offset) {
    (void)offset;
    if (strcmp(path, "tty0") == 0) {
        for (size_t i = 0; i < size; i++) {
            int c = keyboard_getchar();
            if (c < 0) return i ? (int)i : -1;
            buf[i] = (char)c;
            if (c == '\n') return i + 1;
        }
        return size;
    }
    if (strcmp(path, "null") == 0) {
        return 0; // EOF
    }
    if (strcmp(path, "ttyS0") == 0) {
        return 0; // Serial input not supported yet: reads return EOF.
    }
    return -1;
}

static int devfs_write(const char* path, const char* data, size_t size, unsigned int offset) {
    (void)offset;
    if (strcmp(path, "tty0") == 0) {
        if (!task_console_can_write()) return -1;
        char* temp = (char*)kmalloc(size + 1);
        if (temp) {
            for (size_t i = 0; i < size; i++) temp[i] = data[i];
            temp[size] = '\0';
            vga_print(temp);
            kfree(temp);
        }
        return size;
    }
    if (strcmp(path, "null") == 0) {
        return size;
    }
    if (strcmp(path, "ttyS0") == 0) {
        for (size_t i = 0; i < size; i++) {
            serial_putc(data[i]);
        }
        return size;
    }
    return -1;
}

// Called with the scheduler lock held and the owner's mappings active.
// Never wait for input, a busy UART or the console lock here.
static int poll_device(const char* path, const struct task* owner, int writing,
                       char* buf, unsigned size, unsigned* progress) {
    if (!strcmp(path, "null")) return writing ? (int)size : 0;
    unsigned pos = *progress;
    unsigned n = size - pos;
    if (n > 128) n = 128;
    if (!strcmp(path, "ttyS0")) {
        if (!writing) return 0;
        while (n-- && serial_try_putc(buf[pos])) pos++;
    } else if (strcmp(path, "tty0")) {
        return -1;
    } else if (!writing) {
        if (owner->signal || !task_console_can_read_for(owner))
            return pos ? (int)pos : -1;
        while (n-- && keyboard_has_char()) {
            char c = keyboard_getchar_nb();
            buf[pos++] = c;
            if (c == '\n') return pos;
        }
    } else {
        if (!task_console_can_write_for(owner)) return pos ? (int)pos : -1;
        char text[129];
        memcpy(text, buf + pos, n);
        // Keep a trailing escape sequence together across poll batches.
        if (pos + n < size) {
            unsigned i = n;
            while (i && (text[i-1] == ';' || (text[i-1] >= '0' && text[i-1] <= '9'))) i--;
            if (i && text[i-1] == '[') i--;
            if (i > 1 && text[i-1] == '\033') n = i - 1;
        }
        text[n] = 0;
        if (!vga_try_print(text)) return FS_IO_WOULD_BLOCK;
        if (strlen(text) < n) return size;
        pos += n;
    }
    *progress = pos;
    return pos == size ? (int)pos : FS_IO_WOULD_BLOCK;
}

static int devfs_create_file(const char* path) {
    (void)path;
    return -1;
}

static int devfs_create_dir(const char* path) {
    (void)path;
    return -1;
}

static int devfs_delete_file(const char* path) {
    (void)path;
    return -1;
}

static int devfs_list_dir(const char* path, char* output, unsigned int output_size, int detailed) {
    (void)output_size;
    if (path[0] == '\0' || strcmp(path, "/") == 0) {
        if (detailed) {
            strcat(output, "2026-01-01 00:00  0  tty0\n");
            strcat(output, "2026-01-01 00:00  0  ttyS0\n");
            strcat(output, "2026-01-01 00:00  0  null\n");
        } else {
            strcat(output, "tty0 ttyS0 null ");
        }
        return 0;
    }
    return -1;
}

static int devfs_get_size(const char* path) {
    if (strcmp(path, "tty0") == 0 || strcmp(path, "null") == 0 || strcmp(path, "ttyS0") == 0) return 0;
    return -1;
}

static int devfs_is_dir(const char* path) {
    if (path[0] == '\0' || strcmp(path, "/") == 0) return 1;
    return 0;
}

struct fs_driver devfs_driver = {
    .open = devfs_open,
    .read = devfs_read,
    .write = devfs_write,
    .poll_device = poll_device,
    .create_file = devfs_create_file,
    .create_dir = devfs_create_dir,
    .delete_file = devfs_delete_file,
    .list_dir = devfs_list_dir,
    .get_size = devfs_get_size,
    .is_dir = devfs_is_dir
};

void devfs_init(void) {
    fs_mount("/dev", &devfs_driver);
}
