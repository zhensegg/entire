#include "internal.h"
#include "drivers/block/block.h"
#include "drivers/serial/serial.h"
#include "kernel/task.h"
#include "memory/memory.h"
#include "drivers/pit/pit.h"
#include "lib/lib.h"

enum { HAS_JOURNAL = 4, FILETYPE = 2, EXTENT_FEATURE = 64, FIRST_INODE = 11,
       SEARCH = 1, MODIFY = 2, VIEW = 4, REPLACE_LIMIT = 64 * 1024, ORPHAN_OFFSET = 232 };

// Only immutable geometry is cached. All mutable counts live in staged
// blocks, so discarding an operation also rolls back bitmap accounting.
unsigned ext4_block_size;
static uint32_t blocks, inodes, groups, bpg, ipg, inode_size, table_blocks;
static group_t layout[EXT4_MAX_BLOCK / sizeof(group_t)];
static uint32_t scratch[EXT4_MAX_BLOCK / 4], inode_buffer[EXT4_MAX_BLOCK / 4];
static uint8_t directory[EXT4_MAX_BLOCK];

static int inode_location(uint32_t number, uint32_t* block, unsigned* offset) {
    if (!number || number > inodes) return -1;
    unsigned byte = (number - 1) % ipg * inode_size;
    *block = layout[(number - 1) / ipg].bg_inode_table + byte / EXT4_BLOCK;
    *offset = byte % EXT4_BLOCK;
    return 0;
}

static int load_inode(uint32_t number, inode_t* inode, int orphan) {
    uint32_t block, offset;
    if ((number < FIRST_INODE && number != 2) ||
        inode_location(number, &block, &offset) < 0 || jbd_read(block, inode_buffer) < 0)
        return -1;
    memcpy(inode, (uint8_t*)inode_buffer + offset, sizeof(*inode));
    unsigned type = inode->i_mode & EXT2_S_IFMT;
    if ((type != EXT2_S_IFREG && type != EXT2_S_IFDIR) ||
        inode->i_flags != EXTENTS || inode->i_file_acl || inode->i_dir_acl ||
        inode->i_size > __INT_MAX__ ||
        (orphan ? type != EXT2_S_IFREG || inode->i_links_count :
                  !inode->i_links_count || inode->i_dtime) ||
        (type == EXT2_S_IFDIR && (!inode->i_size || inode->i_size % EXT4_BLOCK))) return -1;
    // The Entire ABI uses 16-bit ownership and low block numbers.
    for (unsigned i = 0; i < 8; i++) if (inode->i_osd2[i]) return -1;
    return 0;
}

static int read_inode(uint32_t number, inode_t* inode) {
    return load_inode(number, inode, 0);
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

static unsigned block_group(unsigned block) {
    return (block - EXT4_FIRST) / bpg;
}

int ext4_data_range(uint32_t block, unsigned length) {
    // Checking only the endpoints would allow an extent to span the
    // journal or the next group's bitmap and inode table.
    return !jbd_reserved(block, length) && block_group(block) == block_group(block + length - 1) &&
           block >= layout[block_group(block)].bg_inode_table + table_blocks;
}

static uint32_t allocate(int inode, int dir) {
    uint32_t stride = inode ? ipg : bpg;
    group_t* table = jbd_edit(EXT4_FIRST + 1);
    uint8_t* first = jbd_edit(EXT4_FIRST);
    if (!table || !first) return 0;
    super_t* sb = (void*)(first + EXT4_SB_OFFSET);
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
            uint32_t value = i * stride + bit + (inode ? 1 : EXT4_FIRST);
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
    uint32_t index = value - (inode ? 1 : EXT4_FIRST);
    uint32_t bit = index % stride;
    group_t* table = jbd_edit(EXT4_FIRST + 1);
    uint8_t* first = jbd_edit(EXT4_FIRST);
    if (!table || !first) return -1;
    super_t* sb = (void*)(first + EXT4_SB_OFFSET);
    group_t* g = &table[index / stride];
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

// One pin for each open description, plus a temporary mutation pin when
// unlink or rename may orphan an inode. Descriptor aliases keep the
// description alive in VFS. Close runs under the scheduler lock and never
// touches disk. An orphan is freed by the disk worker after the last pin.
struct open_inode {
    struct open_inode *next, **link, *reap_next;
    unsigned number, refs;
    int orphan;
};
#define OPEN_BUCKETS 64
static struct open_inode* open_inodes[OPEN_BUCKETS];
static struct open_inode *reap_head, *reap_tail;

static struct open_inode* pin_inode(unsigned number) {
    uintptr_t flags = irq_save();
    struct open_inode* entry = open_inodes[number % OPEN_BUCKETS];
    while (entry && entry->number != number) entry = entry->next;
    if (entry) entry->refs++;
    irq_restore(flags);
    return entry;
}

static int open_file(const char* path, void** state) {
    inode_t file;
    int number = resolve(path, &file, NULL);
    if (number < 0 || is_dir(&file)) return -1;
    if (!allowed(&file, VIEW)) return -2;
    struct open_inode* entry = pin_inode(number);
    if (!entry) {
        entry = kmalloc(sizeof(*entry));
        if (!entry) return -1;
        uintptr_t flags = irq_save();
        struct open_inode** head = &open_inodes[number % OPEN_BUCKETS];
        *entry = (struct open_inode){.number = number, .refs = 1, .next = *head, .link = head};
        if (*head) (*head)->link = &entry->next;
        *head = entry;
        irq_restore(flags);
    }
    *state = entry;
    return 0;
}

static void forget_inode(struct open_inode* entry) {
    *entry->link = entry->next;
    if (entry->next) entry->next->link = entry->link;
    kfree(entry);
}

static void queue_orphan(struct open_inode* entry) {
    entry->reap_next = NULL;
    if (reap_tail) reap_tail->reap_next = entry;
    else reap_head = entry;
    reap_tail = entry;
}

static void unpin_inode(struct open_inode* entry) {
    if (!--entry->refs) {
        if (entry->orphan) queue_orphan(entry);
        else forget_inode(entry);
    }
}

static int close_file(unsigned offset, void* state, int mode) {
    (void)offset;
    (void)mode;
    unpin_inode(state);
    return 0;
}

static int read_file(void* state, char* data, size_t size, unsigned offset) {
    const struct open_inode* entry = state;
    inode_t file;
    if (load_inode(entry->number, &file, entry->orphan) < 0 || !allowed(&file, VIEW) ||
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

static int write_batch(unsigned number, inode_t file, const char* data, unsigned size,
                       unsigned offset, const char* expected, unsigned old_size) {
    if (is_dir(&file) || !allowed(&file, MODIFY) || ext4_load_map(&file) < 0) return -1;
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
        uint8_t* buf = fresh || n == EXT4_BLOCK ? jbd_overwrite(block) : jbd_edit(block);
        if (!buf) return -1;
        if (fresh && n != EXT4_BLOCK) memset(buf, 0, EXT4_BLOCK);
        memcpy(buf + within, data + done, n);
        offset += n;
        done += n;
    }
    if (file.i_size < offset) file.i_size = offset;
    if (ext4_save_map(&file) < 0 || store_inode(number, &file, 0) < 0) return -1;
    return size;
}

static int write_file(void* state, const char* data, size_t size, unsigned offset) {
    if (offset > __INT_MAX__ || size > __INT_MAX__ - offset) return -1;
    unsigned done = 0;
    while (done < size) {
        unsigned n = size - done;
        if (n > jbd_write_limit()) n = jbd_write_limit();
        const struct open_inode* entry = state;
        inode_t file;
        if (load_inode(entry->number, &file, entry->orphan) < 0) return done ? (int)done : -1;
        int rc = jbd_finish(write_batch(entry->number, file, data + done, n, offset + done, NULL, 0));
        if (rc < 0) return done ? (int)done : -1;
        done += n;
    }
    return done;
}

static int ext4_replace(const char* path, const char* expected, unsigned old_size,
                        const char* data, unsigned size) {
    if (current_task->euid || size > REPLACE_LIMIT || old_size > REPLACE_LIMIT) return -1;
    inode_t file;
    int number = resolve(path, &file, NULL);
    if (number < 0) return -1;
    return jbd_finish(write_batch(number, file, data, size, 0, old_size ? expected : "", old_size)) < 0 ? -1 : 0;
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
    uint8_t* buf = block ? jbd_overwrite(block) : NULL;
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
                   ((dir ? 0777 : 0666) & ~current_task->files->umask);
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
        uint8_t* buf = block ? jbd_overwrite(block) : NULL;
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

static int sticky_ok(const inode_t* parent, const inode_t* child) {
    return !(parent->i_mode & EXT2_S_ISVTX) || !current_task->euid ||
           current_task->euid == parent->i_uid || current_task->euid == child->i_uid;
}

static int clear_entry(struct slot slot, unsigned number) {
    uint8_t* buf = jbd_edit(slot.block);
    if (!buf) return -1;
    dirent_t* victim = (void*)(buf + slot.offset);
    uint16_t space = victim->rec_len;
    if (victim->inode != number || space < 8 || space > EXT4_BLOCK - slot.offset)
        return -1;
    memset(victim, 0, space);
    victim->rec_len = space;
    return 0;
}

static int free_inode(unsigned number, const inode_t* child) {
    if (ext4_load_map(child) < 0 || ext4_release_map() < 0 ||
        store_inode(number, NULL, 1) < 0) return -1;
    return release(number, 1, is_dir(child));
}

static int drop_link(unsigned number, inode_t* child, struct open_inode** held) {
    if (is_dir(child)) return free_inode(number, child);
    if (--child->i_links_count) return store_inode(number, child, 0);
    *held = pin_inode(number);
    if (!*held) return free_inode(number, child);
    uint8_t* sb = jbd_edit(EXT4_FIRST);
    if (!sb) return -1;
    uint32_t* head = (void*)(sb + EXT4_SB_OFFSET + ORPHAN_OFFSET);
    child->i_dtime = *head;
    *head = number;
    return store_inode(number, child, 0);
}

static int finish_namespace(int result, struct open_inode* held) {
    result = jbd_finish(result);
    if (held) {
        uintptr_t flags = irq_save();
        if (!result) held->orphan = 1;
        unpin_inode(held);
        irq_restore(flags);
    }
    return result;
}

static int unlink_child(const char* path, struct open_inode** held) {
    inode_t parent, child;
    const char* name;
    int p = resolve(path, &parent, &name);
    if (p < 0 || !allowed(&parent, MODIFY) || !strcmp(name, ".") || !strcmp(name, "..")) return -1;
    struct slot slot;
    int number = find(&parent, name, &slot);
    if (number < FIRST_INODE || number == p || read_inode(number, &child) < 0 ||
        !sticky_ok(&parent, &child)) return -1;
    if (is_dir(&child)) {
        if (child.i_links_count != 2 || ext4_load_map(&child) < 0 ||
            !empty_dir(&child, number, p) || parent.i_links_count <= 2) return -1;
        parent.i_links_count--;
        if (store_inode(p, &parent, 0) < 0) return -1;
    }
    if (clear_entry(slot, number) < 0) return -1;
    return drop_link(number, &child, held);
}

static int delete_file(const char* path) {
    struct open_inode* held = NULL;
    int rc = unlink_child(path, &held);
    return finish_namespace(rc, held);
}

static int rename_child(const char* old_path, const char* new_path, struct open_inode** held) {
    inode_t old_parent, new_parent, source, target;
    const char *old_name, *new_name;
    int from = resolve(old_path, &old_parent, &old_name);
    int to = resolve(new_path, &new_parent, &new_name);
    if (from < 0 || to < 0 || !allowed(&old_parent, MODIFY) || !allowed(&new_parent, MODIFY))
        return -1;
    struct slot old_slot, new_slot;
    int number = find(&old_parent, old_name, &old_slot);
    if (number < FIRST_INODE || number == from || read_inode(number, &source) < 0 ||
        !sticky_ok(&old_parent, &source)) return -1;
    int victim = find(&new_parent, new_name, &new_slot);
    if (victim == number) return 0;
    if (victim < 0 || (victim && victim < FIRST_INODE) || victim == to) return -1;
    int dir = is_dir(&source);
    if (dir) {
        unsigned length = strlen(old_path);
        if (number == to || (!strncmp(old_path, new_path, length) && new_path[length] == '/'))
            return -1;
        if (from != to && (!allowed(&source, MODIFY) || old_parent.i_links_count <= 2 ||
                           new_parent.i_links_count >= 65000)) return -1;
    }
    if (victim) {
        if (read_inode(victim, &target) < 0 || is_dir(&target) != dir ||
            !sticky_ok(&new_parent, &target)) return -1;
        if (dir) {
            if (target.i_links_count != 2 || new_parent.i_links_count <= 2 ||
                ext4_load_map(&target) < 0 || !empty_dir(&target, victim, to)) return -1;
            new_parent.i_links_count--;
        }
        // Reuse the destination record without changing its name or size.
        uint8_t* block = jbd_edit(new_slot.block);
        if (!block) return -1;
        ((dirent_t*)(block + new_slot.offset))->inode = number;
        if (drop_link(victim, &target, held) < 0 || clear_entry(old_slot, number) < 0) return -1;
    } else {
        // Reuse the source slot when the new name fits, including on a full disk.
        if (clear_entry(old_slot, number) < 0 || link_child(&new_parent, new_name, number, dir) < 0)
            return -1;
    }
    if (dir && from != to) {
        struct slot parent_slot;
        // The source directory need not grant search permission to its
        // mover. Access only its mandatory first-block dot entries.
        if (ext4_load_map(&source) < 0) return -1;
        parent_slot = (struct slot){ext4_lookup_block(0), 12};
        if (!parent_slot.block || jbd_read(parent_slot.block, directory) < 0) return -1;
        dirent_t* dot = entry_at(0);
        dirent_t* parent = entry_at(parent_slot.offset);
        if (!dot || dot->rec_len != 12 || dot->inode != (unsigned)number || dot->name_len != 1 ||
            dot->name[0] != '.' || !parent || parent->inode != (unsigned)from ||
            parent->name_len != 2 || memcmp(parent->name, "..", 2)) return -1;
        uint8_t* block = jbd_edit(parent_slot.block);
        if (!block) return -1;
        ((dirent_t*)(block + parent_slot.offset))->inode = to;
        old_parent.i_links_count--;
        new_parent.i_links_count++;
        if (store_inode(from, &old_parent, 0) < 0) return -1;
    }
    return store_inode(to, &new_parent, 0);
}

static int rename_file(const char* old_path, const char* new_path) {
    struct open_inode* held = NULL;
    int rc = rename_child(old_path, new_path, &held);
    return finish_namespace(rc, held);
}

static int orphan_head(unsigned* head) {
    if (jbd_read(EXT4_FIRST, scratch) < 0) return -1;
    *head = scratch[(EXT4_SB_OFFSET + ORPHAN_OFFSET) / 4];
    return 0;
}

static int read_orphan(unsigned number, inode_t* inode) {
    if (number < FIRST_INODE || number > inodes) return -1;
    unsigned index = number - 1, bit = index % ipg;
    if (jbd_read(layout[index / ipg].bg_inode_bitmap, scratch) < 0 ||
        !(((uint8_t*)scratch)[bit / 8] & (1u << (bit % 8)))) return -1;
    return load_inode(number, inode, 1);
}

static int reclaim_orphan(unsigned number) {
    unsigned next, previous = 0;
    if (orphan_head(&next) < 0) return -1;
    inode_t inode, before;
    for (unsigned i = 0; next && i < inodes; i++) {
        if (read_orphan(next, &inode) < 0) return -1;
        if (next == number) {
            if (previous) {
                before.i_dtime = inode.i_dtime;
                if (store_inode(previous, &before, 0) < 0) return -1;
            } else {
                uint8_t* sb = jbd_edit(EXT4_FIRST);
                if (!sb) return -1;
                *(uint32_t*)(sb + EXT4_SB_OFFSET + ORPHAN_OFFSET) = inode.i_dtime;
            }
            return free_inode(number, &inode);
        }
        previous = next;
        before = inode;
        next = inode.i_dtime;
    }
    return -1;
}

void ext4_reap_closed(void) {
    static uint64_t retry;
    uintptr_t flags = irq_save();
    struct open_inode* entry = reap_head;
    if (!entry || get_ticks64() < retry) { irq_restore(flags); return; }
    reap_head = entry->reap_next;
    if (!reap_head) reap_tail = NULL;
    irq_restore(flags);
    fs_lock_disk();
    int rc = jbd_finish(reclaim_orphan(entry->number));
    flags = irq_save();
    if (rc < 0) {
        queue_orphan(entry);
        retry = get_ticks64() + PIT_TICKS_PER_SECOND;
    } else forget_inode(entry);
    irq_restore(flags);
    fs_unlock_disk();
}

static int valid_orphans(void) {
    unsigned slow, fast;
    if (orphan_head(&slow) < 0) return 0;
    fast = slow;
    inode_t inode;
    while (fast) {
        if (read_orphan(fast, &inode) < 0) return 0;
        fast = inode.i_dtime;
        if (!fast) break;
        if (read_orphan(fast, &inode) < 0) return 0;
        fast = inode.i_dtime;
        if (read_orphan(slow, &inode) < 0) return 0;
        slow = inode.i_dtime;
        if (slow == fast) return 0;
    }
    return 1;
}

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
    .open_inode = open_file, .read_at = read_file, .write_at = write_file, .close = close_file,
    .sync = jbd_sync, .rename = rename_file, .replace_file = ext4_replace,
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
        sb->s_log_block_size > 2 || sb->s_log_frag_size != sb->s_log_block_size ||
        sb->s_feature_compat != HAS_JOURNAL || sb->s_first_ino != FIRST_INODE ||
        (sb->s_feature_incompat & ~EXT4_RECOVER) != (FILETYPE | EXTENT_FEATURE) ||
        (sb->s_feature_ro_compat & ~3u) ||
        scratch[224 / 4] != 8 || scratch[228 / 4]) return -1;
    int dirty = !!(sb->s_feature_incompat & EXT4_RECOVER);
    memcpy(log->uuid, sb->s_uuid, 16);
    ext4_block_size = 1024u << sb->s_log_block_size;
    blocks = sb->s_blocks_count;
    inodes = sb->s_inodes_count;
    bpg = sb->s_blocks_per_group;
    ipg = sb->s_inodes_per_group;
    inode_size = sb->s_inode_size;
    unsigned sectors = EXT4_BLOCK / 512;
    if (sb->s_first_data_block != EXT4_FIRST || blocks <= EXT4_FIRST ||
        !block_range_valid(0, (uint64_t)blocks * sectors) ||
        !bpg || bpg > EXT4_BLOCK * 8 || bpg != sb->s_frags_per_group || ipg < FIRST_INODE ||
        ipg > EXT4_BLOCK * 8 || (inode_size != 128 && inode_size != 256)) return -1;
    groups = (blocks - EXT4_FIRST - 1) / bpg + 1;
    if (groups > EXT4_BLOCK / sizeof(*layout) || inodes != groups * ipg ||
        block_read_sectors((EXT4_FIRST + 1) * sectors, (void*)layout, sectors) < 0) return -1;
    table_blocks = (ipg * inode_size + EXT4_BLOCK - 1) / EXT4_BLOCK;
    for (unsigned i = 0; i < groups; i++) {
        const group_t* g = &layout[i];
        unsigned end = i + 1 == groups ? blocks : EXT4_FIRST + (i + 1) * bpg;
        int backup = !(sb->s_feature_ro_compat & 1) || i < 2 ||
                     power_of(i, 3) || power_of(i, 5) || power_of(i, 7);
        if (g->bg_block_bitmap < EXT4_FIRST + i * bpg + (backup ? 2 : 0) ||
            g->bg_inode_bitmap <= g->bg_block_bitmap || g->bg_inode_table <= g->bg_inode_bitmap ||
            g->bg_inode_table >= end || table_blocks > end - g->bg_inode_table) return -1;
    }
    uint32_t block, offset;
    if (inode_location(8, &block, &offset) < 0 ||
        block_read_sectors((uint64_t)block * sectors, (void*)inode_buffer, sectors) < 0) return -1;
    const inode_t* journal = (const void*)((uint8_t*)inode_buffer + offset);
    const struct extent_header* h = (const void*)journal->i_block;
    const struct extent* e = (const void*)(h + 1);
    if (journal->i_flags != EXTENTS || (journal->i_mode & EXT2_S_IFMT) != EXT2_S_IFREG ||
        journal->i_dir_acl || h->magic != EXTENT_MAGIC || h->count != 1 || h->depth ||
        h->capacity != 4 || e->logical || e->high || !e->length || e->length > 32768 ||
        e->length * EXT4_BLOCK != journal->i_size || e->physical < EXT4_FIRST || e->physical >= blocks ||
        e->length > blocks - e->physical ||
        block_group(e->physical) != block_group(e->physical + e->length - 1) ||
        e->physical < layout[block_group(e->physical)].bg_inode_table + table_blocks) return -1;
    log->first = e->physical;
    log->length = e->length;
    return dirty;
}

static int marked(const uint8_t* bitmap, unsigned bit) {
    return !!(bitmap[bit / 8] & (1u << (bit % 8)));
}

// Geometry left the raw superblock and journal inode table in scratch
// and inode_buffer. The staged view may change counters, never their
// immutable geometry or the location of the journal itself.
static int consistent_volume(const struct journal_location* log) {
    uint32_t block, offset;
    if (inode_location(8, &block, &offset) < 0 || jbd_read(block, directory) < 0 ||
        memcmp(directory + offset, (uint8_t*)inode_buffer + offset, inode_size) ||
        jbd_read(EXT4_FIRST, directory) < 0) return 0;
    const super_t* sb = (const void*)(directory + EXT4_SB_OFFSET);
    // The free counters and the legacy orphan-list head are mutable.
    const uint8_t* raw = (const void*)scratch;
    const uint8_t* staged = (const void*)sb;
    if (memcmp(staged, raw, 12) || memcmp(staged+20, raw+20, ORPHAN_OFFSET-20) ||
        memcmp(staged+ORPHAN_OFFSET+4, raw+ORPHAN_OFFSET+4, 1024-ORPHAN_OFFSET-4)) return 0;
    unsigned free_blocks = sb->s_free_blocks_count, free_inodes = sb->s_free_inodes_count;
    if (jbd_read(EXT4_FIRST + 1, directory) < 0) return 0;
    const group_t* table = (const void*)directory;
    uint8_t* bitmap = (void*)scratch;
    for (unsigned i = 0; i < groups; i++) {
        const group_t* g = &table[i];
        if (memcmp(g, &layout[i], offsetof(group_t, bg_free_blocks_count)) ||
            g->bg_free_blocks_count > free_blocks || g->bg_free_inodes_count > free_inodes ||
            jbd_read(g->bg_block_bitmap, bitmap) < 0) return 0;
        unsigned start = EXT4_FIRST + i * bpg;
        unsigned n = blocks - start < bpg ? blocks - start : bpg;
        unsigned unused = 0;
        for (unsigned j = 0; j < n; j++) {
            if (marked(bitmap, j)) continue;
            unsigned address = start + j;
            if (address < g->bg_inode_table + table_blocks ||
                (address >= log->first && address < log->first + log->length)) return 0;
            unused++;
        }
        if (unused != g->bg_free_blocks_count || jbd_read(g->bg_inode_bitmap, bitmap) < 0)
            return 0;
        unused = 0;
        for (unsigned j = 0; j < ipg; j++) {
            if (marked(bitmap, j)) continue;
            if (!i && j + 1 < FIRST_INODE) return 0;
            unused++;
        }
        if (unused != g->bg_free_inodes_count || g->bg_used_dirs_count > ipg - unused)
            return 0;
        free_blocks -= g->bg_free_blocks_count;
        free_inodes -= g->bg_free_inodes_count;
    }
    inode_t root;
    return !free_blocks && !free_inodes && read_inode(2, &root) == 0 && is_dir(&root) &&
           ext4_load_map(&root) == 0 && ext4_data_range(ext4_lookup_block(0), 1);
}

int ext4_init(void) {
    struct journal_location log;
    int dirty = geometry(&log);
    if (dirty < 0 || jbd_mount(blocks, log.first, log.length, log.uuid, dirty) < 0) return -1;
    if (jbd_complete_mount(dirty, consistent_volume(&log) && valid_orphans()) < 0) return -1;
    unsigned head;
    if (orphan_head(&head) < 0) return -1;
    while (head) {
        if (jbd_finish(reclaim_orphan(head)) < 0 || orphan_head(&head) < 0) return -1;
    }
    serial_write("entire: root=ext4 data=journal\n");
    return 0;
}
