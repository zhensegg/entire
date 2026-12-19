#include "kernel.h"
#include "../drivers/vga/vga.h"
#include "../drivers/keyboard/keyboard.h"
#include "../drivers/rtc/rtc.h"
#include "../memory/memory.h"
#include "../fs/fs.h"
#include "../memory/paging.h"
#include "../drivers/pit/pit.h"
#include "task.h"

#include "gdt.h"
#include "../drivers/ata/ata.h"
#include "../drivers/serial/serial.h"
#include "gfx/fb.h"

void OSmain(unsigned int magic, unsigned int addr) {
    vga_init();
    serial_init();
    serial_write("entire: serial console online\n");
    
    struct multiboot_info* mbi = (struct multiboot_info*)addr;
    if (magic != MULTIBOOT_BOOTLOADER_MAGIC) {
        vga_print("Invalid multiboot magic!\n");
        mbi = NULL;
    }
    
    const char* cmdline = mbi && (mbi->flags & (1 << 2))
        ? (const char*)mbi->cmdline : NULL;

    gdt_init();
    asm volatile("sti" ::: "memory");
    memory_init(mbi);
    paging_init();
    gdt_install_double_fault_handler(pmm_physical(kernel_page_dir));
    serial_write("entire: paging enabled\n");
    if (fb_init()) {
        vga_enable_framebuffer();
        serial_write("entire: framebuffer console active\n");
    }
    
    ata_init();
    fs_init();
    serial_write("entire: filesystem ready\n");
    
    keyboard_init();
    rtc_init();
    
    tasking_init();
    pit_init(PIT_TICKS_PER_SECOND);
    irq_enable(0); // Unmask IRQ0: hardware preemption at 100 Hz.
    serial_write("entire: tasking and timer ready\n");
    
    start_userspace(cmdline);
}
