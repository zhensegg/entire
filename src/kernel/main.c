#include "kernel.h"
#include "../abi/system.h"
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
#include "../lib/lib.h"
#include "../kernel/net/net.h"
#include "../fs/netfs/netfs.h"


#define QEMU_TEST_EXIT_PORT 0xf4
#define QEMU_TEST_SUCCESS 0x10
#define QEMU_TEST_FAILURE 0x11

static int has_boot_option(const char* cmdline, const char* option) {
    if (!cmdline) return 0;
    size_t length = strlen(option);
    while (*cmdline) {
        while (*cmdline == ' ' || *cmdline == '\t') cmdline++;
        const char* end = cmdline;
        while (*end && *end != ' ' && *end != '\t') end++;
        if ((size_t)(end - cmdline) == length && strncmp(cmdline, option, length) == 0) return 1;
        cmdline = end;
    }
    return 0;
}

static void finish_qemu_test(int status) {
    outb(QEMU_TEST_EXIT_PORT, status == 0 ? QEMU_TEST_SUCCESS : QEMU_TEST_FAILURE);
    while (1) asm volatile("hlt");
}

void OSmain(unsigned int magic, unsigned int addr) {
    vga_init();
    serial_init();
    serial_write("entire: serial console online\n");
    
    struct multiboot_info* mbi = (struct multiboot_info*)addr;
    if (magic != MULTIBOOT_BOOTLOADER_MAGIC) {
        vga_print("Invalid multiboot magic!\n");
        mbi = NULL;
    }
    
    const char* cmdline = mbi && (mbi->flags & (1 << 2))
        ? (const char*)mbi->cmdline : NULL;

    gdt_init();
    asm volatile("sti" ::: "memory");
    memory_init(mbi);
    paging_init();
    gdt_install_double_fault_handler(pmm_physical(kernel_page_dir));
    serial_write("entire: paging enabled\n");
    if (fb_init()) {
        vga_enable_framebuffer();
        serial_write("entire: framebuffer console active\n");
    }
    
    ata_init();
    fs_init();
    serial_write("entire: filesystem ready\n");
    
    keyboard_init();
    rtc_init();
    
    tasking_init();
    pit_init(PIT_TICKS_PER_SECOND);
    irq_enable(0); // Unmask IRQ0: hardware preemption at 100 Hz.
    serial_write("entire: tasking and timer ready\n");
    
    int disk_remount = has_boot_option(cmdline, "diskremount");
    int disk_faults = has_boot_option(cmdline, "diskfaults");
    int identity_suite = has_boot_option(cmdline, "identitytests");
    int tty_suite = has_boot_option(cmdline, "ttytests");
    int file_suite = has_boot_option(cmdline, "filetests");
    int xm_suite = has_boot_option(cmdline, "xmtests");
    int network_stress = has_boot_option(cmdline, "netstress");
    int network_suite = network_stress || has_boot_option(cmdline, "nettests");
    if (net_init() == 0) {
        netfs_init();
        serial_write("entire: /net mounted\n");
        if (network_suite || has_boot_option(cmdline, "nettest")) {
            int ttl = icmp_ping(net_gw, 3000);
            serial_write(ttl < 0 ? "NETTEST_FAIL no reply\n" : "NETTEST_OK gateway replied\n");
            if (ttl < 0 || !network_suite) finish_qemu_test(ttl < 0);
        }
    } else {
        serial_write("entire: network unavailable\n");
        if (network_suite) finish_qemu_test(1);
    }
    
    vga_print("\033[96mBooting Entire v" ENTIRE_VERSION "...\033[0m\n");

    if (cmdline) {
        serial_write("entire: cmdline=\"");
        serial_write(cmdline);
        serial_write("\"\n");
    }

    int disk_read_ok = 0;
    int fd = fs_open("message.txt");
    if (fd >= 0) {
        char buffer[512] = {0};
        int bytes = fs_read(fd, buffer, 511);
        if (bytes > 0) {
            disk_read_ok = 1;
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
    
    if (has_boot_option(cmdline, "test_all")) {
        int paging_ok = paging_protections_enabled();
        serial_write(paging_ok ? "PAGING_PROTECTION_OK\n" : "PAGING_PROTECTION_FAIL\n");
        int ok = disk_read_ok && paging_ok;
        serial_write(ok ? "BOOT_SMOKE_OK\n" : "BOOT_SMOKE_FAIL\n");
        finish_qemu_test(ok ? 0 : 1);
    }

    vga_print("Starting User Space...\n");

    // Headless test mode: run the userland test suite with stdout/stderr
    // redirected to COM1, then report the exit status and power off.
    if (disk_remount || disk_faults || identity_suite || tty_suite || file_suite || xm_suite ||
        network_suite || has_boot_option(cmdline, "alltests")) {
        serial_write(disk_remount ? "entire: disk remount tests\n" :
                     disk_faults ? "entire: disk fault tests\n" :
                     identity_suite ? "entire: identity tests\n" :
                     tty_suite ? "entire: console tests\n" :
                     file_suite ? "entire: file tests\n" :
                     xm_suite ? "entire: SIMD exception tests\n" :
                     network_suite ? "entire: network tests\n" : "entire: alltests mode\n");
        int sfd = fs_open("/dev/ttyS0");
        if (sfd < 0 || fs_dup2(sfd, 1) < 0 || fs_dup2(sfd, 2) < 0) {
            serial_write("ALLTESTS_EXIT status=-1 (serial setup failed)\n");
            finish_qemu_test(1);
        }
        if (sfd > 2) fs_close(sfd);

        int pid = tty_suite ? elf_load_console("/bin/ttytests.elf") : elf_load(disk_remount ? "/bin/diskremount.elf" :
                           disk_faults ? "/bin/diskfaults.elf" :
                           identity_suite ? "/bin/identitytests.elf" :
                           file_suite ? "/bin/filetests.elf" :
                           xm_suite ? "/bin/xmtests.elf" :
                           network_stress ? "/bin/netstress.elf" :
                           network_suite ? "/bin/nettests.elf" : "/bin/alltests.elf");
        int status = -1;
        if (pid >= 0) {
            status = wait_for_task((unsigned int)pid);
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

        finish_qemu_test(status);
    }

    for (;;) {
        struct fs_stat login;
        if (fs_stat("/bin/login.elf", &login) < 0 || login.uid != 0 ||
            (login.mode & 0170777u) != 0100755u) {
            vga_print("Cannot start login: rebuild or repair the system image.\n");
            break;
        }
        keyboard_discard_input();
        int pid = elf_load_console("/bin/login.elf");
        if (pid < 0) {
            vga_print("Cannot load /bin/login.elf.\n");
            break;
        }
        int status = wait_for_task((unsigned int)pid);
        // Keep a broken login program from spinning or scrolling the console.
        if (status != 0) sleep(1000);
    }
    for (;;) {
        yield();
        asm volatile("hlt");
    }
}
