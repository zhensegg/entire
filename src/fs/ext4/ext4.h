#ifndef ENTIRE_EXT4_H
#define ENTIRE_EXT4_H

#include "../fs.h"

int ext4_init(void);
void ext4_reap_closed(void);
extern struct fs_driver ext4_fs_driver;
#endif
