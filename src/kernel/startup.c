#include "kernel.h"
#include "task.h"
#include "services.h"
#include "log.h"
#include "drivers/pit/pit.h"
#include "elf.h"
#include "net/net.h"
#include "net/dhcp.h"
#include "net/firewall.h"
#include "../abi/system.h"
#include "../drivers/vga/vga.h"
#include "../drivers/serial/serial.h"
#include "../drivers/keyboard/keyboard.h"
#include "../fs/netfs/netfs.h"
#include "../lib/lib.h"

#define QEMU_TEST_EXIT_PORT 0xf4
#define QEMU_TEST_SUCCESS 0x10
#define QEMU_TEST_FAILURE 0x11

int has_boot_option(const char* cmdline, const char* option) {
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

// Reject empty, repeated and out-of-range values before starting a service.
static unsigned parse_limit(const char* value, size_t length, unsigned max) {
    unsigned result = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned digit = value[i] - '0';
        if (digit > 9 || result > (max - digit) / 10) return 0;
        result = result * 10 + digit;
    }
    return result;
}

// Single-service boot is opt-in. Accept only a basename under /bin and
// reject ambiguous options instead of falling back to an interactive login.
static int service_path(const char* args, char* path, struct service_usage* u) {
    int found = 0;
    while (*args) {
        while (*args == ' ' || *args == '\t') args++;
        const char* start = args;
        while (*args && *args != ' ' && *args != '\t') args++;
        size_t n = args - start;
        if (n >= 8 && !strncmp(start, "service.", 8)) {
            if (n >= 12 && !strncmp(start, "service.cpu=", 12) && !u->cpu_percent) {
                u->cpu_percent = parse_limit(start + 12, n - 12, cpu_count() * 100);
                if (!u->cpu_percent) return -1;
            } else if (n >= 15 && !strncmp(start, "service.memory=", 15) && !u->page_limit) {
                unsigned mib = parse_limit(start + 15, n - 15, __UINT32_MAX__);
                if (!mib) return -1;
                u->page_limit = mib * (1024ul * 1024 / PAGE_SIZE);
            } else if (n >= 12 && !strncmp(start, "service.fds=", 12) && !u->fd_limit) {
                u->fd_limit = parse_limit(start + 12, n - 12, __INT_MAX__);
                if (u->fd_limit < 3) return -1;
            } else return -1;
            continue;
        }
        if (n < 8 || strncmp(start, "service=", 8)) continue;
        if (found || n == 8 || n > 39) return -1;
        for (size_t i = 8; i < n; i++) {
            char c = start[i];
            if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') &&
                c != '-' && c != '_') return -1;
        }
        strcpy(path, "/bin/");
        memcpy(path + 5, start + 8, n - 8);
        strcpy(path + 5 + n - 8, ".elf");
        found = 1;
    }
    if (!found && (u->cpu_percent || u->page_limit || u->fd_limit)) return -1;
    return found;
}

static void supervise(const char* path, struct service_quota* quota, int test, int quota_test) {
    char name[SERVICE_NAME_SIZE];
    size_t len = strlen(path) - 5 - 4; // validated /bin/NAME.elf
    memcpy(name, path + 5, len);
    name[len] = 0;
    journal_register(quota, name);
    for (int fd = 0; fd < 3; fd++) fs_close(fd);
    if (fs_service_console() < 0) {
        serial_write("entire: service descriptors unavailable\n");
        finish_qemu_test(1);
    }
    unsigned delay = 250;
    for (;;) {
        uint64_t start = get_ticks64();
        const char* program = test ? "/bin/servertests.elf" : path;
        int pid = launch_service(program, "", quota);
        int status = pid < 0 ? -1 : wait_for_task(pid);
        uintptr_t saved = irq_save();
        while (quota->members) sleep_on_io(quota);
        irq_restore(saved);
        journal_service(quota, pid, "exit status", status);
        if (quota_test) {
            uintptr_t flags = irq_save();
            int empty = !quota->usage.pages && !quota->usage.fds;
            irq_restore(flags);
            if (!empty) serial_write("entire: service resources still charged\n");
            finish_qemu_test(status || !empty);
        }
        if (test && status != 42) {
            serial_write("entire: service test failed\n");
            finish_qemu_test(1);
        }
        test = 0;
        if (get_ticks64() - start >= 60 * PIT_TICKS_PER_SECOND) delay = 250;
        char line[128];
        sprintf(line, "entire: service %s exit=%d restart_ms=%u\n", program, status, delay);
        serial_write(line);
        journal_service(quota, 0, "restart delay_ms", delay);
        sleep(delay);
        if (delay < 16000) delay *= 2;
    }
}

void start_userspace(const char* cmdline) {
    int longmode = has_boot_option(cmdline, "longmode");
    int springio = has_boot_option(cmdline, "springio");
    int preempt = has_boot_option(cmdline, "preempttests");
    int scopes = has_boot_option(cmdline, "scopetests");
    int mn = has_boot_option(cmdline, "mntests");
    int springs = has_boot_option(cmdline, "springtests");
    int threads = has_boot_option(cmdline, "threadtests");
    int mixed = has_boot_option(cmdline, "stress64");
    int disk_remount = has_boot_option(cmdline, "diskremount");
    int outage = has_boot_option(cmdline, "diskoutage");
    int slow_disk = has_boot_option(cmdline, "slowdisk");
    int disk_faults = has_boot_option(cmdline, "diskfaults");
    int identity_suite = has_boot_option(cmdline, "identitytests");
    int tty_suite = has_boot_option(cmdline, "ttytests");
    int vfs_suite = has_boot_option(cmdline, "vfstests");
    int file_suite = has_boot_option(cmdline, "filetests");
    int xm_suite = has_boot_option(cmdline, "xmtests");
    int network_stress = has_boot_option(cmdline, "netstress");
    int network_suite = mixed || network_stress || has_boot_option(cmdline, "nettests");
    // Publish a complete policy before polling the NIC or starting any service.
    int firewall = firewall_control(FW_RELOAD, NULL, 0);
    serial_write(firewall ? "firewall: lockdown\n" : "firewall: policy active\n");
    int dynamic = has_boot_option(cmdline, "ip=dhcp");
    int network = net_init(dynamic) == 0;
    if (network) {
        netfs_init();
        if (dynamic) {
            // Bound the boot wait. A missing DHCP server cannot block login.
            struct network_info ni;
            for (int i = 0; i < 120; i++) {
                if (network_control(NET_STATUS, &ni) || ni.address || ni.state == IP_DOWN) break;
                sleep(100);
            }
        }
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

    char path[48];
    static struct service_quota quota = { .uid = ENTIRE_SERVICE_ID };
    int service = service_path(cmdline, path, &quota.usage);
    int managed = has_boot_option(cmdline, "services");
    int manager_test = has_boot_option(cmdline, "servicetests");
    int fw_test = has_boot_option(cmdline, "fwtests");
    int log_test = has_boot_option(cmdline, "logtests");
    if (service < 0 || (service && managed) || ((manager_test || log_test || fw_test) && !managed)) {
        serial_write("entire: invalid service configuration\n");
        finish_qemu_test(1);
    }
    // Keep deterministic block-fault fixtures free of unrelated disk writes.
    int headless = longmode || springio || preempt || scopes || mn || springs || threads ||
        disk_remount || disk_faults || slow_disk || outage || identity_suite || tty_suite ||
        vfs_suite || file_suite || xm_suite || network_suite || has_boot_option(cmdline, "alltests");
    if (managed || service || !headless) {
        if (journal_start() < 0) serial_write("entire: persistent log unavailable\n");
        journal_system(firewall ? "firewall lockdown" : "firewall policy active");
        journal_system(network ? "network online" : "network unavailable");
    }
    if (service) supervise(path, &quota,
        !strcmp(path, "/bin/healthd.elf") && has_boot_option(cmdline, "servertests"),
        !strcmp(path, "/bin/quotatests.elf") && has_boot_option(cmdline, "quotatests"));

    if (managed && services_start() < 0) {
        journal_system("service manager startup failed");
        journal_sync();
        serial_write("entire: service manager startup failed\n");
        finish_qemu_test(1);
    }
    if (manager_test || log_test || fw_test) {
        int fd = fs_open("/dev/ttyS0");
        if (fd < 0 || fs_dup2(fd, 1) < 0 || fs_dup2(fd, 2) < 0) finish_qemu_test(1);
        fs_close(fd);
        const char* args = has_boot_option(cmdline, "logverify") ? "logtests verify" :
                           has_boot_option(cmdline, "logfault") ? "logtests fault" : "";
        if (fw_test) {
            const char* mode = has_boot_option(cmdline, "fwverify") ? "fwtests verify" :
                               has_boot_option(cmdline, "fwlocked") ? "fwtests locked" : "fwtests exercise";
            int pid = launch_process("/bin/fwtests.elf", mode, 1);
            finish_qemu_test(pid < 0 || wait_for_task(pid) || journal_sync());
        }
        int pid = log_test ? launch_process("/bin/logtests.elf", args, 1)
                           : elf_load_console("/bin/servicetests.elf");
        finish_qemu_test(pid < 0 || wait_for_task(pid) || journal_sync());
    }

    // Headless test mode: run the userland test suite with stdout/stderr
    // redirected to COM1, then report the exit status and power off.
    if (headless) {
        serial_write(springio ? "entire: Springtrap I/O tests\n" :
                     preempt ? "entire: Springtrap preemption tests\n" :
                     scopes ? "entire: Springtrap scope tests\n" :
                     mn ? "entire: Springtrap M:N tests\n" :
                     springs ? "entire: Springtrap runtime tests\n" :
                     threads ? "entire: native thread tests\n" :
                     longmode ? "entire: ELF64 process tests\n" :
                     disk_remount ? "entire: disk remount tests\n" :
                     outage ? "entire: disk outage tests\n" :
                     slow_disk ? "entire: delayed disk tests\n" :
                     disk_faults ? "entire: disk fault tests\n" :
                     identity_suite ? "entire: identity tests\n" :
                     tty_suite ? "entire: console tests\n" :
                     file_suite ? "entire: file tests\n" :
                     xm_suite ? "entire: SIMD exception tests\n" :
                     mixed ? "entire: mixed x86_64 stress tests\n" :
                     network_suite ? "entire: network tests\n" : "entire: alltests mode\n");
        int sfd = fs_open("/dev/ttyS0");
        if (sfd < 0 || fs_dup2(sfd, 1) < 0 || fs_dup2(sfd, 2) < 0) {
            serial_write("ALLTESTS_EXIT status=-1 (serial setup failed)\n");
            finish_qemu_test(1);
        }
        if (sfd > 2) fs_close(sfd);

        int pid = tty_suite ? elf_load_console("/bin/ttytests.elf") :
                  outage ? elf_load_console("/bin/diskoutage.elf") :
                  slow_disk ? elf_load_console("/bin/slowdisk.elf") : elf_load(
                           springio ? "/bin/springio.elf" :
                           preempt ? "/bin/preempttests.elf" :
                           scopes ? "/bin/scopetests.elf" :
                           mn ? "/bin/mntests.elf" :
                           springs ? "/bin/springtests.elf" :
                           threads ? "/bin/threadtests.elf" :
                           longmode ? "/bin/process_tests.elf" :
                           disk_remount ? "/bin/diskremount.elf" :
                           disk_faults ? "/bin/diskfaults.elf" :
                           identity_suite ? "/bin/identitytests.elf" :
                           vfs_suite ? "/bin/vfstests.elf" :
                           file_suite ? "/bin/filetests.elf" :
                           xm_suite ? "/bin/xmtests.elf" :
                           mixed ? "/bin/stress64.elf" :
                           network_stress ? "/bin/netstress.elf" :
                           network_suite ? "/bin/nettests.elf" : "/bin/alltests.elf");
        int status = pid >= 0 ? wait_for_task(pid) : -1;
        char line[48];
        sprintf(line, "ALLTESTS_EXIT status=%d\n", status);
        serial_write(line);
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
        journal_system("login session started");
        serial_write("entire: login started\n");
        int status = wait_for_task(pid);
        journal_system(status ? "login session exited with error" : "login session ended");
        // Keep a broken login program from spinning or scrolling the console.
        if (status != 0) sleep(1000);
    }
    for (;;) {
        yield();
        asm volatile("hlt");
    }
}
