// Exercise the exact freestanding policy compiler and matcher with a virtual clock.
#include "kernel/net/policy.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define DEFAULTS "default in drop log\ndefault out allow\n"
static struct fw_policy policy;
static char text[FW_MAX_CONFIG + 1];

static int compile(const char* source) {
    strcpy(text, source);
    return fw_compile(&policy, text, strlen(text));
}

int main(void) {
    const char* bad[] = {
        "", "default in drop", DEFAULTS "default in allow", DEFAULTS "default out allow",
        DEFAULTS "allow incoming tcp", DEFAULTS "allow in udp state=maybe",
        DEFAULTS "allow in icmp dport=5", DEFAULTS "allow in any type=8",
        DEFAULTS "allow in tcp sport=15-14", DEFAULTS "drop in tcp sport=65536",
        DEFAULTS "allow in tcp dport=0", DEFAULTS "allow in tcp dport=22 dport=33",
        DEFAULTS "allow in tcp src=256.0.0.1", DEFAULTS "allow in udp src=1.2.3.4/33",
        DEFAULTS "allow in udp dst=10.1.1.1/8", DEFAULTS "allow in any src=0.0.0.0/",
        DEFAULTS "allow in any src=1.2.3", DEFAULTS "allow in tcp dport=01",
        DEFAULTS "allow in any rate=0", DEFAULTS "drop in tcp rate=1",
        DEFAULTS "allow in icmp burst=90", DEFAULTS "allow out udp rate=3",
        DEFAULTS "allow in tcp dport=42949672960", DEFAULTS "allow in udp log log",
        DEFAULTS "allow in any\033", DEFAULTS "allow in any\rdefault in allow"
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) assert(compile(bad[i]) > 0);
    char nul[] = DEFAULTS "allow in any\0 unexpected";
    assert(fw_compile(&policy, nul, sizeof(nul) - 1) == 3);
    static char many[FW_MAX_CONFIG + 1] = DEFAULTS;
    for (unsigned i = 0; i < FW_MAX_RULES; i++) strcat(many, "drop out tcp\n");
    assert(!compile(many));
    assert(compile(strcat(many, "drop in any")) > 0);

    const char* valid = DEFAULTS
        "drop in tcp src=10.0.0.4 log\r\n"
        "allow in tcp src=10.0.0.0/24 dst=10.0.0.1 sport=100-200 dport=65535 state=new\n"
        "allow in icmp type=8 rate=2 burst=2 log\n"
        "allow in any state=established src=0.0.0.0/0 # return traffic";
    assert(!compile(valid) && !strcmp(policy.stats.config, valid));
    unsigned line;
    struct fw_packet p = {.proto=6, .src=0x0a000004, .dst=0x0a000001, .sport=100,
                          .dport=65535, .bytes=60, .state=FW_NEW};
    assert(!fw_match(&policy, &p, 0, 100, 0, &line) && line == 3);
    p.src++;
    assert(fw_match(&policy, &p, 0, 100, 0, &line) && !line);
    p.sport = 200;
    assert(fw_match(&policy, &p, 0, 100, 0, &line));
    p.sport++;
    assert(!fw_match(&policy, &p, 0, 100, 0, &line) && line == 1);
    assert(policy.stats.rule[1].bytes == 120);
    p.sport = 100;
    p.src += 256;
    assert(!fw_match(&policy, &p, 0, 100, 0, &line));
    p.state = FW_ESTABLISHED;
    assert(fw_match(&policy, &p, 0, 100, 0, &line));
    p.direction = FW_OUT;
    assert(fw_match(&policy, &p, 0, 100, 1, &line) && !policy.stats.allowed[FW_OUT]);
    p = (struct fw_packet){.proto=1, .type=8, .state=FW_NEW};
    for (int i = 0; i < 2; i++) assert(fw_match(&policy, &p, 0, 100, 0, &line) && line == 5);
    assert(!fw_match(&policy, &p, 0, 100, 0, &line));
    assert(!fw_match(&policy, &p, 49, 100, 0, &line));
    assert(fw_match(&policy, &p, 50, 100, 0, &line));
    assert(fw_match(&policy, &p, 1ul << 40, 100, 0, &line));
    assert(policy.stats.rule[2].limited == 2);
    puts("FIREWALL_POLICY_OK");
}
