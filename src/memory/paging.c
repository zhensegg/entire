#include "paging.h"
#include "memory.h"
#include "../drivers/vga/vga.h"
#include "../lib/lib.h"
#include "../kernel/task.h"
#include "../drivers/serial/serial.h"

unsigned int* kernel_page_dir = NULL;

extern char kernel_readonly_start, kernel_readonly_end, boot_stack_guard;

void paging_init(void) {
    kernel_page_dir = (unsigned int*)pmm_alloc_page();
    if (!kernel_page_dir) {
        vga_print("PANIC: Could not allocate page directory!\n");
        while(1);
    }
    
    for (int i = 0; i < 1024; i++) {
        // Initialize as not present, read/write, supervisor
        kernel_page_dir[i] = 0x02; 
    }
    
    // Build both direct-map ranges before enabling allocations above 128 MiB.
    for (unsigned int addr = 0; addr < memory_get_total(); addr += PAGE_SIZE) {
        if (addr == (unsigned int)&boot_stack_guard) continue;
        unsigned int flags = PAGE_PRESENT;
        if (addr < (unsigned int)&kernel_readonly_start ||
            addr >= (unsigned int)&kernel_readonly_end) flags |= PAGE_WRITE;
        if (vmm_map_page_ex(kernel_page_dir, (unsigned int)pmm_address(addr), addr, flags) < 0) {
            vga_print("PANIC: Could not map kernel memory!\n");
            for (;;) asm volatile("cli; hlt");
        }
    }
    
    // Enable paging and enforce read-only mappings even in supervisor mode.
    asm volatile(
        "mov %0, %%cr3\n"
        "mov %%cr0, %%eax\n"
        "or $0x80010000, %%eax\n"
        "mov %%eax, %%cr0\n"
        :: "r"(pmm_physical(kernel_page_dir)) : "eax", "memory"
    );
    
    vga_print("Paging enabled.\n");
}

static unsigned int kernel_page_flags(unsigned int address) {
    unsigned int* table = pmm_address(kernel_page_dir[address >> 22] & ~0xfffu);
    return table[(address >> 12) & 1023] & 0xfffu;
}

int paging_protections_enabled(void) {
    unsigned int cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    if (!(cr0 & (1u << 16)) || (kernel_page_flags((unsigned int)&boot_stack_guard) & PAGE_PRESENT))
        return 0;
    for (unsigned int addr = (unsigned int)&kernel_readonly_start;
         addr < (unsigned int)&kernel_readonly_end; addr += PAGE_SIZE) {
        if ((kernel_page_flags(addr) & (PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) != PAGE_PRESENT)
            return 0;
    }
    return 1;
}

int vmm_map_page_ex(unsigned int* page_dir, unsigned int virt_addr, unsigned int phys_addr, unsigned int flags) {
    // Page-table allocation plus entry write must be atomic: two concurrent
    // first-touch mappings could otherwise create duplicate tables.
    if (page_dir != kernel_page_dir &&
        (virt_addr < USER_IMAGE_BASE || virt_addr >= USER_STACK_TOP ||
         (virt_addr >= USER_HEAP_LIMIT && virt_addr < USER_STACK_BASE))) return -1;
    unsigned int irq_flags = irq_save();
    unsigned int pd_index = virt_addr >> 22;
    unsigned int pt_index = (virt_addr >> 12) & 0x03FF;
    
    if ((page_dir[pd_index] & PAGE_PRESENT) == 0) {
        unsigned int* new_pt = (unsigned int*)pmm_alloc_page();
        if (!new_pt) {
            irq_restore(irq_flags);
            return -1;
        }
        page_dir[pd_index] = pmm_physical(new_pt) | PAGE_PRESENT | PAGE_WRITE | (flags & PAGE_USER);
    }
    
    unsigned int* pt = pmm_address(page_dir[pd_index] & ~0xFFF);
    pt[pt_index] = (phys_addr & ~0xFFF) | flags;
    irq_restore(irq_flags);
    return 0;
}

void vmm_free_user_page(unsigned int* pd, unsigned int address) {
    unsigned int index = address >> 22;
    unsigned int* table = pmm_address(pd[index] & ~0xfffu);
    unsigned int* entry = &table[(address >> 12) & 1023];
    void* page = pmm_address(*entry & ~0xfffu);
    *entry = 0;
    asm volatile("invlpg (%0)" :: "r"(address) : "memory");
    pmm_free_page(page);

    for (unsigned int i = 0; i < 1024; i++) {
        if (table[i] & PAGE_PRESENT) return;
    }
    pd[index] = 0;
    pmm_free_page(table);
}

void vmm_map_page(unsigned int virt_addr, unsigned int phys_addr, unsigned int flags) {
    vmm_map_page_ex(kernel_page_dir, virt_addr, phys_addr, flags);
}

unsigned int* create_address_space(void) {
    unsigned int* new_pd = (unsigned int*)pmm_alloc_page();
    if (!new_pd) return NULL;
    
    for (int i = 0; i < 1024; i++) {
        new_pd[i] = 0x02; // Not present, R/W, supervisor
    }
    
    for (unsigned int i = 0; i < USER_IMAGE_BASE >> 22; i++) {
        new_pd[i] = kernel_page_dir[i];
    }
    
    // Share high RAM, the framebuffer and NIC windows with every process.
    for (unsigned int i = HIGH_RAM_BASE >> 22; i < DEVICE_PDE_END; i++) {
        if (kernel_page_dir[i] & PAGE_PRESENT) new_pd[i] = kernel_page_dir[i] & ~PAGE_USER;
    }
    
    // Note: VGA buffer at 0xB8000 is within the first 4MB and is copied automatically
    return new_pd;
}

static void copy_page(void* dest, const void* src) {
    unsigned int words = PAGE_SIZE / sizeof(unsigned int);
    asm volatile("rep movsl" : "+D"(dest), "+S"(src), "+c"(words) :: "memory");
}

unsigned int* clone_address_space(unsigned int* current_pd, unsigned int user_sp,
                                  const volatile unsigned int* pending_signals) {
    if (*pending_signals) return NULL;
    unsigned int* new_pd = create_address_space();
    if (!new_pd) return NULL;

    for (unsigned int i = USER_IMAGE_BASE >> 22; i < USER_STACK_TOP >> 22; i++) {
        if (!(current_pd[i] & PAGE_PRESENT)) continue;
        if (*pending_signals) goto discard;
        unsigned int* parent_pt = pmm_address(current_pd[i] & ~0xfffu);
        unsigned int* new_pt = pmm_alloc_page();
        if (!new_pt) goto discard;
        new_pd[i] = pmm_physical(new_pt) | (current_pd[i] & 0xfffu);

        for (unsigned int j = 0; j < 1024; j++) {
            unsigned int entry = parent_pt[j];
            if (!(entry & PAGE_PRESENT)) continue;
            unsigned int address = (i << 22) | (j << 12);
            // Both callers need writable stacks as soon as fork returns.
            // Include the live stack pointer if the program switched stacks.
            int stack_page = address >= USER_STACK_BASE ||
                             address == (user_sp & ~(PAGE_SIZE - 1)) ||
                             address == ((user_sp - 1) & ~(PAGE_SIZE - 1));
            if (stack_page && (entry & (PAGE_WRITE | PAGE_COW))) {
                if ((entry & PAGE_COW) && vmm_resolve_cow(current_pd, address) < 0) goto discard;
                entry = parent_pt[j];
                void* page = pmm_alloc_page();
                if (!page) goto discard;
                copy_page(page, pmm_address(entry & ~0xfffu));
                new_pt[j] = pmm_physical(page) | (entry & 0xfffu);
                continue;
            }

            pmm_retain_page(pmm_address(entry & ~0xfffu));
            if (entry & PAGE_WRITE) {
                entry = (entry & ~PAGE_WRITE) | PAGE_COW;
                parent_pt[j] = entry;
                asm volatile("invlpg (%0)" :: "r"(address) : "memory");
            }
            new_pt[j] = entry;
        }
    }
    return new_pd;

discard:
    // Any parent entries converted before failure can become writable again
    // on demand. Dropping the child here releases all of its references.
    destroy_address_space(new_pd);
    return NULL;
}

int vmm_resolve_cow(unsigned int* pd, unsigned int address) {
    unsigned int flags = irq_save();
    unsigned int pde = pd[address >> 22];
    int result = -1;
    if ((pde & (PAGE_PRESENT | PAGE_USER)) != (PAGE_PRESENT | PAGE_USER)) goto done;
    unsigned int* pt = pmm_address(pde & ~0xfffu);
    unsigned int* entry = &pt[(address >> 12) & 1023];
    if ((*entry & (PAGE_PRESENT | PAGE_USER | PAGE_COW)) !=
        (PAGE_PRESENT | PAGE_USER | PAGE_COW)) goto done;

    void* original = pmm_address(*entry & ~0xfffu);
    if (pmm_page_is_shared(original)) {
        void* page = pmm_alloc_page();
        if (!page) goto done;
        copy_page(page, original);
        *entry = pmm_physical(page) | (*entry & 0xfffu);
        pmm_free_page(original);
    }
    *entry = (*entry & ~PAGE_COW) | PAGE_WRITE;
    asm volatile("invlpg (%0)" :: "r"(address) : "memory");
    result = 0;

done:
    irq_restore(flags);
    return result;
}

void destroy_address_space(unsigned int* pd) {
    if (!pd) return;
    for (unsigned int i = USER_IMAGE_BASE >> 22; i < USER_STACK_TOP >> 22; i++) {
        if (!(pd[i] & PAGE_PRESENT)) continue;
        unsigned int* pt = pmm_address(pd[i] & ~0xFFF);
        for (int j = 0; j < 1024; j++) {
            if (pt[j] & PAGE_PRESENT) pmm_free_page(pmm_address(pt[j] & ~0xFFF));
        }
        pmm_free_page(pt);
    }
    pmm_free_page(pd);
}

void vmm_unmap_page(unsigned int virt_addr) {
    unsigned int flags = irq_save();
    unsigned int pd_index = virt_addr >> 22;
    unsigned int pt_index = (virt_addr >> 12) & 0x03FF;
    
    if (kernel_page_dir[pd_index] & PAGE_PRESENT) {
        unsigned int* pt = pmm_address(kernel_page_dir[pd_index] & ~0xFFF);
        pt[pt_index] = 0;
        // Invalidate Translation Lookaside Buffer
        asm volatile("invlpg (%0)" :: "r"(virt_addr) : "memory");
    }
    irq_restore(flags);
}

static void serial_print_dec(unsigned int value) {
    char buf[11];
    buf[10] = '\0';
    int i = 9;
    do {
        buf[i--] = '0' + (value % 10);
        value /= 10;
    } while (value > 0 && i >= 0);
    serial_write(&buf[i + 1]);
}

void page_fault_handler(unsigned int error_code, unsigned int faulting_address, unsigned int eip) {
    // Error code bit 2 (U/S) set means the fault originates from ring 3:
    // terminate only the offending process instead of the whole system.
    if ((error_code & 0x4) && current_task && current_task->page_dir) {
        if ((error_code & 0xf) == 0x7 &&
            vmm_resolve_cow(current_task->page_dir, faulting_address) == 0) return;
        serial_write("\nPAGE FAULT in user process! pid=");
        serial_print_dec(current_task->id);
        serial_write(" addr=0x");
        
        char hex[9];
        hex[8] = 0;
        unsigned int temp = faulting_address;
        for(int i=7; i>=0; i--) {
            int nibble = temp & 0xF;
            hex[i] = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
            temp >>= 4;
        }
        serial_write(hex);
        serial_write(" eip=0x");
        temp = eip;
        for(int i=7; i>=0; i--) {
            int nibble = temp & 0xF;
            hex[i] = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
            temp >>= 4;
        }
        serial_write(hex);
        serial_write(" -> terminating process\n");
        
        vga_print("\n\033[91m[SIGSEGV] Page fault in user process, terminating it.\033[0m\n");
        
        destroy_current_process(139);
    }
    
    vga_print("\nPAGE FAULT! Address: 0x");
    serial_write("\nPAGE FAULT! Address: 0x");
    
    char hex[9];
    hex[8] = 0;
    unsigned int temp = faulting_address;
    for(int i=7; i>=0; i--) {
        int nibble = temp & 0xF;
        hex[i] = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
        temp >>= 4;
    }
    vga_print(hex);
    serial_write(hex);
    
    vga_print(" Error Code: 0x");
    serial_write(" Error Code: 0x");
    temp = error_code;
    for(int i=7; i>=0; i--) {
        int nibble = temp & 0xF;
        hex[i] = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
        temp >>= 4;
    }
    vga_print(hex);
    serial_write(hex);
    
    vga_print(" EIP: 0x");
    serial_write(" EIP: 0x");
    temp = eip;
    for(int i=7; i>=0; i--) {
        int nibble = temp & 0xF;
        hex[i] = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
        temp >>= 4;
    }
    vga_print(hex);
    serial_write(hex);
    serial_write(" Halt.\n");
    
    vga_print(" EIP: 0x");
    temp = eip;
    for(int i=7; i>=0; i--) {
        int nibble = temp & 0xF;
        hex[i] = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
        temp >>= 4;
    }
    vga_print(hex);
    
    vga_print(" Halt.\n");
    while(1) {
        asm volatile("hlt");
    }
}
