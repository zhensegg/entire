#include "process.h"
#include "abi/system.h"
#include "drivers/pit/pit.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

static int user_buffer(uintptr_t addr, size_t size, int writable) {
    if (addr < USER_IMAGE_BASE || addr >= USER_STACK_TOP || size > USER_STACK_TOP - addr)
        return 0;
    pte_t* root = current_task->root;
    for (uintptr_t page = addr & ~(PAGE_SIZE - 1ul); page < addr + size; page += PAGE_SIZE) {
        pte_t entry = vmm_lookup(root, page);
        if ((entry & (PAGE_PRESENT | PAGE_USER)) != (PAGE_PRESENT | PAGE_USER)) return 0;
        if (writable && !(entry & PAGE_WRITE) && vmm_resolve_cow(root, page) < 0) return 0;
    }
    return 1;
}

static int copy_string(char* dst, size_t capacity, uintptr_t addr) {
    for (size_t i = 0; i < capacity; i++, addr++) {
        if ((!i || !(addr & (PAGE_SIZE - 1))) && !user_buffer(addr, 1, 0)) return 0;
        dst[i] = *(const char*)addr;
        if (!dst[i]) return 1;
    }
    return 0;
}

static uintptr_t heap_break(uintptr_t requested) {
    struct process* p = current_task->process;
    if (!requested) return p->heap_end;
    if (requested < p->heap_start || requested > USER_HEAP_LIMIT) return -1;
    uintptr_t old = (p->heap_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul);
    uintptr_t top = (requested + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul);
    pte_t* root = current_task->root;
    if (top > old && top - old > memory_get_free()) return -1;
    for (uintptr_t addr = old; addr < top; addr += PAGE_SIZE) {
        void* page = pmm_alloc_page();
        if (!page || current_task->signal || vmm_map_page_ex(root, addr, pmm_physical(page),
                                                           PAGE_USER | PAGE_WRITE | PAGE_NX) < 0) {
            if (page) pmm_free_page(page);
            while (addr > old) {
                addr -= PAGE_SIZE;
                vmm_free_user_page(root, addr);
            }
            return -1;
        }
    }
    for (uintptr_t addr = top; addr < old; addr += PAGE_SIZE)
        vmm_free_user_page(root, addr);
    p->heap_end = requested;
    return requested;
}

static uintptr_t dispatch(struct interrupt_frame* frame) {
    struct process* p = current_task->process;
    uintptr_t a = frame->rbx, b = frame->rcx, c = frame->rdx;
    char path[EXEC_PATH_SIZE], args[EXEC_ARGS_SIZE];
    switch (frame->rax) {
        case 1:
            if (!copy_string(args, sizeof(args), a)) return -1;
            serial_write(args);
            return 0;
        case 2:
            process_exit((int)a);
        case 4:
            if (!copy_string(path, sizeof(path), a)) return -1;
            return launch_process(path, "");
        case 5:
            return wait_for_task(a);
        case 7:
            if ((a != 1 && a != 2) || c > __INT_MAX__ || !user_buffer(b, c, 0)) return -1;
            for (size_t i = 0; i < c; i++) {
                if (current_task->signal) return -1;
                serial_putc(((const char*)b)[i]);
            }
            return c;
        case 18:
        case 34:
            return fork_process(frame);
        case 19:
            args[0] = 0;
            if (!copy_string(path, sizeof(path), a) ||
                (b && !copy_string(args, sizeof(args), b))) return -1;
            return exec_process(frame, path, args);
        case 20:
            return heap_break(a);
        case 22:
            sleep(a);
            return 0;
        case 23:
            return signal_process(a, b);
        case 24:
            if (!b || b > __INT_MAX__ ||
                !user_buffer(a, b * sizeof(struct process_info), 1)) return -1;
            return list_processes((void*)a, b);
        case 25:
        case 33:
            return p->uid;
        case 26:
            if (p->uid && p->uid != a) return -1;
            p->uid = a;
            return 0;
        case 27:
            return p->gid;
        case 28:
            if (p->uid && p->gid != a) return -1;
            p->gid = a;
            return 0;
        case 31: {
            unsigned int old = p->mask;
            p->mask = a & 0777;
            return old;
        }
        case 35: {
            if (!user_buffer(a, sizeof(struct system_info), 1)) return -1;
            struct system_info info = {
                .uptime_seconds = get_ticks() / PIT_TICKS_PER_SECOND,
                .memory_total_kib = memory_get_total() / 1024,
                .memory_used_kib = memory_get_used() / 1024,
            };
            memcpy((void*)a, &info, sizeof(info));
            return 0;
        }
        default:
            return -1;
    }
}

void syscall_dispatch(struct interrupt_frame* frame) {
    // Keep long copies and page walks preemptible. A pending termination
    // takes effect only after the syscall has released its temporary state.
    asm volatile("sti" ::: "memory");
    frame->rax = dispatch(frame);
    asm volatile("cli" ::: "memory");
    if (current_task->signal) process_exit(128 + current_task->signal);
}
