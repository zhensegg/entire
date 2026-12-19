#include "kernel/kernel.h"
#include "drivers/serial/serial.h"

#define EFER_MSR 0xc0000080u
#define EFER_LMA (1u << 10)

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
    // The smoke test attaches isa-debug-exit. A normal boot halts on return.
    outb(0xf4, 0x10);
}
