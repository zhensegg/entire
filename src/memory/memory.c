#include "memory.h"
#include "paging.h"
#include "../kernel/kernel.h"

#define MAX_PAGES (PHYS_RAM_LIMIT / PAGE_SIZE)
#define MAX_BITMAP_SIZE (MAX_PAGES / 32)

static unsigned int bitmap[MAX_BITMAP_SIZE];
static unsigned int references[MAX_PAGES];
static size_t total_memory = 16 * 1024 * 1024; // Default size is 16MB
static size_t used_memory = 0;
static size_t bitmap_size = (16 * 1024 * 1024) / PAGE_SIZE;
// All words below this index are full. Freeing a lower page moves it back.
static size_t first_free_word;

static void memory_reserve_range(unsigned int start, unsigned int end) {
    unsigned int first_page = start / PAGE_SIZE;
    unsigned int last_page = end / PAGE_SIZE;
    for (unsigned int page = first_page; page <= last_page && page < bitmap_size; page++) {
        size_t word = page / 32;
        size_t bit = page % 32;
        if ((bitmap[word] & (1u << bit)) == 0) {
            bitmap[word] |= (1u << bit);
            used_memory += PAGE_SIZE;
        }
    }
}

void memory_init(struct multiboot_info* mbi) {
    if (mbi && (mbi->flags & 1)) {
        // Multiboot reports contiguous upper memory in KiB from 1 MiB.
        unsigned int upper_kib = mbi->mem_upper;
        if (upper_kib > PHYS_RAM_LIMIT / 1024 - 1024)
            upper_kib = PHYS_RAM_LIMIT / 1024 - 1024;
        total_memory = (upper_kib + 1024) * 1024;
    }
    bitmap_size = total_memory / PAGE_SIZE;
    total_memory = bitmap_size * PAGE_SIZE;

    for (size_t i = 0; i < MAX_BITMAP_SIZE; i++) {
        bitmap[i] = 0;
    }

    // Mark kernel and pre-kernel regions as used
    unsigned int end_addr = (unsigned int)&kernel_end;
    end_addr = (end_addr + 0xFFF) & ~0xFFF;
    
    memory_reserve_range(0, end_addr - 1);

    // Reserve the multiboot structures: without this the allocator hands
    // their pages out and zeroes/overwrites them during early boot, which
    // corrupts the command line before anyone parses it.
    if (mbi) {
        memory_reserve_range((unsigned int)mbi, (unsigned int)mbi + sizeof(struct multiboot_info));
        if (mbi->flags & (1 << 2)) {
            const char* c = (const char*)mbi->cmdline;
            unsigned int len = 0;
            while (c[len]) len++;
            memory_reserve_range((unsigned int)c, (unsigned int)c + len + 1);
        }
    }
}

static void clear_pages(void* ptr, unsigned int count) {
    unsigned int words = count * PAGE_SIZE / sizeof(unsigned int);
    asm volatile("rep stosl" : "+D"(ptr), "+c"(words) : "a"(0) : "memory");
}

void* pmm_alloc_page(void) {
    unsigned int flags = irq_save();
    while (first_free_word * 32 < bitmap_size && bitmap[first_free_word] == ~0u)
        first_free_word++;
    if (first_free_word * 32 >= bitmap_size) {
        irq_restore(flags);
        return NULL;
    }

    unsigned int bit = __builtin_ctz(~bitmap[first_free_word]);
    unsigned int page = first_free_word * 32 + bit;
    if (page >= bitmap_size) {
        irq_restore(flags);
        return NULL;
    }
    bitmap[first_free_word] |= 1u << bit;
    references[page] = 1;
    used_memory += PAGE_SIZE;
    irq_restore(flags);

    // The frame is private as soon as its bit is set.
    void* ptr = pmm_address(page * PAGE_SIZE);
    clear_pages(ptr, 1);
    return ptr;
}

void* pmm_alloc_pages(unsigned int count) {
    if (count == 0) return NULL;
    // Contiguous run allocation (used for multi-page kernel stacks).
    unsigned int flags = irq_save();
    unsigned int start = 0;
    unsigned int run = 0;
    for (size_t i = first_free_word * 32; i < bitmap_size; i++) {
        if (i == USER_IMAGE_BASE / PAGE_SIZE) run = 0;
        if ((bitmap[i / 32] & (1u << (i % 32))) == 0) {
            if (run == 0) start = i;
            run++;
            if (run == count) {
                for (unsigned int p = start; p < start + count; p++) {
                    bitmap[p / 32] |= (1u << (p % 32));
                    references[p] = 1;
                    used_memory += PAGE_SIZE;
                }
                irq_restore(flags);
                void* ptr = pmm_address(start * PAGE_SIZE);
                clear_pages(ptr, count);
                return ptr;
            }
        } else {
            run = 0;
        }
    }
    irq_restore(flags);
    return NULL;
}

void pmm_free_page(void* ptr) {
    unsigned int addr = pmm_physical(ptr);
    if (addr % PAGE_SIZE != 0 || addr < (unsigned int)&kernel_end) return;
    
    unsigned int page = addr / PAGE_SIZE;
    if (page < bitmap_size) {
        unsigned int flags = irq_save();
        size_t word = page / 32;
        size_t bit = page % 32;
        if (references[page] && --references[page] == 0) {
            bitmap[word] &= ~(1u << bit);
            used_memory -= PAGE_SIZE;
            if (word < first_free_word) first_free_word = word;
        }
        irq_restore(flags);
    }
}

void pmm_retain_page(void* ptr) {
    unsigned int flags = irq_save();
    references[pmm_physical(ptr) / PAGE_SIZE]++;
    irq_restore(flags);
}

int pmm_page_is_shared(void* ptr) {
    // Callers hold interrupts disabled until the mapping has been updated.
    return references[pmm_physical(ptr) / PAGE_SIZE] > 1;
}

struct block_header {
    size_t size;
    int is_free;
    struct block_header* next;
};

static struct block_header* heap_head = NULL;

void* kmalloc(size_t size) {
    if (size == 0) return NULL;
    
    size = (size + 3) & ~3;
    
    // The heap is shared between tasks and interrupt context (timer handler
    // frees dead task resources), so the whole allocator is a critical section.
    unsigned int flags = irq_save();
    struct block_header* result = NULL;
    
    struct block_header* curr = heap_head;
    struct block_header* prev = NULL;
    
    // First fit search algorithm
    while (curr) {
        if (curr->is_free && curr->size >= size) {
            if (curr->size > size + sizeof(struct block_header) + 16) {
                struct block_header* next_block = (struct block_header*)((unsigned int)curr + sizeof(struct block_header) + size);
                next_block->size = curr->size - size - sizeof(struct block_header);
                next_block->is_free = 1;
                next_block->next = curr->next;
                
                curr->size = size;
                curr->next = next_block;
            }
            curr->is_free = 0;
            result = curr;
            break;
        }
        prev = curr;
        curr = curr->next;
    }
    
    if (!result) {
        // No free block found; allocate new page(s)
        size_t total_size = size + sizeof(struct block_header);
        size_t pages_needed = (total_size + PAGE_SIZE - 1) / PAGE_SIZE;
        
        // Allocate contiguous physical pages in a single direct-map range.
        // Implements a simple loop to find N contiguous bits in the bitmap
        
        unsigned int start_page = 0;
        unsigned int count = 0;
        
        for (size_t i = first_free_word * 32; i < bitmap_size; i++) {
            if (i == USER_IMAGE_BASE / PAGE_SIZE) count = 0;
            size_t word = i / 32;
            size_t bit = i % 32;
            if ((bitmap[word] & (1u << bit)) == 0) {
                if (count == 0) start_page = i;
                count++;
                if (count == pages_needed) break;
            } else {
                count = 0;
            }
        }
        
        if (count >= pages_needed) {
            for (size_t i = start_page; i < start_page + pages_needed; i++) {
                bitmap[i / 32] |= (1u << (i % 32));
                used_memory += PAGE_SIZE;
                references[i] = 1;
            }
            struct block_header* new_block = pmm_address(start_page * PAGE_SIZE);
            new_block->size = (pages_needed * PAGE_SIZE) - sizeof(struct block_header);
            new_block->is_free = 0;
            new_block->next = NULL;
            
            if (new_block->size > size + sizeof(struct block_header) + 16) {
                struct block_header* split = (struct block_header*)((unsigned int)new_block + sizeof(struct block_header) + size);
                split->size = new_block->size - size - sizeof(struct block_header);
                split->is_free = 1;
                split->next = NULL;
                
                new_block->size = size;
                new_block->next = split;
            }
            
            if (prev) {
                prev->next = new_block;
            } else {
                heap_head = new_block;
            }
            result = new_block;
        }
    }
    
    irq_restore(flags);
    
    if (!result) return NULL;
    return (void*)((unsigned int)result + sizeof(struct block_header));
}

void kfree(void* ptr) {
    if (!ptr) return;
    
    unsigned int flags = irq_save();
    
    struct block_header* block = (struct block_header*)((unsigned int)ptr - sizeof(struct block_header));
    block->is_free = 1;
    
    // Coalesce adjacent free blocks
    struct block_header* curr = heap_head;
    while (curr && curr->next) {
        if (curr->is_free && curr->next->is_free) {
            // Check if adjacent free block addresses match for contiguous merging
            if ((unsigned int)curr + sizeof(struct block_header) + curr->size == (unsigned int)curr->next) {
                curr->size += sizeof(struct block_header) + curr->next->size;
                curr->next = curr->next->next;
                continue; // Re-evaluate with the newly merged next block
            }
        }
        curr = curr->next;
    }
    
    irq_restore(flags);
}

size_t memory_get_total(void) {
    return total_memory;
}

size_t memory_get_used(void) {
    return used_memory;
}

size_t memory_get_free(void) {
    return total_memory - used_memory;
}
