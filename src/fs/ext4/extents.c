#include "internal.h"
#include "lib/lib.h"

_Static_assert(sizeof(struct extent_header) + 4 * sizeof(struct extent) == 60, "inode root");
_Static_assert(sizeof(struct index_entry) == sizeof(struct extent), "extent index");

static struct extent entries[4 * LEAF_ENTRIES];
static uint32_t leaves[4], leaf_buffer[EXT4_BLOCK / 4];
static unsigned used, leaf_count;
static int changed;

static int load_leaf(const struct extent_header* h, unsigned capacity) {
    if (h->magic != EXTENT_MAGIC || h->depth || h->capacity != capacity ||
        h->count > capacity || used + h->count > 4 * LEAF_ENTRIES) return -1;
    const struct extent* input = (const void*)(h + 1);
    for (unsigned i = 0; i < h->count; i++) {
        struct extent e = input[i];
        // Unwritten extents must never expose the previous owner's data.
        if (e.high || !e.length || e.length > 32768 || e.logical > 0xfffffu ||
            e.length > 0x100000u - e.logical || !ext4_data_range(e.physical, e.length) ||
            (used && entries[used-1].logical + entries[used-1].length > e.logical)) return -1;
        entries[used++] = e;
    }
    return 0;
}

static int load_tree(const inode_t* inode) {
    used = leaf_count = changed = 0;
    const struct extent_header* root = (const void*)inode->i_block;
    if (root->magic != EXTENT_MAGIC || root->capacity != 4 || root->count > 4) return -1;
    if (!root->depth) return load_leaf(root, 4);
    if (root->depth != 1 || !root->count) return -1;
    const struct index_entry* index = (const void*)(root + 1);
    for (unsigned i = 0; i < root->count; i++) {
        unsigned before = used;
        if (index[i].high || !ext4_data_range(index[i].leaf, 1) ||
            jbd_read(index[i].leaf, leaf_buffer) < 0 ||
            load_leaf((void*)leaf_buffer, LEAF_ENTRIES) < 0 ||
            before == used || entries[before].logical != index[i].logical) return -1;
        leaves[leaf_count++] = index[i].leaf;
    }
    return 0;
}

int ext4_load_map(const inode_t* inode) {
    if (load_tree(inode) < 0) return -1;
    unsigned allocated = leaf_count;
    unsigned pages = (inode->i_size + EXT4_BLOCK - 1) / EXT4_BLOCK;
    for (unsigned i = 0; i < used; i++) {
        const struct extent* e = &entries[i];
        if (e->logical + e->length > pages) return -1;
        for (unsigned j = 0; j < leaf_count; j++)
            if (leaves[j] >= e->physical && leaves[j] < e->physical + e->length) return -1;
        allocated += e->length;
    }
    return inode->i_blocks == allocated * (EXT4_BLOCK / 512) ? 0 : -1;
}

// First extent whose logical end is strictly beyond the requested page.
static unsigned position(uint32_t logical) {
    unsigned lo = 0, hi = used;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (entries[mid].logical + entries[mid].length <= logical) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

uint32_t ext4_lookup_block(uint32_t logical) {
    unsigned i = position(logical);
    if (i == used || entries[i].logical > logical) return 0;
    return entries[i].physical + logical - entries[i].logical;
}

uint32_t ext4_insert_block(uint32_t logical) {
    unsigned i = position(logical);
    if (i < used && entries[i].logical <= logical) return 0;
    uint32_t block = ext4_allocate();
    if (!block) return 0;
    changed = 1;
    if (i && entries[i-1].length < 32768 &&
        entries[i-1].logical + entries[i-1].length == logical &&
        entries[i-1].physical + entries[i-1].length == block) {
        entries[i-1].length++;
    } else {
        if (used == 4 * LEAF_ENTRIES) return 0;
        memmove(entries + i + 1, entries + i, (used - i) * sizeof(*entries));
        entries[i] = (struct extent){logical, 1, 0, block};
        used++;
    }
    return block;
}

int ext4_save_map(inode_t* inode) {
    if (!changed) return 0;
    unsigned required = used <= 4 ? 0 : (used + LEAF_ENTRIES - 1) / LEAF_ENTRIES;
    while (leaf_count > required)
        if (ext4_free(leaves[--leaf_count]) < 0) return -1;
    memset(inode->i_block, 0, sizeof(inode->i_block));
    struct extent_header* root = (void*)inode->i_block;
    *root = (struct extent_header){EXTENT_MAGIC, required ? required : used, 4, !!required, 0};
    struct index_entry* index = (void*)(root + 1);
    if (!required) memcpy(index, entries, used * sizeof(*entries));
    for (unsigned i = 0; i < required; i++) {
        if (i >= leaf_count) {
            leaves[i] = ext4_allocate();
            if (!leaves[i]) return -1;
            leaf_count++;
        }
        unsigned start = i * LEAF_ENTRIES;
        unsigned n = used - start;
        if (n > LEAF_ENTRIES) n = LEAF_ENTRIES;
        struct extent_header* h = jbd_edit(leaves[i]);
        if (!h) return -1;
        memset(h, 0, EXT4_BLOCK);
        *h = (struct extent_header){EXTENT_MAGIC, n, LEAF_ENTRIES, 0, 0};
        memcpy(h + 1, entries + start, n * sizeof(*entries));
        index[i] = (struct index_entry){entries[start].logical, leaves[i], 0, 0};
    }
    unsigned blocks = required;
    for (unsigned i = 0; i < used; i++) blocks += entries[i].length;
    inode->i_blocks = blocks * (EXT4_BLOCK / 512);
    return 0;
}

int ext4_release_map(void) {
    for (unsigned i = 0; i < used; i++)
        for (unsigned j = 0; j < entries[i].length; j++)
            if (ext4_free(entries[i].physical + j) < 0) return -1;
    used = 0;
    changed = 1;
    return 0;
}
