#include "../lib/lib.h"
#include "../lib/process.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("stress64 failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

enum { ROUNDS = 32, WORKERS = 4, SIZE = 96 * 1024 + 19, GUARD = 0x5a };
static char sent[SIZE], received[SIZE + 1];
static const char* paths[WORKERS] = {
    "/mix0.bin", "/fat32/mix1.bin", "/mix2.bin", "/fat32/mix3.bin"
};

static void submit(int ring, int op, int fd, char* buf, int size, unsigned int tag) {
    struct uring_sqe sqe = { .op = op, .fd = fd, .buf = buf, .len = size, .uarg = tag };
    CHECK(uring_submit(ring, &sqe) == 0);
}

// Observe the executing QEMU CPU from Ring 3, independently of the
// kernel's startup log. Do not count an AP that only ran its idle loop.
static unsigned cpu_id(void) {
    unsigned id, leaf = 1;
    asm volatile("cpuid" : "=b"(id), "+a"(leaf) : : "rcx", "rdx", "memory");
    return id >> 24;
}

static volatile char cow_page[4096] __attribute__((aligned(4096)));

static void live_owner(void) {
    int ready[2], input[2];
    CHECK(pipe(ready) == 0 && pipe(input) == 0);
    cow_page[0] = 'A';
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        int ring = uring_create(1);
        CHECK(ring >= 0 && cow_page[0] == 'A');
        submit(ring, URING_OP_READ, input[0], (char*)cow_page, 1, 7);
        CHECK(write(ready[1], "R", 1) == 1);
        // Keep the old read-only translation hot while the poll worker
        // breaks COW on our behalf. No yield or syscall to reload CR3.
        while (cow_page[0] == 'A') asm volatile("pause");
        struct uring_cqe result;
        CHECK(cow_page[0] == 'B' && uring_wait(ring, &result, 1, 1000) == 1);
        CHECK(result.res == 1 && result.uarg == 7);
        CHECK(write(ready[1], "K", 1) == 1);
        for (;;) asm volatile("pause");
    }
    CHECK(close(ready[1]) == 0 && close(input[0]) == 0);
    char mark;
    CHECK(read(ready[0], &mark, 1) == 1 && mark == 'R');
    sleep(20);
    CHECK(write(input[1], "B", 1) == 1);
    CHECK(read(ready[0], &mark, 1) == 1 && mark == 'K');
    sleep(20);
    CHECK(kill(pid, 9) == 0 && wait(pid) == 137 && cow_page[0] == 'A');
    CHECK(close(ready[0]) == 0 && close(input[1]) == 0);
    print("LIVE_COW_SIGNAL_OK\n");
}

enum { FANOUT = 32, APIC_IDS = 255, RECORD = 128 };
static unsigned char present[APIC_IDS];

// Start a wave together, including on machines with sparse APIC IDs.
// Each grandchild writes through the same inherited open file description.
// The ordering is unconstrained, but every record must occur exactly once.
static unsigned fork_wave(void) {
    const char* path = "/smp.bin";
    int ready[2], gate[2], children[FANOUT];
    CHECK(create_file(path) == 0);
    int out = open(path);
    CHECK(out >= 0 && pipe(ready) == 0 && pipe(gate) == 0);
    cow_page[0] = 0;
    for (int i = 0; i < FANOUT; i++) {
        children[i] = fork();
        CHECK(children[i] >= 0);
        if (children[i]) continue;
        CHECK(close(ready[0]) == 0 && close(gate[1]) == 0);
        unsigned cpu = cpu_id();
        CHECK(cpu < APIC_IDS);
        unsigned char id = cpu;
        CHECK(write(ready[1], (char*)&id, 1) == 1);
        char token;
        CHECK(read(gate[0], &token, 1) == 1 && token == 'G');
        CHECK(cow_page[0] == 0);
        cow_page[0] = i + 1;
        int child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(cow_page[0] == i + 1);
            cow_page[0] = -1;
            char record[RECORD];
            memset(record, i + 1, sizeof(record));
            CHECK(write(out, record, sizeof(record)) == sizeof(record));
            exit(17);
        }
        CHECK(wait(child) == 17 && cow_page[0] == i + 1 && cpu_id() == cpu);
        exit(256 + cpu);
    }
    CHECK(close(ready[1]) == 0 && close(gate[0]) == 0);
    unsigned count = 0;
    for (int i = 0; i < FANOUT; i++) {
        unsigned char id;
        CHECK(read(ready[0], (char*)&id, 1) == 1 && id < APIC_IDS);
        if (!present[id]) count++;
        present[id] = 1;
    }
    char tokens[FANOUT];
    memset(tokens, 'G', sizeof(tokens));
    CHECK(write(gate[1], tokens, sizeof(tokens)) == sizeof(tokens));
    CHECK(close(gate[1]) == 0 && close(ready[0]) == 0 && close(out) == 0);
    for (int i = FANOUT - 1; i >= 0; i--) {
        int status = wait(children[i]);
        CHECK(status >= 256 && status < 256 + APIC_IDS && present[status - 256]);
    }
    CHECK(cow_page[0] == 0);
    int in = open(path);
    CHECK(in >= 0);
    char record[RECORD];
    unsigned seen = 0;
    for (int i = 0; i < FANOUT; i++) {
        CHECK(read(in, record, RECORD) == RECORD);
        unsigned index = (unsigned char)record[0] - 1u;
        CHECK(index < FANOUT && !(seen & (1u << index)));
        seen |= 1u << index;
        for (int j = 1; j < RECORD; j++) CHECK(record[j] == record[0]);
    }
    CHECK(read(in, record, 1) == 0 && close(in) == 0 && unlink(path) == 0);
    print("SMP_SHARED_OFFSET_OK\n");
    return count;
}

static void worker(const char* path, int seed) {
    unsigned cpu = cpu_id();
    CHECK(cpu < APIC_IDS);
    // Dirty private COW pages in user mode. Let the disk worker break COW
    // on the receive buffer, including the last partial page.
    for (int i = 0; i < SIZE; i++) sent[i] = 1 + (i ^ (i >> 10) ^ seed) % 251;
    CHECK(create_file(path) == 0);
    int out = open(path), in = open(path);
    CHECK(out >= 0 && in >= 0);
    int fds[2];
    CHECK(pipe(fds) == 0);
    int ring = uring_create(3);
    CHECK(ring >= 0);
    char byte = 0;
    struct uring_cqe cqe;
    submit(ring, URING_OP_READ, fds[0], &byte, 1, 0);
    CHECK(uring_wait(ring, &cqe, 1, 20) == 0);

    // Independent offsets on the same file. The disk queue preserves order
    // while the pipe may complete before, between or after these requests.
    submit(ring, URING_OP_WRITE, out, sent, SIZE, 1);
    submit(ring, URING_OP_READ, in, received, SIZE + 1, 2);
    CHECK(close(out) == 0 && close(in) == 0);
    CHECK(write(fds[1], "P", 1) == 1);
    unsigned int seen = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(uring_wait(ring, &cqe, 1, 10000) == 1);
        CHECK(cqe.uarg < 3 && !(seen & (1u << cqe.uarg)));
        seen |= 1u << cqe.uarg;
        CHECK(cqe.op == (cqe.uarg == 1 ? URING_OP_WRITE : URING_OP_READ));
        if (cqe.res != (cqe.uarg ? SIZE : 1)) {
            char value[9];
            hex_to_str(cqe.res, value);
            print(path);
            print(cqe.uarg == 0 ? " pipe" : cqe.uarg == 1 ? " write" : " read");
            print(" unexpected result 0x");
            print(value);
            print("\n");
            exit(1);
        }
        CHECK(cqe.fd == (unsigned int)(cqe.uarg == 0 ? fds[0] : cqe.uarg == 1 ? out : in));
    }
    CHECK(uring_wait(ring, &cqe, 1, 0) == 0 && byte == 'P');
    CHECK(!memcmp(sent, received, SIZE) && received[SIZE] == GUARD);
    CHECK(unlink(path) == 0);

    // Alternate explicit cancellation with implicit cleanup on process exit.
    submit(ring, URING_OP_READ, fds[0], &byte, 1, 3);
    if ((seed ^ (seed / WORKERS)) & 1) CHECK(uring_free(ring) == 0);
    CHECK(cpu_id() == cpu);
    exit(256 + cpu);
}

int main(void) {
    struct system_info warm = {0}, now;
    struct process_info tasks[2];
    memset(received, GUARD, sizeof(received));
    live_owner();
    unsigned count = fork_wave();
    unsigned char exercised[APIC_IDS] = {0};
    unsigned samples = 0;
    int network = spawn("/bin/nettests.elf", "nettests.elf");
    CHECK(network > 0);
    for (int round = 0; round < ROUNDS; round++) {
        int children[WORKERS];
        for (int i = 0; i < WORKERS; i++) {
            children[i] = fork();
            CHECK(children[i] >= 0);
            if (!children[i]) worker(paths[i], round * WORKERS + i);
        }
        // Each complete rotation must visit all CPUs exactly once.
        for (int i = 0; i < WORKERS; i++) {
            int status = wait(children[i]);
            CHECK(status >= 256 && status < 256 + APIC_IDS);
            unsigned id = status - 256;
            CHECK(present[id] && !exercised[id]);
            exercised[id] = 1;
            if (++samples == count) {
                memset(exercised, 0, sizeof(exercised));
                samples = 0;
            }
        }
        if (!round) CHECK(wait(network) == 0);
        CHECK(get_processes(tasks, 2) == 1 && tasks[0].state == TASK_RUNNING);
        for (int i = 0; i < SIZE; i++) CHECK(sent[i] == 0 && received[i] == GUARD);
        CHECK(get_system_info(&now) == 0);
        // kmalloc keeps pages for reuse. Allow some variation after warm-up,
        // but catch even one lost page per worker across the remaining rounds.
        if (round == 3) warm = now;
        if (round > 3) CHECK(now.memory_used_kib <= warm.memory_used_kib + 64);
    }
    char marker[] = "WORKER_CPUS_00_OK\n";
    marker[12] = '0' + count / 10;
    marker[13] = '0' + count % 10;
    if (count < 10) memmove(marker + 12, marker + 13, sizeof(marker) - 13);
    print(marker);
    print("MIXED_COW_IO_OK\n");
    print("MIXED_REAP_OK\n");
    return 0;
}
