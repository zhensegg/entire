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
    
    // Identity map the first 128MB of memory to preserve kernel execution
    // 128MB equals 32768 pages
    for (unsigned int addr = 0; addr < USER_IMAGE_BASE; addr += PAGE_SIZE) {
        if (addr == (unsigned int)&boot_stack_guard) continue;
        unsigned int flags = PAGE_PRESENT;
        if (addr < (unsigned int)&kernel_readonly_start ||
            addr >= (unsigned int)&kernel_readonly_end) flags |= PAGE_WRITE;
        if (vmm_map_page_ex(kernel_page_dir, addr, addr, flags) < 0) {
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
        :: "r"(kernel_page_dir) : "eax", "memory"
    );
    
    vga_print("Paging enabled.\n");
}

static unsigned int kernel_page_flags(unsigned int address) {
    unsigned int* table = (unsigned int*)(kernel_page_dir[address >> 22] & ~0xfffu);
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
        for (int i = 0; i < 1024; i++) {
            new_pt[i] = 0;
        }
        page_dir[pd_index] = (unsigned int)new_pt | PAGE_PRESENT | PAGE_WRITE | (flags & PAGE_USER);
    }
    
    unsigned int* pt = (unsigned int*)(page_dir[pd_index] & ~0xFFF);
    pt[pt_index] = (phys_addr & ~0xFFF) | flags;
    irq_restore(irq_flags);
    return 0;
}

void vmm_free_user_page(unsigned int* pd, unsigned int address) {
    unsigned int index = address >> 22;
    unsigned int* table = (unsigned int*)(pd[index] & ~0xfffu);
    unsigned int* entry = &table[(address >> 12) & 1023];
    void* page = (void*)(*entry & ~0xfffu);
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
    
    // Copy kernel PDEs (first 128MB = 32 PDEs)
    for (int i = 0; i < 32; i++) {
        new_pd[i] = kernel_page_dir[i];
    }
    
    // Share the framebuffer and NIC windows into every address space so kernel
    // console output (which runs on the process's CR3) can draw.
    for (unsigned int i = FB_PDE_START; i < DEVICE_PDE_END; i++) {
        if (kernel_page_dir[i] & PAGE_PRESENT) new_pd[i] = kernel_page_dir[i] & ~PAGE_USER;
    }
    
    // Note: VGA buffer at 0xB8000 is within the first 4MB and is copied automatically
    return new_pd;
}

unsigned int* clone_address_space(unsigned int* current_pd) {
    unsigned int* new_pd = (unsigned int*)pmm_alloc_page();
    if (!new_pd) return NULL;
    
    for (int i = 0; i < 1024; i++) {
        new_pd[i] = 0x02; 
    }
    
    // Copy kernel PDEs
    for (int i = 0; i < 32; i++) {
        new_pd[i] = current_pd[i];
    }
    
    // Share the framebuffer and NIC windows (kernel-owned PTs, writable from ring 0
    // but visible while running on a user CR3).
    for (unsigned int i = FB_PDE_START; i < DEVICE_PDE_END; i++) {
        if (current_pd[i] & PAGE_PRESENT) new_pd[i] = current_pd[i];
    }
    
    // Copy user PDEs
    for (int i = 32; i < 1024; i++) {
        if (pde_is_device_shared(i)) continue;
        if (current_pd[i] & PAGE_PRESENT) {
            unsigned int* parent_pt = (unsigned int*)(current_pd[i] & ~0xFFF);
            unsigned int* new_pt = pmm_alloc_page();
            if (!new_pt) {
                destroy_address_space(new_pd);
                return NULL;
            }
            new_pd[i] = ((unsigned int)new_pt) | (current_pd[i] & 0xFFF);

            for (int j = 0; j < 1024; j++) {
                if (!(parent_pt[j] & PAGE_PRESENT)) continue;
                void* page = pmm_alloc_page();
                if (!page) {
                    destroy_address_space(new_pd);
                    return NULL;
                }
                new_pt[j] = (unsigned int)page | (parent_pt[j] & 0xFFF);
                memcpy(page, (void*)(parent_pt[j] & ~0xFFF), PAGE_SIZE);
            }
        }
    }
    return new_pd;
}

void destroy_address_space(unsigned int* pd) {
    if (!pd) return;
    for (unsigned int i = USER_IMAGE_BASE >> 22; i < 1024; i++) {
        if (pde_is_device_shared(i) || !(pd[i] & PAGE_PRESENT)) continue;
        unsigned int* pt = (unsigned int*)(pd[i] & ~0xFFF);
        for (int j = 0; j < 1024; j++) {
            if (pt[j] & PAGE_PRESENT) pmm_free_page((void*)(pt[j] & ~0xFFF));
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
        unsigned int* pt = (unsigned int*)(kernel_page_dir[pd_index] & ~0xFFF);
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
        
        task_mark_current_dead();
        asm volatile("int $32"); // Reschedule; never returns to the dead task.
        while(1) {
            asm volatile("hlt");
        }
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
