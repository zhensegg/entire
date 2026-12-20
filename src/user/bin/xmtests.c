#include "../../lib/lib.h"

// Run on a CPU or emulator that delivers unmasked SSE exceptions.
enum {
    ONE = 0x3f800000,
    MXCSR_INVALID_FLAG = 1u,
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

enum operation { DIV_ZERO, INVALID, EXACT, PACKED };

// DIVPS raises divide-by-zero only in the last lane. DIVSS uses lane zero.
static unsigned int divide(unsigned int control, enum operation op) {
    const unsigned int num[] = {op == INVALID ? 0 : ONE, ONE, ONE, ONE};
    const unsigned int den[] = {op == EXACT || op == PACKED ? ONE : 0, ONE, ONE, 0};
    unsigned int status;
    asm volatile("ldmxcsr %1; movups %2, %%xmm7; movups %3, %%xmm0;"
                 "test %k4, %k4; jz 1f; divps %%xmm0, %%xmm7; jmp 2f;"
                 "1: divss %%xmm0, %%xmm7; 2: stmxcsr %0"
                 : "=m"(status) : "m"(control), "m"(num), "m"(den), "r"(op == PACKED)
                 : "xmm0", "xmm7", "cc");
    return status;
}

static void __attribute__((target("sse"))) set_parent_state(void) {
    const unsigned int control = 0x5f80, value = 0x3f000000;
    asm volatile("ldmxcsr %0; movss %1, %%xmm7" :: "m"(control), "m"(value) : "xmm7");
}

static int check_case(const char* label, unsigned int control, enum operation op,
                      int expected_status) {
    int pid = fork();
    if (pid == 0) {
        unsigned int mxcsr = divide(control, op);
        unsigned int raised = op == EXACT ? 0 :
                              op == INVALID ? MXCSR_INVALID_FLAG : MXCSR_DIVZERO_FLAG;
        if (mxcsr != (control | raised)) exit(3);
        // Returning normally after an unmasked fault is a backend failure.
        exit(expected_status == WAIT_SIGFPE ? 2 : 0);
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
    if (status == 3) print("XM: unexpected MXCSR after operation\n");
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
    const unsigned int dz = MXCSR_DEFAULT & ~MXCSR_DIVZERO_MASK;
    int failures = check_case("xm/masked-divide", MXCSR_DEFAULT, DIV_ZERO, 0);
    failures += check_case("xm/masked-invalid", MXCSR_DEFAULT, INVALID, 0);
    failures += check_case("xm/unmasked-divide", dz, DIV_ZERO, WAIT_SIGFPE);
    failures += check_case("xm/unmasked-invalid", MXCSR_DEFAULT & ~MXCSR_INVALID_MASK,
                           INVALID, WAIT_SIGFPE);
    failures += check_case("xm/sticky-exact", dz | MXCSR_DIVZERO_FLAG, EXACT, 0);
    failures += check_case("xm/sticky-repeat", dz | MXCSR_DIVZERO_FLAG, DIV_ZERO, WAIT_SIGFPE);
    failures += check_case("xm/packed", dz, PACKED, WAIT_SIGFPE);
    if (failures) return 1;
    print("XMTEST_OK\n");
    return 0;
}
