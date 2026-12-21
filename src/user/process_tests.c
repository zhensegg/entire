#include "../lib/lib.h"
#include "../lib/process.h"
#include "../lib/syscall_raw.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("process test failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

static volatile int shared = 17;
static volatile unsigned char zeroed[5000];
static struct system_info snapshot;

// Keep the real stack in a preserved register. The entry and exit paths
// must never dereference the temporary user RSP, even on an error.
static uintptr_t call_on_stack(uintptr_t sp) {
    uintptr_t result = 25; // getuid
    asm volatile("xchgq %%rsp, %1; syscall; xchgq %%rsp, %1"
                 : "+a"(result), "+&r"(sp) :: "rcx", "r11", "cc", "memory");
    return result;
}

static void test_syscall(void) {
    CHECK(raw_syscall0(0x100000019ul) == (uintptr_t)-1);
    CHECK(call_on_stack(0) == 0);
    uintptr_t flags, result = 25;
    asm volatile("std; syscall; pushfq; popq %1; cld"
                 : "+a"(result), "=r"(flags) :: "rcx", "r11", "cc", "memory");
    CHECK(result == 0 && (flags & 0x600) == 0x600);

    // An invalid stack must terminate just the caller before SYSRETQ.
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        call_on_stack(1ul << 47);
        exit(1);
    }
    CHECK(wait(pid) == 139);

    // POPF arms single-step for the transition. The kernel must run with
    // TF masked and restore it only when returning to the child.
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        result = 25;
        asm volatile("pushfq; orq $0x100, (%%rsp); popfq; syscall; nop"
                     : "+a"(result) :: "rcx", "r11", "cc", "memory");
        exit(1);
    }
    CHECK(wait(pid) == 133); // SIGTRAP

    // Ring 3 must get #GP for the retired software interrupt, even with
    // a valid syscall number. Only the child should be terminated.
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        result = 25;
        asm volatile("int $0x80" : "+a"(result) :: "cc", "memory");
        exit(1);
    }
    CHECK(wait(pid) == 139);
    CHECK(getuid() == 0);
    print("INT80_BLOCKED_OK\n");
    print("SYSCALL_ABI_OK\n");
}

static void test_fork(void) {
    int* data = malloc(8192);
    CHECK(data && (uintptr_t)data > 0xfffffffful);
    data[1500] = 123;
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(shared == 17 && data[1500] == 123);
        shared = 77;
        data[1500] = 456;
        CHECK(get_system_info(&snapshot) == 0 && snapshot.memory_total_kib > 0);
        CHECK(exec("/bin/missing.elf", "") == -1);
        // Force failure after mapping a valid image, while building argv.
        CHECK(exec("/bin/hello.elf", "a b c d e f g h i j k l m n o p "
                                     "q r s t u v w x y z 1 2 3 4 5 6") == -1);
        CHECK(shared == 77 && data[1500] == 456);
        exit(42);
    }
    CHECK(wait(pid) == 42);
    CHECK(wait(pid) == -1 && kill(pid, 0) == -1);
    CHECK(shared == 17 && data[1500] == 123 && !snapshot.memory_total_kib);
    free(data);
    print("FORK_WAIT_OK\n");
}

static void test_exec(void) {
    const unsigned short control = 0x077f;
    asm volatile("fldcw %0; fld1" :: "m"(control) : "st");
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        int inherited;
        asm volatile("fistl %0" : "=m"(inherited));
        CHECK(inherited == 1);
        exec("/bin/process_tests.elf", "process_tests.elf check-fx");
        exit(1);
    }
    CHECK(wait(pid) == 0);
    unsigned short parent_control;
    asm volatile("fnstcw %0; fninit" : "=m"(parent_control) :: "st");
    CHECK(parent_control == control);

    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        exec("/bin/hello.elf", "hello.elf ELF64_ARG_OK");
        exit(1);
    }
    CHECK(wait(pid) == 0);
    print("EXEC_OK\n");
}

static void test_signal(int signal) {
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        sleep(60000);
        exit(1);
    }
    int sleeping = 0;
    for (int attempt = 0; attempt < 50 && !sleeping; attempt++) {
        struct process_info tasks[8];
        sleep(10);
        int count = get_processes(tasks, 8);
        CHECK(count >= 2 && count <= 8);
        for (int i = 0; i < count; i++)
            if (tasks[i].id == (unsigned int)pid && tasks[i].state == TASK_SLEEPING)
                sleeping = 1;
    }
    CHECK(sleeping && kill(pid, 0) == 0 && kill(pid, 31) == -1);
    CHECK(kill(pid, signal) == 0 && wait(pid) == 128 + signal);
}

static void test_running_child(void) {
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        for (;;) asm volatile("pause");
    }
    // The parent can run again only if IRQ0 preempts the child in Ring 3.
    sleep(30);
    CHECK(kill(pid, 9) == 0 && wait(pid) == 137);
}

static void test_interrupted_wait(void) {
    int parent = fork();
    CHECK(parent >= 0);
    if (!parent) {
        int child = fork();
        CHECK(child >= 0);
        if (!child) {
            sleep(60000);
            exit(1);
        }
        wait(child);
        exit(1);
    }

    unsigned int orphan = 0;
    for (int attempt = 0; attempt < 50 && !orphan; attempt++) {
        struct process_info tasks[8];
        sleep(10);
        int count = get_processes(tasks, 8);
        int waiting = 0;
        unsigned int child = 0;
        for (int i = 0; i < count; i++) {
            if (tasks[i].id == (unsigned int)parent) waiting = tasks[i].state == TASK_SLEEPING;
            if (tasks[i].id > (unsigned int)parent) child = tasks[i].id;
        }
        if (waiting) orphan = child;
    }
    CHECK(orphan && wait(orphan) == -1);
    CHECK(kill(parent, 9) == 0 && wait(parent) == 137);
    CHECK(kill(orphan, 9) == 0);
    for (int i = 0; i < 50 && kill(orphan, 0) == 0; i++) sleep(10);
    CHECK(kill(orphan, 0) == -1);
}

// All addresses in this ELF are above 4 GiB. Check a real timed wait,
// then deliver the same pending read after its original fd has closed.
static void test_async_pipe(void) {
    int ends[2], ring = uring_create(1);
    struct system_info start, end;
    struct uring_cqe cqe;
    char data[4] = {0};
    CHECK(ring >= 0 && pipe(ends) == 0);
    struct uring_sqe sqe = {
        .op = URING_OP_READ, .fd = ends[0], .buf = (void*)test_async_pipe, .len = 4, .uarg = 0xabcdef01,
    };
    CHECK(uring_submit(ring, &sqe) == -1);
    sqe.buf = (void*)0x7ffffffffffeul;
    CHECK(uring_submit(ring, &sqe) == -1);
    sqe.buf = data;
    CHECK(uring_submit(ring, &sqe) == 0 && close(ends[0]) == 0);
    CHECK(get_system_info(&start) == 0);
    CHECK(uring_wait(ring, &cqe, 1, 1050) == 0);
    CHECK(get_system_info(&end) == 0 && end.uptime_seconds > start.uptime_seconds);
    CHECK(write(ends[1], "pipe", 4) == 4);
    CHECK(uring_wait(ring, &cqe, 1, 1000) == 1 && cqe.res == 4 &&
          cqe.uarg == sqe.uarg && !memcmp(data, "pipe", 4));
    CHECK(uring_free(ring) == 0 && close(ends[1]) == 0);
    print("URING_TIMEOUT_OK\n");
}

static void test_queued_results(void) {
    // Collect one CQE at a time while the first request is still blocked.
    int ring = uring_create(3), pipes[3][2];
    char data[3] = {0};
    struct uring_cqe result;
    CHECK(ring >= 0);
    for (int i = 0; i < 3; i++) {
        CHECK(pipe(pipes[i]) == 0);
        struct uring_sqe sqe = {
            .op = URING_OP_READ, .fd = pipes[i][0], .buf = data + i, .len = 1, .uarg = 10 + i,
        };
        CHECK(uring_submit(ring, &sqe) == 0);
        CHECK(close(pipes[i][0]) == 0);
    }
    for (int i = 2; i >= 0; i--) {
        CHECK(uring_wait(ring, &result, 1, 0) == 0);
        CHECK(write(pipes[i][1], "abc" + i, 1) == 1);
        CHECK(uring_wait(ring, &result, 1, 1000) == 1);
        CHECK(result.res == 1 && result.uarg == 10u + i && result.fd == (unsigned int)pipes[i][0]);
        CHECK(data[i] == "abc"[i] && close(pipes[i][1]) == 0);
    }
    CHECK(uring_wait(ring, &result, 1, 0) == 0 && uring_free(ring) == 0);
    print("URING_COMPACTION_OK\n");
}

static void test_exec_io(void) {
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        int fds[2], ring = uring_create(1);
        char byte;
        CHECK(ring == 0 && pipe(fds) == 0);
        struct uring_sqe sqe = {.op = URING_OP_READ, .fd = fds[0], .buf = &byte, .len = 1};
        CHECK(uring_submit(ring, &sqe) == 0 && close(fds[0]) == 0);
        CHECK(dup2(fds[1], 91) == 91 && close(fds[1]) == 0);
        CHECK(chdir("/bin") == 0 && exec("/message.txt", "") == -1);
        struct uring_cqe result;
        CHECK(uring_wait(ring, &result, 1, 0) == 0);
        exec("process_tests.elf", "process_tests check-io");
        exit(1);
    }
    CHECK(wait(pid) == 0);
    char cwd[8];
    CHECK(getcwd(cwd, sizeof(cwd)) == 0 && !strcmp(cwd, "/"));
    print("EXEC_IO_LIFETIME_OK\n");
}

static int sleeping(int pid) {
    struct process_info tasks[8];
    int n = get_processes(tasks, 8);
    for (int i = 0; i < n; i++)
        if (tasks[i].id == (unsigned int)pid) return tasks[i].state == TASK_SLEEPING;
    return 0;
}

static int blocked(int pid) {
    for (int attempt = 0; attempt < 100; attempt++) {
        if (sleeping(pid)) return 1;
        sleep(10);
    }
    return 0;
}

static void test_interrupt_io(void) {
    for (int async = 0; async <= 1; async++) {
        int fds[2];
        CHECK(pipe(fds) == 0);
        int pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            char byte;
            close(fds[1]);
            if (async) {
                int ring = uring_create(1);
                struct uring_sqe sqe = {.op = URING_OP_READ, .fd = fds[0], .buf = &byte, .len = 1};
                struct uring_cqe cqe;
                CHECK(ring >= 0 && uring_submit(ring, &sqe) == 0);
                uring_wait(ring, &cqe, 1, 60000);
            } else {
                read(fds[0], &byte, 1);
            }
            exit(1);
        }
        CHECK(close(fds[0]) == 0 && blocked(pid));
        // No data and no timeout yet. The waiter must stay parked across
        // scheduling ticks even when the parent runs on a different CPU.
        for (int sample = 0; sample < 5; sample++) {
            sleep(10);
            CHECK(sleeping(pid));
        }
        CHECK(kill(pid, 9) == 0 && wait(pid) == 137);
        CHECK(write(fds[1], "x", 1) == -1 && close(fds[1]) == 0);
    }
    print("INTERRUPTED_IO_OK\n");
}

static void test_process_permissions(void) {
    int target = fork();
    CHECK(target >= 0);
    if (!target) {
        sleep(60000);
        exit(1);
    }
    int peer = fork();
    CHECK(peer >= 0);
    if (!peer) {
        CHECK(setgid(1001) == 0 && setuid(1001) == 0);
        CHECK(getuid() == 1001 && geteuid() == 1001 && getgid() == 1001);
        CHECK(setgid(0) == -1 && setuid(0) == -1);
        CHECK(wait(target) == -1 && kill(target, 0) == -1 && kill(target, 2) == -1);
        CHECK(open("/etc/shadow") < 0);
        CHECK(chdir("/root") < 0);
        exit(0);
    }
    CHECK(wait(peer) == 0 && kill(target, 0) == 0);
    CHECK(kill(target, 9) == 0 && wait(target) == 137);
    CHECK(getuid() == 0 && getgid() == 0);
    print("PROCESS_PERMISSIONS_OK\n");
}

static void test_exception(int signal) {
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        if (signal == 4) asm volatile("ud2");
        if (signal == 8) asm volatile("divl %%ecx" :: "a"(1), "d"(0), "c"(0));
        if (signal == 11) *(volatile int*)0x100000 = 1;
        exit(1);
    }
    CHECK(wait(pid) == 128 + signal);
}

int main(int argc, char** argv) {
    unsigned short cs;
    asm volatile("mov %%cs, %0" : "=r"(cs));
    CHECK((cs & 3) == 3 && (uintptr_t)main >= 0x100000000ul);
    if (argc == 2 && !strcmp(argv[1], "check-io")) {
        char cwd[16];
        CHECK(getcwd(cwd, sizeof(cwd)) == 0 && !strcmp(cwd, "/bin"));
        CHECK(uring_free(0) == -1 && write(91, "x", 1) == -1 && close(91) == 0);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "check-fx")) {
        unsigned short control, status;
        asm volatile("fnstcw %0; fnstsw %1" : "=m"(control), "=m"(status));
        return control != 0x037f || status != 0;
    }
    CHECK(argc == 1 && !argv[1] && !strcmp(argv[0], "/bin/process_tests.elf"));
    CHECK(!zeroed[0] && !zeroed[4999]);
    CHECK(write(1, (const char*)0x100000, 1) == -1);
    CHECK(write(1, (const char*)0x7fffffffffff, 2) == -1);
    CHECK(get_system_info((struct system_info*)(uintptr_t)main) == -1);
    CHECK(kill(0, 9) == -1 && kill(1, 9) == -1);
    print("RING3_OK\n");
    test_syscall();
    test_async_pipe();
    test_queued_results();
    test_exec_io();
    test_interrupt_io();
    test_process_permissions();
    test_fork();
    test_exec();
    test_signal(2);
    test_signal(9);
    test_running_child();
    test_interrupted_wait();
    test_exception(4);
    test_exception(8);
    test_exception(11);
    print("SIGNALS_OK\n");
    return 0;
}
