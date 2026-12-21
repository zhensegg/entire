#include "internal.h"
#include "drivers/block/block.h"
#include "drivers/serial/serial.h"
#include "kernel/task.h"
#include "lib/lib.h"

enum { HAS_JOURNAL = 4, FILETYPE = 2, EXTENT_FEATURE = 64, FIRST_INODE = 11,
       SEARCH = 1, MODIFY = 2, VIEW = 4, WRITE_BATCH = 64 * 1024 };

// Only immutable geometry is cached. All mutable counts live in staged
// blocks, so discarding an operation also rolls back bitmap accounting.
static uint32_t blocks, inodes, groups, bpg, ipg, inode_size, table_blocks;
static group_t layout[EXT4_BLOCK / sizeof(group_t)];
static uint32_t scratch[EXT4_BLOCK / 4], inode_buffer[EXT4_BLOCK / 4];
static uint8_t directory[EXT4_BLOCK];

static int inode_location(uint32_t number, uint32_t* block, unsigned* offset) {
    if (!number || number > inodes) return -1;
    unsigned byte = (number - 1) % ipg * inode_size;
    *block = layout[(number - 1) / ipg].bg_inode_table + byte / EXT4_BLOCK;
    *offset = byte % EXT4_BLOCK;
    return 0;
}

static int read_inode(uint32_t number, inode_t* inode) {
    uint32_t block, offset;
    if ((number < FIRST_INODE && number != 2) ||
        inode_location(number, &block, &offset) < 0 || jbd_read(block, inode_buffer) < 0)
        return -1;
    memcpy(inode, (uint8_t*)inode_buffer + offset, sizeof(*inode));
    unsigned type = inode->i_mode & EXT2_S_IFMT;
    if ((type != EXT2_S_IFREG && type != EXT2_S_IFDIR) ||
        inode->i_flags != EXTENTS || inode->i_file_acl || inode->i_dir_acl ||
        inode->i_size > __INT_MAX__ || !inode->i_links_count ||
        (type == EXT2_S_IFDIR && (!inode->i_size || inode->i_size % EXT4_BLOCK))) return -1;
    // The Entire ABI uses 16-bit ownership and low block numbers.
    for (unsigned i = 0; i < 8; i++) if (inode->i_osd2[i]) return -1;
    return 0;
}

static int store_inode(uint32_t number, const inode_t* inode, int reset) {
    uint32_t block, offset;
    if (inode_location(number, &block, &offset) < 0) return -1;
    uint8_t* buf = jbd_edit(block);
    if (!buf) return -1;
    if (reset) memset(buf + offset, 0, inode_size);
    if (inode) memcpy(buf + offset, inode, sizeof(*inode));
    return 0;
}

int ext4_data_range(uint32_t block, unsigned length) {
    // Checking only the endpoints would allow an extent to span the
    // journal or the next group's bitmap and inode table.
    return !jbd_reserved(block, length) && block / bpg == (block + length - 1) / bpg &&
           block >= layout[block / bpg].bg_inode_table + table_blocks;
}

static uint32_t allocate(int inode, int dir) {
    uint32_t stride = inode ? ipg : bpg;
    group_t* table = jbd_edit(1);
    uint8_t* first = jbd_edit(0);
    if (!table || !first) return 0;
    super_t* sb = (void*)(first + 1024);
    if (!inode && current_task->euid && sb->s_free_blocks_count <= sb->s_r_blocks_count)
        return 0;
    for (unsigned i = 0; i < groups; i++) {
        group_t* g = &table[i];
        if (!(inode ? g->bg_free_inodes_count : g->bg_free_blocks_count)) continue;
        uint8_t* map = jbd_edit(inode ? g->bg_inode_bitmap : g->bg_block_bitmap);
        if (!map) return 0;
        for (unsigned byte = 0; byte < (stride + 7) / 8; byte++) {
            unsigned available = ~map[byte] & 255;
            if (!available) continue;
            unsigned bit = byte * 8 + __builtin_ctz(available);
            if (bit >= stride) return 0;
            uint32_t value = i * stride + bit + inode;
            if (inode) {
                if (value < FIRST_INODE || value > inodes || !sb->s_free_inodes_count) return 0;
                g->bg_free_inodes_count--;
                g->bg_used_dirs_count += dir;
                sb->s_free_inodes_count--;
            } else {
                if (!ext4_data_range(value, 1) || !sb->s_free_blocks_count) return 0;
                g->bg_free_blocks_count--;
                sb->s_free_blocks_count--;
            }
            map[bit / 8] |= 1u << (bit % 8);
            return value;
        }
        return 0;
    }
    return 0;
}

uint32_t ext4_allocate(void) { return allocate(0, 0); }

static int release(uint32_t value, int inode, int dir) {
    if (inode ? (value < FIRST_INODE || value > inodes) : !ext4_data_range(value, 1)) return -1;
    uint32_t stride = inode ? ipg : bpg;
    uint32_t bit = (value - inode) % stride;
    group_t* table = jbd_edit(1);
    uint8_t* first = jbd_edit(0);
    if (!table || !first) return -1;
    super_t* sb = (void*)(first + 1024);
    group_t* g = &table[(value - inode) / stride];
    uint8_t* map = jbd_edit(inode ? g->bg_inode_bitmap : g->bg_block_bitmap);
    if (!map || !(map[bit / 8] & (1u << (bit % 8)))) return -1;
    map[bit / 8] &= ~(1u << (bit % 8));
    if (inode) {
        if (dir && !g->bg_used_dirs_count) return -1;
        g->bg_free_inodes_count++;
        g->bg_used_dirs_count -= dir;
        sb->s_free_inodes_count++;
    } else {
        g->bg_free_blocks_count++;
        sb->s_free_blocks_count++;
    }
    return 0;
}

int ext4_free(uint32_t block) { return release(block, 0, 0); }

static int is_dir(const inode_t* file) {
    return (file->i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
}

static int allowed(const inode_t* file, unsigned mask) {
    if (!current_task->euid) return 1;
    unsigned shift = file->i_uid == current_task->euid ? 6 :
                     file->i_gid == current_task->egid ? 3 : 0;
    return ((file->i_mode >> shift) & mask) == mask;
}

struct slot { uint32_t block, offset; };

static dirent_t* entry_at(unsigned offset) {
    if (offset > EXT4_BLOCK - 8) return NULL;
    dirent_t* e = (void*)(directory + offset);
    if (e->rec_len < 8 || e->rec_len % 4 || e->rec_len > EXT4_BLOCK - offset ||
        e->name_len > e->rec_len - 8 || e->inode > inodes) return NULL;
    return e;
}

// Positive inode, zero if absent, negative on I/O or malformed records.
// A failed search must never be treated as permission to insert.
static int find(const inode_t* dir, const char* name, struct slot* slot) {
    if (!is_dir(dir) || !allowed(dir, SEARCH) || ext4_load_map(dir) < 0) return -1;
    unsigned length = strlen(name);
    for (unsigned i = 0; i < dir->i_size / EXT4_BLOCK; i++) {
        uint32_t block = ext4_lookup_block(i);
        if (!block || jbd_read(block, directory) < 0) return -1;
        for (unsigned off = 0; off < EXT4_BLOCK;) {
            dirent_t* e = entry_at(off);
            if (!e) return -1;
            if (e->inode && e->name_len == length && !memcmp(e->name, name, length)) {
                if (slot) *slot = (struct slot){block, off};
                return e->inode;
            }
            off += e->rec_len;
        }
    }
    return 0;
}

static int resolve(const char* path, inode_t* file, const char** basename) {
    int number = 2;
    if (read_inode(number, file) < 0) return -1;
    while (*path) {
        const char* end = strchr(path, '/');
        if (!end && basename) {
            *basename = path;
            return number;
        }
        unsigned length = end ? (unsigned)(end - path) : strlen(path);
        char name[256];
        if (!length || length >= sizeof(name)) return -1;
        memcpy(name, path, length);
        name[length] = 0;
        number = find(file, name, NULL);
        if (number <= 0 || read_inode(number, file) < 0) return -1;
        if (!end) break;
        path = end + 1;
    }
    return basename ? -1 : number;
}

static int open_file(const char* path) {
    inode_t file;
    if (resolve(path, &file, NULL) < 0 || is_dir(&file)) return -1;
    return allowed(&file, VIEW) ? 0 : -2;
}

static int read_file(const char* path, char* data, size_t size, unsigned offset) {
    inode_t file;
    if (resolve(path, &file, NULL) < 0 || is_dir(&file) || !allowed(&file, VIEW) ||
        ext4_load_map(&file) < 0) return -1;
    if (offset >= file.i_size) return 0;
    if (size > file.i_size - offset) size = file.i_size - offset;
    unsigned done = 0;
    while (done < size) {
        unsigned within = offset % EXT4_BLOCK;
        unsigned n = EXT4_BLOCK - within;
        if (n > size - done) n = size - done;
        uint32_t block = ext4_lookup_block(offset / EXT4_BLOCK);
        if (!block) memset(data + done, 0, n);
        else {
            if (jbd_read(block, scratch) < 0) return done ? (int)done : -1;
            memcpy(data + done, (uint8_t*)scratch + within, n);
        }
        done += n;
        offset += n;
    }
    return done;
}

static int write_batch(const char* path, const char* data, unsigned size, unsigned offset,
                       const char* expected, unsigned old_size) {
    inode_t file;
    int number = resolve(path, &file, NULL);
    if (number < 0 || is_dir(&file) || !allowed(&file, MODIFY) || ext4_load_map(&file) < 0) return -1;
    if (expected) {
        if (file.i_size != old_size) return -1;
        for (unsigned i = 0; i < old_size; i += EXT4_BLOCK) {
            uint32_t block = ext4_lookup_block(i / EXT4_BLOCK);
            if (!block) memset(scratch, 0, EXT4_BLOCK);
            else if (jbd_read(block, scratch) < 0) return -1;
            unsigned n = old_size - i;
            if (memcmp(scratch, expected + i, n < EXT4_BLOCK ? n : EXT4_BLOCK)) return -1;
        }
        if (ext4_release_map() < 0) return -1;
        file.i_size = 0;
    }
    if (current_task->euid) file.i_mode &= ~(EXT2_S_ISUID | EXT2_S_ISGID);
    if (offset > file.i_size && file.i_size % EXT4_BLOCK) {
        uint32_t tail = ext4_lookup_block(file.i_size / EXT4_BLOCK);
        if (tail) {
            uint8_t* buf = jbd_edit(tail);
            if (!buf) return -1;
            memset(buf + file.i_size % EXT4_BLOCK, 0, EXT4_BLOCK - file.i_size % EXT4_BLOCK);
        }
    }
    unsigned done = 0;
    while (done < size) {
        unsigned index = offset / EXT4_BLOCK;
        unsigned within = offset % EXT4_BLOCK;
        unsigned n = EXT4_BLOCK - within;
        if (n > size - done) n = size - done;
        uint32_t block = ext4_lookup_block(index);
        int fresh = !block;
        if (fresh) block = ext4_insert_block(index);
        if (!block) return -1;
        uint8_t* buf = jbd_edit(block);
        if (!buf) return -1;
        if (fresh) memset(buf, 0, EXT4_BLOCK);
        memcpy(buf + within, data + done, n);
        offset += n;
        done += n;
    }
    if (file.i_size < offset) file.i_size = offset;
    if (ext4_save_map(&file) < 0 || store_inode(number, &file, 0) < 0) return -1;
    return size;
}

static int write_file(const char* path, const char* data, size_t size, unsigned offset) {
    if (offset > __INT_MAX__ || size > __INT_MAX__ - offset) return -1;
    unsigned done = 0;
    while (done < size) {
        unsigned n = size - done;
        if (n > WRITE_BATCH) n = WRITE_BATCH;
        int rc = jbd_finish(write_batch(path, data + done, n, offset + done, NULL, 0));
        if (rc < 0) return done ? (int)done : -1;
        done += n;
    }
    return done;
}

static int ext4_replace(const char* path, const char* expected, unsigned old_size,
                        const char* data, unsigned size) {
    if (current_task->euid || size > WRITE_BATCH || old_size > WRITE_BATCH) return -1;
    return jbd_finish(write_batch(path, data, size, 0, old_size ? expected : "", old_size)) < 0 ? -1 : 0;
}

static unsigned record_size(unsigned length) {
    return (8 + length + 3) & ~3u;
}

static void record(void* at, unsigned space, const char* name, unsigned number, int dir) {
    dirent_t* e = at;
    memset(at, 0, space);
    e->inode = number;
    e->rec_len = space;
    e->file_type = dir ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
    e->name_len = strlen(name);
    memcpy(e->name, name, e->name_len);
}

static int link_child(inode_t* parent, const char* name, unsigned number, int dir) {
    if (ext4_load_map(parent) < 0) return -1;
    unsigned required = record_size(strlen(name));
    unsigned pages = parent->i_size / EXT4_BLOCK;
    for (unsigned i = 0; i < pages; i++) {
        uint32_t block = ext4_lookup_block(i);
        if (!block || jbd_read(block, directory) < 0) return -1;
        for (unsigned off = 0; off < EXT4_BLOCK;) {
            dirent_t* e = entry_at(off);
            if (!e) return -1;
            unsigned keep = e->inode ? record_size(e->name_len) : 0;
            if (keep + required <= e->rec_len) {
                uint8_t* buf = jbd_edit(block);
                if (!buf) return -1;
                if (keep) ((dirent_t*)(buf + off))->rec_len = keep;
                record(buf + off + keep, e->rec_len - keep, name, number, dir);
                return 0;
            }
            off += e->rec_len;
        }
    }
    if (parent->i_size > __INT_MAX__ - EXT4_BLOCK) return -1;
    uint32_t block = ext4_insert_block(pages);
    uint8_t* buf = block ? jbd_edit(block) : NULL;
    if (!buf) return -1;
    record(buf, EXT4_BLOCK, name, number, dir);
    parent->i_size += EXT4_BLOCK;
    return ext4_save_map(parent);
}

static int create(const char* path, int dir) {
    inode_t parent, child = {0};
    const char* name;
    int p = resolve(path, &parent, &name);
    if (p < 0 || !allowed(&parent, MODIFY) || !strcmp(name, ".") || !strcmp(name, "..") ||
        strlen(name) > 255 ||
        find(&parent, name, NULL) != 0 || (dir && parent.i_links_count >= 65000) ||
        current_task->euid > 65535 || current_task->egid > 65535) return -1;
    unsigned number = allocate(1, dir);
    if (!number) return -1;
    child.i_mode = (dir ? EXT2_S_IFDIR : EXT2_S_IFREG) |
                   ((dir ? 0777 : 0666) & ~current_task->umask);
    child.i_uid = current_task->euid;
    child.i_gid = current_task->egid;
    if (parent.i_mode & EXT2_S_ISGID) {
        child.i_gid = parent.i_gid;
        if (dir) child.i_mode |= EXT2_S_ISGID;
    }
    child.i_links_count = dir ? 2 : 1;
    child.i_flags = EXTENTS;
    struct extent_header root = {EXTENT_MAGIC, 0, 4, 0, 0};
    memcpy(child.i_block, &root, sizeof(root));
    if (dir) {
        if (ext4_load_map(&child) < 0) return -1;
        uint32_t block = ext4_insert_block(0);
        uint8_t* buf = block ? jbd_edit(block) : NULL;
        if (!buf || ext4_save_map(&child) < 0) return -1;
        record(buf, 12, ".", number, 1);
        record(buf + 12, EXT4_BLOCK - 12, "..", p, 1);
        child.i_size = EXT4_BLOCK;
        parent.i_links_count++;
    }
    if (store_inode(number, &child, 1) < 0 || link_child(&parent, name, number, dir) < 0)
        return -1;
    return store_inode(p, &parent, 0);
}

static int ext4_create(const char* path) { return jbd_finish(create(path, 0)); }
static int create_dir(const char* path) { return jbd_finish(create(path, 1)); }

static int empty_dir(const inode_t* child, unsigned number, unsigned parent) {
    unsigned dots = 0;
    for (unsigned i = 0; i < child->i_size / EXT4_BLOCK; i++) {
        uint32_t block = ext4_lookup_block(i);
        if (!block || jbd_read(block, directory) < 0) return 0;
        for (unsigned off = 0; off < EXT4_BLOCK;) {
            dirent_t* e = entry_at(off);
            if (!e) return 0;
            if (e->inode) {
                if (e->inode == number && e->name_len == 1 && e->name[0] == '.') dots |= 1;
                else if (e->inode == parent && e->name_len == 2 && !memcmp(e->name, "..", 2)) dots |= 2;
                else return 0;
            }
            off += e->rec_len;
        }
    }
    return dots == 3;
}

static int unlink_child(const char* path) {
    inode_t parent, child;
    const char* name;
    int p = resolve(path, &parent, &name);
    if (p < 0 || !allowed(&parent, MODIFY) || !strcmp(name, ".") || !strcmp(name, "..")) return -1;
    struct slot slot;
    int number = find(&parent, name, &slot);
    if (number < FIRST_INODE || number == p || read_inode(number, &child) < 0 ||
        ext4_load_map(&child) < 0) return -1;
    if ((parent.i_mode & EXT2_S_ISVTX) && current_task->euid &&
        current_task->euid != parent.i_uid && current_task->euid != child.i_uid) return -1;
    int dir = is_dir(&child);
    if (child.i_links_count != (dir ? 2 : 1)) return -1;
    if (dir) {
        if (!empty_dir(&child, number, p) || parent.i_links_count <= 2) return -1;
        parent.i_links_count--;
        if (store_inode(p, &parent, 0) < 0) return -1;
    }
    uint8_t* buf = jbd_edit(slot.block);
    if (!buf) return -1;
    dirent_t* victim = (void*)(buf + slot.offset);
    uint16_t space = victim->rec_len;
    if (victim->inode != (uint32_t)number || space < 8 || space > EXT4_BLOCK - slot.offset)
        return -1;
    memset(victim, 0, space);
    victim->rec_len = space;
    if (ext4_release_map() < 0 || ext4_save_map(&child) < 0 || store_inode(number, NULL, 1) < 0) return -1;
    return release(number, 1, dir);
}

static int delete_file(const char* path) { return jbd_finish(unlink_child(path)); }

static int list_dir(const char* path, char* output, unsigned size, int detailed) {
    inode_t dir;
    if (!size || resolve(path, &dir, NULL) < 0 || !is_dir(&dir) ||
        !allowed(&dir, detailed ? VIEW | SEARCH : VIEW) || ext4_load_map(&dir) < 0) return -1;
    *output = 0;
    for (unsigned i = 0; i < dir.i_size / EXT4_BLOCK; i++) {
        uint32_t block = ext4_lookup_block(i);
        if (!block || jbd_read(block, directory) < 0) return -1;
        for (unsigned off = 0; off < EXT4_BLOCK;) {
            dirent_t* e = entry_at(off);
            if (!e) return -1;
            off += e->rec_len;
            if (!e->inode) continue;
            char name[256], line[320];
            memcpy(name, e->name, e->name_len);
            name[e->name_len] = 0;
            unsigned n;
            if (detailed) {
                inode_t child;
                if (read_inode(e->inode, &child) < 0) return -1;
                n = sprintf(line, "2026-01-01 00:00  %u  %s%s\n", child.i_size,
                            is_dir(&child) ? "/" : "", name);
            } else n = sprintf(line, "%s%s ", e->file_type == EXT2_FT_DIR ? "/" : "", name);
            if (n >= size) return 0;
            memcpy(output, line, n + 1);
            output += n;
            size -= n;
        }
    }
    return 0;
}

static int file_size(const char* path) {
    inode_t file;
    return resolve(path, &file, NULL) < 0 ? -1 : (int)file.i_size;
}

static int can_enter(const char* path) {
    inode_t file;
    if (resolve(path, &file, NULL) < 0) return -1;
    return is_dir(&file) && allowed(&file, SEARCH);
}

static int file_stat(const char* path, struct fs_stat* st) {
    inode_t file;
    if (resolve(path, &file, NULL) < 0) return -1;
    *st = (struct fs_stat){file.i_mode, file.i_uid, file.i_gid, file.i_size};
    return 0;
}

static int change_owner(const char* path, int uid, int gid) {
    inode_t file;
    int number = resolve(path, &file, NULL);
    if (number < 0 || current_task->euid || uid < -1 || uid > 65535 || gid < -1 || gid > 65535)
        return -1;
    if (uid >= 0) file.i_uid = uid;
    if (gid >= 0) file.i_gid = gid;
    file.i_mode &= ~(EXT2_S_ISUID | EXT2_S_ISGID);
    return jbd_finish(store_inode(number, &file, 0));
}

static int change_mode(const char* path, int mode) {
    inode_t file;
    int number = resolve(path, &file, NULL);
    if (number < 0 || (current_task->euid && current_task->euid != file.i_uid)) return -1;
    if (current_task->euid && current_task->egid != file.i_gid) mode &= ~EXT2_S_ISGID;
    file.i_mode = (file.i_mode & EXT2_S_IFMT) | (mode & 07777);
    return jbd_finish(store_inode(number, &file, 0));
}

struct fs_driver ext4_fs_driver = {
    .open = open_file, .read = read_file, .write = write_file, .replace_file = ext4_replace,
    .create_file = ext4_create, .create_dir = create_dir, .delete_file = delete_file,
    .list_dir = list_dir, .get_size = file_size, .is_dir = can_enter,
    .chown = change_owner, .chmod = change_mode, .stat = file_stat
};

// A single, classic 32-byte group descriptor table and a contiguous
// internal journal can be located without consulting uncommitted bitmaps.
struct journal_location {
    uint32_t first, length;
    uint8_t uuid[16];
};

static int power_of(unsigned number, unsigned base) {
    while (number > 1 && !(number % base)) number /= base;
    return number == 1;
}

static int geometry(struct journal_location* log) {
    if (block_read_sectors(2, (void*)scratch, 2) < 0) return -1;
    const super_t* sb = (void*)scratch;
    if (sb->s_magic != EXT2_MAGIC || sb->s_state != 1 || sb->s_rev_level != 1 ||
        sb->s_log_block_size != 2 || sb->s_log_frag_size != 2 || sb->s_first_data_block ||
        sb->s_feature_compat != HAS_JOURNAL || sb->s_first_ino != FIRST_INODE ||
        (sb->s_feature_incompat & ~EXT4_RECOVER) != (FILETYPE | EXTENT_FEATURE) ||
        (sb->s_feature_ro_compat & ~3u) ||
        scratch[224 / 4] != 8 || scratch[228 / 4] || scratch[232 / 4]) return -1;
    int dirty = !!(sb->s_feature_incompat & EXT4_RECOVER);
    memcpy(log->uuid, sb->s_uuid, 16);
    blocks = sb->s_blocks_count;
    inodes = sb->s_inodes_count;
    bpg = sb->s_blocks_per_group;
    ipg = sb->s_inodes_per_group;
    inode_size = sb->s_inode_size;
    if (!blocks || !block_range_valid(0, (uint64_t)blocks * 8) ||
        !bpg || bpg > 32768 || bpg != sb->s_frags_per_group || ipg < FIRST_INODE ||
        ipg > 32768 || (inode_size != 128 && inode_size != 256)) return -1;
    groups = (blocks - 1) / bpg + 1;
    if (groups > sizeof(layout) / sizeof(*layout) || inodes != groups * ipg ||
        block_read_sectors(8, (void*)layout, 8) < 0) return -1;
    table_blocks = (ipg * inode_size + EXT4_BLOCK - 1) / EXT4_BLOCK;
    for (unsigned i = 0; i < groups; i++) {
        const group_t* g = &layout[i];
        unsigned end = i + 1 == groups ? blocks : (i + 1) * bpg;
        int backup = !(sb->s_feature_ro_compat & 1) || i < 2 ||
                     power_of(i, 3) || power_of(i, 5) || power_of(i, 7);
        if (g->bg_block_bitmap < i * bpg + (backup ? 2 : 0) ||
            g->bg_inode_bitmap <= g->bg_block_bitmap || g->bg_inode_table <= g->bg_inode_bitmap ||
            g->bg_inode_table >= end || table_blocks > end - g->bg_inode_table) return -1;
    }
    uint32_t block, offset;
    if (inode_location(8, &block, &offset) < 0 ||
        block_read_sectors((uint64_t)block * 8, (void*)inode_buffer, 8) < 0) return -1;
    const inode_t* journal = (const void*)((uint8_t*)inode_buffer + offset);
    const struct extent_header* h = (const void*)journal->i_block;
    const struct extent* e = (const void*)(h + 1);
    if (journal->i_flags != EXTENTS || (journal->i_mode & EXT2_S_IFMT) != EXT2_S_IFREG ||
        journal->i_dir_acl || h->magic != EXTENT_MAGIC || h->count != 1 || h->depth ||
        h->capacity != 4 || e->logical || e->high || !e->length || e->length > 32768 ||
        e->length * EXT4_BLOCK != journal->i_size || e->physical >= blocks ||
        e->length > blocks - e->physical ||
        e->physical / bpg != (e->physical + e->length - 1) / bpg ||
        e->physical < layout[e->physical / bpg].bg_inode_table + table_blocks) return -1;
    log->first = e->physical;
    log->length = e->length;
    return dirty;
}

int ext4_init(void) {
    struct journal_location log, after;
    int dirty = geometry(&log);
    uint32_t total = blocks;
    if (dirty < 0 || jbd_mount(blocks, log.first, log.length, log.uuid, dirty) < 0) return -1;
    if (dirty && (geometry(&after) != 0 || blocks != total || memcmp(&log, &after, sizeof(log))))
        return -1;
    inode_t root;
    if (read_inode(2, &root) < 0 || !is_dir(&root) || ext4_load_map(&root) < 0) return -1;
    if (!ext4_lookup_block(0)) return -1;
    serial_write("entire: root=ext4 data=journal\n");
    return 0;
}
