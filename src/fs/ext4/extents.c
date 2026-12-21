#include "internal.h"
#include "lib/lib.h"

// Only the inode root and one path must fit in memory. Depth four covers
// even a maximally fragmented Entire file on 1 KiB blocks. All mutations
// go through the active journal transaction, including index splits.
enum { MAX_DEPTH = 4 };
union item {
    uint32_t logical;
    struct extent extent;
    struct index_entry index;
};
struct node {
    struct extent_header h;
    union item items[(EXT4_MAX_BLOCK - 12) / 12];
    uint8_t padding[EXT4_MAX_BLOCK % 12];
};
_Static_assert(sizeof(struct extent_header) + 4 * sizeof(union item) == 60, "inode root");
_Static_assert(offsetof(struct node, items) == 12, "extent header");

static struct node root, path[MAX_DEPTH];
static union item overflow[(EXT4_MAX_BLOCK - 12) / 12 + 1];
static unsigned allocated, pages;

static int valid(const struct node* node, unsigned depth, unsigned first, unsigned end) {
    const struct extent_header* h = &node->h;
    if (depth > MAX_DEPTH || h->magic != EXTENT_MAGIC || h->depth != depth ||
        h->capacity != (node == &root ? 4 : LEAF_ENTRIES) || h->count > h->capacity ||
        (!h->count && (depth || node != &root)) ||
        (node != &root && node->items[0].logical != first)) return 0;
    for (unsigned i = 0; i < h->count; i++) {
        const union item* entry = &node->items[i];
        if (entry->logical < first || entry->logical >= end) return 0;
        if (depth) {
            if (entry->index.high || !ext4_data_range(entry->index.leaf, 1)) return 0;
            first = entry->logical + 1;
        } else {
            const struct extent* e = &entry->extent;
            // Do not expose unwritten extents or blocks past EOF.
            if (e->high || !e->length || e->length > 32768 || e->length > end - e->logical ||
                !ext4_data_range(e->physical, e->length)) return 0;
            first = e->logical + e->length;
        }
    }
    return 1;
}

int ext4_load_map(const inode_t* inode) {
    memcpy(&root, inode->i_block, sizeof(inode->i_block));
    pages = (inode->i_size + EXT4_BLOCK - 1) / EXT4_BLOCK;
    allocated = inode->i_blocks / (EXT4_BLOCK / 512);
    if (inode->i_blocks % (EXT4_BLOCK / 512) || !valid(&root, root.h.depth, 0, pages)) return -1;
    if (!root.h.depth) {
        unsigned n = 0;
        for (unsigned i = 0; i < root.h.count; i++) n += root.items[i].extent.length;
        if (allocated != n) return -1;
    }
    return 0;
}

// Return the first record starting strictly after the requested page.
static unsigned upper_bound(const struct node* node, unsigned logical) {
    unsigned lo = 0, hi = node->h.count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (node->items[mid].logical <= logical) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static unsigned child_end(const struct node* parent, unsigned i, unsigned end) {
    return i + 1 == parent->h.count ? end : parent->items[i + 1].logical;
}

static int read_child(const struct node* node, unsigned i, unsigned end, struct node* child) {
    struct index_entry idx = node->items[i].index;
    return jbd_read(idx.leaf, child) == 0 &&
           valid(child, node->h.depth - 1, idx.logical, end);
}

uint32_t ext4_lookup_block(uint32_t logical) {
    if (logical >= pages) return 0;
    const struct node* node = &root;
    unsigned end = pages;
    for (;;) {
        unsigned i = upper_bound(node, logical);
        if (!i) return 0;
        i--;
        if (!node->h.depth) {
            const struct extent* e = &node->items[i].extent;
            unsigned delta = logical - e->logical;
            return delta < e->length ? e->physical + delta : 0;
        }
        end = child_end(node, i, end);
        struct node* child = &path[node->h.depth - 1];
        // An I/O error cannot be interpreted as a hole by a caller.
        if (!read_child(node, i, end, child)) return __UINT32_MAX__;
        node = child;
    }
}

static struct node* new_node(unsigned depth, unsigned n, const union item* items,
                             union item* idx) {
    unsigned block = ext4_allocate();
    struct node* node = block ? jbd_overwrite(block) : NULL;
    if (!node) return NULL;
    allocated++;
    memset(node, 0, EXT4_BLOCK);
    node->h = (struct extent_header){EXTENT_MAGIC, n, LEAF_ENTRIES, depth, 0};
    memcpy(node->items, items, n * sizeof(*items));
    idx->index = (struct index_entry){items[0].logical, block, 0, 0};
    return node;
}

// A positive result propagates one new sibling into the parent. The root
// stays in the inode and grows by moving all five records into a new block.
static int add_record(struct node* node, unsigned at, union item entry, union item* sibling) {
    unsigned n = node->h.count;
    if (n < node->h.capacity) {
        memmove(node->items + at + 1, node->items + at, (n - at) * sizeof(entry));
        node->items[at] = entry;
        node->h.count++;
        return 0;
    }
    memcpy(overflow, node->items, at * sizeof(entry));
    overflow[at] = entry;
    memcpy(overflow + at + 1, node->items + at, (n - at) * sizeof(entry));
    if (node == &root) {
        if (node->h.depth == MAX_DEPTH ||
            !new_node(node->h.depth, n + 1, overflow, &node->items[0])) return -1;
        memset(node->items + 1, 0, 3 * sizeof(entry));
        node->h.depth++;
        node->h.count = 1;
        return 0;
    }
    unsigned left = (n + 1) / 2;
    if (!new_node(node->h.depth, n + 1 - left, overflow + left, sibling)) return -1;
    memcpy(node->items, overflow, left * sizeof(entry));
    memset(node->items + left, 0, (n - left) * sizeof(entry));
    node->h.count = left;
    return 1;
}

uint32_t ext4_insert_block(uint32_t logical) {
    struct node* ancestors[MAX_DEPTH];
    unsigned slots[MAX_DEPTH], levels = 0, end = pages;
    struct node* node = &root;
    while (node->h.depth) {
        unsigned i = upper_bound(node, logical);
        if (i) i--;
        end = child_end(node, i, end);
        struct index_entry idx = node->items[i].index;
        struct node* child = jbd_edit(idx.leaf);
        if (!child || !valid(child, node->h.depth - 1, idx.logical, end)) return 0;
        ancestors[levels] = node;
        slots[levels++] = i;
        node = child;
    }
    unsigned at = upper_bound(node, logical);
    struct extent* prev = at ? &node->items[at - 1].extent : NULL;
    if (prev && prev->logical + prev->length > logical) return 0;
    uint32_t block = ext4_allocate();
    if (!block) return 0;
    allocated++;
    if (logical >= pages) pages = logical + 1;
    union item sibling = {0};
    int split = 0;
    if (prev && prev->length < 32768 && prev->logical + prev->length == logical &&
        prev->physical + prev->length == block) {
        prev->length++;
    } else {
        union item entry = {.extent = {logical, 1, 0, block}};
        split = add_record(node, at, entry, &sibling);
    }
    while (levels && split >= 0) {
        struct node* parent = ancestors[--levels];
        unsigned i = slots[levels];
        parent->items[i].logical = node->items[0].logical;
        if (split) split = add_record(parent, i + 1, sibling, &sibling);
        node = parent;
    }
    return split == 0 ? block : 0;
}

int ext4_save_map(inode_t* inode) {
    memcpy(inode->i_block, &root, sizeof(inode->i_block));
    inode->i_blocks = allocated * (EXT4_BLOCK / 512);
    return 0;
}

// Postorder traversal bounds memory independently of file fragmentation.
// A duplicate block, bad subtree or accounting mismatch aborts the staged
// bitmap edits. We never need to dirty old tree blocks to remove a file.
static int release_tree(const struct node* node, unsigned end) {
    for (unsigned i = 0; i < node->h.count; i++) {
        if (node->h.depth) {
            struct node* child = &path[node->h.depth - 1];
            unsigned stop = child_end(node, i, end);
            if (!read_child(node, i, stop, child) || release_tree(child, stop) < 0 ||
                !allocated || ext4_free(node->items[i].index.leaf) < 0) return -1;
            allocated--;
        } else {
            const struct extent* e = &node->items[i].extent;
            if (e->length > allocated) return -1;
            for (unsigned j = 0; j < e->length; j++)
                if (ext4_free(e->physical + j) < 0) return -1;
            allocated -= e->length;
        }
    }
    return 0;
}

int ext4_release_map(void) {
    if (release_tree(&root, pages) < 0 || allocated) return -1;
    pages = 0;
    memset(&root, 0, sizeof(root));
    root.h = (struct extent_header){EXTENT_MAGIC, 0, 4, 0, 0};
    return 0;
}
