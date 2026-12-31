#include "log_store.h"
#include "fs/fs.h"
#include "lib/lib.h"

static char previous[LOG_SEGMENT], replacement[LOG_SEGMENT];

static int directory(const char* path, unsigned forbidden) {
    struct fs_stat st;
    if (fs_stat(path, &st) < 0 && (fs_create_dir(path) < 0 || fs_stat(path, &st) < 0))
        return 0;
    return !st.uid && (st.mode & (0177000u | forbidden)) == 040000u;
}

// The VFS resolves paths on each operation. Hold the recursive filesystem
// lock across permission checks, reads and replacement, including rotation.
static int read_slot(struct log_store* store, unsigned slot, char* path) {
    sprintf(path, "%s.%u.log", store->base, slot);
    struct fs_stat st;
    if (fs_stat(path, &st) < 0 && (fs_create_file(path) < 0 || fs_stat(path, &st) < 0))
        return -1;
    if (st.uid || st.gid || (st.mode & 0177777u) != 0100600u || st.size > LOG_SEGMENT)
        return -1;
    if (!st.size) return 0;
    int fd = fs_open(path);
    if (fd < 0) return -1;
    int n = fs_read(fd, previous, st.size);
    fs_close(fd);
    return n == (int)st.size ? n : -1;
}

static int scan(struct log_store* store) {
    unsigned long newest = 0;
    unsigned damaged = 0;
    for (unsigned slot = 0; slot < LOG_SLOTS; slot++) {
        char path[80];
        int n = read_slot(store, slot, path);
        if (n < 0) return -1;
        if (!n) continue;
        unsigned long generation = log_generation(previous, n, slot);
        if (!generation) damaged++;
        if (generation > newest) newest = generation;
    }
    store->damaged = damaged;
    store->generation = newest;
    store->scanned = 1;
    return 0;
}

static void hex(char* dest, unsigned long value, unsigned digits) {
    while (digits) {
        dest[--digits] = "0123456789abcdef"[value & 15];
        value >>= 4;
    }
}

static int commit(struct log_store* store, const char* batch, unsigned length) {
    if (!directory("/var", 0022) || !directory("/var/log", 0077)) return -1;
    if (!store->scanned && scan(store) < 0) return -1;
    unsigned long gen = store->pending ? store->pending : store->generation;
    if (!gen) gen = 1;
    char path[80];
    unsigned slot = (gen - 1) % LOG_SLOTS;
    int n = read_slot(store, slot, path);
    if (n < 0) return -1;
    unsigned long stored = log_generation(previous, n, slot);
    if (store->pending && stored == gen && (unsigned)n == store->pending_size &&
        (unsigned)n >= LOG_HEADER + length &&
        log_checksum(previous, n) == store->pending_crc &&
        !memcmp(previous + n - length, batch, length)) {
        store->generation = gen;
        store->pending = 0;
        return 0;
    }

    unsigned used = LOG_HEADER;
    if (gen == store->generation) {
        if (stored != gen) return -1;
        if ((unsigned)n + length <= LOG_SEGMENT) {
            used = n;
            memcpy(replacement + LOG_HEADER, previous + LOG_HEADER, used - LOG_HEADER);
        } else {
            if (!++gen) return -1;
            slot = (gen - 1) % LOG_SLOTS;
            n = read_slot(store, slot, path);
            if (n < 0) return -1;
            stored = log_generation(previous, n, slot);
        }
    }
    if (used == LOG_HEADER && stored >= gen) return -1;
    memcpy(replacement, LOG_PREFIX, sizeof(LOG_PREFIX) - 1);
    hex(replacement + sizeof(LOG_PREFIX) - 1, gen, 16);
    replacement[LOG_HEADER - 10] = ' ';
    replacement[LOG_HEADER - 1] = '\n';
    memcpy(replacement + used, batch, length);
    store->pending = gen;
    store->pending_size = used + length;
    store->pending_crc = log_checksum(replacement, store->pending_size);
    hex(replacement + LOG_HEADER - 9, store->pending_crc, 8);
    // One Ext4 journal transaction switches the slot. There is no rename
    // chain, independent index file or truncate-before-write window.
    if (fs_replace_file(path, previous, n, replacement, store->pending_size) < 0) return -1;
    store->generation = gen;
    store->pending = 0;
    return 0;
}

int log_store_commit(struct log_store* store, const char* batch, unsigned length) {
    if (!length || length > LOG_SEGMENT - LOG_HEADER) return -1;
    fs_lock_disk();
    int result = commit(store, batch, length);
    fs_unlock_disk();
    return result;
}
