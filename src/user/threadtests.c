#include "lib/lib.h"
#include "lib/thread.h"
#include "lib/syscall_raw.h"

#define CHECK(expr) do { if (!(expr)) { print("thread test failed: " #expr "\n"); exit(1); } } while (0)

enum { WORKERS = 32, ITERATIONS = 64 };
static _Thread_local volatile unsigned tls_seed = 0x1234;
static _Thread_local volatile unsigned tls_zero;
static _Atomic unsigned ready, gate;
static thread_mutex mutex = THREAD_MUTEX_INIT;
static unsigned counter;
static unsigned apic[WORKERS];
static uintptr_t tls_addr[WORKERS];
static int ids[WORKERS];

static void notify(_Atomic unsigned* word) {
    (*word)++;
    CHECK(futex_wake(word, ~0u) >= 0);
}

static void await(_Atomic unsigned* word, unsigned wanted) {
    unsigned seen;
    while ((seen = *word) < wanted) {
        int result = futex_wait(word, seen, 5000);
        CHECK(!result || result == FUTEX_CHANGED);
    }
}

static int exercise(void* arg) {
    unsigned i = (uintptr_t)arg;
    unsigned leaf = 1, id;
    asm volatile("cpuid" : "+a"(leaf), "=b"(id) :: "rcx", "rdx", "memory");
    apic[i] = id >> 24;
    CHECK(tls_seed == 0x1234 && !tls_zero);
    tls_seed = i + 1;
    tls_zero = 123 + i;
    tls_addr[i] = (uintptr_t)&tls_seed;
    notify(&ready);
    await(&gate, 1);
    CHECK(thread_id() == ids[i] && thread_join(ids[i], NULL) == -1);
    unsigned short mode = 0x037f | ((i % 4) << 10);
    asm volatile("fldcw %0" :: "m"(mode));
    for (unsigned j = 0; j < ITERATIONS; j++) {
        unsigned size = 17 + (j * 73 + i) % 512;
        unsigned char* ptr = malloc(size);
        CHECK(ptr && !((uintptr_t)ptr & 15));
        memset(ptr, i, size);
        thread_mutex_lock(&mutex);
        unsigned value = counter;
        if (j == 0 && !i) sleep(10);
        counter = value + 1;
        thread_mutex_unlock(&mutex);
        if (!j) sleep(10);
        CHECK(tls_seed == i + 1 && tls_zero == 123 + i);
        unsigned short actual;
        asm volatile("fnstcw %0" : "=m"(actual));
        CHECK(actual == mode);
        for (unsigned k = 0; k < size; k++) CHECK(ptr[k] == i);
        free(ptr);
    }
    return -(int)i - 1;
}

static void wave(void) {
    CHECK(thread_id() == 0 && tls_seed == 0x1234 && !tls_zero);
    tls_seed = 99;
    for (unsigned i = 0; i < WORKERS; i++) {
        ids[i] = thread_create(exercise, (void*)(uintptr_t)i);
        CHECK(ids[i] > 0);
    }
    await(&ready, WORKERS);
    CHECK(fork() == -1 && fork_foreground() == -1);
    CHECK(exec("/bin/hello.elf", "") == -1 && setuid(1) == -1 && setgid(1) == -1);
    CHECK(raw_syscall1(20, raw_syscall1(20, 0) - 1) == (uintptr_t)-1);
    notify(&gate);
    unsigned cpus = thread_cpu_count();
    CHECK(cpus && cpus <= WORKERS);
    for (int i = WORKERS - 1; i >= 0; i--) {
        int status;
        CHECK(thread_join(ids[i], &status) == 0 && status == -i - 1);
        CHECK(thread_join(ids[i], NULL) == -1);
        for (int j = 0; j < i; j++) {
            CHECK(tls_addr[i] != tls_addr[j]);
            CHECK((apic[i] == apic[j]) == ((unsigned)(i - j) % cpus == 0));
        }
    }
    CHECK(counter == WORKERS * ITERATIONS && tls_seed == 99 && tls_zero == 0);
    char digits[3] = {0};
    if (cpus >= 10) digits[0] = '0' + cpus / 10;
    digits[cpus >= 10] = '0' + cpus % 10;
    print("THREAD_CPUS_"); print(digits); print("_OK\nTHREAD_TLS_HEAP_OK\n");
}

static _Atomic unsigned event, awake;
static int park(void* arg) {
    (void)arg;
    CHECK(futex_wait(&event, 0, FUTEX_FOREVER) == 0);
    notify(&awake);
    return 17;
}

static void futex_tests(void) {
    CHECK(futex_wait(&event, 42, FUTEX_FOREVER) == FUTEX_CHANGED);
    CHECK(futex_wait(&event, 0, 0) == FUTEX_TIMEOUT);
    CHECK(futex_wait(&event, 0, 20) == FUTEX_TIMEOUT);
    CHECK(futex_wake(&event, 1) == 0);
    CHECK(futex_wait(NULL, 0, 0) == -1 && futex_wake((void*)1, 1) == -1);
    CHECK(futex_wait((void*)((char*)&event + 1), 0, 0) == -1);
    CHECK(futex_wake((void*)park, 1) == -1);
    CHECK(raw_syscall1(SYS_SET_TLS, 1ul << 47) == (uintptr_t)-1);
    CHECK(thread_create(NULL, NULL) == -1 && thread_create((thread_fn)&event, NULL) == -1);
    CHECK(raw_syscall3(SYS_THREAD_CREATE, (uintptr_t)&event, (uintptr_t)park, 0) == (uintptr_t)-1);
    CHECK(thread_join(0, NULL) == -1 && thread_join(999999, NULL) == -1);

    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(tls_seed == 99);
        tls_seed = 100;
        CHECK(futex_wait(&event, 0, 150) == FUTEX_TIMEOUT);
        exit(0);
    }
    for (int i = 0; i < 4; i++) CHECK((ids[i] = thread_create(park, NULL)) > 0);
    CHECK(futex_wake(&event, 0) == 0);
    while (!futex_wake(&event, 1)) sleep(10);
    await(&awake, 1);
    CHECK(awake == 1);
    unsigned woken = 1;
    while (woken < 4) {
        sleep(10);
        int n = futex_wake(&event, ~0u);
        CHECK(n >= 0 && n <= 3);
        woken += n;
    }
    for (int i = 0; i < 4; i++) CHECK(thread_join(ids[i], NULL) == 0);
    CHECK(awake == 4 && wait(child) == 0 && tls_seed == 99);
    print("THREAD_FUTEX_OK\n");
}

static int fds[2];
static _Atomic unsigned reading;
static int reader(void* arg) {
    (void)arg;
    char byte;
    CHECK(chdir("/bin") == 0);
    umask(077);
    notify(&reading);
    CHECK(read(fds[0], &byte, 1) == 1 && byte == 'x');
    return open("/message.txt");
}

static int abandon_ring(void* arg) {
    (void)arg;
    int ring = uring_create(1);
    char byte;
    struct uring_sqe sqe = {.fd = fds[0], .buf = &byte, .len = 1};
    CHECK(ring >= 0 && uring_submit(ring, &sqe) == 0);
    thread_exit(42);
}

static void files(void) {
    CHECK(pipe(fds) == 0);
    int id = thread_create(reader, NULL);
    CHECK(id > 0);
    await(&reading, 1);
    sleep(30);
    char cwd[256];
    CHECK(getcwd(cwd, sizeof(cwd)) == 0 && !strcmp(cwd, "/bin"));
    CHECK(umask(022) == 077 && chdir("/") == 0);
    CHECK(close(fds[0]) == 0 && open("/dev/null") == fds[0]);
    CHECK(write(fds[1], "x", 1) == 1);
    int fd;
    CHECK(thread_join(id, &fd) == 0 && fd >= 0);
    CHECK(read(fd, cwd, 1) == 1 && close(fd) == 0);
    CHECK(close(fds[0]) == 0 && close(fds[1]) == 0);
    CHECK(pipe(fds) == 0);
    for (int i = 0; i < 12; i++) {
        int status;
        id = thread_create(abandon_ring, NULL);
        CHECK(id > 0 && thread_join(id, &status) == 0 && status == 42);
    }
    CHECK(close(fds[0]) == 0 && write(fds[1], "x", 1) == -1 && close(fds[1]) == 0);
    print("THREAD_FILES_OK\n");
}

static int nested(void* arg) {
    uintptr_t depth = (uintptr_t)arg;
    if (!depth) return 42;
    int id = thread_create(nested, (void*)(depth - 1)), status;
    CHECK(id > 0 && thread_join(id, &status) == 0);
    return status + 1;
}

static _Atomic unsigned joining, done;
static int pair[2];

static int join_peer(void* arg) {
    await(&joining, 1);
    int status;
    int result = thread_join(pair[(uintptr_t)arg ^ 1], &status);
    if (!result) CHECK(status == 23);
    notify(&done);
    return result ? 23 : 24;
}

static int join_target(void* arg) {
    int status;
    int result = thread_join((uintptr_t)arg, &status);
    if (!result) CHECK(status == 42);
    return result;
}

static void competing_joins(void) {
    // Whichever thread inserts the second edge must reject the cycle.
    for (uintptr_t i = 0; i < 2; i++)
        CHECK((pair[i] = thread_create(join_peer, (void*)i)) > 0);
    notify(&joining);
    await(&done, 2);
    int status = 0;
    int a = thread_join(pair[0], &status);
    int b = thread_join(pair[1], &status);
    CHECK(a + b == -1 && status == 24);

    int target = thread_create(nested, NULL);
    CHECK(target > 0);
    for (int i = 0; i < 2; i++)
        CHECK((pair[i] = thread_create(join_target, (void*)(uintptr_t)target)) > 0);
    CHECK(!thread_join(pair[0], &a) && !thread_join(pair[1], &b));
    CHECK(a + b == -1 && thread_join(target, NULL) == -1);
}

static void pressure(void) {
    struct system_info info;
    CHECK(!get_system_info(&info));
    if (info.memory_total_kib > 16384) return;
    // Leave room for a kernel task, but too few frames for its entire
    // user stack. Repeated failures must not consume frames or leave IDs.
    uintptr_t base = raw_syscall1(20, 0), end = base;
    for (;;) {
        unsigned free_kib = info.memory_total_kib - info.memory_used_kib;
        if (free_kib <= 40) break;
        end += free_kib > 304 ? 256 * 1024 : 4096;
        CHECK(raw_syscall1(20, end) == end);
        CHECK(!get_system_info(&info));
    }
    unsigned before = info.memory_used_kib;
    for (int i = 0; i < 4; i++) CHECK(thread_create(nested, NULL) == -1);
    CHECK(!get_system_info(&info) && info.memory_used_kib == before);
    CHECK(raw_syscall1(20, base) == base);
    int id = thread_create(nested, NULL), status;
    CHECK(id > 0 && !thread_join(id, &status) && status == 42);
    print("THREAD_OOM_RECOVERY_OK\n");
}

static int end_group(void* arg) {
    if (!arg) exit(35);
    if ((uintptr_t)arg == 1) asm volatile("ud2");
    if ((uintptr_t)arg == 2) {
        uintptr_t sp;
        asm volatile("mov %%rsp, %0" : "=r"(sp));
        // Walk down to the guard without skipping over it.
        for (;;) {
            sp -= 4096;
            *(volatile char*)sp = 0;
        }
    }
    sleep(30);
    return 1;
}

static void lifetime(void) {
    for (int i = 0; i < 4; i++) {
        int id = thread_create(nested, (void*)5), status;
        CHECK(id > 0 && thread_join(id, &status) == 0 && status == 47);
    }
    competing_joins();
    print("THREAD_JOIN_OK\n");
    int expected[] = {35, 132, 139, 43, 137, 130};
    for (uintptr_t i = 0; i < 6; i++) {
        CHECK(pipe(fds) == 0);
        int child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(close(fds[0]) == 0);
            if (i != 3) CHECK(thread_create(park, NULL) > 0);
            if (i < 4) {
                int id = thread_create(end_group, (void*)i);
                CHECK(id > 0);
                if (i == 3) thread_exit(43);
                CHECK(thread_join(id, NULL) == 0);
            } else {
                CHECK(write(fds[1], "r", 1) == 1);
                sleep(60000);
            }
            exit(1);
        }
        CHECK(close(fds[1]) == 0);
        char byte;
        if (i >= 4) {
            CHECK(read(fds[0], &byte, 1) == 1);
            sleep(20);
            CHECK(kill(child, i == 4 ? 9 : 2) == 0);
        }
        CHECK(wait(child) == expected[i]);
        CHECK(read(fds[0], &byte, 1) == 0 && close(fds[0]) == 0);
    }
    print("THREAD_EXIT_OK\n");
}

int main(void) {
    struct service_usage u;
    CHECK(get_service_usage(&u) == -1);
    // Start the full worker wave in a COW image while the parent keeps
    // the old mappings. Several CPUs can fault on the same globals.
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        wave();
        exit(0);
    }
    CHECK(!wait(pid) && !ready && !counter && tls_seed == 0x1234);
    tls_seed = 99;
    print("THREAD_COW_OK\n");
    futex_tests();
    files();
    lifetime();
    pressure();
    return 0;
}
