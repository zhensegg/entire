#include "fat32.h"
#include "../../drivers/block/block.h"
#include "../../lib/lib.h"
#include "../../drivers/vga/vga.h"
#include "../../drivers/rtc/rtc.h"

static unsigned int partition_offset = 0;
static struct fat32_bpb bpb;
static unsigned int fat_start = 0;
static unsigned int data_start = 0;
static unsigned int root_cluster = 0;

unsigned char fat32_lfn_checksum(const unsigned char* short_name) {
    unsigned char sum = 0;
    for (int i = 11; i != 0; i--) {
        sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + *short_name++;
    }
    return sum;
}

static unsigned int fat32_get_next_cluster(unsigned int cluster);
static void format_83_name(const char* input, char* output);
static int strncmp_83(const char* name11, const char* formatted_name);

unsigned short fat32_pack_time(int hours, int minutes, int seconds) {
    return (unsigned short)((hours << 11) | (minutes << 5) | (seconds / 2));
}

unsigned short fat32_pack_date(int year, int month, int day) {
    if (year < 1980) year = 1980;
    return (unsigned short)(((year - 1980) << 9) | (month << 5) | day);
}

int strcmp_ignore_case(const char* s1, const char* s2) {
    while (*s1 && *s2) {
        char c1 = *s1 >= 'A' && *s1 <= 'Z' ? *s1 + 32 : *s1;
        char c2 = *s2 >= 'A' && *s2 <= 'Z' ? *s2 + 32 : *s2;
        if (c1 != c2) return c1 - c2;
        s1++; s2++;
    }
    return *s1 - *s2;
}

struct fat32_lfn_location {
    unsigned int sector;
    unsigned int index;
};
#define FAT32_LFN_MAX 20
#define FAT_NOT_FOUND (-2)
#define FAT_CHAIN_ERROR 0xffffffffu

static int fat32_find_entry_in_dir(unsigned int dir_cluster, const char* target_name, struct fat32_dir_entry* out_entry, unsigned int* out_sector, unsigned int* out_index,
                                  struct fat32_lfn_location* locations, unsigned int* location_count) {
    char lfn_buf[256];
    int lfn_active = 0;
    unsigned int expected_order = 0;
    unsigned int recorded = 0;
    unsigned char expected_checksum = 0;
    unsigned char sector[512];
    
    char formatted_name[11];
    format_83_name(target_name, formatted_name);

    unsigned int cluster = dir_cluster;
    while (cluster < 0x0FFFFFF8) {
        unsigned int first_sector_of_cluster = data_start + (cluster - 2) * bpb.sectors_per_cluster;
        for (int i = 0; i < bpb.sectors_per_cluster; i++) {
            if (block_read_sector(first_sector_of_cluster + i, sector) < 0) return -1;
            struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
            for (unsigned int j = 0; j < 512 / sizeof(struct fat32_dir_entry); j++) {
                if (dir[j].name[0] == 0x00) return FAT_NOT_FOUND;
                if (dir[j].name[0] == (char)0xE5) {
                    lfn_active = 0;
                    continue;
                }
                
                if (dir[j].attributes == FAT_ATTR_LFN) {
                    struct fat32_lfn_entry* lfn = (struct fat32_lfn_entry*)&dir[j];
                    if (lfn->order & 0x40) {
                        for(int k=0; k<256; k++) lfn_buf[k] = 0;
                        expected_order = lfn->order & 0x3f;
                        lfn_active = expected_order > 0 && expected_order <= FAT32_LFN_MAX;
                        recorded = 0;
                        expected_checksum = lfn->checksum;
                    }
                    if (lfn_active && expected_order && (lfn->order & 0x3f) == expected_order &&
                        lfn->checksum == expected_checksum) {
                        expected_order--;
                        if (locations) {
                            locations[recorded++] = (struct fat32_lfn_location){
                                first_sector_of_cluster + i, j
                            };
                        }
                        int index = (lfn->order & 0x3F) - 1;
                        int offset = index * 13;
                        if (offset >= 0 && offset < 242) {
                            lfn_buf[offset+0] = lfn->name1[0] & 0xFF; lfn_buf[offset+1] = lfn->name1[1] & 0xFF; lfn_buf[offset+2] = lfn->name1[2] & 0xFF; lfn_buf[offset+3] = lfn->name1[3] & 0xFF; lfn_buf[offset+4] = lfn->name1[4] & 0xFF;
                            lfn_buf[offset+5] = lfn->name2[0] & 0xFF; lfn_buf[offset+6] = lfn->name2[1] & 0xFF; lfn_buf[offset+7] = lfn->name2[2] & 0xFF; lfn_buf[offset+8] = lfn->name2[3] & 0xFF; lfn_buf[offset+9] = lfn->name2[4] & 0xFF; lfn_buf[offset+10]= lfn->name2[5] & 0xFF;
                            lfn_buf[offset+11]= lfn->name3[0] & 0xFF; lfn_buf[offset+12]= lfn->name3[1] & 0xFF;
                        }
                    } else {
                        lfn_active = 0;
                    }
                    continue;
                }
                
                char name[256];

                int is_match = 0;
                
                int valid_lfn = lfn_active && !expected_order &&
                    fat32_lfn_checksum((unsigned char*)dir[j].name) == expected_checksum;
                if (valid_lfn) {
                    strcpy(name, lfn_buf);
                    if (strcmp_ignore_case(name, target_name) == 0) is_match = 1;
                }
                lfn_active = 0;
                
                if (!is_match && strncmp_83(dir[j].name, formatted_name) == 0) {
                    is_match = 1;
                }
                
                if (is_match) {
                    if (out_entry) *out_entry = dir[j];
                    if (out_sector) *out_sector = first_sector_of_cluster + i;
                    if (out_index) *out_index = j;
                    if (location_count) *location_count = valid_lfn ? recorded : 0;
                    return 0;
                }
            }
        }
        cluster = fat32_get_next_cluster(cluster);
    }
    return cluster == FAT_CHAIN_ERROR ? -1 : FAT_NOT_FOUND;
}

// MBR Partition entry
struct partition_entry {
    unsigned char  status;
    unsigned char  chs_first[3];
    unsigned char  type;
    unsigned char  chs_last[3];
    unsigned int   lba_first;
    unsigned int   sectors;
} __attribute__((packed));

static int valid_bpb(const unsigned char* sector) {
    memcpy(&bpb, sector, sizeof(bpb));
    if (sector[510] != 0x55 || sector[511] != 0xAA || bpb.bytes_per_sector != 512 ||
        !bpb.sectors_per_cluster || (bpb.sectors_per_cluster & (bpb.sectors_per_cluster - 1)) ||
        !bpb.reserved_sectors || !bpb.fat_count || !bpb.fat_size_32 || bpb.fat_size_16 ||
        bpb.total_sectors_long <= bpb.reserved_sectors ||
        bpb.fat_size_32 > (bpb.total_sectors_long - bpb.reserved_sectors) / bpb.fat_count)
        return 0;
    unsigned int overhead = bpb.reserved_sectors + bpb.fat_count * bpb.fat_size_32;
    unsigned int clusters = (bpb.total_sectors_long - overhead) / bpb.sectors_per_cluster;
    return clusters && bpb.root_cluster >= 2 && bpb.root_cluster - 2 < clusters &&
           (clusters + 1) / 128 < bpb.fat_size_32;
}

int fat32_init(void) {
    unsigned char sector[512];
    if (block_read_sector(0, sector) < 0) return -1;
    partition_offset = 0;
    unsigned int partition_sectors = __UINT32_MAX__;
    if (!valid_bpb(sector)) {
        if (sector[510] != 0x55 || sector[511] != 0xAA) return -1;
        struct partition_entry entries[4];
        memcpy(entries, sector + 446, sizeof(entries));
        for (int i = 0; i < 4; i++) {
            if ((entries[i].type == 0x0B || entries[i].type == 0x0C) &&
                entries[i].lba_first && entries[i].sectors) {
                partition_offset = entries[i].lba_first;
                partition_sectors = entries[i].sectors;
                break;
            }
        }
        if (!partition_offset || block_read_sector(partition_offset, sector) < 0 ||
            !valid_bpb(sector)) return -1;
    }

    // This driver still uses 32-bit absolute sector numbers.
    if (bpb.total_sectors_long > partition_sectors ||
        (uint64_t)partition_offset + bpb.total_sectors_long > (1ull << 32) ||
        !block_range_valid(partition_offset, bpb.total_sectors_long)) return -1;

    fat_start = partition_offset + bpb.reserved_sectors;
    data_start = fat_start + bpb.fat_count * bpb.fat_size_32;
    root_cluster = bpb.root_cluster;
    return 0;
}

// VFS serializes FAT operations. Cache the primary FAT sector for chain walks.
static unsigned char fat_cache[512];
static unsigned int fat_cache_sector = 0xFFFFFFFF;

static unsigned int fat32_get_next_cluster(unsigned int cluster) {
    unsigned int offset = cluster * 4;
    unsigned int sector = fat_start + offset / 512;
    if (fat_cache_sector != sector) {
        if (block_read_sector(sector, fat_cache) < 0) return FAT_CHAIN_ERROR;
        fat_cache_sector = sector;
    }
    unsigned int next;
    memcpy(&next, fat_cache + offset % 512, sizeof(next));
    return next & 0x0FFFFFFF;
}

// The VFS disk lock covers one complete mutation. FSInfo is only a hint:
// invalidate its count before changing the FAT, then publish the net change
// once per operation. An interrupted update must not leave a stale count.
#define FREE_UNKNOWN 0xffffffffu
static unsigned int free_hint = FREE_UNKNOWN;
static unsigned int info_sector[128];

static unsigned int cluster_count(void) {
    unsigned int overhead = bpb.reserved_sectors + bpb.fat_count * bpb.fat_size_32;
    return (bpb.total_sectors_long - overhead) / bpb.sectors_per_cluster;
}

static int begin_free_change(void) {
    if (free_hint != FREE_UNKNOWN || !bpb.fs_info || bpb.fs_info >= bpb.reserved_sectors ||
        bpb.fs_info == bpb.backup_boot_sector) return 0;
    unsigned int lba = partition_offset + bpb.fs_info;
    if (block_read_sector(lba, (unsigned char*)info_sector) < 0) return -1;
    if (info_sector[0] != 0x41615252 || info_sector[484 / 4] != 0x61417272 ||
        info_sector[508 / 4] != 0xaa550000) return 0;
    unsigned int count = info_sector[488 / 4];
    if (count == FREE_UNKNOWN) return 0;
    info_sector[488 / 4] = FREE_UNKNOWN;
    if (block_write_sector(lba, (unsigned char*)info_sector) < 0) return -1;
    if (count <= cluster_count()) free_hint = count;
    return 0;
}

static int finish_free_change(int result) {
    if (free_hint != FREE_UNKNOWN) {
        info_sector[488 / 4] = free_hint;
        free_hint = FREE_UNKNOWN;
        // The on-disk count is already unknown if the hint cannot be saved.
        // Never retry or report a committed data write as incomplete for it.
        block_write_sector(partition_offset + bpb.fs_info, (unsigned char*)info_sector);
    }
    return result;
}

static int fat32_write_fat_entry(unsigned int cluster, unsigned int value) {
    unsigned char sector[512];
    unsigned int fat_offset = cluster * 4;
    unsigned int fat_sector = fat_start + (fat_offset / 512);
    unsigned int ent_offset = fat_offset % 512;
    
    if (fat_cache_sector == fat_sector) fat_cache_sector = 0xFFFFFFFF;

    // We must update the FAT entry in all FAT copies.
    for (int i = 0; i < bpb.fat_count; i++) {
        unsigned int current_fat_sector = fat_sector + (i * bpb.fat_size_32);
        if (block_read_sector(current_fat_sector, sector) < 0) return -1;
        
        unsigned int existing;
        memcpy(&existing, sector + ent_offset, sizeof(existing));
        int delta = (value == 0) - ((existing & 0x0FFFFFFF) == 0);
        if (!i && delta && begin_free_change() < 0) return -1;
        // Preserve the top 4 bits.
        existing = (existing & 0xF0000000) | (value & 0x0FFFFFFF);
        memcpy(sector + ent_offset, &existing, sizeof(existing));
        
        if (block_write_sector(current_fat_sector, sector) < 0) {
            free_hint = FREE_UNKNOWN;
            return -1;
        }
        if (!i && free_hint != FREE_UNKNOWN) {
            free_hint += delta;
            if (free_hint > cluster_count()) free_hint = FREE_UNKNOWN;
        }
    }
    return 0;
}

static unsigned int fat32_find_free_cluster(void) {
    static unsigned int hint = 2;
    unsigned int clusters = cluster_count();
    for (unsigned int scanned = 0; scanned < clusters; scanned++) {
        unsigned int cluster = hint++;
        if (hint >= clusters + 2) hint = 2;
        unsigned int next = fat32_get_next_cluster(cluster);
        if (next == FAT_CHAIN_ERROR) return 0;
        if (!next) return cluster;
    }
    return 0;
}

static unsigned int fat32_allocate_cluster(unsigned int previous_cluster) {
    unsigned int new_cluster = fat32_find_free_cluster();
    if (new_cluster == 0) return 0;
    
    

    unsigned char zero_sector[512];
    for (int i=0; i<512; i++) zero_sector[i] = 0;
    
    unsigned int first_sector = data_start + (new_cluster - 2) * bpb.sectors_per_cluster;
    for (int i = 0; i < bpb.sectors_per_cluster; i++) {
        if (block_write_sector(first_sector + i, zero_sector) < 0) return 0;
    }
    

    if (fat32_write_fat_entry(new_cluster, 0x0FFFFFFF) < 0) return 0;
    if (previous_cluster != 0) {
        if (fat32_write_fat_entry(previous_cluster, new_cluster) < 0) return 0;
    }
    
    return new_cluster;
}

static int fat32_free_chain(unsigned int start_cluster) {
    unsigned int cluster = start_cluster;
    while (cluster >= 2 && cluster < 0x0FFFFFF8) {
        unsigned int next = fat32_get_next_cluster(cluster);
        if (next == FAT_CHAIN_ERROR || fat32_write_fat_entry(cluster, 0) < 0) return -1;
        cluster = next;
    }
    return 0;
}

static void format_83_name(const char* input, char* output) {
    // Initialize with spaces for 8.3 name format.
    for (int i = 0; i < 11; i++) {
        output[i] = ' ';
    }
    
    if (input[0] == '.' && input[1] == '\0') {
        output[0] = '.';
        return;
    }
    if (input[0] == '.' && input[1] == '.' && input[2] == '\0') {
        output[0] = '.';
        output[1] = '.';
        return;
    }
    
    int i = 0;
    int j = 0;

    while (input[i] != '\0' && input[i] != '.' && j < 8) {
        char c = input[i++];
        if (c >= 'a' && c <= 'z') c -= 32;
        output[j++] = c;
    }
    

    while (input[i] != '\0' && input[i] != '.') i++;
    if (input[i] == '.') {
        i++;
        j = 8;
        
        while (input[i] != '\0' && j < 11) {
            char c = input[i++];
            if (c >= 'a' && c <= 'z') c -= 32;
            output[j++] = c;
        }
    }
}

static int strncmp_83(const char* name11, const char* formatted_name) {
    for(int i=0; i<11; i++) {
        if (name11[i] != formatted_name[i]) return 1;
    }
    return 0;
}

unsigned int fat32_find_dir_cluster(const char* abs_path, unsigned int* parent_cluster, char* filename) {
    unsigned int current_cluster = root_cluster;
    if (parent_cluster) *parent_cluster = root_cluster;
    
    char path_copy[256];
    strcpy(path_copy, abs_path);
    

    if (path_copy[0] == '\0' || strcmp(path_copy, "/") == 0) {
        if (filename) filename[0] = '\0';
        return root_cluster;
    }
    
    char* token = path_copy;
    if (token[0] == '/') token++;
    
    char* next_token = token;
    
    while (*token) {

        while (*next_token && *next_token != '/') next_token++;
        
        if (*next_token == '/') {
            *next_token = '\0';
            next_token++;
        }
        
        // If there is no next token, this is the last part (the filename or target directory).
        if (*next_token == '\0' || strlen(next_token) == 0) {
            if (filename) strcpy(filename, token);
            return current_cluster;
        }
        
        // Search for the directory 'token' in current_cluster.
        struct fat32_dir_entry entry;
        if (fat32_find_entry_in_dir(current_cluster, token, &entry, NULL, NULL, NULL, NULL) == 0) {
            if (entry.attributes & FAT_ATTR_DIRECTORY) {
                unsigned int next_cluster = ((unsigned int)entry.cluster_high << 16) | entry.cluster_low;
                if (next_cluster == 0) next_cluster = root_cluster;
                current_cluster = next_cluster;
                if (parent_cluster) *parent_cluster = current_cluster;
                token = next_token;
                continue;
            }
        }
        return 0xFFFFFFFF; // Path not found or not a directory.
    }
    
    return current_cluster;
}

unsigned int fat32_get_cluster_for_path(const char* path) {
    if (path[0] == '\0' || strcmp(path, "/") == 0) return root_cluster;
    
    char filename[256];
    unsigned int parent_cluster = fat32_find_dir_cluster(path, NULL, filename);
    if (parent_cluster == 0xFFFFFFFF) return 0xFFFFFFFF;
    
    char formatted_name[11];
    format_83_name(filename, formatted_name);
    
    unsigned char sector[512];
    unsigned int cluster = parent_cluster;
    
    while (cluster < 0x0FFFFFF8) {
        unsigned int first_sector_of_cluster = data_start + (cluster - 2) * bpb.sectors_per_cluster;
        for (int i = 0; i < bpb.sectors_per_cluster; i++) {
            if (block_read_sector(first_sector_of_cluster + i, sector) < 0) return 0xFFFFFFFF;
            struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
            for (unsigned int j = 0; j < 512 / sizeof(struct fat32_dir_entry); j++) {
                if (dir[j].name[0] == 0x00) return 0xFFFFFFFF;
                if (dir[j].name[0] == (char)0xE5 || (dir[j].attributes & FAT_ATTR_LFN) == FAT_ATTR_LFN) continue;
                
                if (strncmp_83(dir[j].name, formatted_name) == 0) {
                    unsigned int target_cluster = ((unsigned int)dir[j].cluster_high << 16) | dir[j].cluster_low;
                    if (target_cluster == 0) return root_cluster;
                    return target_cluster;
                }
            }
        }
        cluster = fat32_get_next_cluster(cluster);
    }
    return 0xFFFFFFFF;
}

int fat32_is_dir(const char* path) {
    if (path[0] == '\0' || strcmp(path, "/") == 0) return 1;
    
    char filename[256];
    unsigned int dir_cluster = fat32_find_dir_cluster(path, NULL, filename);
    if (dir_cluster == 0xFFFFFFFF) return 0;
    
    struct fat32_dir_entry entry;
    if (fat32_find_entry_in_dir(dir_cluster, filename, &entry, NULL, NULL, NULL, NULL) == 0) {
        return (entry.attributes & FAT_ATTR_DIRECTORY) ? 1 : 0;
    }
    return 0;
}

int fat32_read_file_ex(const char* filename, unsigned char* buffer, size_t size, unsigned int offset) {
    char target_name[256];
    unsigned int cluster = fat32_find_dir_cluster(filename, NULL, target_name);
    if (cluster == 0xFFFFFFFF) return -1;
    
    struct fat32_dir_entry entry;
    if (fat32_find_entry_in_dir(cluster, target_name, &entry, NULL, NULL, NULL, NULL) == 0) {
        if (entry.attributes & FAT_ATTR_DIRECTORY) return -1;
        
        unsigned int file_cluster = ((unsigned int)entry.cluster_high << 16) | entry.cluster_low;
        unsigned int file_size = entry.size;
        
        if (offset >= file_size) return 0;
        unsigned int to_read = size;
        if (size > file_size - offset) to_read = file_size - offset;
        
        unsigned int bytes_read = 0;
        unsigned int current_pos = 0;
        unsigned char sector[512];
        
        while (file_cluster < 0x0FFFFFF8 && bytes_read < to_read) {
            unsigned int first_sector_of_cluster = data_start + (file_cluster - 2) * bpb.sectors_per_cluster;
            for (int i = 0; i < bpb.sectors_per_cluster && bytes_read < to_read; i++) {
                if (current_pos + 512 <= offset) {
                    current_pos += 512;
                    continue; // Skip this sector entirely
                }
                
                if (block_read_sector(first_sector_of_cluster + i, sector) < 0)
                    return bytes_read ? (int)bytes_read : -1;
                
                for (int k = 0; k < 512 && bytes_read < to_read; k++, current_pos++) {
                    if (current_pos >= offset) {
                        buffer[bytes_read++] = sector[k];
                    }
                }
            }
            file_cluster = fat32_get_next_cluster(file_cluster);
        }
        return bytes_read;
    }
    return -1;
}

int fat32_read_file(const char* filename, unsigned char* buffer) {
    int size = fat32_get_file_size(filename);
    if (size < 0) return -1;
    return fat32_read_file_ex(filename, buffer, size, 0);
}

int fat32_get_file_size(const char* filename) {
    char target_name[256];
    unsigned int cluster = fat32_find_dir_cluster(filename, NULL, target_name);
    if (cluster == 0xFFFFFFFF) return -1;
    
    struct fat32_dir_entry entry;
    if (fat32_find_entry_in_dir(cluster, target_name, &entry, NULL, NULL, NULL, NULL) == 0) {
        if (entry.attributes & FAT_ATTR_DIRECTORY) return -1;
        return entry.size;
    }
    return -1;
}

// A failed write of the short entry may still publish the cluster number.
#define FAT_PUBLISH_UNCERTAIN (-2)

static int fat32_allocate_dir_entries(unsigned int dir_cluster, struct fat32_dir_entry* entries, int count) {
    unsigned char sector[512];
    unsigned int cluster = dir_cluster;
    unsigned int prev_cluster = 0;
    
    int free_count = 0;

    unsigned int start_sector_idx = 0;
    unsigned int start_entry_idx = 0;
    
    while (cluster < 0x0FFFFFF8) {
        unsigned int first_sector_of_cluster = data_start + (cluster - 2) * bpb.sectors_per_cluster;
        for (int i = 0; i < bpb.sectors_per_cluster; i++) {
            if (block_read_sector(first_sector_of_cluster + i, sector) < 0) return -1;
            struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
            
            for (unsigned int j = 0; j < 512 / sizeof(struct fat32_dir_entry); j++) {
                if (dir[j].name[0] == 0x00 || dir[j].name[0] == (char)0xE5) {
                    if (free_count == 0) {
                        start_sector_idx = first_sector_of_cluster + i;
                        start_entry_idx = j;
                    }
                    free_count++;
                    
                    if (free_count == count) {
                        // Write the entries starting from start_cluster/sector/entry.

                        unsigned int c_sector_idx = start_sector_idx;
                        unsigned int c_entry_idx = start_entry_idx;
                        
                        for (int k = 0; k < count; k++) {
                            if (block_read_sector(c_sector_idx, sector) < 0) return -1;
                            struct fat32_dir_entry* w_dir = (struct fat32_dir_entry*)sector;
                            memcpy(&w_dir[c_entry_idx], &entries[k], sizeof(struct fat32_dir_entry));
                            if (block_write_sector(c_sector_idx, sector) < 0)
                                return k == count - 1 ? FAT_PUBLISH_UNCERTAIN : -1;
                            
                            c_entry_idx++;
                            if (c_entry_idx >= 512 / sizeof(struct fat32_dir_entry)) {
                                c_entry_idx = 0;
                                c_sector_idx++;
                                // If crossed cluster boundary, assume contiguous sectors within cluster for simplicity.
                                // A robust implementation should properly iterate through the cluster chain.
                            }
                        }
                        return 0;
                    }
                } else {
                    free_count = 0;
                }
            }
        }
        prev_cluster = cluster;
        cluster = fat32_get_next_cluster(cluster);
    }
    
    if (cluster == FAT_CHAIN_ERROR) return -1;
    // If the directory is full, allocate a new cluster.
    if (count > (int)(sizeof(sector) / sizeof(*entries))) return -1;
    unsigned int new_cluster = fat32_allocate_cluster(prev_cluster);
    if (new_cluster == 0) return -1;
    
    unsigned int first_sector_of_new_cluster = data_start + (new_cluster - 2) * bpb.sectors_per_cluster;
    if (block_read_sector(first_sector_of_new_cluster, sector) < 0) return -1;
    struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
    for (int k = 0; k < count; k++) {
        memcpy(&dir[k], &entries[k], sizeof(struct fat32_dir_entry));
    }
    if (block_write_sector(first_sector_of_new_cluster, sector) < 0) return FAT_PUBLISH_UNCERTAIN;
    
    return 0;
}

static int fat32_create_file_impl(const char* filename, unsigned char attr) {
    char target_name[256];
    unsigned int dir_cluster = fat32_find_dir_cluster(filename, NULL, target_name);
    if (dir_cluster == 0xFFFFFFFF) return -1;
    
    // A lookup error is not evidence that the name is available.
    if (fat32_find_entry_in_dir(dir_cluster, target_name, NULL, NULL, NULL, NULL, NULL)
            != FAT_NOT_FOUND) return -1;

    struct fat32_dir_entry main_entry;
    char formatted_name[11];
    format_83_name(target_name, formatted_name);
    memcpy(main_entry.name, formatted_name, 11);
    
    unsigned int file_cluster = (attr & FAT_ATTR_DIRECTORY) ? fat32_allocate_cluster(0) : 0;
    if ((attr & FAT_ATTR_DIRECTORY) && file_cluster == 0) return -1;

    int hours, minutes, seconds;
    int day, month, year;
    rtc_getTime(&hours, &minutes, &seconds);
    rtc_getDate(&day, &month, &year);

    unsigned short time = fat32_pack_time(hours, minutes, seconds);
    unsigned short date = fat32_pack_date(year, month, day);

    main_entry.attributes = attr;
    main_entry.reserved = 0;
    main_entry.creation_time_tenths = 0;
    main_entry.creation_time = time;
    main_entry.creation_date = date;
    main_entry.last_access_date = date;
    main_entry.cluster_high = (unsigned short)(file_cluster >> 16);
    main_entry.last_write_time = time;
    main_entry.last_write_date = date;
    main_entry.cluster_low = (unsigned short)(file_cluster & 0xFFFF);
    main_entry.size = 0;
    
    int name_len = strlen(target_name);
    int lfn_count = (name_len + 12) / 13; // 13 characters per LFN entry.
    
    struct fat32_dir_entry entries[32]; // Max LFN entries is ~20, plus 1 for main entry
    unsigned char chksum = fat32_lfn_checksum((unsigned char*)main_entry.name);
    
    for (int i = 0; i < lfn_count; i++) {
        struct fat32_lfn_entry* lfn = (struct fat32_lfn_entry*)&entries[lfn_count - 1 - i];
        int lfn_index = i;
        lfn->order = (lfn_index + 1) | (lfn_index == lfn_count - 1 ? 0x40 : 0x00);
        lfn->attributes = FAT_ATTR_LFN;
        lfn->type = 0;
        lfn->checksum = chksum;
        lfn->first_cluster = 0;
        
        int offset = lfn_index * 13;
        for (int k = 0; k < 5; k++) lfn->name1[k] = (offset + k < name_len) ? target_name[offset + k] : ((offset + k == name_len) ? 0x0000 : 0xFFFF);
        offset += 5;
        for (int k = 0; k < 6; k++) lfn->name2[k] = (offset + k < name_len) ? target_name[offset + k] : ((offset + k == name_len) ? 0x0000 : 0xFFFF);
        offset += 6;
        for (int k = 0; k < 2; k++) lfn->name3[k] = (offset + k < name_len) ? target_name[offset + k] : ((offset + k == name_len) ? 0x0000 : 0xFFFF);
    }
    
    entries[lfn_count] = main_entry;
    
    if (attr & FAT_ATTR_DIRECTORY) {
        // Initialize . and .. for the new directory.
        unsigned char sector[512];
        for(int i=0; i<512; i++) sector[i] = 0;
        
        struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
        

        format_83_name(".", (char*)dir[0].name);
        dir[0].attributes = FAT_ATTR_DIRECTORY;
        dir[0].cluster_high = file_cluster >> 16;
        dir[0].cluster_low = file_cluster & 0xFFFF;
        

        format_83_name("..", (char*)dir[1].name);
        dir[1].attributes = FAT_ATTR_DIRECTORY;
        dir[1].cluster_high = dir_cluster >> 16;
        dir[1].cluster_low = dir_cluster & 0xFFFF;
        
        unsigned int file_sector = data_start + (file_cluster - 2) * bpb.sectors_per_cluster;
        if (block_write_sector(file_sector, sector) < 0) {
            fat32_free_chain(file_cluster);
            return -1;
        }
    }

    int result = fat32_allocate_dir_entries(dir_cluster, entries, lfn_count + 1);
    if (result < 0 && result != FAT_PUBLISH_UNCERTAIN && file_cluster)
        fat32_free_chain(file_cluster);
    return result < 0 ? -1 : 0;
}

static int fat32_write_file_ex_impl(const char* filename, const unsigned char* buffer,
                                    unsigned int size, unsigned int offset) {
    if (!size) return 0;
    char name[256];
    unsigned int folder = fat32_find_dir_cluster(filename, NULL, name);
    if (folder == 0xFFFFFFFF) return -1;

    struct fat32_dir_entry entry;
    unsigned int entry_sector, entry_index;
    if (fat32_find_entry_in_dir(folder, name, &entry, &entry_sector, &entry_index, NULL, NULL) < 0 ||
        (entry.attributes & FAT_ATTR_DIRECTORY)) return -1;

    unsigned int first = ((unsigned int)entry.cluster_high << 16) | entry.cluster_low;
    unsigned int current = first;
    unsigned int previous = 0;
    unsigned int cluster_bytes = 512u * bpb.sectors_per_cluster;
    unsigned int position = offset < entry.size ? offset : entry.size;
    unsigned int cluster_start = 0;
    while (cluster_start + cluster_bytes <= position && current >= 2 && current < 0x0FFFFFF8) {
        previous = current;
        current = fat32_get_next_cluster(current);
        cluster_start += cluster_bytes;
    }
    if (current == FAT_CHAIN_ERROR) return -1;

    unsigned int written = 0;
    unsigned int added = 0, old_tail = 0;
    unsigned char sector[512];
    while (written < size) {
        if (current == FAT_CHAIN_ERROR) break;
        if (current < 2 || current >= 0x0FFFFFF8) {
            current = fat32_allocate_cluster(previous);
            if (!current) break;
            if (!added) {
                added = current;
                old_tail = previous;
            }
            if (!first) first = current;
        }

        unsigned int within_cluster = position - cluster_start;
        unsigned int sector_index = data_start + (current - 2) * bpb.sectors_per_cluster
                                    + within_cluster / 512;
        unsigned int within_sector = within_cluster % 512;
        unsigned int count = 512 - within_sector;
        unsigned int remaining = position < offset ? offset - position : size - written;
        if (count > remaining) count = remaining;
        if ((within_sector || count != 512) && block_read_sector(sector_index, sector) < 0) break;
        if (position < offset) memset(sector + within_sector, 0, count);
        else memcpy(sector + within_sector, buffer + written, count);
        if (block_write_sector(sector_index, sector) < 0) break;
        if (position >= offset) written += count;
        position += count;

        if (position - cluster_start == cluster_bytes) {
            previous = current;
            current = fat32_get_next_cluster(current);
            cluster_start += cluster_bytes;
        }
    }

    if ((written && offset + written > entry.size) || first != (((unsigned int)entry.cluster_high << 16) | entry.cluster_low)) {
        if (block_read_sector(entry_sector, sector) < 0) return -1;
        struct fat32_dir_entry* updated = (struct fat32_dir_entry*)sector + entry_index;
        updated->cluster_high = first >> 16;
        updated->cluster_low = first & 0xFFFF;
        if (written && offset + written > entry.size) updated->size = offset + written;
        if (block_write_sector(entry_sector, sector) < 0) {
            // A failed flush can still leave the directory entry updated.
            // Reclaim the tail only after confirming the old entry is visible.
            if (added && block_read_sector(entry_sector, sector) == 0 &&
                updated->size == entry.size && updated->cluster_high == entry.cluster_high &&
                updated->cluster_low == entry.cluster_low &&
                (!old_tail || fat32_write_fat_entry(old_tail, 0x0FFFFFFF) == 0))
                fat32_free_chain(added);
            return -1;
        }
    }
    return written ? (int)written : -1;
}

static int fat32_delete_file_impl(const char* filename) {
    char target_name[256];
    unsigned int cluster = fat32_find_dir_cluster(filename, NULL, target_name);
    if (cluster == 0xFFFFFFFF) return -1;

    struct fat32_dir_entry entry;
    struct fat32_lfn_location locations[FAT32_LFN_MAX];
    unsigned int sector_idx, entry_idx, count;
    if (fat32_find_entry_in_dir(cluster, target_name, &entry, &sector_idx,
                               &entry_idx, locations, &count) < 0) return -1;

    unsigned char sector[512];
    if (block_read_sector(sector_idx, sector) < 0) return -1;
    struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
    dir[entry_idx].name[0] = (char)0xe5;
    while (count && locations[count - 1].sector == sector_idx)
        dir[locations[--count].index].name[0] = (char)0xe5;
    if (block_write_sector(sector_idx, sector) < 0) return -1;

    // The short entry is gone before we release clusters or remove an LFN
    // stored in preceding directory sectors.
    unsigned int first = ((unsigned int)entry.cluster_high << 16) | entry.cluster_low;
    int result = fat32_free_chain(first);
    while (count) {
        sector_idx = locations[count - 1].sector;
        if (block_read_sector(sector_idx, sector) < 0) return -1;
        do {
            dir[locations[--count].index].name[0] = (char)0xe5;
        } while (count && locations[count - 1].sector == sector_idx);
        if (block_write_sector(sector_idx, sector) < 0) return -1;
    }
    return result;
}

int fat32_create_file(const char* filename, unsigned char attr) {
    return finish_free_change(fat32_create_file_impl(filename, attr));
}

int fat32_write_file_ex(const char* filename, const unsigned char* buffer,
                        unsigned int size, unsigned int offset) {
    return finish_free_change(fat32_write_file_ex_impl(filename, buffer, size, offset));
}

int fat32_delete_file(const char* filename) {
    return finish_free_change(fat32_delete_file_impl(filename));
}

int fat32_list_dir(const char* path, char* output, unsigned int output_size, int detailed) {
    unsigned int cluster = fat32_get_cluster_for_path(path);
    if (cluster == 0xFFFFFFFF) return -1;
    
    unsigned char sector[512];
    unsigned int out_len = 0;
    output[0] = '\0';
    
    char lfn_buf[256];
    int lfn_active = 0;
    unsigned char expected_checksum = 0;
    
    while (cluster < 0x0FFFFFF8) {
        unsigned int first_sector_of_cluster = data_start + (cluster - 2) * bpb.sectors_per_cluster;
        for (int i = 0; i < bpb.sectors_per_cluster; i++) {
            if (block_read_sector(first_sector_of_cluster + i, sector) < 0) return -1;
            struct fat32_dir_entry* dir = (struct fat32_dir_entry*)sector;
            for (unsigned int j = 0; j < 512 / sizeof(struct fat32_dir_entry); j++) {
                if (dir[j].name[0] == 0x00) return 0;
                if (dir[j].name[0] == (char)0xE5) {
                    lfn_active = 0;
                    continue;
                }
                
                if (dir[j].attributes == FAT_ATTR_LFN) {
                    struct fat32_lfn_entry* lfn = (struct fat32_lfn_entry*)&dir[j];
                    if (lfn->order & 0x40) {
                        for(int k=0; k<256; k++) lfn_buf[k] = 0;
                        lfn_active = 1;
                        expected_checksum = lfn->checksum;
                    }
                    if (lfn_active && lfn->checksum == expected_checksum) {
                        int index = (lfn->order & 0x3F) - 1;
                        int offset = index * 13;
                        if (offset >= 0 && offset < 242) {
                            lfn_buf[offset+0] = lfn->name1[0] & 0xFF;
                            lfn_buf[offset+1] = lfn->name1[1] & 0xFF;
                            lfn_buf[offset+2] = lfn->name1[2] & 0xFF;
                            lfn_buf[offset+3] = lfn->name1[3] & 0xFF;
                            lfn_buf[offset+4] = lfn->name1[4] & 0xFF;
                            lfn_buf[offset+5] = lfn->name2[0] & 0xFF;
                            lfn_buf[offset+6] = lfn->name2[1] & 0xFF;
                            lfn_buf[offset+7] = lfn->name2[2] & 0xFF;
                            lfn_buf[offset+8] = lfn->name2[3] & 0xFF;
                            lfn_buf[offset+9] = lfn->name2[4] & 0xFF;
                            lfn_buf[offset+10]= lfn->name2[5] & 0xFF;
                            lfn_buf[offset+11]= lfn->name3[0] & 0xFF;
                            lfn_buf[offset+12]= lfn->name3[1] & 0xFF;
                        }
                    }
                    continue;
                }
                
                char name[256];
                int n = 0;
                
                if (lfn_active && fat32_lfn_checksum((unsigned char*)dir[j].name) == expected_checksum) {
                    strcpy(name, lfn_buf);
                    n = strlen(name);
                } else {
                    for (int k = 0; k < 8 && dir[j].name[k] != ' '; k++) {
                        char c = dir[j].name[k];
                        if (c >= 'A' && c <= 'Z') c += 32;
                        name[n++] = c;
                    }
                    if (dir[j].name[8] != ' ') {
                        name[n++] = '.';
                        for (int k = 8; k < 11 && dir[j].name[k] != ' '; k++) {
                            char c = dir[j].name[k];
                            if (c >= 'A' && c <= 'Z') c += 32;
                            name[n++] = c;
                        }
                    }
                    name[n] = '\0';
                }
                lfn_active = 0;
                
                if (detailed) {
                    int year = ((dir[j].last_write_date >> 9) & 0x7F) + 1980;
                    int month = (dir[j].last_write_date >> 5) & 0x0F;
                    int day = dir[j].last_write_date & 0x1F;
                    int hours = (dir[j].last_write_time >> 11) & 0x1F;
                    int minutes = (dir[j].last_write_time >> 5) & 0x3F;
                    
                    if (year < 1980 || year > 2100) year = 1980;
                    if (month < 1 || month > 12) month = 1;
                    if (day < 1 || day > 31) day = 1;
                    
                    char entry_buf[512];
                    
                    // Manual padding since our sprintf does not support %02d.
                    char y_str[8], m_str[4], d_str[4], h_str[4], min_str[4], sz_str[16];
                    

                    int ty = year, i = 3;
                    y_str[4] = 0;
                    while(i >= 0) { y_str[i--] = '0' + (ty % 10); ty /= 10; }
                    

                    m_str[0] = '0' + (month / 10); m_str[1] = '0' + (month % 10); m_str[2] = 0;
                    

                    d_str[0] = '0' + (day / 10); d_str[1] = '0' + (day % 10); d_str[2] = 0;
                    

                    h_str[0] = '0' + (hours / 10); h_str[1] = '0' + (hours % 10); h_str[2] = 0;
                    

                    min_str[0] = '0' + (minutes / 10); min_str[1] = '0' + (minutes % 10); min_str[2] = 0;
                    
                    // Size (simple implementation uses %d with spaces).
                    sprintf(sz_str, "%d", dir[j].size);
                    
                    sprintf(entry_buf, "%s-%s-%s %s:%s  %s  %s%s\n", 
                            y_str, m_str, d_str, h_str, min_str, 
                            sz_str, 
                            name, 
                            (dir[j].attributes & FAT_ATTR_DIRECTORY) ? "/" : "");
                    
                    if (out_len + strlen(entry_buf) < output_size) {
                        strcat(output, entry_buf);
                        out_len += strlen(entry_buf);
                    }
                } else {
                    if (out_len + n + (out_len != 0) + ((dir[j].attributes & FAT_ATTR_DIRECTORY) != 0) < output_size) {
                        if (out_len > 0) {
                            output[out_len++] = ' ';
                            output[out_len] = '\0';
                        }
                        strcat(output, name);
                        if (dir[j].attributes & FAT_ATTR_DIRECTORY) {
                            strcat(output, "/");
                            out_len++;
                        }
                        out_len += n;
                    }
                }
            }
        }
        cluster = fat32_get_next_cluster(cluster);
    }
    return cluster == FAT_CHAIN_ERROR ? -1 : 0;
}
