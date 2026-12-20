#ifndef ENTIRE_BLOCK_H
#define ENTIRE_BLOCK_H

#include "../../kernel/stddef.h"

#define BLOCK_SECTOR_SIZE 512u

// One boot device, bound before mounting any filesystem. Operations are
// synchronous and must not retain caller buffers. A successful write includes
// persistence (flush or equivalent). A failed write may have reached disk.
struct block_device {
    const char* name;
    uint32_t sector_size;
    uint64_t sector_limit; // Exclusive LBA bound, limited by transport or namespace.
    int (*read)(uint64_t lba, uint8_t* buffer, uint32_t count);
    int (*write)(uint64_t lba, const uint8_t* buffer, uint32_t count);
};

// The descriptor must remain valid for the lifetime of the kernel.
int block_bind(const struct block_device* device);
int block_range_valid(uint64_t lba, uint64_t count);
int block_read_sectors(uint64_t lba, uint8_t* buffer, uint32_t count);
int block_write_sectors(uint64_t lba, const uint8_t* buffer, uint32_t count);

static inline int block_read_sector(uint64_t lba, uint8_t* buffer) {
    return block_read_sectors(lba, buffer, 1);
}

static inline int block_write_sector(uint64_t lba, const uint8_t* buffer) {
    return block_write_sectors(lba, buffer, 1);
}

#endif
