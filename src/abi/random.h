#ifndef ENTIRE_RANDOM_H
#define ENTIRE_RANDOM_H
#include <cpuid.h>

// Fail closed on unsupported CPUs and repeated hardware failures.
static inline int random_word(unsigned* out) {
    unsigned a, b, c, d;
    __cpuid(1, a, b, c, d);
    if (!(c & bit_RDRND)) return -1;
    for (unsigned i = 0; i < 10; i++) {
        unsigned word;
        unsigned char ok;
        asm volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
        if (ok) { *out = word; return 0; }
        asm volatile("pause");
    }
    return -1;
}
#endif
