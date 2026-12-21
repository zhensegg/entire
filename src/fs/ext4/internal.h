#ifndef ENTIRE_EXT4_INTERNAL_H
#define ENTIRE_EXT4_INTERNAL_H

#include "ext4.h"
#include "../ext2/ext2.h"
#include "jbd2.h"

typedef ext2_inode_t inode_t;
typedef ext2_bg_descriptor_t group_t;
typedef ext2_superblock_t super_t;
typedef ext2_dir_entry_t dirent_t;

#define EXTENTS 0x80000u
#define EXTENT_MAGIC 0xf30a
#define LEAF_ENTRIES ((EXT4_BLOCK - 12) / 12)

struct extent_header {
    uint16_t magic, count, capacity, depth;
    uint32_t generation;
} __attribute__((packed));
struct extent {
    uint32_t logical;
    uint16_t length, high;
    uint32_t physical;
} __attribute__((packed));
struct index_entry {
    uint32_t logical, leaf;
    uint16_t high, unused;
} __attribute__((packed));

// The VFS disk lock also serializes the extent workspace. Load one map,
// edit it, then store it before resolving another inode.
int ext4_load_map(const inode_t* inode);
uint32_t ext4_lookup_block(uint32_t logical);
uint32_t ext4_insert_block(uint32_t logical);
int ext4_save_map(inode_t* inode);
int ext4_release_map(void);
int ext4_data_range(uint32_t block, unsigned length);
uint32_t ext4_allocate(void);
int ext4_free(uint32_t block);

#endif
