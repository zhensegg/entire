#ifndef PAGING_H
#define PAGING_H

#include "../kernel/kernel.h"
#include "memory.h"

#define PAGE_SIZE 4096
#define PAGE_PRESENT  0x01
#define PAGE_WRITE    0x02
#define PAGE_USER     0x04
#define PAGE_COW      0x200

#ifdef __x86_64__
#include "../arch/x86_64/paging.h"
#else
#define USER_IMAGE_BASE 0x08000000u
#define USER_STACK_TOP 0xB0000000u
#define USER_STACK_PAGES 4
#define USER_STACK_BASE (USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE)
#define USER_HEAP_LIMIT (USER_STACK_BASE - PAGE_SIZE)

extern unsigned int* kernel_page_dir;

// Framebuffer virtual window shared into every user address space (Bochs LFB at 0xE4000000).
#define FB_VIRT_BASE 0xE4000000u
#define FB_VIRT_SIZE (24u * 1024 * 1024)
#define NIC_VIRT_BASE (FB_VIRT_BASE + FB_VIRT_SIZE)
#define DEVICE_PDE_END ((NIC_VIRT_BASE >> 22) + 1)
// Low RAM remains identity mapped. Higher RAM has a supervisor-only alias
// between the user address space and the device windows.
#define HIGH_RAM_BASE USER_STACK_TOP
#define PHYS_RAM_LIMIT (USER_IMAGE_BASE + (FB_VIRT_BASE - HIGH_RAM_BASE))
static inline void* pmm_address(unsigned int physical) {
    return (void*)(physical < USER_IMAGE_BASE ? physical :
                   HIGH_RAM_BASE + (physical - USER_IMAGE_BASE));
}
static inline unsigned int pmm_physical(const void* address) {
    unsigned int virt = (unsigned int)address;
    return virt < HIGH_RAM_BASE ? virt : USER_IMAGE_BASE + (virt - HIGH_RAM_BASE);
}

void paging_init(void);
void vmm_map_page(unsigned int virt_addr, unsigned int phys_addr, unsigned int flags);
int vmm_map_page_ex(unsigned int* page_dir, unsigned int virt_addr, unsigned int phys_addr, unsigned int flags);
static inline int map_device_page(uintptr_t virt, uintptr_t phys) {
    return vmm_map_page_ex(kernel_page_dir, virt, phys, PAGE_PRESENT | PAGE_WRITE);
}
unsigned int* create_address_space(void);
unsigned int* clone_address_space(unsigned int* current_pd, unsigned int user_sp,
                                  const volatile unsigned int* pending_signals);
int vmm_resolve_cow(unsigned int* pd, unsigned int address);
void destroy_address_space(unsigned int* pd);
void vmm_unmap_page(unsigned int virt_addr);
void vmm_free_user_page(unsigned int* pd, unsigned int virt_addr);
int paging_protections_enabled(void);
void page_fault_handler(unsigned int error_code, unsigned int faulting_address, unsigned int eip);

#endif
#endif
