#ifndef X86_64_PAGING_H
#define X86_64_PAGING_H

#include "abi/stack.h"

#define PAGE_NX (1ull << 63)
#define PAGE_FRAME 0x000ffffffffff000ull
#define DIRECT_BASE 0xffff800000000000ul
#define BOOT_MAP_END (1ul << 30)

// The first PDPT slot contains the identity-mapped kernel image.
#define USER_IMAGE_BASE BOOT_MAP_END
#define USER_STACK_TOP (1ul << 47)
#define USER_STACK_PAGES 4
#define USER_STACK_BASE (USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE)
#define USER_HEAP_LIMIT (USER_STACK_BASE - PAGE_SIZE)
// Reserve the top GiB below the main guard for guarded native stacks.
#define USER_STACK_ARENA (USER_HEAP_LIMIT - (1ul << 30))
#define USER_BRK_LIMIT (USER_STACK_ARENA - STACK_MAX_SLOTS * (STACK_MAX_BYTES + PAGE_SIZE))

static inline void* pmm_address(uintptr_t physical) {
    return (void*)(DIRECT_BASE + physical);
}

static inline uintptr_t pmm_physical(const void* ptr) {
    return (uintptr_t)ptr - DIRECT_BASE;
}

typedef uint64_t pte_t;
extern pte_t* kernel_page_dir;

#define FB_VIRT_BASE 0xffffffffc0000000ul
#define NIC_VIRT_BASE (FB_VIRT_BASE + 24 * 1024 * 1024)
#define NVME_VIRT_BASE (FB_VIRT_BASE + 32 * 1024 * 1024)
int map_device_page(uintptr_t virt, uintptr_t phys);
pte_t* active_root(void);
int paging_init(void);
int paging_protections_enabled(void);
int map_physical_memory(void);
int map_ram_range(uintptr_t start, uintptr_t end);
void enable_high_memory(void);
int pmm_page_allocated(uintptr_t physical);
int vmm_map_page_ex(pte_t* root, uintptr_t address, uintptr_t physical, pte_t flags);
pte_t vmm_lookup(pte_t* root, uintptr_t address);
int set_stack_guard(void* page, int guarded);
void vmm_free_user_page(pte_t* root, uintptr_t address);
void activate_address_space(pte_t* root);
pte_t* create_address_space_owned(struct service_quota* owner);
pte_t* create_address_space(void);
pte_t* clone_address_space(pte_t* parent, uintptr_t user_sp, const _Atomic unsigned int* pending);
int vmm_resolve_cow(pte_t* root, uintptr_t address);
void destroy_address_space(pte_t* root);
int resolve_write_fault(uintptr_t address);
int recover_test_fault(uintptr_t address, uintptr_t rip, uintptr_t error);
int memory_tests(void);

#endif
