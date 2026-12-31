#ifndef ABI_SYSTEM_H
#define ABI_SYSTEM_H

// Reserved UID and GID for supervised programs.
#define ENTIRE_SERVICE_ID 65534

#define ENTIRE_VERSION "2.1.0"

enum { SYS_SERVICE_USAGE = 55 };

// One snapshot for the entire supervised process tree. Zero means no cap.
struct service_usage {
    unsigned cpu_percent, cpu_mask;
    unsigned long cpu_ticks, throttles;
    unsigned long page_limit, pages, peak_pages, page_denials;
    unsigned long fd_limit, fds, peak_fds, fd_denials;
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
