#ifndef ENTIRE_HEAP_OWNER_H
#define ENTIRE_HEAP_OWNER_H

#include "kernel/stddef.h"

// Private allocator interface. Links are protected by the heap mutex.
// The owner record must outlive unlinking the last block.
struct heap_owner {
    struct block_meta* head;
};

void* heap_alloc_shared(size_t size);
int heap_share(struct heap_owner* owner, void* ptr);
unsigned heap_retire(struct heap_owner* owner, int reclaim);

#endif
