#include "task.h"
#include "drivers/serial/serial.h"

struct gate {
    uint16_t offset_low, selector;
    uint8_t ist, flags;
    uint16_t offset_middle;
    uint32_t offset_high, reserved;
} __attribute__((packed));

struct descriptor {
    uint16_t limit;
    uintptr_t base;
} __attribute__((packed));

struct task_state_segment {
    uint32_t reserved;
    uintptr_t rsp[3];
    uint64_t reserved2;
    uintptr_t ist[7];
    uint64_t reserved3;
    uint16_t reserved4, iomap;
} __attribute__((packed));

_Static_assert(sizeof(struct task_state_segment) == 104, "Long-mode TSS size");
static struct task_state_segment tss __attribute__((aligned(16)));
static unsigned char emergency_stacks[3][2 * PAGE_SIZE] __attribute__((aligned(16)));
static struct gate idt[256] __attribute__((aligned(16)));
extern const uintptr_t interrupt_vectors[256];
extern volatile unsigned int timer_ticks;

void set_kernel_stack(uintptr_t top) {
    tss.rsp[0] = top;
}

uintptr_t kernel_stack_top(void) {
    return tss.rsp[0];
}

static void install_tss(void) {
    // Match the boot selectors. LTR sets the busy bit in this writable GDT.
    static uint64_t gdt[7] = {
        0, 0x00af9b000000ffff, 0x00cf93000000ffff, 0, 0,
        [USER_CS >> 3] = 0x00affb000000ffff,
        [USER_SS >> 3] = 0x00cff3000000ffff,
    };
    set_kernel_stack((uintptr_t)&stack_top);
    tss.iomap = sizeof(tss);
    for (int i = 0; i < 3; i++)
        tss.ist[i] = (uintptr_t)emergency_stacks[i] + sizeof(emergency_stacks[i]);

    uintptr_t base = (uintptr_t)&tss;
    gdt[3] = (sizeof(tss) - 1) | ((base & 0xffffff) << 16) |
             (0x89ul << 40) | ((base & 0xff000000) << 32);
    gdt[4] = base >> 32;
    struct descriptor gdtr = {sizeof(gdt) - 1, (uintptr_t)gdt};
    asm volatile("lgdt %0; ltr %1" :: "m"(gdtr), "r"((uint16_t)0x18) : "memory");
}

void interrupts_init(void) {
    install_tss();
    for (int i = 0; i < 256; i++) {
        uintptr_t handler = interrupt_vectors[i];
        idt[i] = (struct gate){
            .offset_low = handler, .selector = 8, .flags = 0x8e,
            .offset_middle = handler >> 16, .offset_high = handler >> 32,
        };
    }
    idt[128].flags = 0xee; // DPL 3, interrupt gate
    idt[8].ist = 1;    // Double fault, including kernel stack overflow
    idt[2].ist = 2;    // NMI
    idt[18].ist = 3;   // Machine check
    struct descriptor idtr = {sizeof(idt) - 1, (uintptr_t)idt};
    asm volatile("lidt %0" :: "m"(idtr) : "memory");
    pic_remap();
}

static void print_hex(uintptr_t value) {
    for (int shift = 60; shift >= 0; shift -= 4)
        serial_putc("0123456789abcdef"[(value >> shift) & 15]);
}

struct interrupt_frame* interrupt_dispatch(struct interrupt_frame* frame) {
    unsigned int vector = frame->vector;
    int hardware = vector >= 32 && vector < 48;
    if (hardware) {
        if (vector == 32) timer_ticks++;
        irq_handler_c(vector - 32, frame);
    }
    if (frame->cs == USER_CS && !idt[vector].ist && current_task->signal)
        process_exit(128 + current_task->signal);
    // Reject invalid user return addresses before IRETQ faults in Ring 0.
    if (frame->cs == USER_CS && !idt[vector].ist &&
        (frame->rsp >= USER_STACK_TOP || frame->rip >= USER_STACK_TOP)) process_exit(139);
    if (vector == 32 || vector == 129) return schedule(frame);
    if (hardware) return frame;
    if (vector == 128 && frame->cs == USER_CS) {
        syscall_dispatch(frame);
        return frame;
    }
    if (vector == 14) {
        uintptr_t address;
        asm volatile("mov %%cr2, %0" : "=r"(address));
        if ((frame->error & ~4ul) == 3 && resolve_write_fault(address) == 0) return frame;
        if (frame->cs == 8 && recover_test_fault(address, frame->rip, frame->error)) {
            extern void probe_recovered(void);
            frame->rip = (uintptr_t)probe_recovered;
            return frame;
        }
        if (frame->cs == USER_CS) process_exit(139);
        serial_write("CR2=");
        print_hex(address);
    }
    if (frame->cs == USER_CS && !idt[vector].ist) {
        if (vector == 6) process_exit(132); // SIGILL
        if (vector == 0 || vector == 16 || vector == 19) process_exit(136); // SIGFPE
        if (vector == 1 || vector == 3) process_exit(133); // SIGTRAP
        process_exit(139); // SIGSEGV
    }
    serial_write(" unhandled interrupt vector=");
    print_hex(vector);
    serial_write(" error=");
    print_hex(frame->error);
    serial_write(" RIP=");
    print_hex(frame->rip);
    serial_write("\n");
    outb(0xf4, 0x11);
    for (;;) asm volatile("cli; hlt");
}
