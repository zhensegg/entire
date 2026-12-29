#include "lib/syscall_raw.h"
#include "malloc.h"
#include "heap_owner.h"
#include "abi/stack.h"
#include "thread.h"


struct block_meta {
    size_t size;
    struct block_meta *next;
    struct block_meta *owned_next, **owner_link;
    enum { IN_USE, AVAILABLE, DEFERRED } state;
} __attribute__((aligned(2 * sizeof(void*))));

#define META_SIZE sizeof(struct block_meta)
static thread_mutex heap_mutex = THREAD_MUTEX_INIT;
static void *global_base = NULL;

static void* sbrk(size_t increment) {
    uintptr_t current_brk = raw_syscall1(20, 0);
    
    if (increment == 0) return (void*)current_brk;
    
    if (increment > (uintptr_t)-1 - current_brk) return (void*)-1;
    uintptr_t new_brk = raw_syscall1(20, current_brk + increment);
    
    if (new_brk == (uintptr_t)-1) {
        return (void*)-1;
    }
    return (void*)current_brk;
}

static struct block_meta *find_free_block(struct block_meta **last, size_t size) {
    struct block_meta *current = (struct block_meta*)global_base;
    while (current) {
        if (current->size >= size) {
            // A foreign ring can still have a reference when its peer
            // dies. Recheck quarantined buffers before granting reuse.
            if (current->state == DEFERRED &&
                !raw_syscall2(SYS_SPRING_BUFFER_BUSY, (uintptr_t)(current + 1), current->size))
                current->state = AVAILABLE;
            if (current->state == AVAILABLE) break;
        }
        *last = current;
        current = current->next;
    }
    return current;
}

static struct block_meta *request_space(struct block_meta* last, size_t size) {
    struct block_meta *block;
    void *request = sbrk(size + META_SIZE);
    if (request == (void*)-1) {
        return NULL; // sbrk failed.
    }
    
    block = request;
    if (last) { // NULL on first request.
        last->next = block;
    }
    block->size = size;
    block->next = NULL;
    block->state = IN_USE;
    return block;
}

static void* allocate(size_t size) {
    struct block_meta *block;

    size_t alignment = __alignof__(struct block_meta);
    if (!size || size > (size_t)-1 - META_SIZE - (alignment - 1)) {
        return NULL;
    }
    size = (size + alignment - 1) & ~(alignment - 1);

    if (!global_base) { // First call.
        block = request_space(NULL, size);
        if (!block) {
            return NULL;
        }
        global_base = block;
    } else {
        struct block_meta *last = (struct block_meta*)global_base;
        block = find_free_block(&last, size);
        if (!block) { // Failed to find free block.
            block = request_space(last, size);
            if (!block) {
                return NULL;
            }
        } else { // Found free block
            block->state = IN_USE;
        }
    }
    
    block->owned_next = NULL;
    block->owner_link = NULL;
    return (block + 1);
}

extern struct heap_owner* st_current_heap(void) __attribute__((weak));

static void* allocate_for(size_t size, struct heap_owner* owner) {
    thread_mutex_lock(&heap_mutex);
    void* result = allocate(size);
    if (result && owner) {
        struct block_meta* block = (struct block_meta*)result - 1;
        block->owner_link = &owner->head;
        block->owned_next = owner->head;
        if (owner->head) owner->head->owner_link = &block->owned_next;
        owner->head = block;
    }
    thread_mutex_unlock(&heap_mutex);
    return result;
}

void* malloc(size_t size) {
    return allocate_for(size, st_current_heap ? st_current_heap() : NULL);
}

void* heap_alloc_shared(size_t size) {
    return allocate_for(size, NULL);
}

static void unlink_owner(struct block_meta* block) {
    if (!block->owner_link) return;
    *block->owner_link = block->owned_next;
    if (block->owned_next) block->owned_next->owner_link = block->owner_link;
    block->owned_next = NULL;
    block->owner_link = NULL;
}

int heap_share(struct heap_owner* owner, void* ptr) {
    thread_mutex_lock(&heap_mutex);
    struct block_meta* b = owner->head;
    while (b && b + 1 != ptr) b = b->owned_next;
    if (b) unlink_owner(b);
    thread_mutex_unlock(&heap_mutex);
    return b ? 0 : -1;
}

unsigned heap_retire(struct heap_owner* owner, int reclaim) {
    unsigned count = 0;
    thread_mutex_lock(&heap_mutex);
    while (owner->head) {
        struct block_meta* b = owner->head;
        unlink_owner(b);
        if (reclaim) {
            b->state = raw_syscall2(SYS_SPRING_BUFFER_BUSY, (uintptr_t)(b + 1), b->size)
                     ? DEFERRED : AVAILABLE;
            count++;
        }
    }
    thread_mutex_unlock(&heap_mutex);
    return count;
}

static struct block_meta *get_block_ptr(void *ptr) {
    return (struct block_meta*)ptr - 1;
}

void free(void *ptr) {
    if (!ptr) {
        return;
    }
    
    struct block_meta* block_ptr = get_block_ptr(ptr);
    thread_mutex_lock(&heap_mutex);
    unlink_owner(block_ptr);
    block_ptr->state = AVAILABLE;
    thread_mutex_unlock(&heap_mutex);
}
