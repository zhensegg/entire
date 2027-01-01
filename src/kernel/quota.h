#ifndef ENTIRE_SERVICE_QUOTA_H
#define ENTIRE_SERVICE_QUOTA_H

#include "abi/system.h"

// Supervisor-owned for the entire boot, including restarts and deferred frees.
// Limits are immutable after publication. All usage mutations and snapshots
// hold the scheduler lock, including the PMM and descriptor install paths.
enum { GROUP_RUNNING, GROUP_DRAINING, GROUP_KILLING };

struct service_quota {
    struct service_usage usage;
    struct block_header* heap;
    unsigned uid, cpu_base, members;
    int leader_pid, stopping, notified;
    struct service* service;
    struct log_source* log;
};

unsigned quota_cpus(const struct service_quota* q);
unsigned quota_place(const struct service_quota* q, unsigned cpu, unsigned offset);
int quota_runnable(struct service_quota* q, unsigned cpu, unsigned long tick);
int quota_take_pages(struct service_quota* q, unsigned count);
int quota_take_fds(struct service_quota* q, unsigned count);

#endif
