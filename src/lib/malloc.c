#include "lib/syscall_raw.h"
#include "malloc.h"
#include "thread.h"


struct block_meta {
    size_t size;
    struct block_meta *next;
    int free;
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
    while (current && !(current->free && current->size >= size)) {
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
    block->free = 0;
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
            block->free = 0;
        }
    }
    
    return (block + 1);
}

void* malloc(size_t size) {
    thread_mutex_lock(&heap_mutex);
    void* result = allocate(size);
    thread_mutex_unlock(&heap_mutex);
    return result;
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
    block_ptr->free = 1;
    thread_mutex_unlock(&heap_mutex);
}
