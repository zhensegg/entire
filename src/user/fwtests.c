#include "lib/lib.h"
#include "lib/thread.h"

#define CHECK(x) do { if (!(x)) { print("fw test failed: " #x "\n"); exit(1); } } while (0)
#define CLOSED "default in drop\ndefault out drop log\n"
#define INVALID "default in allow\ndefault out allow\nallow in tcp dport=0\n"
#define APPLY(text) CHECK(!fw_control(FW_APPLY, (text), sizeof(text) - 1))

static char saved[] =
    "default in drop log\ndefault out allow\n"
    "allow in any state=established\n"
    "allow in tcp state=new dport=8080 dst=10.0.2.15\n"
    "allow in udp dport=7878 rate=1 burst=2 log\n";
static char blocked[] = CLOSED "drop in tcp dport=8080 log\ndrop in udp dport=7878 log\n";
static struct fw_snapshot s;

static void snapshot(void) {
    CHECK(!fw_control(FW_STATUS, &s, sizeof(s)));
}

static void cli(const char* args) {
    int pid = spawn("/bin/fw.elf", args);
    CHECK(pid > 0 && !wait(pid));
}

static int async_io(int op, int fd, char* data, unsigned size) {
    int ring = uring_create(1);
    struct uring_sqe sqe = {.op=op, .fd=fd, .buf=data, .len=size};
    struct uring_cqe result;
    CHECK(ring >= 0 && !uring_submit(ring, &sqe));
    CHECK(uring_wait(ring, &result, 1, 2000) == 1 && !uring_free(ring));
    return result.res;
}

static void ping_blocked(void) {
    int fd = open("/net/icmp/ctl");
    char reply[64] = {0};
    CHECK(fd >= 0 && write(fd, "ping 10.0.2.2", 13) == 13);
    CHECK(read(fd, reply, sizeof(reply)) > 0 && !strcmp(reply, "no reply\n"));
    close(fd);
}

static void denied(void) {
    int tcp = open("/net/tcp/ctl");
    int udp = open("/net/udp/ctl");
    char connect[] = "connect 10.0.2.2 15555";
    CHECK(tcp >= 0 && udp >= 0 && write(tcp, connect, sizeof(connect)-1) < 0);
    CHECK(write(udp, connect, sizeof(connect)-1) > 0);
    int data = open("/net/udp/0/data");
    CHECK(data >= 0 && write(data, "x", 1) == -1);
    CHECK(async_io(URING_OP_WRITE, data, "y", 1) == -1);
    close(data);
    close(udp);
    close(tcp);
    ping_blocked();
    snapshot();
    CHECK(s.dropped[FW_OUT] >= 4 && !s.allowed[FW_OUT]);
}

static void permissions(void) {
    CHECK(fw_control(FW_STATUS, NULL, sizeof(s)) < 0);
    CHECK(fw_control(FW_APPLY, NULL, 1) < 0);
    CHECK(fw_control(FW_CHECK, saved, FW_MAX_CONFIG + 1) < 0);
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setuid(1234) && open(FW_CONFIG) < 0);
        CHECK(fw_control(FW_STATUS, &s, sizeof(s)) < 0);
        CHECK(fw_control(FW_APPLY, saved, sizeof(saved) - 1) < 0);
        CHECK(fw_control(FW_SAVE, saved, sizeof(saved) - 1) < 0);
        CHECK(fw_control(FW_RELOAD, NULL, 0) < 0 && fw_control(FW_RESET, NULL, 0) < 0);
        exit(0);
    }
    CHECK(!wait(child));
}

static _Atomic unsigned go, done;
static int publish(void* arg) {
    while (!go) futex_wait(&go, 0, 1000);
    for (unsigned i = 0; i < 64; i++) {
        if ((i + (uintptr_t)arg) & 1) APPLY(CLOSED);
        else APPLY(blocked);
    }
    done++;
    return 0;
}

static void concurrent(void) {
    APPLY(CLOSED);
    snapshot();
    unsigned long generation = s.generation;
    int a = thread_create(publish, NULL), b = thread_create(publish, (void*)1);
    CHECK(a > 0 && b > 0);
    go = 1;
    futex_wake(&go, ~0u);
    do {
        snapshot();
        CHECK((!s.rules && !strcmp(s.config, CLOSED)) ||
              (s.rules == 2 && !strcmp(s.config, blocked)));
        ping_blocked();
        sleep(10);
    } while (done != 2);
    CHECK(!thread_join(a, NULL) && !thread_join(b, NULL));
    snapshot();
    CHECK(s.generation == generation + 128);
    print("FW_ATOMIC_OK\n");
}

int main(int argc, char** argv) {
    if (argc != 2 || (strcmp(argv[1], "exercise") && strcmp(argv[1], "verify") &&
                      strcmp(argv[1], "locked"))) {
        print("Run make fwtests on a disposable disk.\n");
        return 1;
    }
    snapshot();
    if (!strcmp(argv[1], "locked")) {
        CHECK(!s.generation && !s.size);
        denied();
        print("FW_LOCKDOWN_OK\n");
        return 0;
    }
    CHECK(s.generation == 1);
    if (!strcmp(argv[1], "verify")) {
        CHECK(s.rules == 3 && !strcmp(saved, s.config));
        print("FW_REBOOT_OK\n");
        return 0;
    }
    permissions();
    concurrent();
    APPLY(blocked);
    denied();
    snapshot();
    unsigned long generation = s.generation;
    CHECK(fw_control(FW_SAVE, INVALID, sizeof(INVALID)-1) == 3);
    CHECK(!chmod(FW_CONFIG, 0644));
    CHECK(fw_control(FW_RELOAD, NULL, 0) < 0);
    CHECK(!chmod(FW_CONFIG, 0600));
    snapshot();
    CHECK(s.generation == generation && !strcmp(s.config, blocked));
    CHECK(!fw_control(FW_RESET, NULL, 0));
    snapshot();
    CHECK(!s.dropped[FW_OUT] && s.generation == generation);
    cli("fw check /etc/firewall.conf");
    cli("fw reload");
    APPLY(blocked);
    int ctl = open("/net/udp/ctl");
    CHECK(ctl >= 0 && write(ctl, "announce 7878", 13) == 13);
    int data = open("/net/udp/0/data");
    CHECK(data >= 0);
    struct service_info info;
    for (int i = 0; i < 500; i++) {
        CHECK(service_info(0, &info) == 1);
        if (info.state == SERVICE_RUNNING) break;
        sleep(20);
    }
    CHECK(info.state == SERVICE_RUNNING);
    print("FW_DROP_READY\n");
    for (int i = 0; i < 500; i++) {
        snapshot();
        if (s.rule[0].packets && s.rule[1].packets) break;
        sleep(20);
    }
    CHECK(s.rule[0].packets && s.rule[1].packets);
    sleep(400);
    // Admit the SYN but deny the kernel's outbound SYN-ACK.
    APPLY(CLOSED "allow in tcp dport=8080 state=new\n");
    print("FW_REPLY_READY\n");
    for (int i = 0; i < 500; i++) {
        snapshot();
        if (s.rule[0].packets && s.dropped[FW_OUT]) break;
        sleep(20);
    }
    CHECK(s.rule[0].packets && s.dropped[FW_OUT] && !s.allowed[FW_OUT]);
    sleep(400);
    CHECK(!create_file("/fw.test"));
    int fd = open("/fw.test");
    CHECK(fd >= 0 && write(fd, saved, sizeof(saved)-1) == sizeof(saved)-1 && !close(fd));
    cli("fw apply /fw.test");
    cli("fw save /fw.test");
    CHECK(!unlink("/fw.test"));
    snapshot();
    CHECK(!strcmp(s.config, saved));
    print("FW_ALLOW_READY\n");
    for (int i = 0; i < 1500; i++) {
        snapshot();
        if (s.rule[2].limited && s.rule[1].packets >= 32) break;
        sleep(20);
    }
    CHECK(s.rule[2].limited && s.rule[1].packets >= 32 && s.rule[0].packets >= 32);
    CHECK(s.suppressed && s.dropped[FW_IN] >= s.rule[2].limited);
    char buf[16];
    CHECK(async_io(URING_OP_READ, data, buf, sizeof(buf)) == 4 && !memcmp(buf, "pass", 4));
    close(data);
    close(ctl);
    cli("fw list");
    cli("fw status");
    print("FW_TRAFFIC_OK\n");
    return 0;
}
