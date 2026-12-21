#ifndef ENTIRE_JBD2_H
#define ENTIRE_JBD2_H

#include "kernel/stddef.h"

#define EXT4_BLOCK 4096u
#define EXT4_RECOVER 4u

// One internal, contiguous journal. The VFS disk lock covers the entire
// operation, including all reads, transaction edits and the final checkpoint.
int jbd_mount(uint32_t blocks, uint32_t first, uint32_t length, const uint8_t* uuid, int dirty);
int jbd_read(uint32_t block, void* buffer);
void* jbd_edit(uint32_t block);
int jbd_finish(int result);
int jbd_reserved(uint32_t block, uint32_t length);

#endif
