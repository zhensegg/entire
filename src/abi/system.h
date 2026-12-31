#ifndef ABI_SYSTEM_H
#define ABI_SYSTEM_H

// Reserved UID and GID for supervised programs.
#define ENTIRE_SERVICE_ID 65534

#define ENTIRE_VERSION "2.1.0"

struct system_info {
    unsigned int uptime_seconds;
    unsigned int memory_total_kib;
    unsigned int memory_used_kib;
    unsigned int display_width;
    unsigned int display_height;
    unsigned int framebuffer;
};

#endif
