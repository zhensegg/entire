#include "block.h"

static const struct block_device* boot_disk;

int block_bind(const struct block_device* device) {
    if (boot_disk || !device || !device->name || !device->name[0] ||
        device->sector_size != BLOCK_SECTOR_SIZE || !device->sector_limit ||
        !device->read || !device->write) return -1;
    boot_disk = device;
    return 0;
}

int block_range_valid(uint64_t lba, uint64_t count) {
    return boot_disk && lba <= boot_disk->sector_limit && count <= boot_disk->sector_limit - lba;
}

int block_read_sectors(uint64_t lba, uint8_t* buffer, uint32_t count) {
    if (!block_range_valid(lba, count) || (count && !buffer)) return -1;
    return count ? boot_disk->read(lba, buffer, count) : 0;
}

int block_write_sectors(uint64_t lba, const uint8_t* buffer, uint32_t count) {
    if (!block_range_valid(lba, count) || (count && !buffer)) return -1;
    return count ? boot_disk->write(lba, buffer, count) : 0;
}
