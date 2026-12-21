#include "jbd2.h"
#include "drivers/block/block.h"
#include "drivers/serial/serial.h"
#include "memory/memory.h"
#include "lib/lib.h"

// Full data journaling, one outstanding transaction and one descriptor.
// Checkpoint before reusing the log, so no transaction needs revocations.
enum {
    MAGIC = 0xc03b3998u, DESCRIPTOR = 1, COMMIT = 2, SUPER_V2 = 4,
    ESCAPE = 1, SAME_UUID = 2, LAST = 8, CSUM_V3 = 16, CRC32C = 4,
    MAX_BLOCKS = 64, SECTORS = EXT4_BLOCK / BLOCK_SECTOR_SIZE
};

struct header { uint32_t magic, type, sequence; };
struct tag { uint32_t home, flags, high, checksum; };
struct journal_super {
    struct header header;
    uint32_t size, length, first, sequence, start, error, compat, incompat, ro;
    uint8_t uuid[16];
    uint32_t users, dynamic, max_transaction, max_data;
    uint8_t checksum_type, padding[171];
    uint32_t checksum;
    uint8_t user_ids[768];
};
_Static_assert(sizeof(struct journal_super) == 1024, "JBD2 superblock");
_Static_assert(offsetof(struct journal_super, checksum) == 0xfc, "JBD2 checksum");
_Static_assert(12 + MAX_BLOCKS * sizeof(struct tag) + 16 + 4 <= EXT4_BLOCK, "descriptor capacity");

static struct journal_super js;
static uint32_t base, limit, total, seed;
static struct { uint32_t home; uint8_t* bytes; } tx[MAX_BLOCKS];
static unsigned count;
static int offline;
static uint32_t descriptor[EXT4_BLOCK / 4], commit[EXT4_BLOCK / 4];
static uint32_t crc_table[256];

static uint32_t be(uint32_t x) { return __builtin_bswap32(x); }

static uint32_t crc(uint32_t value, const void* data, unsigned size) {
    const uint8_t* p = data;
    while (size--) value = crc_table[(value ^ *p++) & 255] ^ (value >> 8);
    return value;
}

static int read_raw(uint32_t block, void* data) {
    return block_read_sectors((uint64_t)block * SECTORS, data, SECTORS);
}

static int write_raw(uint32_t block, const void* data) {
    return block_write_sectors((uint64_t)block * SECTORS, data, SECTORS);
}

int jbd_reserved(uint32_t block, uint32_t length) {
    return !length || block >= total || length > total - block ||
           (block < limit && block + length > base);
}

static uint8_t* staged(uint32_t block) {
    for (unsigned i = 0; i < count; i++)
        if (tx[i].home == block) return tx[i].bytes;
    return NULL;
}

int jbd_read(uint32_t block, void* buffer) {
    if (offline || jbd_reserved(block, 1)) return -1;
    uint8_t* bytes = staged(block);
    if (!bytes) return read_raw(block, buffer);
    memcpy(buffer, bytes, EXT4_BLOCK);
    return 0;
}

static uint8_t* reserve(uint32_t block) {
    if (count == MAX_BLOCKS || jbd_reserved(block, 1)) return NULL;
    uint8_t* bytes = pmm_alloc_page();
    if (!bytes) return NULL;
    tx[count].home = block;
    tx[count++].bytes = bytes;
    return bytes;
}

void* jbd_edit(uint32_t block) {
    if (offline) return NULL;
    uint8_t* bytes = staged(block);
    if (bytes) return bytes;
    bytes = reserve(block);
    if (!bytes || read_raw(block, bytes) < 0) return NULL;
    return bytes;
}

static void discard(void) {
    while (count) pmm_free_page(tx[--count].bytes);
}

// Only the first sector of either superblock changes. The device contract
// includes a cache flush on each successful write. Keep RECOVER set in
// every journaled copy until all home writes and the log reset are durable.
static int mark_recovery(int dirty) {
    uint32_t sector[128];
    if (block_read_sector(2, (uint8_t*)sector) < 0) return -1;
    if (dirty) sector[24] |= EXT4_RECOVER;
    else sector[24] &= ~EXT4_RECOVER;
    return block_write_sector(2, (uint8_t*)sector);
}

static int log_position(uint32_t start) {
    js.start = be(start);
    js.incompat = be(CSUM_V3);
    js.checksum_type = CRC32C;
    js.checksum = 0;
    js.checksum = be(crc(~0u, &js, sizeof(js)));
    return block_write_sector((uint64_t)base * SECTORS, (const uint8_t*)&js);
}

static int checkpoint(void) {
    for (unsigned i = 0; i < count; i++)
        if (write_raw(tx[i].home, tx[i].bytes) < 0) return -1;
    js.sequence = be(be(js.sequence) + 1);
    if (log_position(0) < 0) return -1;
    return mark_recovery(0);
}

static struct tag* tag_at(unsigned i) {
    // The first tag carries the UUID. All subsequent tags share it.
    return (struct tag*)((uint8_t*)descriptor + 12 + i * sizeof(struct tag) + (i ? 16 : 0));
}

static int publish(void) {
    memset(descriptor, 0, sizeof(descriptor));
    descriptor[0] = be(MAGIC);
    descriptor[1] = be(DESCRIPTOR);
    descriptor[2] = js.sequence;
    memcpy(tag_at(0) + 1, js.uuid, 16);
    uint32_t data_seed = crc(seed, &js.sequence, 4);
    uint32_t end = base + 2 + count;

    // Invalidate the previous commit and terminate the next scan before
    // publishing s_start. A crash during preparation leaves an empty log.
    memset(commit, 0, sizeof(commit));
    if (mark_recovery(1) < 0 || write_raw(end, commit) < 0 ||
        write_raw(end + 1, commit) < 0) return -1;
    for (unsigned i = 0; i < count; i++) {
        uint32_t* words = (void*)tx[i].bytes;
        if (!tx[i].home) words[256 + 24] |= EXT4_RECOVER;
        unsigned flags = i ? SAME_UUID : 0;
        if (i + 1 == count) flags |= LAST;
        uint32_t first = words[0];
        if (first == be(MAGIC)) {
            flags |= ESCAPE;
            words[0] = 0;
        }
        *tag_at(i) = (struct tag){be(tx[i].home), be(flags), 0,
                                  be(crc(data_seed, words, EXT4_BLOCK))};
        if (write_raw(base + 2 + i, words) < 0) return -1;
        words[0] = first;
    }
    descriptor[EXT4_BLOCK / 4 - 1] = be(crc(seed, descriptor, EXT4_BLOCK));
    if (write_raw(base + 1, descriptor) < 0 || log_position(1) < 0) return -1;

    // The remainder of the commit block was zeroed and flushed above.
    commit[0] = be(MAGIC);
    commit[1] = be(COMMIT);
    commit[2] = js.sequence;
    commit[4] = be(crc(seed, commit, EXT4_BLOCK));
    if (block_write_sector((uint64_t)end * SECTORS, (uint8_t*)commit) < 0) return -1;
    return checkpoint();
}

int jbd_finish(int result) {
    if (result >= 0 && count && publish() < 0) {
        // A timed-out command may still complete. Never overwrite evidence
        // or serve a partially checkpointed image from this mount.
        offline = 1;
        serial_write("ext4: journal I/O failed, remount required\n");
    }
    discard();
    return offline ? -1 : result;
}

static int valid_checksum(uint32_t* block, unsigned index) {
    uint32_t saved = block[index];
    block[index] = 0;
    return saved == be(crc(seed, block, EXT4_BLOCK));
}

static int replay(void) {
    if (js.start != be(1) || js.incompat != be(CSUM_V3) ||
        read_raw(base + 1, descriptor) < 0 || descriptor[0] != be(MAGIC) ||
        descriptor[1] != be(DESCRIPTOR) || descriptor[2] != js.sequence ||
        !valid_checksum(descriptor, EXT4_BLOCK / 4 - 1) ||
        memcmp(tag_at(0) + 1, js.uuid, 16)) return -1;

    unsigned n = 0;
    do {
        if (n == MAX_BLOCKS) return -1;
        struct tag* tag = tag_at(n);
        unsigned flags = be(tag->flags);
        if (tag->high || (flags & ~(ESCAPE | LAST | SAME_UUID)) ||
            !!(flags & SAME_UUID) != !!n) return -1;
        n++;
    } while (!(be(tag_at(n - 1)->flags) & LAST));

    if (read_raw(base + 2 + n, commit) < 0) return -1;
    if (!commit[0]) {
        for (unsigned i = 1; i < EXT4_BLOCK / 4; i++) if (commit[i]) return -1;
        serial_write("ext4: discarded incomplete transaction\n");
        return checkpoint();
    }
    if (commit[0] != be(MAGIC) || commit[1] != be(COMMIT) ||
        commit[2] != js.sequence || !valid_checksum(commit, 4)) return -1;
    // Refuse a foreign multi-transaction log before applying any home block.
    if (read_raw(base + 3 + n, commit) < 0 || commit[0] == be(MAGIC)) return -1;
    uint32_t data_seed = crc(seed, &js.sequence, 4);
    for (unsigned i = 0; i < n; i++) {
        struct tag* tag = tag_at(i);
        uint32_t home = be(tag->home);
        if (staged(home)) return -1;
        uint32_t* words = (void*)reserve(home);
        if (!words || read_raw(base + 2 + i, words) < 0 ||
            tag->checksum != be(crc(data_seed, words, EXT4_BLOCK))) return -1;
        if (be(tag->flags) & ESCAPE) {
            if (words[0]) return -1;
            words[0] = be(MAGIC);
        }
        if (!home && !(words[256 + 24] & EXT4_RECOVER)) return -1;
    }
    if (checkpoint() < 0) return -1;
    serial_write("ext4: replayed committed transaction\n");
    return 0;
}

int jbd_mount(uint32_t blocks, uint32_t first, uint32_t length, const uint8_t* uuid, int dirty) {
    if (count || length < 1024 || first >= blocks || length > blocks - first) return -1;
    offline = 0;
    base = first;
    limit = first + length;
    total = blocks;
    for (unsigned i = 0; i < 256; i++) {
        uint32_t v = i;
        for (int j = 0; j < 8; j++) v = (v >> 1) ^ ((v & 1) ? 0x82f63b78u : 0);
        crc_table[i] = v;
    }
    if (block_read_sectors((uint64_t)base * SECTORS, (uint8_t*)&js, 2) < 0 ||
        js.header.magic != be(MAGIC) || js.header.type != be(SUPER_V2) ||
        js.size != be(EXT4_BLOCK) || js.length != be(length) || js.first != be(1) ||
        js.error || js.compat || js.ro || js.users != be(1) || memcmp(js.uuid, uuid, 16) ||
        (js.incompat && js.incompat != be(CSUM_V3))) return -1;
    if (js.incompat) {
        uint32_t saved = js.checksum;
        js.checksum = 0;
        if (js.checksum_type != CRC32C || saved != be(crc(~0u, &js, sizeof(js)))) return -1;
    }
    seed = crc(~0u, uuid, 16);
    if (!dirty) return js.start ? -1 : 0;
    int result = js.start ? replay() : mark_recovery(0);
    discard();
    return result;
}
