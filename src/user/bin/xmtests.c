#include "../../lib/lib.h"

// Run on a CPU or emulator that delivers unmasked SSE exceptions.
enum {
    MXCSR_DEFAULT = 0x1f80,
    MXCSR_INVALID_MASK = 1u << 7,
    MXCSR_DIVZERO_MASK = 1u << 9,
    MXCSR_DIVZERO_FLAG = 1u << 2,
    WAIT_SIGFPE = 128 + 8
};

static int has_sse(void) {
    unsigned int eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(1));
    return (edx & (3u << 24)) == (3u << 24); // FXSR and SSE
}

static unsigned int __attribute__((target("sse")))
divide_by_zero(unsigned int control, unsigned int numerator) {
    unsigned int status;
    asm volatile("ldmxcsr %1; movss %2, %%xmm7; xorps %%xmm0, %%xmm0;"
                 "divss %%xmm0, %%xmm7; stmxcsr %0"
                 : "=m"(status) : "m"(control), "m"(numerator) : "xmm0", "xmm7");
    return status;
}

static void __attribute__((target("sse"))) set_parent_state(void) {
    const unsigned int control = 0x5f80, value = 0x3f000000;
    asm volatile("ldmxcsr %0; movss %1, %%xmm7" :: "m"(control), "m"(value) : "xmm7");
}

static int check_case(const char* label, unsigned int control, unsigned int numerator,
                      int expected_status) {
    int pid = fork();
    if (pid == 0) {
        unsigned int mxcsr = divide_by_zero(control, numerator);
        if (control != MXCSR_DEFAULT) {
            // Distinguish an operation returning with the status bit set
            // from a delivered exception mapped to the wrong signal.
            unsigned int raised = numerator ? MXCSR_DIVZERO_FLAG : 1u;
            exit(mxcsr == (control | raised) ? 2 : 3);
        }
        exit(mxcsr == (control | MXCSR_DIVZERO_FLAG) ? 0 : 1);
    }

    int status = pid > 0 ? wait(pid) : -1;
    unsigned int parent_mxcsr, parent_value;
    asm volatile("stmxcsr %0; movss %%xmm7, %1" : "=m"(parent_mxcsr), "=m"(parent_value));
    if (status == expected_status && parent_mxcsr == 0x5f80 && parent_value == 0x3f000000) {
        print("[PASS] ");
        print(label);
        print("\n");
        return 0;
    }
    if (status == 2) print("XM: status bit set without a trap\n");
    if (status == 3) print("XM: unexpected MXCSR after unmasked operation\n");
    char hex[9];
    hex_to_str((unsigned int)status, hex);
    print("[FAIL] ");
    print(label);
    print(" (child status 0x");
    print(hex);
    print(")\n");
    return 1;
}

int main(void) {
    if (!has_sse()) {
        print("XMTEST requires FXSR and SSE\n");
        return 1;
    }
    set_parent_state();
    int failures = check_case("xm/masked-divide", MXCSR_DEFAULT, 0x3f800000, 0);
    failures += check_case("xm/unmasked-divide", MXCSR_DEFAULT & ~MXCSR_DIVZERO_MASK,
                           0x3f800000, WAIT_SIGFPE);
    failures += check_case("xm/unmasked-invalid", MXCSR_DEFAULT & ~MXCSR_INVALID_MASK,
                           0, WAIT_SIGFPE);
    if (failures) return 1;
    print("XMTEST_OK\n");
    return 0;
}
