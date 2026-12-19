#include "ext2.h"
#include "../../lib/lib.h"
#include "../../drivers/ata/ata.h"
#include "../../memory/memory.h"
#include "../../drivers/vga/vga.h"
#include "../../kernel/task.h"

extern struct task* current_task;

static ext2_superblock_t sb;
static ext2_bg_descriptor_t* bgd_table = NULL;
static uint32_t block_size;
static uint32_t inodes_per_group;
static uint32_t blocks_per_group;
static uint32_t num_groups;

static int ext2_read_block(uint32_t block, uint8_t* buffer) {
    if (block >= sb.s_blocks_count) return -1;
    uint32_t sectors_per_block = block_size / 512;
    uint32_t lba = block * sectors_per_block;
    return ata_read_sectors(lba, buffer, sectors_per_block);
}

static int ext2_write_block(uint32_t block, const uint8_t* buffer) {
    if (block >= sb.s_blocks_count) return -1;
    uint32_t sectors_per_block = block_size / 512;
    uint32_t lba = block * sectors_per_block;
    return ata_write_sectors(lba, buffer, sectors_per_block);
}

static int ext2_read_inode(uint32_t inode_num, ext2_inode_t* inode) {
    if (inode_num == 0 || inode_num > sb.s_inodes_count) return -1;
    
    uint32_t bg_index = (inode_num - 1) / inodes_per_group;
    uint32_t index_in_bg = (inode_num - 1) % inodes_per_group;
    
    uint32_t inode_table_block = bgd_table[bg_index].bg_inode_table;
    uint32_t inode_size = (sb.s_rev_level >= 1) ? sb.s_inode_size : 128;
    
    uint32_t block_index = (index_in_bg * inode_size) / block_size;
    uint32_t offset_in_block = (index_in_bg * inode_size) % block_size;
    
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) return -1;
    if (ext2_read_block(inode_table_block + block_index, block_buf) < 0) {
        kfree(block_buf);
        return -1;
    }
    memcpy(inode, block_buf + offset_in_block, sizeof(ext2_inode_t));
    kfree(block_buf);
    return 0;
}

static int ext2_write_superblock(void) {
    unsigned char sectors[1024];
    if (ata_read_sectors(2, sectors, 2) < 0) return -1;
    memcpy(sectors, &sb, sizeof(sb));
    return ata_write_sectors(2, sectors, 2);
}

static int ext2_write_bgd(void) {
    uint32_t bgdt_block = sb.s_first_data_block + 1;
    uint32_t bgdt_sectors = (num_groups * sizeof(ext2_bg_descriptor_t) + 511) / 512;
    return ata_write_sectors(bgdt_block * (block_size / 512),
                             (const unsigned char*)bgd_table, bgdt_sectors);
}

static int ext2_write_inode_sync(uint32_t inode_num, ext2_inode_t* inode) {
    if (inode_num == 0 || inode_num > sb.s_inodes_count) return -1;
    
    uint32_t bg_index = (inode_num - 1) / inodes_per_group;
    uint32_t index_in_bg = (inode_num - 1) % inodes_per_group;
    
    uint32_t inode_table_block = bgd_table[bg_index].bg_inode_table;
    uint32_t inode_size = (sb.s_rev_level >= 1) ? sb.s_inode_size : 128;
    
    uint32_t block_index = (index_in_bg * inode_size) / block_size;
    uint32_t offset_in_block = (index_in_bg * inode_size) % block_size;
    
    // Read-modify-write of a shared inode table block must be atomic,
    // otherwise concurrent writers to different inodes in the same block
    // overwrite each other's changes.
    unsigned int offset = offset_in_block % 512;
    if (offset + sizeof(*inode) > 512) return -1;
    unsigned int lba = (inode_table_block + block_index) * (block_size / 512) + offset_in_block / 512;
    unsigned char sector[512];
    unsigned int irq_flags = irq_save();
    int result = ata_read_sector(lba, sector);
    if (result == 0) {
        memcpy(sector + offset, inode, sizeof(*inode));
        result = ata_write_sector(lba, sector);
    }
    irq_restore(irq_flags);
    return result;
}

static uint32_t ext2_allocate_block(void) {
    if (sb.s_free_blocks_count == 0) return 0;
    // Bitmap read-modify-write is not atomic; without this critical section
    // two tasks can be preempted between read and write and allocate the
    // same block twice.
    unsigned int irq_flags = irq_save();
    uint32_t result = 0;
    for (uint32_t g = 0; g < num_groups; g++) {
        if (bgd_table[g].bg_free_blocks_count > 0) {
            uint8_t* bitmap = (uint8_t*)kmalloc(block_size);
            if (!bitmap) goto done;
            if (ext2_read_block(bgd_table[g].bg_block_bitmap, bitmap) < 0) {
                kfree(bitmap);
                goto done;
            }
            for (uint32_t byte = 0; byte < block_size; byte++) {
                if (bitmap[byte] != 0xFF) {
                    int found = 0;
                    for (int bit = 0; bit < 8; bit++) {
                        if (!(bitmap[byte] & (1 << bit))) {
                            bitmap[byte] |= (1 << bit);
                            if (ext2_write_block(bgd_table[g].bg_block_bitmap, bitmap) < 0) {
                                kfree(bitmap);
                                goto done;
                            }
                            bgd_table[g].bg_free_blocks_count--;
                            sb.s_free_blocks_count--;
                            if (ext2_write_bgd() < 0 || ext2_write_superblock() < 0) {
                                kfree(bitmap);
                                goto done;
                            }
                            result = g * blocks_per_group + (byte * 8 + bit) + sb.s_first_data_block;
                            found = 1;
                            break;
                        }
                    }
                    kfree(bitmap);
                    if (found) goto done;
                }
            }
            kfree(bitmap);
        }
    }
done:
    irq_restore(irq_flags);
    return result;
}

static void ext2_free_block(uint32_t block) {
    if (block < sb.s_first_data_block || block >= sb.s_blocks_count) return;
    uint32_t bg_index = (block - sb.s_first_data_block) / blocks_per_group;
    uint32_t bit_index = (block - sb.s_first_data_block) % blocks_per_group;
    unsigned int irq_flags = irq_save();
    uint8_t* bitmap = (uint8_t*)kmalloc(block_size);
    if (!bitmap || ext2_read_block(bgd_table[bg_index].bg_block_bitmap, bitmap) < 0 ||
        !(bitmap[bit_index / 8] & (1u << (bit_index % 8)))) {
        if (bitmap) kfree(bitmap);
        irq_restore(irq_flags);
        return;
    }
    bitmap[bit_index / 8] &= ~(1 << (bit_index % 8));
    int result = ext2_write_block(bgd_table[bg_index].bg_block_bitmap, bitmap);
    if (result < 0) {
        kfree(bitmap);
        irq_restore(irq_flags);
        return;
    }
    kfree(bitmap);
    bgd_table[bg_index].bg_free_blocks_count++;
    sb.s_free_blocks_count++;
    ext2_write_bgd();
    ext2_write_superblock();
    irq_restore(irq_flags);
}

static uint32_t ext2_allocate_inode(void) {
    if (sb.s_free_inodes_count == 0) return 0;
    // Same critical section requirement as ext2_allocate_block.
    unsigned int irq_flags = irq_save();
    uint32_t result = 0;
    for (uint32_t g = 0; g < num_groups; g++) {
        if (bgd_table[g].bg_free_inodes_count > 0) {
            uint8_t* bitmap = (uint8_t*)kmalloc(block_size);
            ext2_read_block(bgd_table[g].bg_inode_bitmap, bitmap);
            for (uint32_t byte = 0; byte < block_size; byte++) {
                if (bitmap[byte] != 0xFF) {
                    int found = 0;
                    for (int bit = 0; bit < 8; bit++) {
                        if (!(bitmap[byte] & (1 << bit))) {
                            bitmap[byte] |= (1 << bit);
                            ext2_write_block(bgd_table[g].bg_inode_bitmap, bitmap);
                            bgd_table[g].bg_free_inodes_count--;
                            sb.s_free_inodes_count--;
                            ext2_write_bgd();
                            ext2_write_superblock();
                            result = g * inodes_per_group + (byte * 8 + bit) + 1;
                            found = 1;
                            break;
                        }
                    }
                    kfree(bitmap);
                    if (found) goto done;
                }
            }
            kfree(bitmap);
        }
    }
done:
    irq_restore(irq_flags);
    return result;
}

static void ext2_free_inode(uint32_t inode_num) {
    if (inode_num == 0 || inode_num > sb.s_inodes_count) return;
    uint32_t bg_index = (inode_num - 1) / inodes_per_group;
    uint32_t bit_index = (inode_num - 1) % inodes_per_group;
    unsigned int irq_flags = irq_save();
    uint8_t* bitmap = (uint8_t*)kmalloc(block_size);
    ext2_read_block(bgd_table[bg_index].bg_inode_bitmap, bitmap);
    bitmap[bit_index / 8] &= ~(1 << (bit_index % 8));
    ext2_write_block(bgd_table[bg_index].bg_inode_bitmap, bitmap);
    kfree(bitmap);
    bgd_table[bg_index].bg_free_inodes_count++;
    sb.s_free_inodes_count++;
    ext2_write_bgd();
    ext2_write_superblock();
    irq_restore(irq_flags);
}

// Translate a logical block into the inode slot and at most two table indices.
static int ext2_block_path(uint32_t index, uint32_t path[3]) {
    uint32_t entries = block_size / sizeof(uint32_t);
    if (index < 12) {
        path[0] = index;
        return 0;
    }
    index -= 12;
    if (index < entries) {
        path[0] = 12;
        path[1] = index;
        return 1;
    }
    index -= entries;
    if (index / entries >= entries) return -1;
    path[0] = 13;
    path[1] = index / entries;
    path[2] = index % entries;
    return 2;
}

static uint32_t ext2_lookup_file_block(ext2_inode_t* inode, uint32_t file_block) {
    uint32_t path[3];
    int depth = ext2_block_path(file_block, path);
    if (depth < 0) return 0;
    uint32_t block = inode->i_block[path[0]];
    if (!depth || !block) return block;

    uint32_t* entries = kmalloc(block_size);
    if (!entries) return 0xffffffffu;
    for (int level = 1; level <= depth && block; level++) {
        if (ext2_read_block(block, (uint8_t*)entries) < 0) {
            kfree(entries);
            return 0xffffffffu;
        }
        block = entries[path[level]];
    }
    kfree(entries);
    return block;
}

static uint32_t ext2_get_file_block(ext2_inode_t* inode, uint32_t file_block) {
    uint32_t block = ext2_lookup_file_block(inode, file_block);
    return block == 0xffffffffu ? 0 : block;
}

// Each new path changes at most one pointer in a pre-existing table.
// Remember that link so rollback can detach it before freeing new storage.
struct ext2_allocation {
    struct ext2_allocation* next;
    uint32_t blocks[3];
    unsigned int count;
    uint32_t table;
    uint32_t index;
    uint32_t previous;
};

static uint32_t ext2_record_block(struct ext2_allocation* change) {
    uint32_t block = ext2_allocate_block();
    if (block) change->blocks[change->count++] = block;
    return block;
}

static void ext2_discard_allocation(struct ext2_allocation* change) {
    if (change->table) {
        uint32_t* entries = kmalloc(block_size);
        if (!entries) return;
        int result = ext2_read_block(change->table, (uint8_t*)entries);
        if (result == 0 && entries[change->index] != change->previous) {
            entries[change->index] = change->previous;
            result = ext2_write_block(change->table, (uint8_t*)entries);
        }
        kfree(entries);
        // Keep the blocks allocated if their pointer might still be visible.
        if (result < 0) return;
    }
    while (change->count) ext2_free_block(change->blocks[--change->count]);
}

static uint32_t ext2_attach_block(uint32_t* slot, const uint32_t* path, int depth,
                                  uint32_t* scratch, struct ext2_allocation* change) {
    if (!depth) {
        *slot = ext2_record_block(change);
        return *slot;
    }

    uint32_t table = *slot;
    if (table) {
        if (ext2_read_block(table, (uint8_t*)scratch) < 0) return 0;
    } else {
        table = ext2_record_block(change);
        if (!table) return 0;
        memset(scratch, 0, block_size);
    }
    uint32_t previous = scratch[*path];
    uint32_t data = ext2_attach_block(&scratch[*path], path + 1, depth - 1,
                                     scratch + block_size / sizeof(*scratch), change);
    if (!data) return 0;
    if (!*slot || scratch[*path] != previous) {
        if (*slot) {
            change->table = table;
            change->index = *path;
            change->previous = previous;
        }
        if (ext2_write_block(table, (uint8_t*)scratch) < 0) return 0;
    }
    *slot = table;
    return data;
}

static uint32_t ext2_add_file_block(ext2_inode_t* inode, uint32_t index,
                                    struct ext2_allocation* change) {
    uint32_t path[3] = {0};
    int depth = ext2_block_path(index, path);
    if (depth < 0) return 0;
    uint32_t* scratch = depth ? kmalloc(depth * block_size) : NULL;
    if (depth && !scratch) return 0;
    uint32_t root = inode->i_block[path[0]];
    uint32_t data = ext2_attach_block(&root, path + 1, depth, scratch, change);
    if (scratch) kfree(scratch);
    if (data) {
        inode->i_block[path[0]] = root;
        inode->i_blocks += change->count * (block_size / 512);
    }
    return data;
}

static int ext2_inode_mapping_unchanged(uint32_t inode_num, const ext2_inode_t* original) {
    ext2_inode_t on_disk;
    return ext2_read_inode(inode_num, &on_disk) == 0 &&
           on_disk.i_size == original->i_size &&
           on_disk.i_blocks == original->i_blocks &&
           memcmp(on_disk.i_block, original->i_block, sizeof(on_disk.i_block)) == 0;
}

static void ext2_free_block_tree(uint32_t block, int depth, uint32_t* scratch) {
    if (!block) return;
    if (depth) {
        unsigned int count = block_size / sizeof(*scratch);
        if (ext2_read_block(block, (uint8_t*)scratch) < 0) return;
        for (unsigned int i = 0; i < count; i++) {
            ext2_free_block_tree(scratch[i], depth - 1, scratch + count);
        }
    }
    ext2_free_block(block);
}

static int ext2_find_in_dir(ext2_inode_t* dir_inode, const char* name, ext2_inode_t* out_inode, uint32_t* out_inode_num) {
    if (!(dir_inode->i_mode & EXT2_S_IFDIR)) return -1;
    
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) return -1;
    uint32_t blocks = dir_inode->i_size / block_size + (dir_inode->i_size % block_size ? 1 : 0);
    
    for (uint32_t b = 0; b < blocks; b++) {
        uint32_t pblock = ext2_get_file_block(dir_inode, b);
        if (!pblock) continue;
        
        if (ext2_read_block(pblock, block_buf) < 0) break;
        uint32_t offset = 0;
        
        while (block_size - offset >= 8) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block_buf + offset);
            if (entry->rec_len < 8 || entry->rec_len > block_size - offset ||
                entry->name_len > entry->rec_len - 8) break;
            if (entry->inode != 0 && entry->name_len > 0) {
                if (strlen(name) == entry->name_len && strncmp(name, entry->name, entry->name_len) == 0) {
                    uint32_t inum = entry->inode;
                    kfree(block_buf);
                    if (out_inode_num) *out_inode_num = inum;
                    return ext2_read_inode(inum, out_inode);
                }
            }
            offset += entry->rec_len;
        }
    }
    
    kfree(block_buf);
    return -1;
}

enum ext2_dir_insert_result {
    EXT2_DIR_INSERT_OK,
    EXT2_DIR_INSERT_FAILED,
    EXT2_DIR_INSERT_UNCERTAIN,
};

static void ext2_fill_dir_entry(ext2_dir_entry_t* entry, uint16_t rec_len,
                                uint32_t inode_num, const char* name, uint32_t name_len,
                                uint8_t type) {
    entry->inode = inode_num;
    entry->rec_len = rec_len;
    entry->name_len = name_len;
    entry->file_type = type;
    memcpy(entry->name, name, name_len);
}

static enum ext2_dir_insert_result ext2_add_dir_entry(ext2_inode_t* dir, uint32_t dir_inum,
                                                     uint32_t inode_num, const char* name,
                                                     uint8_t type) {
    uint32_t name_len = strlen(name);
    uint32_t needed_len = (8 + name_len + 3) & ~3;
    if ((dir->i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR || dir->i_size % block_size ||
        !name_len || name_len > 255) return EXT2_DIR_INSERT_FAILED;

    uint8_t* block_buf = kmalloc(block_size);
    if (!block_buf) return EXT2_DIR_INSERT_FAILED;
    uint32_t blocks = dir->i_size / block_size;
    enum ext2_dir_insert_result result = EXT2_DIR_INSERT_FAILED;

    for (uint32_t b = 0; b < blocks; b++) {
        uint32_t pblock = ext2_lookup_file_block(dir, b);
        if (!pblock || ext2_read_block(pblock, block_buf) < 0) goto done;
        uint32_t offset = 0;

        while (block_size - offset >= 8) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block_buf + offset);
            uint32_t rec_len = entry->rec_len;
            if (rec_len < 8 || rec_len % 4 || rec_len > block_size - offset ||
                entry->name_len > rec_len - 8) goto done;

            uint32_t used = entry->inode ? (8 + entry->name_len + 3) & ~3 : 0;
            if (rec_len - used >= needed_len) {
                if (used) entry->rec_len = used;
                ext2_dir_entry_t* new_entry = (ext2_dir_entry_t*)(block_buf + offset + used);
                ext2_fill_dir_entry(new_entry, rec_len - used, inode_num, name, name_len, type);
                // Even on an error, the write may have published the entry.
                result = ext2_write_block(pblock, block_buf) == 0
                    ? EXT2_DIR_INSERT_OK : EXT2_DIR_INSERT_UNCERTAIN;
                goto done;
            }
            offset += rec_len;
        }
        if (offset != block_size) goto done;
    }

    if (ext2_lookup_file_block(dir, blocks) != 0) goto done;
    ext2_inode_t grown = *dir;
    struct ext2_allocation change = {0};
    uint32_t pblock = ext2_add_file_block(&grown, blocks, &change);
    memset(block_buf, 0, block_size);
    ext2_fill_dir_entry((ext2_dir_entry_t*)block_buf, block_size, inode_num, name, name_len, type);
    if (!pblock || ext2_write_block(pblock, block_buf) < 0) {
        ext2_discard_allocation(&change);
        goto done;
    }

    grown.i_size += block_size;
    if (ext2_write_inode_sync(dir_inum, &grown) == 0) {
        *dir = grown;
        result = EXT2_DIR_INSERT_OK;
    } else if (ext2_inode_mapping_unchanged(dir_inum, dir)) {
        ext2_discard_allocation(&change);
    } else {
        result = EXT2_DIR_INSERT_UNCERTAIN;
    }

done:
    kfree(block_buf);
    return result;
}

static int ext2_resolve_path(const char* path, ext2_inode_t* out_inode, uint32_t* out_inode_num) {
    if (path[0] == '/') path++; // Skip leading slash
    
    ext2_inode_t current_inode;
    if (ext2_read_inode(2, &current_inode) < 0) return -1; // Inode 2 is Root
    uint32_t current_inum = 2;
    
    if (path[0] == '\0') {
        if (out_inode) *out_inode = current_inode;
        if (out_inode_num) *out_inode_num = current_inum;
        return 0;
    }
    
    char token[256];
    int p_idx = 0;
    
    while (path[p_idx] != '\0') {
        int t_idx = 0;
        while (path[p_idx] != '\0' && path[p_idx] != '/') {
            token[t_idx++] = path[p_idx++];
        }
        token[t_idx] = '\0';
        
        if (path[p_idx] == '/') p_idx++;
        
        if (strlen(token) == 0) continue;
        
        if (current_task && current_task->euid != 0) {
            if (current_inode.i_uid == current_task->euid) {
                if (!(current_inode.i_mode & EXT2_S_IXUSR)) return -2;
            } else if (current_inode.i_gid == current_task->egid) {
                if (!(current_inode.i_mode & EXT2_S_IXGRP)) return -2;
            } else {
                if (!(current_inode.i_mode & EXT2_S_IXOTH)) return -2;
            }
        }
        
        if (ext2_find_in_dir(&current_inode, token, &current_inode, &current_inum) < 0) {
            return -1; // Not found
        }
    }
    
    if (out_inode) *out_inode = current_inode;
    if (out_inode_num) *out_inode_num = current_inum;
    return 0;
}


int ext2_open_file(const char* path) {
    ext2_inode_t inode;
    if (ext2_resolve_path(path, &inode, NULL) == 0) {
        // Permissions check
        if (current_task && current_task->euid != 0) {
            if (inode.i_uid == current_task->euid) {
                if (!(inode.i_mode & EXT2_S_IRUSR)) return -2;
            } else if (inode.i_gid == current_task->egid) {
                if (!(inode.i_mode & EXT2_S_IRGRP)) return -2;
            } else {
                if (!(inode.i_mode & EXT2_S_IROTH)) return -2;
            }
        }
        return 0;
    }
    return -1;
}

int ext2_read_file(const char* path, char* buf, size_t size, unsigned int offset) {
    ext2_inode_t inode;
    if (ext2_resolve_path(path, &inode, NULL) < 0) return -1;
    
    if (current_task && current_task->euid != 0) {
        unsigned int shift = inode.i_uid == current_task->euid ? 6 :
                             inode.i_gid == current_task->egid ? 3 : 0;
        if (!(inode.i_mode & (4u << shift))) return -1;
    }

    if (offset >= inode.i_size) return 0;
    uint32_t entries = block_size / sizeof(uint32_t);
    uint32_t supported = (12 + entries + entries * entries) * block_size;
    if (offset >= supported) return -1;
    if (size > supported - offset) size = supported - offset;
    uint32_t to_read = size;
    if (size > inode.i_size - offset) to_read = inode.i_size - offset;
    if (to_read == 0) return 0;
    
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) return -1;
    uint32_t bytes_read = 0;
    
    while (bytes_read < to_read) {
        uint32_t current_offset = offset + bytes_read;
        uint32_t block_index = current_offset / block_size;
        uint32_t offset_in_block = current_offset % block_size;
        
        uint32_t pblock = ext2_lookup_file_block(&inode, block_index);
        if (pblock == 0) {
            // Sparse file block
            memset(block_buf, 0, block_size);
        } else {
            if (ext2_read_block(pblock, block_buf) < 0) {
                kfree(block_buf);
                return bytes_read ? (int)bytes_read : -1;
            }
        }
        
        uint32_t chunk = block_size - offset_in_block;
        if (chunk > to_read - bytes_read) chunk = to_read - bytes_read;
        
        memcpy(buf + bytes_read, block_buf + offset_in_block, chunk);
        bytes_read += chunk;
    }
    
    kfree(block_buf);
    return bytes_read;
}

int ext2_write_file(const char* path, const char* data, size_t size, unsigned int offset) {
    ext2_inode_t inode;
    uint32_t inode_num;
    if (ext2_resolve_path(path, &inode, &inode_num) < 0) return -1;
    
    // Check permissions
    if (current_task && current_task->euid != 0) {
        if (inode.i_uid == current_task->euid) {
            if (!(inode.i_mode & EXT2_S_IWUSR)) return -1;
        } else if (inode.i_gid == current_task->egid) {
            if (!(inode.i_mode & EXT2_S_IWGRP)) return -1;
        } else {
            if (!(inode.i_mode & EXT2_S_IWOTH)) return -1;
        }
    }
    
    if (offset + size < offset) return -1;
    
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) return -1;
    uint32_t bytes_written = 0;
    ext2_inode_t original = inode;
    struct ext2_allocation* allocations = NULL;
    
    while (bytes_written < size) {
        uint32_t current_offset = offset + bytes_written;
        uint32_t block_index = current_offset / block_size;
        uint32_t offset_in_block = current_offset % block_size;
        
        struct ext2_allocation* change = NULL;
        ext2_inode_t before_block = inode;
        uint32_t pblock = ext2_lookup_file_block(&inode, block_index);
        if (pblock == 0) {
            change = kmalloc(sizeof(*change));
            if (!change) break;
            memset(change, 0, sizeof(*change));
            pblock = ext2_add_file_block(&inode, block_index, change);
            if (!pblock) {
                ext2_discard_allocation(change);
                kfree(change);
                break;
            }
            memset(block_buf, 0, block_size);
        } else {
            if (ext2_read_block(pblock, block_buf) < 0) break;
        }
        
        uint32_t chunk = block_size - offset_in_block;
        if (chunk > size - bytes_written) chunk = size - bytes_written;
        
        memcpy(block_buf + offset_in_block, data + bytes_written, chunk);
        if (ext2_write_block(pblock, block_buf) < 0) {
            if (change) {
                ext2_discard_allocation(change);
                kfree(change);
                inode = before_block;
            }
            break;
        }
        if (change) {
            change->next = allocations;
            allocations = change;
        }
        
        bytes_written += chunk;
    }
    
    if (bytes_written && offset + bytes_written > inode.i_size) {
        inode.i_size = offset + bytes_written;
    }
    kfree(block_buf);
    int result = 0;
    int rollback = 0;
    if (inode.i_size != original.i_size || allocations) {
        result = ext2_write_inode_sync(inode_num, &inode);
        if (result < 0 && allocations) {
            rollback = ext2_inode_mapping_unchanged(inode_num, &original);
        }
    }
    while (allocations) {
        struct ext2_allocation* change = allocations;
        allocations = change->next;
        if (rollback) ext2_discard_allocation(change);
        kfree(change);
    }
    if (result < 0) return -1;
    return bytes_written || !size ? (int)bytes_written : -1;
}

// Called with the disk lock held. Publish the entire new block map in
// one inode update, keeping the previous map until the commit succeeds.
static int ext2_replace_file(const char* path, const char* expected, unsigned int old_size,
                             const char* data, unsigned int size) {
    ext2_inode_t original;
    uint32_t inum;
    if (ext2_resolve_path(path, &original, &inum) < 0 ||
        (original.i_mode & EXT2_S_IFMT) != EXT2_S_IFREG || original.i_size != old_size ||
        original.i_block[14] || original.i_file_acl) return -1;

    unsigned int scratch_blocks = original.i_block[13] ? 2 : 1;
    uint8_t* scratch = kmalloc(scratch_blocks * block_size);
    if (!scratch) return -1;

    int result = -1;
    for (unsigned int offset = 0; offset < old_size;) {
        unsigned int chunk = old_size - offset;
        if (chunk > block_size) chunk = block_size;
        if (ext2_read_file(path, (char*)scratch, chunk, offset) != (int)chunk ||
            memcmp(scratch, expected + offset, chunk)) goto done;
        offset += chunk;
    }

    ext2_inode_t replacement = original;
    memset(replacement.i_block, 0, sizeof(replacement.i_block));
    replacement.i_size = size;
    replacement.i_blocks = 0;
    struct ext2_allocation* allocations = NULL;
    unsigned int offset = 0;
    while (offset < size) {
        struct ext2_allocation* change = kmalloc(sizeof(*change));
        if (!change) break;
        memset(change, 0, sizeof(*change));
        change->next = allocations;
        allocations = change;
        uint32_t block = ext2_add_file_block(&replacement, offset / block_size, change);
        if (!block) break;
        unsigned int chunk = size - offset;
        if (chunk > block_size) chunk = block_size;
        memset(scratch, 0, block_size);
        memcpy(scratch, data + offset, chunk);
        if (ext2_write_block(block, scratch) < 0) break;
        offset += chunk;
    }

    int discard = offset != size;
    if (!discard) {
        result = ext2_write_inode_sync(inum, &replacement);
        if (result < 0) discard = ext2_inode_mapping_unchanged(inum, &original);
    }
    while (allocations) {
        struct ext2_allocation* change = allocations;
        allocations = change->next;
        // All links here are into unpublished tables which will also be freed.
        if (discard) {
            change->table = 0;
            ext2_discard_allocation(change);
        }
        kfree(change);
    }
    if (!result) {
        for (int i = 0; i < 12; i++) ext2_free_block_tree(original.i_block[i], 0, NULL);
        ext2_free_block_tree(original.i_block[12], 1, (uint32_t*)scratch);
        ext2_free_block_tree(original.i_block[13], 2, (uint32_t*)scratch);
    }
done:
    kfree(scratch);
    return result;
}

int ext2_list_dir(const char* path, char* output, unsigned int output_size, int detailed) {
    if (!output_size) return -1;
    ext2_inode_t dir_inode;
    if (ext2_resolve_path(path, &dir_inode, NULL) < 0) return -1;
    
    if (!(dir_inode.i_mode & EXT2_S_IFDIR)) return -1;
    
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) return -1;
    size_t written = 0;
    uint32_t blocks = dir_inode.i_size / block_size + (dir_inode.i_size % block_size ? 1 : 0);
    
    output[0] = '\0';
    
    for (uint32_t b = 0; b < blocks; b++) {
        uint32_t pblock = ext2_lookup_file_block(&dir_inode, b);
        if (!pblock || ext2_read_block(pblock, block_buf) < 0) {
            kfree(block_buf);
            return -1;
        }
        uint32_t offset = 0;
        
        while (block_size - offset >= 8) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block_buf + offset);
            if (entry->rec_len < 8 || entry->rec_len > block_size - offset ||
                entry->name_len > entry->rec_len - 8) break;
            if (entry->inode != 0 && entry->name_len > 0) {
                char name[256];
                memcpy(name, entry->name, entry->name_len);
                name[entry->name_len] = '\0';
                
                char line[320];
                int length;
                if (detailed) {
                    ext2_inode_t child;
                    if (ext2_read_inode(entry->inode, &child) < 0) {
                        kfree(block_buf);
                        return -1;
                    }
                    const char* prefix = (child.i_mode & EXT2_S_IFDIR) ? "/" : "";
                    length = sprintf(line, "2026-01-01 00:00  %u  %s%s\n",
                                     child.i_size, prefix, name);
                } else {
                    const char* prefix = entry->file_type == EXT2_FT_DIR ? "/" : "";
                    length = sprintf(line, "%s%s ", prefix, name);
                }
                if ((size_t)length >= output_size - written) {
                    kfree(block_buf);
                    return 0;
                }
                memcpy(output + written, line, length + 1);
                written += length;
            }
            offset += entry->rec_len;
        }
    }
    
    kfree(block_buf);
    return 0;
}

int ext2_get_size(const char* path) {
    ext2_inode_t inode;
    if (ext2_resolve_path(path, &inode, NULL) < 0) return -1;
    return inode.i_size;
}

int ext2_is_dir(const char* path) {
    ext2_inode_t inode;
    if (ext2_resolve_path(path, &inode, NULL) < 0) return -1;
    return (inode.i_mode & EXT2_S_IFDIR) ? 1 : 0;
}

int ext2_init(void) {
    unsigned char superblock[1024];
    if (ata_read_sectors(2, superblock, 2) < 0) return -1;
    memcpy(&sb, superblock, sizeof(sb));
    if (sb.s_magic != EXT2_MAGIC || sb.s_log_block_size > 2 || sb.s_rev_level > 1 ||
        (sb.s_feature_incompat & ~2u) || (sb.s_feature_ro_compat & ~3u)) return -1;

    block_size = 1024u << sb.s_log_block_size;
    inodes_per_group = sb.s_inodes_per_group;
    blocks_per_group = sb.s_blocks_per_group;
    unsigned int inode_size = sb.s_rev_level ? sb.s_inode_size : 128;
    if (sb.s_first_data_block != (block_size == 1024) ||
        sb.s_blocks_count <= sb.s_first_data_block ||
        sb.s_blocks_count > (0x10000000u / (block_size / 512)) ||
        !blocks_per_group || blocks_per_group > block_size * 8 ||
        !inodes_per_group || inodes_per_group > block_size * 8 ||
        inode_size < sizeof(ext2_inode_t) || inode_size > block_size ||
        (inode_size & (inode_size - 1)) || sb.s_inodes_count < 2) return -1;

    unsigned int data_blocks = sb.s_blocks_count - sb.s_first_data_block;
    num_groups = (data_blocks - 1) / blocks_per_group + 1;
    if ((sb.s_inodes_count - 1) / inodes_per_group >= num_groups) return -1;

    unsigned int table_size = num_groups * sizeof(ext2_bg_descriptor_t);
    unsigned int sectors = (table_size + 511) / 512;
    unsigned int table_lba = (sb.s_first_data_block + 1) * (block_size / 512);
    if (table_lba + sectors > sb.s_blocks_count * (block_size / 512)) return -1;
    ext2_bg_descriptor_t* table = kmalloc(sectors * 512);
    if (!table) return -1;
    if (ata_read_sectors(table_lba, (uint8_t*)table, sectors) < 0) {
        kfree(table);
        return -1;
    }

    unsigned int inode_blocks = (inodes_per_group * inode_size + block_size - 1) / block_size;
    for (unsigned int i = 0; i < num_groups; i++) {
        const ext2_bg_descriptor_t* group = &table[i];
        if (!group->bg_block_bitmap || group->bg_block_bitmap >= sb.s_blocks_count ||
            !group->bg_inode_bitmap || group->bg_inode_bitmap >= sb.s_blocks_count ||
            !group->bg_inode_table || group->bg_inode_table >= sb.s_blocks_count ||
            inode_blocks > sb.s_blocks_count - group->bg_inode_table) {
            kfree(table);
            return -1;
        }
    }
    bgd_table = table;
    return 0;
}

static void ext2_split_path(const char* path, char* parent_path, char* filename) {
    int last_slash = -1;
    for (int i = 0; path[i] != '\0'; i++) {
        if (path[i] == '/') last_slash = i;
    }
    
    if (last_slash == -1) {
        strcpy(parent_path, "");
        strcpy(filename, path);
    } else if (last_slash == 0) {
        strcpy(parent_path, "/");
        strcpy(filename, path + 1);
    } else {
        strncpy(parent_path, path, last_slash);
        parent_path[last_slash] = '\0';
        strcpy(filename, path + last_slash + 1);
    }
}

static int ext2_remove_dir_entry(ext2_inode_t* dir, uint32_t dir_inum, const char* name) {
    (void)dir_inum;
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) return -1;
    uint32_t blocks = dir->i_size / block_size + (dir->i_size % block_size ? 1 : 0);
    for (uint32_t b = 0; b < blocks; b++) {
        uint32_t pblock = ext2_get_file_block(dir, b);
        if (!pblock) continue;
        
        if (ext2_read_block(pblock, block_buf) < 0) break;
        uint32_t offset = 0;
        
        while (block_size - offset >= 8) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block_buf + offset);
            if (entry->rec_len < 8 || entry->rec_len > block_size - offset ||
                entry->name_len > entry->rec_len - 8) break;
            if (entry->inode != 0 && entry->name_len > 0) {
                if (strlen(name) == entry->name_len && strncmp(name, entry->name, entry->name_len) == 0) {
                    entry->inode = 0;
                    int result = ext2_write_block(pblock, block_buf);
                    kfree(block_buf);
                    return result;
                }
            }
            offset += entry->rec_len;
        }
    }
    kfree(block_buf);
    return -1;
}

int ext2_create_file(const char* path) {
    char parent_path[256];
    char filename[256];
    ext2_split_path(path, parent_path, filename);
    
    ext2_inode_t parent_inode;
    uint32_t parent_inum;
    if (ext2_resolve_path(parent_path, &parent_inode, &parent_inum) < 0) return -1;
    
    if (current_task && current_task->euid != 0) {
        if (parent_inode.i_uid == current_task->euid) {
            if (!(parent_inode.i_mode & EXT2_S_IWUSR)) return -1;
        } else if (parent_inode.i_gid == current_task->egid) {
            if (!(parent_inode.i_mode & EXT2_S_IWGRP)) return -1;
        } else {
            if (!(parent_inode.i_mode & EXT2_S_IWOTH)) return -1;
        }
    }
    
    uint32_t new_inum = ext2_allocate_inode();
    if (!new_inum) return -1;
    
    unsigned int mask = current_task ? current_task->umask : 022;
    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(ext2_inode_t));
    new_inode.i_mode = EXT2_S_IFREG | ((0666 & ~mask) & 07777);
    new_inode.i_uid = current_task ? current_task->euid : 0;
    new_inode.i_gid = current_task ? current_task->egid : 0;
    new_inode.i_size = 0;
    new_inode.i_links_count = 1;
    new_inode.i_blocks = 0;
    
    if (ext2_write_inode_sync(new_inum, &new_inode) < 0) {
        ext2_free_inode(new_inum);
        return -1;
    }

    enum ext2_dir_insert_result result =
        ext2_add_dir_entry(&parent_inode, parent_inum, new_inum, filename, EXT2_FT_REG_FILE);
    if (result == EXT2_DIR_INSERT_FAILED) ext2_free_inode(new_inum);
    return result == EXT2_DIR_INSERT_OK ? 0 : -1;
}

int ext2_create_dir(const char* path) {
    char parent_path[256];
    char filename[256];
    ext2_split_path(path, parent_path, filename);
    
    ext2_inode_t parent_inode;
    uint32_t parent_inum;
    if (ext2_resolve_path(parent_path, &parent_inode, &parent_inum) < 0) return -1;
    
    if (current_task && current_task->euid != 0) {
        if (parent_inode.i_uid == current_task->euid) {
            if (!(parent_inode.i_mode & EXT2_S_IWUSR)) return -1;
        } else if (parent_inode.i_gid == current_task->egid) {
            if (!(parent_inode.i_mode & EXT2_S_IWGRP)) return -1;
        } else {
            if (!(parent_inode.i_mode & EXT2_S_IWOTH)) return -1;
        }
    }
    
    uint32_t new_inum = ext2_allocate_inode();
    if (!new_inum) return -1;
    
    unsigned int mask = current_task ? current_task->umask : 022;
    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(ext2_inode_t));
    new_inode.i_mode = EXT2_S_IFDIR | ((0777 & ~mask) & 07777);
    new_inode.i_uid = current_task ? current_task->euid : 0;
    new_inode.i_gid = current_task ? current_task->egid : 0;
    new_inode.i_size = 0;
    new_inode.i_links_count = 2;
    new_inode.i_blocks = 0;
    
    uint32_t block = ext2_allocate_block();
    if (!block) {
        ext2_free_inode(new_inum);
        return -1;
    }
    new_inode.i_block[0] = block;
    new_inode.i_size = block_size;
    new_inode.i_blocks = block_size / 512;
    
    uint8_t* block_buf = (uint8_t*)kmalloc(block_size);
    if (!block_buf) {
        ext2_free_block(block);
        ext2_free_inode(new_inum);
        return -1;
    }
    memset(block_buf, 0, block_size);
    
    ext2_dir_entry_t* dot = (ext2_dir_entry_t*)block_buf;
    dot->inode = new_inum;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = EXT2_FT_DIR;
    dot->name[0] = '.';
    
    ext2_dir_entry_t* dotdot = (ext2_dir_entry_t*)(block_buf + 12);
    dotdot->inode = parent_inum;
    dotdot->rec_len = block_size - 12;
    dotdot->name_len = 2;
    dotdot->file_type = EXT2_FT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    
    int block_result = ext2_write_block(block, block_buf);
    kfree(block_buf);

    if (block_result < 0 || ext2_write_inode_sync(new_inum, &new_inode) < 0) {
        ext2_free_block(block);
        ext2_free_inode(new_inum);
        return -1;
    }

    enum ext2_dir_insert_result result =
        ext2_add_dir_entry(&parent_inode, parent_inum, new_inum, filename, EXT2_FT_DIR);
    if (result == EXT2_DIR_INSERT_FAILED) {
        ext2_inode_t cleared = {0};
        if (ext2_write_inode_sync(new_inum, &cleared) == 0) {
            ext2_free_block(block);
            ext2_free_inode(new_inum);
        }
    }
    if (result != EXT2_DIR_INSERT_OK) {
        return -1;
    }
    
    parent_inode.i_links_count++;
    ext2_write_inode_sync(parent_inum, &parent_inode);
    
    return 0;
}

int ext2_delete_file(const char* path) {
    char parent_path[256];
    char filename[256];
    ext2_split_path(path, parent_path, filename);
    
    ext2_inode_t parent_inode;
    uint32_t parent_inum;
    if (ext2_resolve_path(parent_path, &parent_inode, &parent_inum) < 0) return -1;
    
    if (current_task && current_task->euid != 0) {
        if (parent_inode.i_uid == current_task->euid) {
            if (!(parent_inode.i_mode & EXT2_S_IWUSR)) return -1;
        } else if (parent_inode.i_gid == current_task->egid) {
            if (!(parent_inode.i_mode & EXT2_S_IWGRP)) return -1;
        } else {
            if (!(parent_inode.i_mode & EXT2_S_IWOTH)) return -1;
        }
    }
    
    ext2_inode_t target_inode;
    uint32_t target_inum;
    if (ext2_resolve_path(path, &target_inode, &target_inum) < 0) return -1;
    
    if (target_inode.i_block[14]) return -1;
    int depth = target_inode.i_block[13] ? 2 : (target_inode.i_block[12] ? 1 : 0);
    uint32_t* scratch = depth ? kmalloc(depth * block_size) : NULL;
    if (depth && !scratch) return -1;
    if (ext2_remove_dir_entry(&parent_inode, parent_inum, filename) < 0) {
        if (scratch) kfree(scratch);
        return -1;
    }

    ext2_inode_t cleared;
    memset(&cleared, 0, sizeof(cleared));
    if (ext2_write_inode_sync(target_inum, &cleared) < 0) {
        if (scratch) kfree(scratch);
        return -1;
    }
    for (int i = 0; i < 12; i++) ext2_free_block_tree(target_inode.i_block[i], 0, NULL);
    ext2_free_block_tree(target_inode.i_block[12], 1, scratch);
    ext2_free_block_tree(target_inode.i_block[13], 2, scratch);
    if (scratch) kfree(scratch);
    ext2_free_inode(target_inum);
    return 0;
}
int ext2_close(unsigned int offset, void* internal_data, int mode) { 
    (void)offset; (void)internal_data; (void)mode; return 0; 
}

int ext2_chown(const char* path, int uid, int gid) {
    ext2_inode_t inode;
    uint32_t inum;
    if (ext2_resolve_path(path, &inode, &inum) < 0) return -1;
    
    // Only root may change ownership; letting an owner reassign uid/gid
    // enables privilege escalation when combined with the SUID bit.
    if (!current_task || current_task->euid != 0) {
        return -1;
    }
    
    if (uid != -1) inode.i_uid = uid;
    if (gid != -1) inode.i_gid = gid;
    
    // chown must clear SUID/SGID (POSIX behaviour).
    inode.i_mode &= ~(EXT2_S_ISUID | EXT2_S_ISGID);
    
    return ext2_write_inode_sync(inum, &inode);
}

int ext2_chmod(const char* path, int mode) {
    ext2_inode_t inode;
    uint32_t inum;
    if (ext2_resolve_path(path, &inode, &inum) < 0) return -1;
    
    if (current_task && current_task->euid != 0 && inode.i_uid != current_task->euid) {
        return -1; // Only owner or root can chmod
    }
    
    inode.i_mode = (inode.i_mode & EXT2_S_IFMT) | (mode & 07777);
    
    return ext2_write_inode_sync(inum, &inode);
}

int ext2_stat(const char* path, struct fs_stat* st) {
    ext2_inode_t inode;
    if (ext2_resolve_path(path, &inode, NULL) < 0) return -1;
    st->mode = inode.i_mode;
    st->uid = inode.i_uid;
    st->gid = inode.i_gid;
    st->size = inode.i_size;
    return 0;
}

struct fs_driver ext2_fs_driver = {
    .open = ext2_open_file,
    .read = ext2_read_file,
    .write = ext2_write_file,
    .replace_file = ext2_replace_file,
    .create_file = ext2_create_file,
    .create_dir = ext2_create_dir,
    .delete_file = ext2_delete_file,
    .list_dir = ext2_list_dir,
    .get_size = ext2_get_size,
    .is_dir = ext2_is_dir,
    .chown = ext2_chown,
    .chmod = ext2_chmod,
    .stat = ext2_stat,
    .close = ext2_close
};
