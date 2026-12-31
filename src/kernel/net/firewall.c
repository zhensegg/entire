#include "policy.h"
#include "net.h"
#include "kernel/log.h"
#include "kernel/task.h"
#include "drivers/pit/pit.h"
#include "fs/fs.h"
#include "lib/lib.h"

// A zero-initialized policy denies both directions even on startup OOM.
// All readers finish under the scheduler lock. Only the publisher touches
// the retired allocation after dropping that lock.
static struct fw_policy lockdown;
static struct fw_policy* active = &lockdown;
static unsigned long log_window;
static unsigned logged;

int firewall_permit(const struct fw_packet* packet, int preflight) {
    unsigned line;
    unsigned long now = get_ticks64();
    int pass = fw_match(active, packet, now, PIT_TICKS_PER_SECOND, preflight, &line);
    if (!line) return pass;
    if (now - log_window >= PIT_TICKS_PER_SECOND) {
        log_window = now;
        logged = 0;
    }
    if (logged >= 4) {
        active->stats.suppressed++;
        return pass;
    }
    logged++;
    char src[16], dst[16], text[160];
    net_ip_str(packet->src, src);
    net_ip_str(packet->dst, dst);
    sprintf(text, "fw %s %s line=%u proto=%u %s:%u -> %s:%u",
            packet->direction == FW_IN ? "in" : "out", pass ? "allow" : "drop",
            line, packet->proto, src, packet->sport, dst, packet->dport);
    journal_system(text);
    return pass;
}

// Called with the recursive disk lock covering both validation and use.
static int read_config(char* text) {
    struct fs_stat st;
    if (fs_stat("/etc", &st) < 0 || st.uid || (st.mode & 0177022u) != 040000u ||
        fs_stat(FW_CONFIG, &st) < 0 || st.uid || st.gid ||
        (st.mode & 0177777u) != 0100600u || st.size > FW_MAX_CONFIG) return -1;
    int fd = fs_open(FW_CONFIG);
    if (fd < 0) return -1;
    int n = fs_read(fd, text, st.size);
    fs_close(fd);
    return n == (int)st.size ? n : -1;
}

static void reset_counter(struct fw_counter* c) {
    c->packets = c->bytes = c->limited = 0;
}

static void reset_stats(struct fw_snapshot* s) {
    s->suppressed = 0;
    for (unsigned i = 0; i < 2; i++) {
        s->allowed[i] = s->dropped[i] = 0;
        reset_counter(&s->defaults[i]);
    }
    for (unsigned i = 0; i < s->rules; i++) reset_counter(&s->rule[i]);
}

int firewall_control(unsigned op, void* buffer, unsigned size) {
    if (op == FW_STATUS || op == FW_RESET) {
        uintptr_t flags = irq_save();
        if (op == FW_RESET) reset_stats(&active->stats);
        else memcpy(buffer, &active->stats, sizeof(active->stats));
        irq_restore(flags);
        return 0;
    }
    struct fw_policy* candidate = kmalloc(sizeof(*candidate));
    char* scratch = kmalloc(FW_MAX_CONFIG + 1);
    int rc = -1;
    if (!candidate || !scratch) goto done;
    // Serialize control operations without blocking packet processing.
    // Copy user bytes exactly once. Only validated kernel bytes reach disk.
    if (op != FW_RELOAD) memcpy(scratch, buffer, size);
    fs_lock_disk();
    if (op == FW_RELOAD) {
        int n = read_config(scratch);
        if (n < 0) goto unlock;
        size = n;
    }
    rc = fw_compile(candidate, scratch, size);
    if (rc || op == FW_CHECK) goto unlock;
    if (op == FW_SAVE) {
        int n = read_config(scratch);
        if (n < 0 || fs_replace_file(FW_CONFIG, scratch, n, candidate->stats.config, size) < 0) {
            rc = -1;
            goto unlock;
        }
    }
    uintptr_t flags = irq_save();
    struct fw_policy* old = active;
    candidate->stats.generation = old->stats.generation + 1;
    active = candidate;
    candidate = old == &lockdown ? NULL : old;
    irq_restore(flags);
unlock:
    fs_unlock_disk();
done:
    kfree(scratch);
    kfree(candidate);
    if (op != FW_CHECK)
        journal_system(rc ? "firewall update failed" :
                       op == FW_SAVE ? "firewall saved and activated" : "firewall policy activated");
    return rc;
}
