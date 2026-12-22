#include "pit.h"

volatile uint64_t timer_ticks = 0;

void pit_init(unsigned int frequency) {
    // The value sent to the PIT divides its input clock (1193180 Hz) to achieve the target frequency.
    unsigned int divisor = 1193180 / frequency;

    // Send command byte: channel 0, lobyte/hibyte, square wave, binary
    outb(0x43, 0x36);

    // Split divisor into upper and lower bytes for byte-wise transmission
    unsigned char l = (unsigned char)(divisor & 0xFF);
    unsigned char h = (unsigned char)( (divisor>>8) & 0xFF );

    outb(0x40, l);
    outb(0x40, h);
}

uint64_t get_ticks64(void) {
    return __atomic_load_n(&timer_ticks, __ATOMIC_RELAXED);
}

unsigned int get_ticks(void) {
    return (unsigned)get_ticks64();
}
