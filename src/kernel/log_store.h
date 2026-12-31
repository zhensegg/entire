#ifndef ENTIRE_LOG_STORE_H
#define ENTIRE_LOG_STORE_H

#include "log.h"

// Private to the single writer. A failed disk operation can already have
// committed, so keep its intended target until the next read resolves it.
struct log_store {
    char base[64];
    unsigned long generation, pending;
    unsigned pending_size, pending_crc, damaged;
    int scanned;
};

int log_store_commit(struct log_store* store, const char* batch, unsigned length);

#endif
