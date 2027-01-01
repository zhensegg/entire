#include "jbd2.h"
#include "drivers/block/block.h"
#include "drivers/serial/serial.h"
#include "memory/memory.h"
#include "lib/lib.h"

// Full data journaling with one outstanding transaction and a bounded log.
// Checkpoint before reusing the log, so no transaction needs revocations.
enum {
    MAGIC = 0xc03b3998u, DESCRIPTOR = 1, COMMIT = 2, SUPER_V2 = 4,
    ESCAPE = 1, SAME_UUID = 2, LAST = 8, CSUM_V3 = 16, CRC32C = 4,
    MAX_BLOCKS = 256, METADATA_RESERVE = 32
};

#define SECTORS (EXT4_BLOCK / BLOCK_SECTOR_SIZE)
#define RECOVER_WORD ((EXT4_SB_OFFSET + 96) / 4)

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
// Each descriptor has a 12-byte header, one UUID and a 4-byte tail.
static unsigned tags_per_descriptor(void) {
    return (EXT4_BLOCK - 32) / sizeof(struct tag);
}

static unsigned capacity;

unsigned jbd_write_limit(void) {
    // Includes slack for an unaligned write, sparse tail, tree splits,
    // inode, bitmaps, group table and superblock.
    return (capacity - METADATA_RESERVE) * EXT4_BLOCK;
}

static struct journal_super js;
static uint32_t base, limit, total, seed;
static struct { uint32_t home; uint8_t* bytes; } tx[MAX_BLOCKS];
static unsigned count;
static int offline, pending_marker;
static int mark_recovery(int dirty);
static uint32_t descriptor[EXT4_MAX_BLOCK / 4], commit[EXT4_MAX_BLOCK / 4];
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
    return !length || block < EXT4_FIRST || block >= total || length > total - block ||
           (block < limit && block + length > base);
}

static uint8_t* staged(uint32_t block) {
    for (unsigned i = 0; i < count; i++)
        if (tx[i].home == block) return tx[i].bytes;
    return NULL;
}

int jbd_read(uint32_t block, void* buffer) {
    if (offline || jbd_reserved(block, 1)) return -1;
    // The device drains a timed-out command before the next read. If
    // publication stopped at its very first sector, no journal entry or
    // home block could have been written. Reconcile only that marker.
    if (pending_marker) {
        if (mark_recovery(0) < 0) return -1;
        pending_marker = 0;
    }
    uint8_t* bytes = staged(block);
    if (!bytes) return read_raw(block, buffer);
    memcpy(buffer, bytes, EXT4_BLOCK);
    return 0;
}

static uint8_t* reserve(uint32_t block) {
    if (count == capacity || jbd_reserved(block, 1)) return NULL;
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

// Caller supplies the entire block. In particular a newly allocated page
// never needs a read of the previous owner's contents.
void* jbd_overwrite(uint32_t block) {
    if (offline) return NULL;
    uint8_t* bytes = staged(block);
    return bytes ? bytes : reserve(block);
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
    if (!dirty && !(sector[24] & EXT4_RECOVER)) return 0;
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

// Pack adjacent journal payloads into a single device write and flush.
// The final commit always has its own persistence barrier. The original
// staged pages remain unchanged for checkpoint, including escaped data.
static uint32_t payload[32 * 1024 / 4];

static int write_descriptor(unsigned pos, unsigned first, unsigned n, uint32_t data_seed) {
    memset(descriptor, 0, EXT4_BLOCK);
    descriptor[0] = be(MAGIC);
    descriptor[1] = be(DESCRIPTOR);
    descriptor[2] = js.sequence;
    memcpy(tag_at(0) + 1, js.uuid, 16);
    unsigned buffered = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned index = first + i;
        uint32_t* words = payload + buffered * (EXT4_BLOCK / 4);
        if (tx[index].home == EXT4_FIRST)
            ((uint32_t*)tx[index].bytes)[RECOVER_WORD] |= EXT4_RECOVER;
        memcpy(words, tx[index].bytes, EXT4_BLOCK);
        unsigned flags = i ? SAME_UUID : 0;
        if (i + 1 == n) flags |= LAST;
        if (words[0] == be(MAGIC)) {
            flags |= ESCAPE;
            words[0] = 0;
        }
        *tag_at(i) = (struct tag){be(tx[index].home), be(flags), 0,
                                  be(crc(data_seed, words, EXT4_BLOCK))};
        buffered++;
        if (buffered * EXT4_BLOCK == sizeof(payload) || i + 1 == n) {
            uint32_t start = pos + 2 + i - buffered;
            if (block_write_sectors((uint64_t)start * SECTORS, (const void*)payload,
                                    buffered * SECTORS) < 0) return -1;
            buffered = 0;
        }
    }
    descriptor[EXT4_BLOCK / 4 - 1] = be(crc(seed, descriptor, EXT4_BLOCK));
    return write_raw(pos, descriptor);
}

static int publish(void) {
    unsigned tags = tags_per_descriptor();
    uint32_t end = base + 1 + count + (count + tags - 1) / tags;
    if (end + 1 >= limit) return -1;
    // Never expose an old commit or a stale next transaction to replay.
    memset(commit, 0, EXT4_BLOCK);
    if (mark_recovery(1) < 0) {
        pending_marker = 1;
        return -1;
    }
    if (write_raw(end, commit) < 0 || write_raw(end + 1, commit) < 0) return -1;
    uint32_t data_seed = crc(seed, &js.sequence, 4);
    unsigned pos = base + 1;
    for (unsigned i = 0; i < count; i += tags) {
        unsigned n = count - i;
        if (n > tags) n = tags;
        if (write_descriptor(pos, i, n, data_seed) < 0) return -1;
        pos += 1 + n;
    }
    if (log_position(1) < 0) return -1;

    // The remainder of the commit block was zeroed and flushed above.
    commit[0] = be(MAGIC);
    commit[1] = be(COMMIT);
    commit[2] = js.sequence;
    commit[4] = be(crc(seed, commit, EXT4_BLOCK));
    if (block_write_sector((uint64_t)end * SECTORS, (uint8_t*)commit) < 0) return -1;
    return checkpoint();
}

int jbd_sync(void) {
    if (offline) return -1;
    if (pending_marker) {
        if (mark_recovery(0) < 0) return -1;
        pending_marker = 0;
    }
    // A successful checkpoint includes all persistence barriers.
    return 0;
}

int jbd_finish(int result) {
    if (result >= 0 && count && publish() < 0) {
        // A timed-out command may still complete. Never overwrite evidence
        // or serve a partially checkpointed image from this mount.
        offline = !pending_marker;
        result = -1;
        serial_write(offline ? "ext4: journal I/O failed, remount required\n" :
                               "ext4: journal I/O failed before publication\n");
    }
    discard();
    return offline ? -1 : result;
}

static int valid_checksum(uint32_t* block, unsigned index) {
    uint32_t saved = block[index];
    block[index] = 0;
    return saved == be(crc(seed, block, EXT4_BLOCK));
}

static int read_descriptor(unsigned pos, uint32_t data_seed) {
    if (descriptor[2] != js.sequence || !valid_checksum(descriptor, EXT4_BLOCK / 4 - 1) ||
        memcmp(tag_at(0) + 1, js.uuid, 16)) return -1;
    for (unsigned i = 0; i < tags_per_descriptor(); i++) {
        struct tag* tag = tag_at(i);
        unsigned flags = be(tag->flags);
        uint32_t home = be(tag->home);
        if (tag->high || (flags & ~(ESCAPE | LAST | SAME_UUID)) ||
            !!(flags & SAME_UUID) != !!i || staged(home) || pos + i + 3 >= limit) return -1;
        uint32_t* words = (void*)reserve(home);
        if (!words || read_raw(pos + 1 + i, words) < 0 ||
            tag->checksum != be(crc(data_seed, words, EXT4_BLOCK))) return -1;
        if (flags & ESCAPE) {
            if (words[0]) return -1;
            words[0] = be(MAGIC);
        }
        if (home == EXT4_FIRST && !(words[RECOVER_WORD] & EXT4_RECOVER)) return -1;
        if (flags & LAST) return i + 1;
    }
    return -1;
}

static int scan(void) {
    if (js.start != be(1) || js.incompat != be(CSUM_V3)) return -1;
    uint32_t data_seed = crc(seed, &js.sequence, 4);
    unsigned pos = base + 1;
    for (;;) {
        if (pos + 1 >= limit || read_raw(pos, descriptor) < 0) return -1;
        if (descriptor[0] != be(MAGIC) || descriptor[1] != be(DESCRIPTOR)) break;
        int n = read_descriptor(pos, data_seed);
        if (n < 0) return -1;
        pos += 1 + n;
    }
    if (!count) return -1;
    if (!descriptor[0]) {
        for (unsigned i = 1; i < EXT4_BLOCK / 4; i++) if (descriptor[i]) return -1;
        discard();
        return 0;
    }
    if (descriptor[0] != be(MAGIC) || descriptor[1] != be(COMMIT) ||
        descriptor[2] != js.sequence || !valid_checksum(descriptor, 4)) return -1;
    if (read_raw(pos + 1, commit) < 0 || commit[0] == be(MAGIC)) return -1;
    return 0;
}

// A valid checksum establishes that a payload matches its descriptor.
// Let Ext4 validate the resulting filesystem through jbd_read before any
// recovery write, even when an old checkpoint stopped partway through.
int jbd_complete_mount(int dirty, int valid) {
    int result = valid ? 0 : -1;
    if (valid && dirty) {
        if (js.start) {
            result = checkpoint();
            if (!result) serial_write(count ? "ext4: replayed committed transaction\n" :
                                              "ext4: discarded incomplete transaction\n");
        } else result = mark_recovery(0);
    }
    discard();
    offline = result < 0;
    return result;
}

int jbd_mount(uint32_t blocks, uint32_t first, uint32_t length, const uint8_t* uuid, int dirty) {
    if (count || length < 1024 || first >= blocks || length > blocks - first) return -1;
    pending_marker = offline = 0;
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
    // Bound the dirty working set even for a very large external image.
    capacity = length / 4;
    if (capacity > MAX_BLOCKS) capacity = MAX_BLOCKS;
    seed = crc(~0u, uuid, 16);
    if (js.start && (!dirty || scan() < 0)) {
        discard();
        return -1;
    }
    return 0;
}
