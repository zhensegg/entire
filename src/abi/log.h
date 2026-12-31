#ifndef ENTIRE_ABI_LOG_H
#define ENTIRE_ABI_LOG_H

#include "system.h"

enum { SYS_LOG_INFO = 59, SYS_LOG_SYNC };
#define LOG_SLOTS 4u
#define LOG_SEGMENT (16u * 1024u)
#define LOG_PREFIX "# entire-v1 "
#define LOG_HEADER (sizeof(LOG_PREFIX) - 1 + 16 + 1 + 8 + 1)

struct log_info {
    char name[SERVICE_NAME_SIZE];
    unsigned long written, dropped, errors, generation;
    unsigned queued, damaged;
};

// Shared by the kernel writer and the reader. Include the generation in the
// CRC32C so a damaged header cannot reorder an otherwise valid segment.
static inline unsigned log_crc(unsigned crc, const char* data, unsigned size) {
    while (size--) {
        crc ^= (unsigned char)*data++;
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((0u - (crc & 1)) & 0x82f63b78u);
    }
    return crc;
}

static inline unsigned log_checksum(const char* data, unsigned size) {
    unsigned seed = log_crc(~0u, data, LOG_HEADER - 9);
    return ~log_crc(seed, data + LOG_HEADER, size - LOG_HEADER);
}

static inline unsigned long log_generation(const char* data, unsigned size, unsigned slot) {
    if (size <= LOG_HEADER || size > LOG_SEGMENT || data[size - 1] != '\n' ||
        data[LOG_HEADER - 1] != '\n' || data[LOG_HEADER - 10] != ' ') return 0;
    for (unsigned i = 0; i < sizeof(LOG_PREFIX) - 1; i++)
        if (data[i] != LOG_PREFIX[i]) return 0;
    unsigned long generation = 0;
    unsigned checksum = 0;
    for (unsigned i = sizeof(LOG_PREFIX) - 1; i < LOG_HEADER - 1; i++) {
        if (i == LOG_HEADER - 10) continue;
        char c = data[i];
        unsigned d = c >= '0' && c <= '9' ? c - '0' :
                     c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
        if (d >= 16) return 0;
        if (i < LOG_HEADER - 10) generation = generation * 16 + d;
        else checksum = checksum * 16 + d;
    }
    if (!generation || (generation - 1) % LOG_SLOTS != slot ||
        log_checksum(data, size) != checksum) return 0;
    return generation;
}

#endif
