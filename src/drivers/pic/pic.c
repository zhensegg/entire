#include "kernel/kernel.h"

void pic_remap(void) {
    // ICW1: Initialize PIC.
    outb(0x20, 0x11);
    outb(0xA0, 0x11);

    // ICW2: Configure vector offsets.
    outb(0x21, 0x20);  // Map IRQ0-7 to interrupt vectors 0x20-0x27.
    outb(0xA1, 0x28);  // Map IRQ8-15 to interrupt vectors 0x28-0x2F.

    // ICW3: Configure master/slave cascading.
    outb(0x21, 0x04);
    outb(0xA1, 0x02);

    // ICW4: Set 8086/88 mode.
    outb(0x21, 0x01);
    outb(0xA1, 0x01);

    // Drivers unmask lines after installing their handlers.
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
}


void irq_enable(int irq) {
    if (irq < 0 || irq >= 16) return;
    uintptr_t flags = irq_save();
    if (irq < 8) {
        unsigned char mask = inb(0x21);
        mask &= ~(1 << irq);
        outb(0x21, mask);
    } else {
        unsigned char mask = inb(0xA1);
        mask &= ~(1 << (irq - 8));
        outb(0xA1, mask);
        outb(0x21, inb(0x21) & ~(1u << 2)); // Cascade IRQ
    }
    irq_restore(flags);
}


void irq_disable(int irq) {
    if (irq < 0 || irq >= 16) return;
    uintptr_t flags = irq_save();
    if (irq < 8) {
        unsigned char mask = inb(0x21);
        mask |= (1 << irq);
        outb(0x21, mask);
    } else {
        unsigned char mask = inb(0xA1);
        mask |= (1 << (irq - 8));
        outb(0xA1, mask);
    }
    irq_restore(flags);
}


static void eoi(unsigned char irq) {
    if (irq >= 8) {
        outb(0xA0, 0x20);
    }
    outb(0x20, 0x20);
}


static irq_handler_t irq_handlers[16];

void irq_register_handler(int irq, irq_handler_t handler) {
    if (irq >= 0 && irq < 16) irq_handlers[irq] = handler;
}

void irq_handler_c(unsigned int irq, void* regs) {
    (void)regs;
    if (irq >= 16) return;
    if (irq == 7 || irq == 15) {
        unsigned short command = irq == 7 ? 0x20 : 0xA0;
        outb(command, 0x0b); // Read in-service register.
        if (!(inb(command) & 0x80)) {
            if (irq == 15) eoi(2);
            return;
        }
    }
    if (irq_handlers[irq]) irq_handlers[irq]();
    eoi(irq);
}
