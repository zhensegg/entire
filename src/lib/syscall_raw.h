#ifndef ENTIRE_SYSCALL_RAW_H
#define ENTIRE_SYSCALL_RAW_H

#include "../kernel/stddef.h"

// Native x86-64 uses the SysV argument registers except for RCX, which
// SYSCALL replaces with the return IP.
#define CALL_CLOBBERS "rcx", "r11", "cc", "memory"

static inline uintptr_t raw_syscall0(uintptr_t number) {
    asm volatile("syscall" : "+a"(number) :: CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall1(uintptr_t number, uintptr_t a) {
    asm volatile("syscall" : "+a"(number)
                 : "D"(a)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall2(uintptr_t number, uintptr_t a, uintptr_t b) {
    asm volatile("syscall" : "+a"(number)
                 : "D"(a), "S"(b)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall3(uintptr_t number, uintptr_t a, uintptr_t b,
                                     uintptr_t c) {
    asm volatile("syscall" : "+a"(number)
                 : "D"(a), "S"(b), "d"(c)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall4(uintptr_t number, uintptr_t a, uintptr_t b,
                                     uintptr_t c, uintptr_t d) {
    register uintptr_t fourth asm("r10") = d;
    asm volatile("syscall" : "+a"(number)
                 : "D"(a), "S"(b), "d"(c), "r"(fourth)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall5(uintptr_t number, uintptr_t a, uintptr_t b,
                                     uintptr_t c, uintptr_t d, uintptr_t e) {
    register uintptr_t fourth asm("r10") = d;
    register uintptr_t fifth asm("r8") = e;
    asm volatile("syscall" : "+a"(number)
                 : "D"(a), "S"(b), "d"(c), "r"(fourth), "r"(fifth)
                 : CALL_CLOBBERS);
    return number;
}

#undef CALL_CLOBBERS
#endif
