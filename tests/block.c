#include "drivers/block/block.h"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

static unsigned int calls;
static uint64_t last_lba;
static uint32_t last_count;
static uint8_t data[2 * BLOCK_SECTOR_SIZE];

static int read_blocks(uint64_t lba, uint8_t* buffer, uint32_t count) {
    calls++;
    last_lba = lba;
    last_count = count;
    return buffer == data ? 0 : -1;
}

static int fail_write(uint64_t lba, const uint8_t* buffer, uint32_t count) {
    calls++;
    last_lba = lba;
    last_count = count;
    return buffer == data ? -1 : 0;
}

int main(void) {
    const uint64_t limit = (1ull << 32) + 32;
    struct block_device disk = {"test", 4096, limit, read_blocks, fail_write};
    CHECK(block_read_sector(0, data) < 0);
    CHECK(block_bind(NULL) < 0 && block_bind(&disk) < 0);
    disk.sector_size = BLOCK_SECTOR_SIZE;
    disk.write = NULL;
    CHECK(block_bind(&disk) < 0);
    disk.write = fail_write;
    CHECK(block_bind(&disk) == 0 && block_bind(&disk) < 0);
    CHECK(block_read_sectors(limit, NULL, 0) == 0);
    CHECK(block_read_sector(limit, data) < 0);
    CHECK(block_write_sectors(limit - 1, data, 2) < 0);
    CHECK(block_read_sectors(~0ull, data, 2) < 0);
    CHECK(!block_range_valid(1, ~0ull));
    CHECK(block_read_sector(1, NULL) < 0 && block_write_sector(1, NULL) < 0);
    CHECK(!calls);
    CHECK(block_read_sectors(limit - 2, data, 2) == 0);
    CHECK(calls == 1 && last_lba == limit - 2 && last_count == 2);
    CHECK(block_write_sector(limit - 1, data) == -1);
    CHECK(calls == 2 && last_lba == limit - 1 && last_count == 1);
    return 0;
}
