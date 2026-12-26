#include "serial.h"
#include "../../kernel/kernel.h"

#define COM1 0x3F8

void serial_init(void) {
    outb(COM1 + 1, 0x00); // Disable interrupts
    outb(COM1 + 3, 0x80); // Enable DLAB (baud rate divisor mode)
    outb(COM1 + 0, 0x01); // Divisor 1 -> 115200 baud
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03); // 8 bits, no parity, one stop bit
    outb(COM1 + 2, 0xC7); // Enable FIFO, clear, 14-byte threshold
    outb(COM1 + 4, 0x0B); // DTR + RTS + OUT2
}

int serial_try_putc(char c) {
    if (!(inb(COM1 + 5) & 0x20)) return 0;
    outb(COM1, c);
    return 1;
}

void serial_putc(char c) {
    while (!serial_try_putc(c)) {}
}

void serial_write(const char* str) {
    while (*str) {
        serial_putc(*str++);
    }
}
