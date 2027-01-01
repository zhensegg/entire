#include "kernel/services.h"
#include "kernel/kernel.h"
#include "drivers/serial/serial.h"
#include "task.h"
#include "drivers/vga/vga.h"
#include "drivers/ata/ata.h"
#include "drivers/block/block.h"
#include "drivers/nvme/probe.h"
#include "drivers/nvme/nvme.h"
#include "drivers/keyboard/keyboard.h"
#include "drivers/rtc/rtc.h"
#include "kernel/gfx/fb.h"
#include "kernel/net/net.h"
#include "kernel/uring.h"
#include "lib/lib.h"

#define EFER_MSR 0xc0000080u
#define EFER_LMA (1u << 10)

// Only an omitted selector defaults to ATA. A typo or an ambiguous boot
// command must never direct writes to the wrong device.
static const struct block_device* boot_disk(const char* args) {
    const struct block_device* (*init)(void) = NULL;
    while (*args) {
        while (*args == ' ' || *args == '\t') args++;
        const char* start = args;
        while (*args && *args != ' ' && *args != '\t') args++;
        size_t length = args - start;
        if (length < 5 || strncmp(start, "disk=", 5)) continue;
        if (init) return NULL;
        if (length == 9 && !strncmp(start + 5, "nvme", 4)) init = nvme_init;
        else if (length == 8 && !strncmp(start + 5, "ata", 3)) init = ata_init;
        else return NULL;
    }
    return init ? init() : ata_init();
}

static void disk_worker(void* arg) {
    (void)arg;
    uring_disk_worker();
}

// The x86-64 idle task runs only when no other task is runnable. Poll in a
// separate scheduled task so CPU-bound user processes cannot starve I/O.
static void poll_worker(void* arg) {
    (void)arg;
    for (;;) {
        services_watchdog();
        net_update();
        uring_poll();
        sleep(10);
    }
}

void OSmain(unsigned int magic, unsigned int addr) {
    _Static_assert(sizeof(void*) == 8, "Expected the x86-64 ABI");
    serial_init();

    unsigned int low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(EFER_MSR));
    if (magic != MULTIBOOT_BOOTLOADER_MAGIC || !addr || !(low & EFER_LMA)) {
        serial_write("entire: invalid x86_64 boot state\n");
        outb(0xf4, 0x11);
        return;
    }

    serial_write("entire: x86_64 long mode active\n");
    // Some CPUs only advertise SYSCALL once long mode is active.
    unsigned int features;
    asm volatile("cpuid" : "=d"(features), "=a"(low) : "a"(0x80000001u) : "rbx", "rcx");
    if (!(features & (1u << 11))) {
        serial_write("entire: CPU lacks SYSCALL/SYSRET support\n");
        outb(0xf4, 0x11);
        return;
    }
    struct multiboot_info* info = (void*)(uintptr_t)addr;
    memory_init(info);
    // The bootloader's command line is no longer mapped after paging_init.
    char cmdline[1024] = {0};
    if (memory_get_free() && (info->flags & 4)) {
        const char* args = (const char*)(uintptr_t)info->cmdline;
        if (strnlen(args, sizeof(cmdline)) == sizeof(cmdline)) {
            serial_write("entire: boot arguments too long\n");
            outb(0xf4, 0x11);
            return;
        }
        strcpy(cmdline, args);
    }
    int test = has_boot_option(cmdline, "longmode");
    prepare_ap();
    interrupts_init();
    if (!paging_init()) {
        serial_write("entire: memory initialization failed\n");
        outb(0xf4, 0x11);
        return;
    }
    serial_write("entire: x86_64 paging active\n");
    if (test && !memory_tests()) {
        outb(0xf4, 0x11);
        return;
    }
    if (!tasking_init()) {
        serial_write("entire: task initialization failed\n");
        outb(0xf4, 0x11);
        return;
    }
    serial_write("entire: x86_64 scheduler online\n");
    if (!smp_init()) {
        serial_write("entire: SMP startup failed\n");
        outb(0xf4, 0x11);
        return;
    }
    if (test && !task_tests()) {
        outb(0xf4, 0x11);
        return;
    }
    vga_init();
    if (fb_init()) vga_enable_framebuffer();
    if (has_boot_option(cmdline, "nvmeprobe")) {
        struct nvme_pci_device controller;
        int found = nvme_probe(&controller) == 0;
        serial_write(found ? "NVME_PCI_OK\n" : "NVME_PCI_MISSING\n");
        outb(0xf4, found ? 0x10 : 0x11);
        return;
    }
    const struct block_device* disk = boot_disk(cmdline);
    if (block_bind(disk) < 0) {
        serial_write("entire: cannot bind boot disk\n");
        outb(0xf4, 0x11);
        return;
    }
    serial_write("entire: block=");
    serial_write(disk->name);
    serial_write("\n");
    if (fs_init() < 0) {
        serial_write("entire: root mount failed\n");
        outb(0xf4, 0x11);
        return;
    }
    keyboard_init();
    irq_register_handler(1, keyboard_handler_main);
    irq_enable(1);
    rtc_init();
    for (int fd = 0; fd < 3; fd++) {
        if (fs_open("/dev/tty0") != fd) {
            serial_write("entire: console initialization failed\n");
            outb(0xf4, 0x11);
            return;
        }
    }
    if (!create_task(disk_worker, NULL, NULL) || !create_task(poll_worker, NULL, NULL)) {
        serial_write("entire: I/O worker creation failed\n");
        outb(0xf4, 0x11);
        return;
    }
    serial_write("entire: filesystem ready\n");
    start_userspace(cmdline);
}
