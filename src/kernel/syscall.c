#include "syscall.h"
#include "kernel.h"
#include "task.h"
#include "../drivers/vga/vga.h"
#include "../memory/paging.h"
#include "../fs/fs.h"
#include "../drivers/rtc/rtc.h"
#include "uring.h"
#include "gfx/fb.h"
#include "../abi/system.h"
#include "../drivers/pit/pit.h"

extern int elf_exec(const char* filename, const char* args, struct registers* regs);
extern void sleep(unsigned int ms);
extern int task_kill(unsigned int pid, int signal);
extern int task_get_processes(void* buffer, int max_count);
extern struct task* current_task;

static unsigned int* active_page_directory(void) {
    unsigned int pd;
    asm volatile("mov %%cr3, %0" : "=r"(pd));
    return pmm_address(pd);
}

static unsigned int user_page_flags(const unsigned int* pd, unsigned int address) {
    unsigned int pde = pd[address >> 22];
    if ((pde & (PAGE_PRESENT | PAGE_USER)) != (PAGE_PRESENT | PAGE_USER)) return 0;
    const unsigned int* table = pmm_address(pde & ~0xfffu);
    return table[(address >> 12) & 1023] & 0xfffu;
}

int validate_user_buffer(const void* ptr, unsigned int size, int writable) {
    unsigned int addr = (unsigned int)ptr;
    if (addr < USER_IMAGE_BASE || addr >= USER_STACK_TOP || size > USER_STACK_TOP - addr)
        return 0;

    const unsigned int* pd = active_page_directory();
    unsigned int page = addr & ~(PAGE_SIZE - 1);
    unsigned int last = size ? addr + size - 1 : addr;
    for (; page <= last; page += PAGE_SIZE) {
        unsigned int flags = user_page_flags(pd, page);
        if ((flags & (PAGE_PRESENT | PAGE_USER)) != (PAGE_PRESENT | PAGE_USER) ||
            (writable && !(flags & (PAGE_WRITE | PAGE_COW)))) return 0;
    }
    return 1;
}

// Requires a validated destination and uses the active CR3, which also
// covers uring workers temporarily operating in a different address space.
int prepare_user_write(void* ptr, unsigned int size) {
    unsigned int* pd = active_page_directory();
    unsigned int addr = (unsigned int)ptr;
    if (!size) return 1;
    for (unsigned int page = addr & ~(PAGE_SIZE - 1); page < addr + size; page += PAGE_SIZE) {
        if ((user_page_flags(pd, page) & PAGE_COW) && vmm_resolve_cow(pd, page) < 0) return 0;
    }
    return 1;
}

static int syscall_user_write(struct registers* regs, void* ptr, unsigned int size) {
    if (!validate_user_buffer(ptr, size, 1)) destroy_current_process(139);
    if (prepare_user_write(ptr, size)) return 1;
    regs->eax = -1;
    return 0;
}

static int validate_user_ptr(const void* ptr, unsigned int size) {
    return validate_user_buffer(ptr, size, 0);
}

static int validate_user_string(const char* str) {
    unsigned int addr = (unsigned int)str;
    if (addr < USER_IMAGE_BASE) return 0;

    const unsigned int* pd = active_page_directory();
    while (addr < USER_STACK_TOP) {
        if ((user_page_flags(pd, addr) & (PAGE_PRESENT | PAGE_USER)) !=
            (PAGE_PRESENT | PAGE_USER)) return 0;
        unsigned int next_page = (addr & ~(PAGE_SIZE - 1)) + PAGE_SIZE;
        for (; addr < next_page; addr++) {
            if (*(const char*)addr == '\0') return 1;
        }
    }
    return 0;
}

static unsigned int set_heap_break(unsigned int requested) {
    if (!requested) return current_task->heap_end;
    if (requested < current_task->heap_start || requested > USER_HEAP_LIMIT) return -1;

    unsigned int* pd = current_task->page_dir;
    unsigned int old_top = (current_task->heap_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    unsigned int new_top = (requested + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    for (unsigned int address = old_top; address < new_top; address += PAGE_SIZE) {
        void* page = pmm_alloc_page();
        if (!page || vmm_map_page_ex(pd, address, pmm_physical(page),
                                    PAGE_PRESENT | PAGE_USER | PAGE_WRITE) < 0) {
            if (page) pmm_free_page(page);
            while (address > old_top) {
                address -= PAGE_SIZE;
                vmm_free_user_page(pd, address);
            }
            return -1;
        }
        // Invalidate any formerly cached mapping at this virtual address.
        asm volatile("invlpg (%0)" :: "r"(address) : "memory");
    }
    for (unsigned int address = new_top; address < old_top; address += PAGE_SIZE)
        vmm_free_user_page(pd, address);

    current_task->heap_end = requested;
    return requested;
}

void syscall_handler(struct registers* regs) {
    unsigned int syscall_no = regs->eax;
    unsigned int arg1 = regs->ebx;
    unsigned int arg2 = regs->ecx;
    unsigned int arg3 = regs->edx;
    unsigned int arg4 = regs->esi;
    
    switch (syscall_no) {
        case 1:
            if (!task_console_can_write()) { regs->eax = -1; break; }
            if (!validate_user_string((const char*)arg1)) {
                vga_print("\n[SIGSEGV] User process tried to access invalid memory!\n");
                destroy_current_process(139);
                break;
            }
            vga_print((const char*)arg1);
            break;
        case 2:
            destroy_current_process((int)arg1);
            break;
        case 3:
            if (!syscall_user_write(regs, (void*)arg2, arg3)) break;
            regs->eax = fs_read(arg1, (char*)arg2, arg3);
            break;
        case 4:
            if (!validate_user_string((const char*)arg1)) {
                vga_print("\n[SIGSEGV] User process tried to access invalid memory!\n");
                destroy_current_process(139);
                break;
            }
            extern int elf_load(const char* filename);
            regs->eax = elf_load((const char*)arg1);
            break;
        case 5:
            regs->eax = wait_for_task(arg1);
            break;
        case 6:
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            int fd = fs_open((const char*)arg1);
            regs->eax = fd;
            break;
        case 7:
            if (!validate_user_ptr((void*)arg2, arg3)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_write(arg1, (const char*)arg2, arg3);
            break;
        case 8:
            regs->eax = fs_close(arg1);
            break;
        case 9:
            regs->eax = fs_seek(arg1, arg2);
            break;
        case 10:
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_create_dir((const char*)arg1);
            break;
        case 11:
            if (!validate_user_string((const char*)arg1)) destroy_current_process(139);
            if (!syscall_user_write(regs, (void*)arg2, arg3)) break;
            regs->eax = fs_list((const char*)arg1, (char*)arg2, arg3, arg4);
            break;
        case 12:
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_delete((const char*)arg1);
            break;
        case 13:
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_change_dir((const char*)arg1);
            break;
        case 14:
            {
                if (!syscall_user_write(regs, (void*)arg1, arg2)) break;
                const char* cwd = fs_get_cwd();
                int len = 0;
                while (cwd[len] != '\0') len++;
                if (len >= (int)arg2) {
                    regs->eax = -1;
                } else {
                    for(int i=0; i<=len; i++) ((char*)arg1)[i] = cwd[i];
                    regs->eax = 0;
                }
            }
            break;
        case 15:
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_create_file((const char*)arg1);
            break;
        case 16:
            if (!syscall_user_write(regs, (void*)arg1, 6 * sizeof(int))) break;
            {
                int* time_arr = (int*)arg1;
                rtc_getDate(&time_arr[2], &time_arr[1], &time_arr[0]); 
                rtc_getTime(&time_arr[3], &time_arr[4], &time_arr[5]); 
            }
            regs->eax = 0;
            break;
        case 17:
            if (!syscall_user_write(regs, (void*)arg1, 2 * sizeof(int))) break;
            regs->eax = fs_pipe((int*)arg1);
            break;
        case 18:
            regs->eax = task_fork(regs, 0);
            break;
        case 19:
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            if (arg2 != 0 && !validate_user_string((const char*)arg2)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = elf_exec((const char*)arg1, (const char*)arg2, regs);
            break;
        case 20: // sys_brk
            regs->eax = set_heap_break(arg1);
            break;
        case 21: // sys_dup2
            regs->eax = fs_dup2(arg1, arg2);
            break;
        case 22: // sys_sleep
            sleep(arg1);
            regs->eax = 0;
            break;
        case 23: // sys_kill
            regs->eax = task_kill(arg1, arg2);
            break;
        case 24: // sys_get_processes
            // Bound max_count first: an unchecked arg2 * 40 could overflow
            // and bypass the buffer validation below.
            if (arg2 == 0 || arg2 > 0xffffffffu / 40 || !validate_user_buffer((void*)arg1, arg2 * 40, 1) ||
                !prepare_user_write((void*)arg1, arg2 * 40)) { // 40 bytes per process_info struct (4+4+32)
                regs->eax = -1;
                break;
            }
            regs->eax = task_get_processes((void*)arg1, arg2);
            break;
        case 25: // sys_getuid
            regs->eax = current_task->uid;
            break;
        case 26: // sys_setuid
            // Only root may assume an arbitrary identity; unprivileged
            // callers may only re-assert their own real uid.
            if (current_task->euid != 0 && arg1 != current_task->uid) {
                regs->eax = -1;
                break;
            }
            current_task->uid = arg1;
            current_task->euid = arg1;
            regs->eax = 0;
            break;
        case 27: // sys_getgid
            regs->eax = current_task->gid;
            break;
        case 28: // sys_setgid
            if (current_task->euid != 0 && arg1 != current_task->gid) {
                regs->eax = -1;
                break;
            }
            current_task->gid = arg1;
            current_task->egid = arg1;
            regs->eax = 0;
            break;
        case 29: // sys_chown
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_chown((const char*)arg1, arg2, arg3);
            break;
        case 30: // sys_chmod
            if (!validate_user_string((const char*)arg1)) {
                destroy_current_process(139);
                break;
            }
            regs->eax = fs_chmod((const char*)arg1, arg2);
            break;
        case 31: // sys_umask
            regs->eax = current_task->umask;
            current_task->umask = arg1 & 0777;
            break;
        case 32: // sys_stat
            if (!validate_user_string((const char*)arg1)) destroy_current_process(139);
            if (!syscall_user_write(regs, (void*)arg2, sizeof(struct fs_stat))) break;
            regs->eax = fs_stat((const char*)arg1, (struct fs_stat*)arg2);
            break;
        case 33: // sys_geteuid
            regs->eax = current_task->euid;
            break;
        case 34: // fork a foreground command
            regs->eax = task_fork(regs, 1);
            break;
        case 35: { // system information
            struct system_info* info = (struct system_info*)arg1;
            if (!validate_user_buffer(info, sizeof(*info), 1) || !prepare_user_write(info, sizeof(*info))) {
                regs->eax = -1;
                break;
            }
            unsigned int framebuffer = fb_is_active();
            *info = (struct system_info){
                .uptime_seconds = get_ticks() / PIT_TICKS_PER_SECOND,
                .memory_total_kib = memory_get_total() / 1024,
                .memory_used_kib = memory_get_used() / 1024,
                .display_width = framebuffer ? fb_width() : VGA_WIDTH,
                .display_height = framebuffer ? fb_height() : VGA_HEIGHT,
                .framebuffer = framebuffer,
            };
            regs->eax = 0;
            break;
        }
        case 36: // replace an existing Ext2 file if its contents still match
            regs->eax = -1;
            if (current_task->euid != 0 || arg3 > 65536 || regs->edi > 65536 ||
                !validate_user_string((const char*)arg1) ||
                (arg3 && !validate_user_buffer((const void*)arg2, arg3, 0)) ||
                (regs->edi && !validate_user_buffer((const void*)arg4, regs->edi, 0))) break;
            regs->eax = fs_replace_file((const char*)arg1, (const char*)arg2, arg3,
                                        (const char*)arg4, regs->edi);
            break;
        case 100: // sys_uring_create(entries)
            regs->eax = sys_uring_create(arg1);
            break;
        case 101: // sys_uring_submit(ring, const struct uring_sqe* sqe)
            if (!validate_user_ptr((void*)arg2, sizeof(struct uring_sqe))) {
                destroy_current_process(139);
                break;
            }
            {
                struct uring_sqe* sqe = (struct uring_sqe*)arg2;
                regs->eax = sys_uring_submit(arg1, sqe->op, sqe->fd, sqe->buf, sqe->len, sqe->uarg);
            }
            break;
        case 102: // sys_uring_wait(ring, cqes, max, timeout_ms)
            regs->eax = sys_uring_wait((int)arg1, (struct uring_cqe*)arg2, (int)arg3, arg4);
            break;
        case 103: // sys_uring_free(ring)
            regs->eax = sys_uring_free((int)arg1);
            break;
        default:
            regs->eax = -1;
            break;
    }
}
