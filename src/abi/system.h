#ifndef ABI_SYSTEM_H
#define ABI_SYSTEM_H

// Single-service boot uses the last reserved identity.
#define ENTIRE_SERVICE_ID 65534
#define SERVICE_MAX 32
#define SERVICE_NAME_SIZE 32
#define SERVICE_ID_MIN (ENTIRE_SERVICE_ID - SERVICE_MAX + 1)
static inline int service_identity(unsigned id) {
    return id >= SERVICE_ID_MIN && id <= ENTIRE_SERVICE_ID;
}

#define ENTIRE_VERSION "2.1.0"

enum { SYS_TIME_UTC = 62, SYS_SERVICE_STOPPING = 68 };
enum { SYS_SERVICE_USAGE = 55, SYS_SERVICE_READY, SYS_SERVICE_INFO, SYS_SERVICE_CONTROL };
enum service_action { SERVICE_START, SERVICE_STOP, SERVICE_RESTART };
enum service_state {
    SERVICE_STOPPED, SERVICE_BLOCKED, SERVICE_STARTING, SERVICE_RUNNING,
    SERVICE_STOPPING, SERVICE_BACKOFF, SERVICE_FAILED, SERVICE_DONE
};

// One snapshot for the entire supervised process tree. Zero means no cap.
struct service_usage {
    unsigned cpu_percent, cpu_mask;
    unsigned long cpu_ticks, throttles;
    unsigned long page_limit, pages, peak_pages, page_denials;
    unsigned long fd_limit, fds, peak_fds, fd_denials;
};

struct service_info {
    char name[SERVICE_NAME_SIZE];
    unsigned state, uid, attempts, failures, members, dependencies;
    int pid, status;
    struct service_usage usage;
};

struct system_info {
    unsigned int uptime_seconds;
    unsigned int memory_total_kib;
    unsigned int memory_used_kib;
    unsigned int display_width;
    unsigned int display_height;
    unsigned int framebuffer;
};

#endif
