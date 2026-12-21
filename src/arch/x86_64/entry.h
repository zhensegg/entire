#ifndef X86_64_ENTRY_H
#define X86_64_ENTRY_H

// Shared by the GDT, STAR and the synthetic syscall frame.
#define KERNEL_CS 0x08
#define USER_SS 0x2b
#define USER_CS 0x33
#define TSS_RSP0 4
#define CPU_STACK 8
#define CPU_USER_RSP 16
#define AP_TICK_VECTOR 240
#define TLB_VECTOR 241
#define SPURIOUS_VECTOR 255
#define SYSCALL_VECTOR 256

#endif
