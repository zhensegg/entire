#include "ata.h"
#include "../vga/vga.h"
#include "../../kernel/task.h"

#define ATA_PRIMARY_ALT_STATUS 0x3F6
#define ATA_LBA28_MAX 0x0FFFFFFFu
#define ATA_POLL_LIMIT 200000u

static int ata_lock;

static void acquire_ata_lock(void) {
    while (__sync_lock_test_and_set(&ata_lock, 1)) yield();
}

static int ata_wait(unsigned char required, unsigned char forbidden, int check_error) {
    for (unsigned int attempt = 0; attempt < ATA_POLL_LIMIT; attempt++) {
        unsigned char status = inb(ATA_PRIMARY_COMM_STAT);
        if (!status || status == 0xff) return -1;
        if (status & ATA_SR_BSY) continue;
        if (check_error && (status & (ATA_SR_ERR | ATA_SR_DF))) return -1;
        if ((status & required) == required && !(status & forbidden)) return 0;
    }
    return -1;
}

// Wait at least 400 ns after drive selection and command issue.
static void ata_delay(void) {
    for (int i = 0; i < 4; i++) inb(ATA_PRIMARY_ALT_STATUS);
}

static int ata_begin(unsigned int lba, unsigned char command) {
    // Before drive selection the status port can read zero.
    if ((inb(ATA_PRIMARY_COMM_STAT) & ATA_SR_BSY) && ata_wait(0, 0, 0) < 0) return -1;
    outb(ATA_PRIMARY_DRV_HEAD, 0xE0 | (lba >> 24));
    ata_delay();
    if (ata_wait(ATA_SR_DRDY, ATA_SR_DRQ, 0) < 0) return -1;
    outb(ATA_PRIMARY_ERR, 0);
    outb(ATA_PRIMARY_SECCOUNT, 1);
    outb(ATA_PRIMARY_LBA_LO, (unsigned char)lba);
    outb(ATA_PRIMARY_LBA_MID, (unsigned char)(lba >> 8));
    outb(ATA_PRIMARY_LBA_HI, (unsigned char)(lba >> 16));
    outb(ATA_PRIMARY_COMM_STAT, command);
    ata_delay();
    return ata_wait(ATA_SR_DRQ, 0, 1);
}

void ata_init(void) {
    vga_print("ATA PIO Primary Master initialized.\n");
}

int ata_read_sector(unsigned int lba, unsigned char* buffer) {
    if (lba > ATA_LBA28_MAX) return -1;
    acquire_ata_lock();
    int result = ata_begin(lba, ATA_CMD_READ_PIO);
    if (!result) {
        for (int i = 0; i < 256; i++) {
            unsigned short word = inw(ATA_PRIMARY_DATA);
            buffer[i * 2] = (unsigned char)word;
            buffer[i * 2 + 1] = (unsigned char)(word >> 8);
        }
        result = ata_wait(0, ATA_SR_DRQ, 1);
    }
    __sync_lock_release(&ata_lock);
    return result;
}

int ata_write_sector(unsigned int lba, const unsigned char* buffer) {
    if (lba > ATA_LBA28_MAX) return -1;
    acquire_ata_lock();
    int result = ata_begin(lba, ATA_CMD_WRITE_PIO);
    if (!result) {
        for (int i = 0; i < 256; i++) {
            unsigned short word = buffer[i * 2] | (buffer[i * 2 + 1] << 8);
            outw(ATA_PRIMARY_DATA, word);
        }
        result = ata_wait(0, ATA_SR_DRQ, 1);
        if (!result) {
            outb(ATA_PRIMARY_COMM_STAT, ATA_CMD_CACHE_FLUSH);
            ata_delay();
            result = ata_wait(0, ATA_SR_DRQ, 1);
        }
    }
    __sync_lock_release(&ata_lock);
    return result;
}

int ata_read_sectors(unsigned int lba, unsigned char* buffer, unsigned int count) {
    if (count && (lba > ATA_LBA28_MAX || count - 1 > ATA_LBA28_MAX - lba)) return -1;
    for (unsigned int i = 0; i < count; i++) {
        if (ata_read_sector(lba + i, buffer + i * 512) < 0) return -1;
    }
    return 0;
}

int ata_write_sectors(unsigned int lba, const unsigned char* buffer, unsigned int count) {
    if (count && (lba > ATA_LBA28_MAX || count - 1 > ATA_LBA28_MAX - lba)) return -1;
    for (unsigned int i = 0; i < count; i++) {
        if (ata_write_sector(lba + i, buffer + i * 512) < 0) return -1;
    }
    return 0;
}
