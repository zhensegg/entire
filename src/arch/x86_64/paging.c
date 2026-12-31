#include "task.h"

#define ENTRIES 512
#define TABLE_FLAGS (PAGE_PRESENT | PAGE_WRITE)
#define PAGE_MASK (~(PAGE_SIZE - 1ul))

extern char kernel_text_end, kernel_readonly_end, boot_stack_guard;
pte_t* kernel_page_dir;

static unsigned int slot(uintptr_t address, int level) {
    return (address >> (12 + 9 * (level - 1))) & 511;
}

static pte_t* frame(pte_t entry) {
    return pmm_address(entry & PAGE_FRAME);
}

static void invalidate(uintptr_t address) {
    asm volatile("invlpg (%0)" :: "r"(address) : "memory");
}

void activate_address_space(pte_t* root) {
    asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(root)) : "memory");
}

pte_t* active_root(void) {
    uintptr_t cr3;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    return frame(cr3);
}

static int user_address(uintptr_t address) {
    return address >= USER_IMAGE_BASE && address < USER_STACK_TOP &&
           (address < USER_HEAP_LIMIT || address >= USER_STACK_BASE);
}

// Free an owned subtree, including the frame at a leaf.
static void release(pte_t entry, int level) {
    pte_t* table = frame(entry);
    if (level > 0) {
        for (int i = 0; i < ENTRIES; i++)
            if (table[i] & PAGE_PRESENT) release(table[i], level - 1);
    }
    pmm_free_page(table);
}

static pte_t* walk(pte_t* table, uintptr_t address, int create, pte_t flags) {
    for (int level = 4; level > 1; level--) {
        pte_t* entry = &table[slot(address, level)];
        if (!(*entry & PAGE_PRESENT)) {
            if (!create) return NULL;
            // Prepare the entire missing path privately. On OOM no CPU
            // can have cached a translation through a discarded table.
            pte_t branch = 0;
            for (int depth = 1; depth < level; depth++) {
                pte_t* next = pmm_alloc_owned(1, pmm_owner(table));
                if (!next) {
                    if (branch) release(branch, depth - 1);
                    return NULL;
                }
                if (branch) next[slot(address, depth)] = branch;
                branch = pmm_physical(next) | TABLE_FLAGS | (flags & PAGE_USER);
            }
            __atomic_store_n(entry, branch, __ATOMIC_RELEASE);
        }
        table = frame(*entry);
    }
    return &table[slot(address, 1)];
}

pte_t vmm_lookup(pte_t* root, uintptr_t address) {
    if (!root || (address >= USER_STACK_TOP && address < DIRECT_BASE)) return 0;
    // A concurrent stack or heap allocation may still roll back newly
    // created intermediate tables. Stabilize the entire walk.
    uintptr_t saved = irq_save();
    pte_t* entry = walk(root, address, 0, 0);
    pte_t value = entry ? *entry : 0;
    irq_restore(saved);
    return value;
}

static int map_page(pte_t* root, uintptr_t address, uintptr_t physical, pte_t flags) {
    pte_t* entry = walk(root, address, 1, flags);
    if (!entry || (*entry & PAGE_PRESENT)) return -1;
    *entry = physical | flags | PAGE_PRESENT;
    return 0;
}

int map_ram_range(uintptr_t start, uintptr_t end) {
    for (uintptr_t addr = start; addr < end; addr += PAGE_SIZE)
        if (map_page(kernel_page_dir, DIRECT_BASE + addr, addr, PAGE_WRITE | PAGE_NX) < 0)
            return 0;
    return 1;
}

// Set up shared, supervisor-only uncached MMIO before creating user roots.
int map_device_page(uintptr_t virt, uintptr_t phys) {
    const pte_t uncached = (1u << 3) | (1u << 4);
    if ((virt | phys) & (PAGE_SIZE - 1)) return -1;
    return map_page(kernel_page_dir, virt, phys, PAGE_WRITE | PAGE_NX | uncached);
}

int paging_init(void) {
    kernel_page_dir = pmm_alloc_page();
    if (!kernel_page_dir) return 0;
    for (uintptr_t addr = KERNEL_START; addr < (uintptr_t)&kernel_end; addr += PAGE_SIZE) {
        if (addr == (uintptr_t)&boot_stack_guard) continue;
        pte_t flags = addr < (uintptr_t)&kernel_text_end ? 0 : PAGE_NX;
        if (addr >= (uintptr_t)&kernel_readonly_end) flags |= PAGE_WRITE;
        if (map_page(kernel_page_dir, addr, addr, flags) < 0) return 0;
    }
    if (map_device_page(VGA_MEMORY, VGA_MEMORY) < 0) return 0;
    if (!map_physical_memory()) return 0;
    activate_address_space(kernel_page_dir);
    enable_high_memory();
    return 1;
}

// A successful mapping takes ownership of one allocated frame reference.
int vmm_map_page_ex(pte_t* root, uintptr_t address, uintptr_t physical, pte_t flags) {
    if (!root || root == kernel_page_dir || !user_address(address) ||
        (address & (PAGE_SIZE - 1)) || !(flags & PAGE_USER) ||
        ((flags & PAGE_WRITE) && !(flags & PAGE_NX)) ||
        (flags & ~(PAGE_PRESENT | PAGE_USER | PAGE_WRITE | PAGE_NX))) return -1;
    uintptr_t saved = irq_save();
    int result = -1;
    if (pmm_page_allocated(physical))
        result = map_page(root, address, physical, flags);
    irq_restore(saved);
    return result;
}

// Kernel stacks use a reserved frame in the shared direct map. Keep its
// page tables in place so removing a guard never needs an allocation.
int set_stack_guard(void* page, int guarded) {
    uintptr_t address = (uintptr_t)page;
    uintptr_t physical = pmm_physical(page);
    uintptr_t saved = irq_save();
    int result = -1;
    if (pmm_page_allocated(physical) && !pmm_page_is_shared(page)) {
        pte_t* entry = walk(kernel_page_dir, address, 0, 0);
        if (entry) {
            *entry = guarded ? 0 : physical | PAGE_PRESENT | PAGE_WRITE | PAGE_NX;
            invalidate(address);
            // Only removing a present mapping can leave a cached translation.
            if (guarded) smp_invalidate(address, NULL);
            result = 0;
        }
    }
    irq_restore(saved);
    return result;
}

void vmm_free_user_page(pte_t* root, uintptr_t address) {
    if (!root || root == kernel_page_dir || !user_address(address)) return;
    uintptr_t saved = irq_save();
    pte_t* tables[5];
    tables[4] = root;
    for (int level = 4; level > 1; level--) {
        pte_t entry = tables[level][slot(address, level)];
        if (!(entry & PAGE_PRESENT)) goto done;
        tables[level - 1] = frame(entry);
    }
    pte_t* leaf = &tables[1][slot(address, 1)];
    if (!(*leaf & PAGE_PRESENT)) goto done;
    void* page = frame(*leaf);
    *leaf = 0;
    int level = 1;
    for (; level < 4; level++) {
        int i = 0;
        while (i < ENTRIES && !(tables[level][i] & PAGE_PRESENT)) i++;
        if (i < ENTRIES) break;
        tables[level + 1][slot(address, level + 1)] = 0;
    }
    // Unlink empty parent tables before the shootdown, and keep their
    // frames alive until every CPU using this root has acknowledged it.
    invalidate(address);
    smp_invalidate(address, root);
    pmm_free_page(page);
    for (int i = 1; i < level; i++) pmm_free_page(tables[i]);
done:
    irq_restore(saved);
}

pte_t* create_address_space(void) {
    return create_address_space_owned(NULL);
}

pte_t* create_address_space_owned(struct service_quota* owner) {
    pte_t* root = pmm_alloc_owned(1, owner);
    if (!root) return NULL;
    pte_t* low = pmm_alloc_owned(1, owner);
    if (!low) {
        pmm_free_page(root);
        return NULL;
    }
    // PDPT[0] stays supervisor-only. Other slots can contain user pages.
    low[0] = frame(kernel_page_dir[0])[0];
    root[0] = pmm_physical(low) | TABLE_FLAGS | PAGE_USER;
    for (int i = 256; i < ENTRIES; i++) root[i] = kernel_page_dir[i];
    return root;
}

void destroy_address_space(pte_t* root) {
    if (!root || root == kernel_page_dir || root == active_root()) return;
    frame(root[0])[0] = 0;
    for (int i = 0; i < 256; i++)
        if (root[i] & PAGE_PRESENT) release(root[i], 3);
    pmm_free_page(root);
}

static void copy_page(void* dest, const void* src) {
    size_t words = PAGE_SIZE / 8;
    asm volatile("rep movsq" : "+D"(dest), "+S"(src), "+c"(words) :: "memory");
}

int vmm_resolve_cow(pte_t* root, uintptr_t address) {
    if (!root || !user_address(address)) return -1;
    uintptr_t saved = irq_save();
    int result = -1;
    pte_t* leaf = walk(root, address, 0, 0);
    // A worker can break COW for a running owner before its #PF handler
    // acquires the lock. Retry that stale fault on the now writable page.
    if (!leaf || !(*leaf & PAGE_COW)) {
        if (leaf && (*leaf & (PAGE_PRESENT | PAGE_USER | PAGE_WRITE)) ==
                    (PAGE_PRESENT | PAGE_USER | PAGE_WRITE)) {
            invalidate(address);
            result = 0;
        }
        goto done;
    }
    pte_t replacement = (*leaf & ~PAGE_COW) | PAGE_WRITE;
    void* old = frame(*leaf);
    int shared = pmm_page_is_shared(old);
    if (shared) {
        void* page = pmm_alloc_owned(1, pmm_owner(old));
        if (!page) goto done;
        copy_page(page, old);
        replacement = pmm_physical(page) | (replacement & ~PAGE_FRAME);
    }
    __atomic_store_n(leaf, replacement, __ATOMIC_RELEASE);
    invalidate(address);
    smp_invalidate(address, root);
    if (shared) pmm_free_page(old);
    result = 0;
done:
    irq_restore(saved);
    return result;
}

static int clone_table(pte_t* parent, pte_t* child, pte_t* table, int level,
                       uintptr_t base, uintptr_t sp, const _Atomic unsigned int* pending) {
    if (pending && *pending) return 0;
    int count = level == 4 ? 256 : ENTRIES;
    for (int i = 0; i < count; i++) {
        pte_t entry = table[i];
        if (!(entry & PAGE_USER)) continue;
        uintptr_t addr = base | ((uintptr_t)i << (12 + 9 * (level - 1)));
        if (level > 1) {
            if (!clone_table(parent, child, frame(entry), level - 1, addr, sp, pending))
                return 0;
            continue;
        }
        // Keep both live stacks writable even if the next allocation fails.
        int stack = addr >= USER_STACK_BASE || addr == (sp & PAGE_MASK) ||
                    addr == ((sp - 1) & PAGE_MASK);
        if (stack && (entry & (PAGE_WRITE | PAGE_COW))) {
            if ((entry & PAGE_COW) && vmm_resolve_cow(parent, addr) < 0) return 0;
            void* copy = pmm_alloc_owned(1, pmm_owner(child));
            if (!copy) return 0;
            copy_page(copy, frame(table[i]));
            entry = pmm_physical(copy) | (table[i] & ~PAGE_FRAME);
        } else {
            if (entry & PAGE_WRITE) {
                entry = (entry & ~PAGE_WRITE) | PAGE_COW;
                table[i] = entry;
                invalidate(addr);
            }
            pmm_retain_page(frame(entry));
        }
        if (map_page(child, addr, entry & PAGE_FRAME, entry & ~PAGE_FRAME) < 0) {
            pmm_free_page(frame(entry));
            return 0;
        }
    }
    return 1;
}

pte_t* clone_address_space(pte_t* parent, uintptr_t sp, const _Atomic unsigned int* pending) {
    if (!parent || parent == kernel_page_dir) return NULL;
    pte_t* child = create_address_space_owned(pmm_owner(parent));
    if (child && !clone_table(parent, child, parent, 4, 0, sp, pending)) {
        destroy_address_space(child);
        return NULL;
    }
    return child;
}

int resolve_write_fault(uintptr_t address) {
    return vmm_resolve_cow(active_root(), address);
}

int paging_protections_enabled(void) {
    uintptr_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    return (cr0 & (1ul << 16)) && !(vmm_lookup(active_root(), KERNEL_START) & PAGE_WRITE);
}
