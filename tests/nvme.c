// Only linked into the raw I/O test kernel. Never write a filesystem image.
#include "drivers/block/block.h"
#include "drivers/serial/serial.h"
#include "kernel/kernel.h"
#include "memory/paging.h"

#define CHECK(expr) do { if (!(expr)) { serial_write("NVMe check failed: " #expr "\n"); return 0; } } while (0)
#define SECTORS 17
#define BYTES (SECTORS * BLOCK_SECTOR_SIZE)

static int check_io(void) {
    // The host provisions one of two disposable disks with a known pattern.
    // 8 + 8 + 1 sectors forces PRP reuse and a nonzero high LBA dword.
    const uint64_t boundary = 1ull << 32;
    int high = block_range_valid(boundary, 1);
    uint64_t first = high ? boundary - 8 : 32;
    uint64_t end = first + SECTORS;
    static uint8_t bytes[BYTES + BLOCK_SECTOR_SIZE + 2];
    uint8_t* buf = bytes + 1;
    CHECK(block_range_valid(first, SECTORS) && !block_range_valid(end, 1));
    CHECK(block_read_sectors(first, buf, SECTORS + 1) < 0);
    CHECK(block_write_sectors(first, buf, SECTORS + 1) < 0);
    CHECK(block_read_sectors(first, buf, SECTORS) == 0);
    for (unsigned i = 0; i < BYTES; i++) CHECK(buf[i] == 0xa5);
    for (unsigned i = 0; i < BYTES; i++) buf[i] = 0x31 + i / PAGE_SIZE;
    if (!high) {
        // The first flush fails, after a successful write completion.
        CHECK(block_write_sector(first, buf) < 0);
        CHECK(block_write_sector(first + 1, buf) == 0);
        CHECK(block_read_sector(first + 1, buf) == 0 && buf[0] == 0x31);
        serial_write("NVME_FLUSH_ERROR_OK\n");
    } else {
        CHECK(block_write_sectors(first, buf, SECTORS) == 0);
        for (unsigned i = 0; i < BYTES; i++) buf[i] = 0;
        CHECK(block_read_sectors(first, buf, SECTORS) == 0);
        for (unsigned i = 0; i < BYTES; i++) CHECK(buf[i] == 0x31 + i / PAGE_SIZE);
        serial_write("NVME_HIGH_LBA_OK\n");
    }
    return !bytes[0] && !bytes[BYTES + 1];
}

void __wrap_fs_init(void) {
    outb(0xf4, check_io() ? 0x10 : 0x11);
    for (;;) asm volatile("hlt");
}
