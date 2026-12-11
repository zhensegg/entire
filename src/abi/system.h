#ifndef ABI_SYSTEM_H
#define ABI_SYSTEM_H

#define ENTIRE_VERSION "1.0.0"

struct system_info {
    unsigned int uptime_seconds;
    unsigned int memory_total_kib;
    unsigned int memory_used_kib;
    unsigned int display_width;
    unsigned int display_height;
    unsigned int framebuffer;
};

#endif
