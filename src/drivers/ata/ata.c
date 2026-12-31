#include "ata.h"
#include "../block/block.h"
#include "../pit/pit.h"
#include "../serial/serial.h"
#include "../vga/vga.h"
#include "../../kernel/task.h"
#include "kernel/log.h"

#define ATA_PRIMARY_ALT_STATUS 0x3F6
#define ATA_PRIMARY_CONTROL 0x3F6
#define ATA_SRST 0x04
#define ATA_LBA28_MAX 0x0FFFFFFFu
#define ATA_TIMEOUT_TICKS (5u * PIT_TICKS_PER_SECOND)
#define ATA_POLL_BATCH 4096u
#define ATA_TIMEOUT (-2) // Internal only. Sector operations return -1 on failure.

static int ata_lock;
// Protected by ata_lock. Never keep a pointer into an expired request.
static enum { ATA_IDLE, DRAIN_READ, ABORT_WRITE, FLUSH_WRITE } pending;
// Allow the original wait and one recovery wait. While the device still
// makes no progress, later callers only probe it under the same lock.
static unsigned int consecutive_timeouts;

static int acquire_ata_lock(void) {
    // All disk I/O runs after tasking_init. Refuse an atomic caller before
    // issuing a command: the PIT must be able to advance during a wait.
    uintptr_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags) :: "memory");
    if (!current_task || !(flags & (1ul << 9))) return -1;
    while (__sync_lock_test_and_set(&ata_lock, 1)) yield();
    return 0;
}

static int ata_wait(unsigned char required, unsigned char forbidden, int check_error) {
    unsigned int start = get_ticks();
    for (;;) {
        // Fast path for normal PIO. Poll count controls only when to yield,
        // never whether the device has timed out.
        for (unsigned int i = 0; i < ATA_POLL_BATCH; i++) {
            unsigned char status = inb(ATA_PRIMARY_COMM_STAT);
            if (!status || status == 0xff) return -1;
            if (!(status & ATA_SR_BSY)) {
                if (check_error && (status & (ATA_SR_ERR | ATA_SR_DF))) return -1;
                if ((status & required) == required && !(status & forbidden)) {
                    consecutive_timeouts = 0;
                    return 0;
                }
            }
            // Preserve pending so a late sector can still be drained or
            // flushed when the controller finally responds.
            if (consecutive_timeouts >= 2) return ATA_TIMEOUT;
        }
        // Unsigned elapsed time also handles a wrap of the PIT counter.
        unsigned int elapsed = get_ticks() - start;
        if (elapsed >= ATA_TIMEOUT_TICKS) {
            consecutive_timeouts++;
            serial_write("ata: device wait timed out\n");
            journal_system("ata: device wait timed out");
            return ATA_TIMEOUT;
        }
        // Keep ownership across the wait. Never reissue a pending write.
        if (elapsed) sleep(1000u / PIT_TICKS_PER_SECOND);
        else yield();
    }
}

// Wait at least 400 ns after drive selection and command issue.
static void ata_delay(void) {
    for (int i = 0; i < 4; i++) inb(ATA_PRIMARY_ALT_STATUS);
}

static int ata_flush(void) {
    outb(ATA_PRIMARY_COMM_STAT, ATA_CMD_CACHE_FLUSH);
    ata_delay();
    return ata_wait(0, ATA_SR_DRQ, 1);
}

// Hold SRST and then allow the device to settle for at least one full
// PIT tick each, even if a pending signal interrupts sleep().
static void reset_delay(void) {
    unsigned int start = get_ticks();
    while (get_ticks() - start < 2) sleep(1000u / PIT_TICKS_PER_SECOND);
}

// A timeout ends the caller's wait, not necessarily the device command.
// Finish its data phase before selecting a drive or touching the next LBA.
static int ata_recover(void) {
    if (ata_wait(0, 0, 0) < 0) return -1;
    unsigned char status = inb(ATA_PRIMARY_COMM_STAT);
    if (pending == ABORT_WRITE && (status & ATA_SR_DRQ)) {
        // The expired write never sent data. A late request for output
        // cannot be drained or filled with bytes from the next request.
        outb(ATA_PRIMARY_CONTROL, ATA_SRST);
        reset_delay();
        outb(ATA_PRIMARY_CONTROL, 0);
        reset_delay();
    } else if (pending == DRAIN_READ && (status & ATA_SR_DRQ)) {
        // READ PIO always requests one sector. Discard its late data without
        // exposing any of it to the next caller or their address space.
        for (int i = 0; i < 256; i++) (void)inw(ATA_PRIMARY_DATA);
        ata_delay();
    } else if (pending == FLUSH_WRITE && !(status & (ATA_SR_ERR | ATA_SR_DF))) {
        if (status & ATA_SR_DRQ) return -1;
        // The data words were already sent. Only the cache flush is missing.
        pending = ATA_IDLE;
        return ata_flush();
    }
    pending = ATA_IDLE;
    return ata_wait(0, ATA_SR_DRQ, 0);
}

static int ata_begin(unsigned int lba, unsigned char command) {
    if (pending != ATA_IDLE && ata_recover() < 0) return -1;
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
    int result = ata_wait(ATA_SR_DRQ, 0, 1);
    if (result == ATA_TIMEOUT)
        pending = command == ATA_CMD_READ_PIO ? DRAIN_READ : ABORT_WRITE;
    return result;
}

static int ata_read_sector(unsigned int lba, unsigned char* buffer) {
    if (lba > ATA_LBA28_MAX) return -1;
    if (acquire_ata_lock() < 0) return -1;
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
    return result < 0 ? -1 : 0;
}

static int ata_write_sector(unsigned int lba, const unsigned char* buffer) {
    if (lba > ATA_LBA28_MAX) return -1;
    if (acquire_ata_lock() < 0) return -1;
    int result = ata_begin(lba, ATA_CMD_WRITE_PIO);
    if (!result) {
        for (int i = 0; i < 256; i++) {
            unsigned short word = buffer[i * 2] | (buffer[i * 2 + 1] << 8);
            outw(ATA_PRIMARY_DATA, word);
        }
        result = ata_wait(0, ATA_SR_DRQ, 1);
        if (result == ATA_TIMEOUT) pending = FLUSH_WRITE;
        if (!result) result = ata_flush();
    }
    __sync_lock_release(&ata_lock);
    return result < 0 ? -1 : 0;
}

static int ata_read_sectors(uint64_t lba, unsigned char* buffer, unsigned int count) {
    if (count && (lba > ATA_LBA28_MAX || count - 1 > ATA_LBA28_MAX - lba)) return -1;
    for (unsigned int i = 0; i < count; i++) {
        if (ata_read_sector(lba + i, buffer + (size_t)i * BLOCK_SECTOR_SIZE) < 0) return -1;
    }
    return 0;
}

static int ata_write_sectors(uint64_t lba, const unsigned char* buffer, unsigned int count) {
    if (count && (lba > ATA_LBA28_MAX || count - 1 > ATA_LBA28_MAX - lba)) return -1;
    for (unsigned int i = 0; i < count; i++) {
        if (ata_write_sector(lba + i, buffer + (size_t)i * BLOCK_SECTOR_SIZE) < 0) return -1;
    }
    return 0;
}

const struct block_device* ata_init(void) {
    static const struct block_device device = {
        .name = "ata",
        .sector_size = BLOCK_SECTOR_SIZE,
        .sector_limit = ATA_LBA28_MAX + 1ull,
        .read = ata_read_sectors,
        .write = ata_write_sectors,
    };
    vga_print("ATA PIO Primary Master initialized.\n");
    return &device;
}
