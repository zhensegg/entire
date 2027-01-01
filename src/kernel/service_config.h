#ifndef ENTIRE_SERVICE_CONFIG_H
#define ENTIRE_SERVICE_CONFIG_H

#include "task.h"

enum service_type { SIMPLE, NOTIFY, ONESHOT };
enum restart_policy { ALWAYS, ON_FAILURE, NEVER };

struct service {
    char name[SERVICE_NAME_SIZE], path[48], args[256];
    enum service_type type;
    enum restart_policy restart;
    unsigned requires, ancestors, dependents;
    unsigned retries, timeout_ms, stop_timeout_ms;
    struct service_quota quota;

    enum service_state state;
    int may_manage;
    int wanted, recycle, timed_out, pid, status;
    unsigned attempts, failures, streak;
    uint64_t started, deadline, stop_deadline;
};

struct service_graph {
    struct service units[SERVICE_MAX];
    unsigned count, order[SERVICE_MAX];
};

int service_index(const struct service_graph* g, const char* name);
int read_services(struct service_graph* g);

#endif
