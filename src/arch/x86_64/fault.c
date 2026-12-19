#include "memory/paging.h"
#include "drivers/serial/serial.h"

struct gate {
    uint16_t offset_low, selector;
    uint8_t ist, flags;
    uint16_t offset_middle;
    uint32_t offset_high, reserved;
} __attribute__((packed));

static struct gate idt[256] __attribute__((aligned(16)));
extern void page_fault_entry(void);

void install_page_fault_handler(void) {
    uintptr_t handler = (uintptr_t)page_fault_entry;
    idt[14] = (struct gate){
        .offset_low = handler, .selector = 8, .flags = 0x8e,
        .offset_middle = handler >> 16, .offset_high = handler >> 32,
    };
    struct {
        uint16_t limit;
        uintptr_t base;
    } __attribute__((packed)) descriptor = {sizeof(idt) - 1, (uintptr_t)idt};
    asm volatile("lidt %0" :: "m"(descriptor) : "memory");
}

struct fault_frame {
    uintptr_t error, rip, cs;
};

void page_fault_handler(uintptr_t address, struct fault_frame* frame) {
    if ((frame->error & ~4ul) == 3 && resolve_write_fault(address) == 0) return;
    if (frame->cs == 8 && recover_test_fault(address, frame->rip, frame->error)) {
        extern void probe_recovered(void);
        frame->rip = (uintptr_t)probe_recovered;
        return;
    }
    serial_write("entire: unhandled x86_64 page fault\n");
    outb(0xf4, 0x11);
    for (;;) asm volatile("cli; hlt");
}
