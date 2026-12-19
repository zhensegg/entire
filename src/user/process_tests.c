#include "../lib/lib.h"
#include "../lib/process.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("process test failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

static volatile int shared = 17;
static volatile unsigned char zeroed[5000];
static struct system_info snapshot;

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
    test_async_pipe();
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
