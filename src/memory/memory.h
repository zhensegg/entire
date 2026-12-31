#ifndef MEMORY_H
#define MEMORY_H

#include "../kernel/kernel.h"

void memory_init(struct multiboot_info* mbi);
struct service_quota;
void* pmm_alloc_owned(unsigned count, struct service_quota* owner);
struct service_quota* pmm_owner(const void* page);
void* pmm_alloc_page(void);
void* pmm_alloc_pages(unsigned int count);
void pmm_free_page(void* ptr);
void pmm_retain_page(void* ptr);
int pmm_page_is_shared(void* ptr);

void* kmalloc(size_t size);
void* kmalloc_owned(size_t size, struct service_quota* owner);
void kfree(void* ptr);

size_t memory_get_total(void);
size_t memory_get_used(void);
size_t memory_get_free(void);

#endif
