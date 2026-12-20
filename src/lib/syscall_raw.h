#ifndef ENTIRE_SYSCALL_RAW_H
#define ENTIRE_SYSCALL_RAW_H

#include "../kernel/stddef.h"

// Native x86-64 uses the SysV argument registers except for RCX, which
// SYSCALL replaces with the return IP. i386 keeps its original interrupt ABI.
#ifdef __x86_64__
#define CALL_INSN "syscall"
#define CALL_CLOBBERS "rcx", "r11", "cc", "memory"
#define CALL_FIRST "D"
#define CALL_SECOND "S"
#else
#define CALL_INSN "int $0x80"
#define CALL_CLOBBERS "cc", "memory"
#define CALL_FIRST "b"
#define CALL_SECOND "c"
#endif

static inline uintptr_t raw_syscall0(uintptr_t number) {
    asm volatile(CALL_INSN : "+a"(number) :: CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall1(uintptr_t number, uintptr_t a) {
    asm volatile(CALL_INSN : "+a"(number)
                 : CALL_FIRST(a)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall2(uintptr_t number, uintptr_t a, uintptr_t b) {
    asm volatile(CALL_INSN : "+a"(number)
                 : CALL_FIRST(a), CALL_SECOND(b)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall3(uintptr_t number, uintptr_t a, uintptr_t b,
                                     uintptr_t c) {
    asm volatile(CALL_INSN : "+a"(number)
                 : CALL_FIRST(a), CALL_SECOND(b), "d"(c)
                 : CALL_CLOBBERS);
    return number;
}

static inline uintptr_t raw_syscall4(uintptr_t number, uintptr_t a, uintptr_t b,
                                     uintptr_t c, uintptr_t d) {
#ifdef __x86_64__
    register uintptr_t fourth asm("r10") = d;
    asm volatile("syscall" : "+a"(number)
                 : "D"(a), "S"(b), "d"(c), "r"(fourth)
                 : CALL_CLOBBERS);
#else
    asm volatile(CALL_INSN : "+a"(number)
                 : CALL_FIRST(a), CALL_SECOND(b), "d"(c), "S"(d)
                 : CALL_CLOBBERS);
#endif
    return number;
}

static inline uintptr_t raw_syscall5(uintptr_t number, uintptr_t a, uintptr_t b,
                                     uintptr_t c, uintptr_t d, uintptr_t e) {
#ifdef __x86_64__
    register uintptr_t fourth asm("r10") = d;
    register uintptr_t fifth asm("r8") = e;
    asm volatile("syscall" : "+a"(number)
                 : "D"(a), "S"(b), "d"(c), "r"(fourth), "r"(fifth)
                 : CALL_CLOBBERS);
#else
    asm volatile(CALL_INSN : "+a"(number)
                 : CALL_FIRST(a), CALL_SECOND(b), "d"(c), "S"(d), "D"(e)
                 : CALL_CLOBBERS);
#endif
    return number;
}

#undef CALL_INSN
#undef CALL_CLOBBERS
#undef CALL_FIRST
#undef CALL_SECOND
#endif
