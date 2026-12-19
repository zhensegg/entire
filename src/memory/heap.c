#include "memory.h"
#include "paging.h"

struct block_header {
    size_t size;
    int is_free;
    struct block_header* next;
} __attribute__((aligned(__SIZEOF_POINTER__ * 2)));

static struct block_header* heap_head;

void* kmalloc(size_t size) {
    const size_t alignment = __alignof__(struct block_header);
    if (!size || size > (size_t)-1 - sizeof(struct block_header) - PAGE_SIZE - alignment)
        return NULL;
    size = (size + alignment - 1) & ~(alignment - 1);

    // Timer cleanup also frees heap blocks.
    uintptr_t flags = irq_save();
    struct block_header** link = &heap_head;
    while (*link && (!(*link)->is_free || (*link)->size < size))
        link = &(*link)->next;

    struct block_header* block = *link;
    if (!block) {
        size_t pages = (size + sizeof(*block) + PAGE_SIZE - 1) / PAGE_SIZE;
        if (pages <= __UINT32_MAX__) block = pmm_alloc_pages(pages);
        if (!block) {
            irq_restore(flags);
            return NULL;
        }
        block->size = pages * PAGE_SIZE - sizeof(*block);
        block->next = NULL;
        *link = block;
    }
    if (block->size - size >= sizeof(*block) + alignment) {
        struct block_header* rest = (void*)((char*)(block + 1) + size);
        rest->size = block->size - size - sizeof(*block);
        rest->is_free = 1;
        rest->next = block->next;
        block->size = size;
        block->next = rest;
    }
    block->is_free = 0;
    irq_restore(flags);
    return block + 1;
}

void kfree(void* ptr) {
    if (!ptr) return;
    uintptr_t flags = irq_save();
    struct block_header* block = (struct block_header*)ptr - 1;
    block->is_free = 1;
    for (block = heap_head; block && block->next; ) {
        struct block_header* next = block->next;
        if (block->is_free && next->is_free &&
            (char*)(block + 1) + block->size == (char*)next) {
            block->size += sizeof(*next) + next->size;
            block->next = next->next;
        } else {
            block = next;
        }
    }
    irq_restore(flags);
}
