#include "../../lib/lib.h"

// Diagnostic utility: triggers an invalid opcode exception (#UD) to verify
// that a crashing user process is terminated while the system survives.
int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    
    print("crash: triggering #UD (ud2) in 1s...\n");
    sleep(1000);
    __asm__("ud2");
    print("crash: NOT REACHED - exception was not delivered!\n");
    return 0;
}
