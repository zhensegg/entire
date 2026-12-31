#include "task.h"

unsigned quota_cpus(const struct service_quota* q) {
    unsigned percent = q ? q->usage.cpu_percent : 0;
    return percent ? (percent + 99) / 100 : cpu_count();
}

// Assign each group a contiguous, wrapping CPU set. Both fork and native
// workers advance within that set, even when it crosses the last CPU.
unsigned quota_place(const struct service_quota* q, unsigned cpu, unsigned offset) {
    unsigned base = q ? q->cpu_base : 0;
    unsigned index = (cpu + cpu_count() - base) % cpu_count();
    return (base + (index + offset) % quota_cpus(q)) % cpu_count();
}

// Full cores plus evenly spaced slots on the last core. Use the same PIT
// timeline for all tasks: yield, fork and wakeups cannot buy another slot.
int quota_runnable(struct service_quota* q, unsigned cpu, unsigned long tick) {
    if (!q || !q->usage.cpu_percent) return 1;
    unsigned percent = q->usage.cpu_percent;
    cpu = (cpu + cpu_count() - q->cpu_base) % cpu_count();
    if (cpu < percent / 100) return 1;
    unsigned fraction = percent % 100;
    if (cpu == percent / 100 && (tick % 100) * fraction % 100 < fraction) return 1;
    q->usage.throttles++;
    return 0;
}

static int reserve(unsigned long limit, unsigned long* used, unsigned long* peak,
                   unsigned long* denials, unsigned count) {
    if (limit && count > limit - *used) {
        (*denials)++;
        return 0;
    }
    *used += count;
    if (*used > *peak) *peak = *used;
    return 1;
}

int quota_take_pages(struct service_quota* q, unsigned count) {
    if (!q) return 1;
    struct service_usage* u = &q->usage;
    return reserve(u->page_limit, &u->pages, &u->peak_pages, &u->page_denials, count);
}

int quota_take_fds(struct service_quota* q, unsigned count) {
    if (!q) return 1;
    struct service_usage* u = &q->usage;
    return reserve(u->fd_limit, &u->fds, &u->peak_fds, &u->fd_denials, count);
}
