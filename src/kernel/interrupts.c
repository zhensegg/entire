#include "kernel.h"
#include "task.h"
#include "../drivers/serial/serial.h"
#include "../drivers/vga/vga.h"

enum {
    DIVIDE_ERROR_VECTOR = 0,
    INVALID_OPCODE_VECTOR = 6,
    X87_EXCEPTION_VECTOR = 16,
    SIMD_EXCEPTION_VECTOR = 19,
    SIGILL = 4,
    SIGFPE = 8,
    SIGSEGV = 11
};

static const char* exception_names[32] = {
    "Divide Error", NULL, NULL, "Breakpoint", "Overflow", "Bound Range",
    "Invalid Opcode", "Device Not Available", "Double Fault", NULL,
    "Invalid TSS", "Segment Not Present", "Stack Fault", "General Protection",
    "Page Fault", NULL, "x87 FPU Error", NULL, NULL, "SIMD Floating-Point Error"
};

struct exc_frame {
    unsigned int error_code;
    unsigned int eip;
    unsigned int cs;
    unsigned int eflags;
};

static void serial_print_hex(unsigned int value) {
    char hex[9];
    hex[8] = 0;
    for (int i = 7; i >= 0; i--) {
        hex[i] = "0123456789abcdef"[value & 0xF];
        value >>= 4;
    }
    serial_write(hex);
}

// Common CPU exception entry (vector, pointer to the error-code slot).
// Layout above that slot: eip, cs, eflags regardless of the origin ring.
void exception_handler_c(unsigned int vector, unsigned int frame_ptr) {
    struct exc_frame* f = (struct exc_frame*)frame_ptr;

    serial_write("\nEXCEPTION ");
    if (vector < 32 && exception_names[vector]) {
        serial_write(exception_names[vector]);
    } else {
        serial_write("#");
    }
    serial_write(" v=0x");
    outb(0x3F8, "0123456789abcdef"[(vector >> 4) & 0xF]);
    outb(0x3F8, "0123456789abcdef"[vector & 0xF]);
    serial_write(" err=0x");
    serial_print_hex(f->error_code);
    serial_write(" eip=0x");
    serial_print_hex(f->eip);
    serial_write(" cs=0x");
    serial_print_hex(f->cs);
    
    if ((f->cs & 3) == 3 && current_task && current_task->page_dir) {
        serial_write(" -> terminating user process\n");
        if (vector == INVALID_OPCODE_VECTOR) {
            vga_print("\n\033[91m[SIGILL] Invalid instruction in user process.\033[0m\n");
            destroy_current_process(128 + SIGILL);
        }
        if (vector == DIVIDE_ERROR_VECTOR || vector == X87_EXCEPTION_VECTOR ||
            vector == SIMD_EXCEPTION_VECTOR) {
            vga_print("\n\033[91m[SIGFPE] Arithmetic exception in user process.\033[0m\n");
            destroy_current_process(128 + SIGFPE);
        }
        vga_print("\n\033[91m[SIGSEGV] CPU exception in user process, terminating it.\033[0m\n");
        destroy_current_process(128 + SIGSEGV);
    }
    
    // Ring 0 exception: kernel bug, halt with diagnostics.
    serial_write(" KERNEL MODE - halted.\n");
    vga_print("\nKERNEL EXCEPTION - system halted. See serial log.\n");
    while (1) {
        asm volatile("hlt");
    }
}



struct idt_entry {
    unsigned short offset_low;
    unsigned short selector;
    unsigned char zero;
    unsigned char flags;
    unsigned short offset_high;
} __attribute__((packed));


struct idt_ptr {
    unsigned short limit;
    unsigned int base;
} __attribute__((packed));


static struct idt_entry idt[256];
static struct idt_ptr idt_ptr;

void idt_init(void) {
    idt_ptr.limit = sizeof(idt) - 1;
    idt_ptr.base = (unsigned int)&idt;
    

    for (int i = 0; i < 256; i++) {
        idt[i].offset_low = 0;
        idt[i].selector = 0;
        idt[i].zero = 0;
        idt[i].flags = 0;
        idt[i].offset_high = 0;
    }
    
}

void idt_set_gate(unsigned char num, unsigned int handler, unsigned short selector, unsigned char flags) {
    idt[num].offset_low = handler & 0xFFFF;
    idt[num].offset_high = (handler >> 16) & 0xFFFF;
    idt[num].selector = selector;
    idt[num].zero = 0;
    idt[num].flags = flags;
}
