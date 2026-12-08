#include "fb.h"
#include "../kernel.h"
#include "../gdt.h"
#include "../../memory/paging.h"
#include "../../memory/memory.h"
#include "../../drivers/vga/vga.h"
#include "../../drivers/serial/serial.h"

// Bochs VBE DISPI port interface.
#define VBE_DISPI_IOPORT_INDEX 0x01CE
#define VBE_DISPI_IOPORT_DATA  0x01CF
#define VBE_DISPI_INDEX_ID     0x0
#define VBE_DISPI_INDEX_XRES   0x1
#define VBE_DISPI_INDEX_YRES   0x2
#define VBE_DISPI_INDEX_BPP    0x3
#define VBE_DISPI_INDEX_ENABLE 0x4
#define VBE_DISPI_INDEX_BANK   0x5
#define VBE_DISPI_INDEX_VIRT_WIDTH 0x6
#define VBE_DISPI_INDEX_VIRT_HEIGHT 0x7
#define VBE_DISPI_INDEX_X_OFFSET  0x8
#define VBE_DISPI_INDEX_Y_OFFSET  0x9
#define VBE_DISPI_DISABLED 0x00
#define VBE_DISPI_ENABLED  0x01
#define VBE_DISPI_LFB_ENABLED 0x40
#define VBE_DISPI_NOCLEARMEM  0x80

static unsigned int fb_w = 0, fb_h = 0, fb_pitch_val = 0;
static unsigned int* fb_vaddr = (unsigned int*)0;
static unsigned int fb_phys = 0;
static int fb_active = 0;

static inline void outl_port(unsigned short port, unsigned int val) {
    asm volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline unsigned int inl_port(unsigned short port) {
    unsigned int ret;
    asm volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void bga_write(unsigned short idx, unsigned short val) {
    outw(VBE_DISPI_IOPORT_INDEX, idx);
    outw(VBE_DISPI_IOPORT_DATA, val);
}
static inline unsigned short bga_read(unsigned short idx) {
    outw(VBE_DISPI_IOPORT_INDEX, idx);
    return inw(VBE_DISPI_IOPORT_DATA);
}
static inline unsigned int bga_read_id(void) {
    return bga_read(VBE_DISPI_INDEX_ID);
}

static unsigned int pci_read_bar0_bochs(void) {
    for (unsigned int dev = 0; dev < 32; dev++) {
        unsigned int addr = 0x80000000u | (0u << 16) | (dev << 11) | (0u << 8) | 0x00u;
        outl_port(0xCF8, addr);
        unsigned int id = inl_port(0xCFC);
        unsigned short vendor = id & 0xFFFF;
        unsigned short device = (id >> 16) & 0xFFFF;
        if (vendor == 0x1234 && device == 0x1111) {
            unsigned int bar_addr = 0x80000000u | (0u << 16) | (dev << 11) | (0u << 8) | 0x10u;
            outl_port(0xCF8, bar_addr);
            unsigned int bar = inl_port(0xCFC) & 0xFFFFFFF0u;
            if (bar != 0 && bar != 0xFFFFFFF0u) return bar;
        }
    }
    return 0xE0000000u;
}

static int bga_try_mode(unsigned int w, unsigned int h, unsigned int bpp) {
    bga_write(VBE_DISPI_INDEX_VIRT_WIDTH, (unsigned short)w);
    bga_write(VBE_DISPI_INDEX_BPP, (unsigned short)bpp);
    bga_write(VBE_DISPI_INDEX_XRES, (unsigned short)w);
    bga_write(VBE_DISPI_INDEX_YRES, (unsigned short)h);
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
    unsigned short rx = bga_read(VBE_DISPI_INDEX_XRES);
    unsigned short ry = bga_read(VBE_DISPI_INDEX_YRES);
    unsigned short rb = bga_read(VBE_DISPI_INDEX_BPP);
    serial_write("fb: requested ");
    for (int sh = 12; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(w >> sh) & 0xF]);
    outb(0x3F8, 'x');
    for (int sh = 12; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(h >> sh) & 0xF]);
    serial_write(" got ");
    for (int sh = 12; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(rx >> sh) & 0xF]);
    outb(0x3F8, 'x');
    for (int sh = 12; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(ry >> sh) & 0xF]);
    serial_write(" bpp ");
    outb(0x3F8, '0' + rb / 10); outb(0x3F8, '0' + rb % 10);
    outb(0x3F8, '\n');
    return (rx == w && ry == h && rb == bpp) ? 1 : 0;
}

int fb_init(void) {
    unsigned short id = (unsigned short)bga_read_id();
    serial_write("fb: DISPI id=");
    for (int sh = 12; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(id >> sh) & 0xF]);
    serial_write(" (expect B0C0..B0C5)\n");

    if (id < 0xB0C0 || id > 0xB0C5) {
        serial_write("fb: no Bochs DISPI, keeping VGA text mode\n");
        return 0;
    }

    // Lower resolution keeps the console text readable: the QEMU window is
    // zoom-to-fit onto the host screen, so 1280x720 renders ~2x bigger glyphs
    // than 2560x1440 with the same 16x32 font.
    const unsigned int W = 1280, H = 720;
    const unsigned int FALLBACK_W = 1024, FALLBACK_H = 768;
    const unsigned int BPP = 32;

    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);

    int ok = bga_try_mode(W, H, BPP);
    if (!ok) {
        serial_write("fb: 1280x720 rejected, trying 1024x768 fallback\n");
        bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
        ok = bga_try_mode(FALLBACK_W, FALLBACK_H, BPP);
        if (!ok) {
            serial_write("fb: fallback rejected, keeping text mode\n");
            bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
            return 0;
        }
    }

    fb_w = bga_read(VBE_DISPI_INDEX_XRES);
    fb_h = bga_read(VBE_DISPI_INDEX_YRES);
    fb_pitch_val = fb_w * (BPP / 8);

    fb_phys = pci_read_bar0_bochs();
    serial_write("fb: phys base ");
    for (int sh = 28; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(fb_phys >> sh) & 0xF]);
    serial_write(" pitch ");
    for (int sh = 16; sh >= 0; sh -= 4) outb(0x3F8, "0123456789abcdef"[(fb_pitch_val >> sh) & 0xF]);
    outb(0x3F8, '\n');

    unsigned int pages = (fb_pitch_val * fb_h + 4095) / 4096;
    extern unsigned int* kernel_page_dir;
    for (unsigned int i = 0; i < pages; i++) {
        unsigned int phys = fb_phys + i * 4096;
        unsigned int virt = FB_VIRT_BASE + i * 4096;
        vmm_map_page_ex(kernel_page_dir, virt, phys, PAGE_PRESENT | PAGE_WRITE);
    }
    fb_vaddr = (unsigned int*)FB_VIRT_BASE;
    fb_active = 1;

    fb_clear(0x101216);

    serial_write("fb: active\n");
    return 1;
}

unsigned int fb_width(void) { return fb_w; }
unsigned int fb_height(void) { return fb_h; }
unsigned int fb_pitch(void) { return fb_pitch_val; }
unsigned int* fb_virt(void) { return fb_vaddr; }
int fb_is_active(void) { return fb_active; }

void fb_fill_rect(unsigned int x, unsigned int y, unsigned int w, unsigned int h, unsigned int color) {
    if (!fb_active) return;
    if (x >= fb_w || y >= fb_h) return;
    if (x + w > fb_w) w = fb_w - x;
    if (y + h > fb_h) h = fb_h - y;
    for (unsigned int yy = 0; yy < h; yy++) {
        unsigned int* row = (unsigned int*)((unsigned char*)fb_vaddr + (y + yy) * fb_pitch_val);
        for (unsigned int xx = 0; xx < w; xx++) row[x + xx] = color;
    }
}

void fb_copy_rows_up(unsigned int row_bytes) {
    if (!fb_active) return;
    unsigned int total = fb_h * fb_pitch_val;
    unsigned char* base = (unsigned char*)fb_vaddr;
    extern void* memmove(void* dest, const void* src, size_t n);
    memmove(base, base + row_bytes, total - row_bytes);
}

void fb_clear(unsigned int color) {
    if (!fb_active) return;
    fb_fill_rect(0, 0, fb_w, fb_h, color);
}
