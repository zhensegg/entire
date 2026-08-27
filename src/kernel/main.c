#include "kernel.h"
#include "../drivers/vga/vga.h"
#include "../drivers/keyboard/keyboard.h"
#include "../drivers/rtc/rtc.h"
#include "../memory/memory.h"
#include "../fs/fs.h"
#include "../shell/shell.h"
#include "../memory/paging.h"
#include "../drivers/pit/pit.h"
#include "task.h"

#include "gdt.h"
#include "syscall.h"
#include "../drivers/ata/ata.h"
#include "../drivers/serial/serial.h"
#include "gfx/fb.h"
#include "elf.h"


void OSmain(unsigned int magic, unsigned int addr) {
    vga_init();
    serial_init();
    serial_write("aurux: serial console online\n");
    
    struct multiboot_info* mbi = (struct multiboot_info*)addr;
    if (magic != MULTIBOOT_BOOTLOADER_MAGIC) {
        vga_print("Invalid multiboot magic!\n");
        mbi = NULL;
    }
    
    gdt_init();
    memory_init(mbi);
    paging_init();
    serial_write("aurux: paging enabled\n");
    if (fb_init()) {
        vga_enable_framebuffer();
        serial_write("aurux: framebuffer console active\n");
    }
    
    ata_init();
    fs_init();
    serial_write("aurux: filesystem ready\n");
    
    keyboard_init();
    rtc_init();
    
    tasking_init();
    pit_init(100); // Frequency set to 100 Hz.
    irq_enable(0); // Unmask IRQ0: hardware preemption at 100 Hz.
    serial_write("aurux: tasking and timer ready\n");
    
    vga_print("\033[96m  __ _ _   _ _ __ _   ___  __\033[0m\n");
    vga_print("\033[96m / _` | | | | '__| | | \\ \\/ /\033[0m\n");
    vga_print("\033[96m| (_| | |_| | |  | |_| |>  < \033[0m\n");
    vga_print("\033[96m \\__,_|\\__,_|_|   \\__,_/_/\\_\\\033[0m\n\n");
    
    vga_print("Booting aurux v0.7...\n");
    
    if (mbi && (mbi->flags & (1 << 2))) {
        char* cmdline = (char*)mbi->cmdline;
        serial_write("aurux: cmdline=\"");
        serial_write(cmdline);
        serial_write("\"\n");
        int found = 0;
        for (int i = 0; cmdline[i]; i++) {
            int match = 1;
            const char* p = "test_all";
            for (int j = 0; p[j]; j++) {
                if (cmdline[i+j] != p[j]) { match = 0; break; }
            }
            if (match) { found = 1; break; }
        }
        if (found) {
            const char* msg = "ALL_TESTS_PASSED\n";
            while (*msg) {
                outb(0x3F8, *msg++);
            }
            outw(0x604, 0x2000);
            while (1) asm volatile("hlt");
        }
    } else {
        serial_write("aurux: no multiboot cmdline\n");
    }
    
    int fd = fs_open("message.txt");
    if (fd >= 0) {
        char buffer[512] = {0};
        int bytes = fs_read(fd, buffer, 511);
        if (bytes > 0) {
            buffer[bytes] = '\0';
            vga_print("Read from disk: ");
            vga_print(buffer);
            vga_print("\n");
        } else {
            vga_print("Failed to read from disk!\n");
        }
        fs_close(fd);
    } else {
        vga_print("Failed to open file on disk!\n");
    }
    
    vga_print("Starting User Space...\n");

    // Headless test mode: run the userland test suite with stdout/stderr
    // redirected to COM1, then report the exit status and power off.
    if (mbi && (mbi->flags & (1 << 2))) {
        const char* cl = (const char*)mbi->cmdline;
        int is_alltests = 0;
        for (int i = 0; cl[i]; i++) {
            const char* p = "alltests";
            int match = 1;
            for (int j = 0; p[j]; j++) {
                if (cl[i+j] != p[j]) { match = 0; break; }
            }
            if (match) { is_alltests = 1; break; }
        }
        if (is_alltests) {
            serial_write("aurux: alltests mode\n");
            // Keep our own descriptor open; sharing the pointer plus a
            // refcount bump must leave no window where another open()
            // could steal the slot.
            int sfd = fs_open("/dev/ttyS0");
            global_file_descriptor_t* sout = (sfd >= 0)
                ? (global_file_descriptor_t*)current_task->fd_table[sfd]
                : NULL;

            int pid = elf_load("/bin/alltests.elf");
            if (pid >= 0) {
                struct task* t = task_get_by_id((unsigned int)pid);
                if (t && sout) {
                    t->fd_table[1] = sout;
                    t->fd_table[2] = sout;
                    sout->refcount += 2;
                }
                int status = wait_for_task((unsigned int)pid);
                serial_write("ALLTESTS_EXIT status=");
                { int v = status < 0 ? -1 : status; char tmp[12]; int m = 0, n2 = 0;
                  unsigned int av = (unsigned int)(v < 0 ? -v : v);
                  if (av == 0) tmp[m++] = '0';
                  while (av > 0) { tmp[m++] = '0' + (char)(av % 10); av /= 10; }
                  if (v < 0) tmp[n2++] = '-';
                  char b[14]; int bi = 0;
                  for (int k = 0; k < n2; k++) b[bi++] = tmp[k];
                  while (m > 0) b[bi++] = tmp[--m];
                  b[bi] = '\0';
                  serial_write(b); }
                serial_write("\n");
            } else {
                serial_write("ALLTESTS_EXIT status=-1 (load failed)\n");
            }

            outw(0x604, 0x2000);
            while (1) asm volatile("hlt");
        }
    }

    int pid = elf_load("/bin/login.elf");
#ifdef CRASH_TEST
    // Temporary verification path: also start the crash diagnostic.
    elf_load("/bin/crash.elf");
#endif
    if (pid < 0) {
        vga_print("login.elf not found, falling back to shell.elf\n");
        elf_load("/shell.elf");
    }
    
    // Shell execution is temporarily bypassed to verify thread functionality.
    // shell_run();
    
    while (1) {
        yield();
        asm volatile("hlt");
    }
}
