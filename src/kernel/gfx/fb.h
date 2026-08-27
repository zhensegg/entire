#ifndef FB_H
#define FB_H

#include "../kernel.h"
#include "../../memory/paging.h"

// Linear framebuffer over the QEMU/Bochs DISPI interface (-vga std).
// Mode is set from protected mode through ports 0x1CE/0x1CF; the physical
// address comes from the PCI BAR of the 1234:1111 display device.
#define FB_MAX_BYTES FB_VIRT_SIZE

// Returns 1 on success (mode set, framebuffer mapped, vga console switched).
int fb_init(void);

unsigned int fb_width(void);
unsigned int fb_height(void);
unsigned int fb_pitch(void);
unsigned int* fb_virt(void);
int fb_is_active(void);

void fb_fill_rect(unsigned int x, unsigned int y, unsigned int w, unsigned int h, unsigned int color);
void fb_copy_rows_up(unsigned int row_bytes);          // scroll helper
void fb_clear(unsigned int color);

#endif
