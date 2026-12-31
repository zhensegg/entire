// Test kernel only. A failed operation may have persisted nothing, or the
// acknowledgement may have been lost after the real filesystem commit.
#include "kernel/kernel.h"
#include "drivers/block/block.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

int __real_fs_replace_file(const char*, const char*, unsigned, const char*, unsigned);
void __real_start_userspace(const char*);
int __real_block_write_sectors(uint64_t, const uint8_t*, uint32_t);

static int before, after, rotating;

void __wrap_start_userspace(const char* args) {
    before = has_boot_option(args, "logbefore");
    after = has_boot_option(args, "logafter");
    __real_start_userspace(args);
}

// isa-debug-exit requests shutdown asynchronously. Do not let the writer
// issue the commit or checkpoint while the host is stopping the guest.
static __attribute__((noreturn)) void cut_power(void) {
    asm volatile("cli" ::: "memory");
    outb(0xf4, 0x12);
    for (;;) asm volatile("hlt");
}

int __wrap_block_write_sectors(uint64_t lba, const uint8_t* buf, uint32_t count) {
    // Cut at the exact JBD2 commit sector while replacing the oldest file.
    int cut = rotating && count == 1 && !memcmp(buf, "\xc0\x3b\x39\x98\0\0\0\2", 8);
    if (cut && before) cut_power();
    int rc = __real_block_write_sectors(lba, buf, count);
    if (cut && after && !rc) cut_power();
    return rc;
}

int __wrap_fs_replace_file(const char* path, const char* expected, unsigned old_size,
                           const char* data, unsigned size) {
    static int refused, lost_ack;
    int first = !strcmp(path, "/var/log/svc-alpha.0.log");
    if (before || after) {
        rotating = first && log_generation(expected, old_size, 0) == 1 &&
                   log_generation(data, size, 0) == 5;
        int result = __real_fs_replace_file(path, expected, old_size, data, size);
        rotating = 0;
        return result;
    }
    if (first && !refused++) return -1;
    int result = __real_fs_replace_file(path, expected, old_size, data, size);
    if (!result && !strcmp(path, "/var/log/svc-beta.0.log") && !lost_ack++) return -1;
    return result;
}
