#include "kernel/kernel.h"
#include "drivers/serial/serial.h"
#include "task.h"

#define EFER_MSR 0xc0000080u
#define EFER_LMA (1u << 10)

// memory_init validated the boot string. Read it before dropping the low map.
static int test_requested(const struct multiboot_info* info) {
    if (!(info->flags & 4)) return 0;
    const char* cmd = (const char*)(uintptr_t)info->cmdline;
    while (*cmd) {
        while (*cmd == ' ') cmd++;
        const char* option = "longmode";
        while (*option && *cmd == *option) {
            option++;
            cmd++;
        }
        if (!*option && (!*cmd || *cmd == ' ')) return 1;
        while (*cmd && *cmd != ' ') cmd++;
    }
    return 0;
}

void OSmain(unsigned int magic, unsigned int addr) {
    _Static_assert(sizeof(void*) == 8, "Expected the x86-64 ABI");
    serial_init();

    unsigned int low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(EFER_MSR));
    if (magic != MULTIBOOT_BOOTLOADER_MAGIC || !addr || !(low & EFER_LMA)) {
        serial_write("entire: invalid x86_64 boot state\n");
        outb(0xf4, 0x11);
        return;
    }

    serial_write("entire: x86_64 long mode active\n");
    struct multiboot_info* info = (void*)(uintptr_t)addr;
    memory_init(info);
    int test = memory_get_free() && test_requested(info);
    interrupts_init();
    if (!paging_init()) {
        serial_write("entire: memory initialization failed\n");
        outb(0xf4, 0x11);
        return;
    }
    serial_write("entire: x86_64 paging active\n");
    if (test && !memory_tests()) {
        outb(0xf4, 0x11);
        return;
    }
    if (!tasking_init()) {
        serial_write("entire: task initialization failed\n");
        outb(0xf4, 0x11);
        return;
    }
    serial_write("entire: x86_64 scheduler online\n");
    if (test && !task_tests()) {
        outb(0xf4, 0x11);
        return;
    }
    const char* program = test ? "/bin/process_tests.elf" : "/bin/hello.elf";
    int pid = launch_process(program, "");
    int ok = pid > 0 && wait_for_task(pid) == 0;
    if (!ok) serial_write("entire: user program failed\n");
    if (test) outb(0xf4, ok ? 0x10 : 0x11);
    for (;;) asm volatile("hlt");
}
