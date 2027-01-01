// Linked only into the recovery test kernel. Every counted write has
// completed through the real driver, including its persistence barrier.
#include "kernel/kernel.h"
#include "drivers/serial/serial.h"
#include "drivers/block/block.h"
#include "fs/fs.h"
#include "lib/lib.h"
#include "memory/memory.h"
#include "fs/ext4/jbd2.h"

static unsigned cut, fail, writes, commit, partial, commits;
static char data[8192 + 19], buffer[sizeof(data)];

extern void __real_OSmain(unsigned magic, unsigned addr);
extern int __real_block_write_sectors(uint64_t lba, const uint8_t* buf, uint32_t count);

void __wrap_OSmain(unsigned magic, unsigned addr) {
    // Arm before mount so that replay can itself be interrupted.
    struct multiboot_info* info = (void*)(uintptr_t)addr;
    if (magic == MULTIBOOT_BOOTLOADER_MAGIC && info && (info->flags & 4)) {
        const char* args = (const void*)(uintptr_t)info->cmdline;
        for (; *args; args++) {
            if (strncmp(args, "cut=", 4)) continue;
            args += 4;
            while (*args >= '0' && *args <= '9') cut = 10 * cut + *args++ - '0';
            break;
        }
        partial = has_boot_option((const void*)(uintptr_t)info->cmdline, "partial");
        fail = has_boot_option((const void*)(uintptr_t)info->cmdline, "fail");
    }
    __real_OSmain(magic, addr);
}

int __wrap_block_write_sectors(uint64_t lba, const uint8_t* buf, uint32_t count) {
    writes++;
    if (fail && writes == cut) return -1;
    if (partial && writes == cut) {
        if (count < 2) return -1;
        count /= 2;
    }
    int result = __real_block_write_sectors(lba, buf, count);
    if (result < 0) return result;
    if (count == 1 && !memcmp(buf, "\xc0\x3b\x39\x98\0\0\0\2", 8)) {
        commit = writes;
        commits++;
    }
    if (writes == cut) {
        serial_write("EXT4_POWER_CUT\n");
        outb(0xf4, 0x12);
    }
    return result;
}

static int sparse(void) {
    if (fs_create_dir("/sparse") || fs_create_file("/sparse/data") || !fs_delete("/sparse"))
        return -1;
    int fd = fs_open("/sparse/data");
    if (fd < 0) return -1;
    for (unsigned i = 0; i < 10; i++) {
        char c = 'A' + i;
        if (fs_seek(fd, i * 8192 + 5) || fs_write(fd, &c, 1) != 1) return -1;
    }
    for (unsigned i = 0; i < 9; i++) {
        if (fs_seek(fd, i * 8192) || fs_read(fd, buffer, 8192) != 8192) return -1;
        for (unsigned j = 0; j < 8192; j++)
            if (buffer[j] != (j == 5 ? 'A' + (int)i : 0)) return -1;
    }
    if (fs_close(fd)) return -1;
    return 0;
}

static int large_write(void) {
    unsigned size = jbd_write_limit();
    unsigned npages = (size + 4095) / 4096;
    char* bytes = pmm_alloc_pages(npages);
    if (!bytes) return -1;
    for (unsigned i = 0; i < size; i++) bytes[i] = i * 37 + 13;
    for (unsigned i = 0; i < size; i += EXT4_BLOCK)
        memcpy(bytes + i, "\xc0\x3b\x39\x98", 4);
    int fd = fs_open("/journal.bin");
    int rc = fd < 0 ? -1 : fs_write(fd, bytes, size);
    for (unsigned i = 0; i < npages; i++) pmm_free_page(bytes + i * 4096);
    return rc == (int)size && commits == 1 && !fs_close(fd) ? 0 : -1;
}

static int split_tree(void) {
    int fd = fs_open("/tree");
    if (fd < 0) return -1;
    for (unsigned i = 0; i < 12; i++) {
        if (fs_seek(fd, i * 8192) || fs_write(fd, "Z", 1) != 1) return -1;
    }
    for (unsigned i = 0; i < 1356; i++) {
        if (fs_seek(fd, i * 8192 + 4096) || fs_read(fd, buffer, 1) != 1 || buffer[0] != 'A')
            return -1;
    }
    return fs_close(fd);
}

static int run(const char* args) {
    if (has_boot_option(args, "large")) return large_write();
    if (has_boot_option(args, "split")) return split_tree();
    if (has_boot_option(args, "unlink")) return fs_delete("/tree");
    if (has_boot_option(args, "mount")) return 0;
    if (has_boot_option(args, "rename")) {
        int fd = fs_open("/victim");
        if (fd < 0 || fs_rename("/journal.bin", "/victim") ||
            fs_open("/journal.bin") >= 0 || fs_pread(fd, buffer, 1, 0) != 1 || buffer[0] != 'V')
            return -1;
        // Leave the displaced inode open when the VM goes away.
        return 0;
    }
    if (has_boot_option(args, "orphan")) {
        int fd = fs_open("/journal.bin");
        if (fd < 0 || fs_delete("/journal.bin") ||
            fs_pread(fd, buffer, 1, 0) != 1 || buffer[0] != 'x') return -1;
        return 0;
    }
    if (has_boot_option(args, "orphan_order")) {
        int a = fs_open("/journal.bin"), b = fs_open("/victim");
        char byte;
        if (a < 0 || b < 0 || fs_delete("/journal.bin") || fs_delete("/victim") || fs_close(a))
            return -1;
        // Close the older orphan while the newer one is still open.
        // Reap at production boundaries, with exactly one worker.
        for (unsigned i = 0; i < 10; i++) sleep(10);
        if (fs_pread(b, &byte, 1, 0) != 1 || byte != 'V' || fs_close(b)) return -1;
        for (unsigned i = 0; i < 10; i++) sleep(10);
        uint32_t sector[128];
        if (block_read_sector(2, (void*)sector) < 0 || sector[232 / 4]) return -1;
        return 0;
    }
    if (has_boot_option(args, "orphan_pair")) {
        int a = fs_open("/journal.bin"), b = fs_open("/victim");
        if (a < 0 || b < 0 || fs_delete("/journal.bin") || fs_delete("/victim") ||
            fs_pwrite(a, "A", 1, 0) != 1 || fs_pwrite(b, "B", 1, 0) != 1 || fs_sync(a) || fs_sync(b))
            return -1;
        return 0;
    }
    if (has_boot_option(args, "sparse")) return sparse();
    if (has_boot_option(args, "remove"))
        return fs_delete("/sparse/data") || fs_delete("/sparse");
    if (has_boot_option(args, "mkdir")) return fs_create_dir("/atomic");
    if (has_boot_option(args, "rmdir")) return fs_delete("/atomic");
    for (unsigned i = 0; i < sizeof(data); i++) data[i] = i * 37 + 13;
    memcpy(data, "\xc0\x3b\x39\x98", 4);
    int fd = fs_open("/journal.bin");
    if (fd < 0) return -1;
    int rc = fs_write(fd, data, sizeof(data));
    if (fail) {
        if (rc >= 0 || (cut && writes != cut)) return -1;
        if (fs_sync(fd) >= 0) return -1;
        if (cut == 1) return fs_sync(fd) || fs_read(fd, buffer, sizeof(buffer)) != 4096;
        return fs_sync(fd) >= 0 || fs_open("/journal.bin") >= 0;
    }
    if (has_boot_option(args, "full")) {
        // The first allocation succeeded in memory but the second failed.
        // Abort all changes, including the overwrite of the first page.
        if (rc >= 0 || writes || fs_seek(fd, 0) || fs_read(fd, buffer, sizeof(buffer)) != 4096)
            return -1;
        for (unsigned i = 0; i < 4096; i++) if (buffer[i] != 'x') return -1;
        return fs_write(fd, "z", 1) != 1;
    }
    if (rc != sizeof(data) || fs_seek(fd, 0) || fs_read(fd, buffer, sizeof(buffer)) != rc ||
        memcmp(data, buffer, sizeof(data)) || fs_close(fd)) return -1;
    return 0;
}

void __wrap_start_userspace(const char* args) {
    int result = run(args);
    char line[80];
    sprintf(line, "COMMIT=%u WRITES=%u\n", commit, writes);
    serial_write(line);
    serial_write(result ? "EXT4_TEST_FAILED\n" : "EXT4_TEST_OK\n");
    outb(0xf4, result ? 0x11 : 0x10);
}
