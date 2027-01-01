#include "user_stack.h"
#include "abi/system.h"
#include "abi/vfs.h"
#include "abi/thread.h"
#include "drivers/pit/pit.h"
#include "drivers/vga/vga.h"
#include "drivers/rtc/rtc.h"
#include "kernel/syscall.h"
#include "kernel/gfx/fb.h"
#include "kernel/uring.h"
#include "kernel/services.h"
#include "kernel/log.h"
#include "kernel/net/firewall.h"
#include "kernel/net/dhcp.h"
#include "lib/lib.h"

// uring workers temporarily activate the owner's address space.
static int check_range(uintptr_t addr, size_t size, int writable, int prepare) {
    if (addr < USER_IMAGE_BASE || addr >= USER_STACK_TOP || size > USER_STACK_TOP - addr)
        return 0;
    pte_t* root = active_root();
    // A concurrent brk can still fail and roll back its provisional pages.
    // A syscall may keep a pointer across sleeps only below the committed
    // break or in the stack arena. uring revalidates each borrowed mapping
    // under the scheduler lock, without carrying a mapping across sleeps.
    struct process* p = current_task->process;
    if (p && addr < USER_BRK_LIMIT &&
        addr + size > ((p->heap_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul))) return 0;
    // The kernel uring workers have no process and borrow mappings only
    // under the scheduler lock. A user syscall may sleep after validation.
    if (p && size && addr >= USER_BRK_LIMIT && addr < USER_STACK_ARENA &&
        !pin_user_stack(addr, size)) return 0;
    for (uintptr_t page = addr & ~(PAGE_SIZE - 1ul); page < addr + size; page += PAGE_SIZE) {
        pte_t entry = vmm_lookup(root, page);
        if ((entry & (PAGE_PRESENT | PAGE_USER)) != (PAGE_PRESENT | PAGE_USER)) return 0;
        if (writable && !(entry & (PAGE_WRITE | PAGE_COW))) return 0;
        if (prepare && (entry & PAGE_COW) && vmm_resolve_cow(root, page) < 0) return 0;
    }
    return 1;
}

int validate_user_buffer(const void* ptr, unsigned int size, int writable) {
    return check_range((uintptr_t)ptr, size, writable, 0);
}

int prepare_user_write(void* ptr, unsigned int size) {
    return check_range((uintptr_t)ptr, size, 1, 1);
}

static int user_buffer(uintptr_t addr, size_t size, int writable) {
    return check_range(addr, size, writable, writable);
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
    uintptr_t flags = irq_save();
    uintptr_t result = (uintptr_t)-1;
    if (!requested) {
        result = p->heap_end;
        goto out;
    }
    // A blocking syscall on another CPU may already hold a validated
    // pointer. Shrinking is safe only after all workers have been joined.
    if (p->heap_busy || requested < p->heap_start || requested > USER_BRK_LIMIT ||
        (p->threads && requested < p->heap_end)) goto out;
    p->heap_busy = 1;
    irq_restore(flags);

    uintptr_t old = (p->heap_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul);
    uintptr_t top = (requested + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul);
    pte_t* root = current_task->page_dir;
    if (top > old && top - old > memory_get_free()) goto finish;
    for (uintptr_t addr = old; addr < top; addr += PAGE_SIZE) {
        void* page = pmm_alloc_owned(1, current_task->quota);
        if (!page || current_task->signal ||
            vmm_map_page_ex(root, addr, pmm_physical(page),
                            PAGE_USER | PAGE_WRITE | PAGE_NX) < 0) {
            if (page) pmm_free_page(page);
            while (addr > old) {
                addr -= PAGE_SIZE;
                vmm_free_user_page(root, addr);
            }
            goto finish;
        }
    }
    for (uintptr_t addr = top; addr < old; addr += PAGE_SIZE)
        vmm_free_user_page(root, addr);
    p->heap_end = result = requested;
finish:
    flags = irq_save();
    p->heap_busy = 0;
out:
    irq_restore(flags);
    return result;
}

static uintptr_t dispatch(struct interrupt_frame* frame) {
    struct process* p = current_task->process;
    uintptr_t a = frame->rdi, b = frame->rsi, c = frame->rdx;
    uintptr_t d = frame->r10, e = frame->r8;
    char path[EXEC_PATH_SIZE], args[EXEC_ARGS_SIZE];
    // Only the leader with no outstanding join records can replace the
    // image, duplicate descriptors/VM or change the credential snapshot.
    switch (frame->rax) {
        case 4: case 18: case 19: case 26: case 28: case 34: {
            uintptr_t flags = irq_save();
            int enabled = !p->threads && !p->exiting;
            irq_restore(flags);
            if (!enabled) return -1;
        }
    }
    switch (frame->rax) {
        case 1:
            if (!task_console_can_write() || !copy_string(args, sizeof(args), a)) return -1;
            vga_print(args);
            return 0;
        case 2:
            process_exit((int)a);
        case 3:
            if (c > __INT_MAX__ || !user_buffer(b, c, 1)) return -1;
            return fs_read(a, (char*)b, c);
        case 4:
            if (!copy_string(path, sizeof(path), a)) return -1;
            return launch_process(path, "", 0);
        case 5:
            return wait_for_task(a);
        case SYS_SPRING_OPEN:
        case 6:
            if (!copy_string(path, sizeof(path), a)) return -1;
            return fs_open_owned(path, frame->rax == SYS_SPRING_OPEN ? b : 0);
        case 7:
            if (c > __INT_MAX__ || !user_buffer(b, c, 0)) return -1;
            return fs_write(a, (const char*)b, c);
        case 8:
            return fs_close(a);
        case 9:
            if (b > __UINT32_MAX__) return -1;
            return fs_seek(a, b);
        case SYS_RENAME:
            if (!copy_string(path, sizeof(path), a) || !copy_string(args, FS_PATH_MAX, b)) return -1;
            return fs_rename(path, args);
        case SYS_FSYNC:
            return a <= __INT_MAX__ ? fs_sync(a) : -1;
        case SYS_PREAD: case SYS_PWRITE: {
            int reading = frame->rax == SYS_PREAD;
            if (a > __INT_MAX__ || d > __INT_MAX__ || c > __INT_MAX__ - d ||
                (c && !user_buffer(b, c, reading))) return -1;
            return reading ? fs_pread(a, (char*)b, c, d) : fs_pwrite(a, (const char*)b, c, d);
        }
        case 10:
            return copy_string(path, sizeof(path), a) ? fs_create_dir(path) : -1;
        case 11:
            if (!copy_string(path, sizeof(path), a) || c > __INT_MAX__ || !user_buffer(b, c, 1))
                return -1;
            return fs_list(path, (char*)b, c, d);
        case 12:
            return copy_string(path, sizeof(path), a) ? fs_delete(path) : -1;
        case 13:
            return copy_string(path, sizeof(path), a) ? fs_change_dir(path) : -1;
        case 14: {
            if (b > __INT_MAX__) return -1;
            if (!validate_user_buffer((void*)a, b, 1)) return -1;
            fs_copy_cwd(path);
            size_t bytes = strlen(path) + 1;
            if (bytes > b || !prepare_user_write((void*)a, bytes)) return -1;
            memcpy((void*)a, path, bytes);
            return 0;
        }
        case 15:
            return copy_string(path, sizeof(path), a) ? fs_create_file(path) : -1;
        case SYS_TIME_UTC: {
            if (!user_buffer(a, 6 * sizeof(int), 1)) return -1;
            // Do not mix yesterday's date with today's time at midnight.
            int t[6], after[3];
            for (int attempt = 0; attempt < 3; attempt++) {
                rtc_getDate(&t[2], &t[1], &t[0]);
                rtc_getTimeUTC(&t[3], &t[4], &t[5]);
                rtc_getDate(&after[2], &after[1], &after[0]);
                if (!memcmp(t, after, sizeof(after))) {
                    memcpy((void*)a, t, sizeof(t));
                    return 0;
                }
            }
            return -1;
        }
        case 16: {
            int* t = (int*)a;
            if (!user_buffer(a, 6 * sizeof(int), 1)) return -1;
            rtc_getDate(&t[2], &t[1], &t[0]);
            rtc_getTime(&t[3], &t[4], &t[5]);
            return 0;
        }
        case SYS_SPRING_PIPE:
        case 17:
            if (!user_buffer(a, 2 * sizeof(int), 1)) return -1;
            return fs_pipe_owned((int*)a, frame->rax == SYS_SPRING_PIPE ? b : 0);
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
        case SYS_SPRING_DUP2:
        case 21:
            return fs_dup2_owned(a, b, frame->rax == SYS_SPRING_DUP2 ? c : 0);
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
            return p->uid;
        case 26: {
            if (current_task->euid && p->uid != a) return -1;
            uintptr_t flags = irq_save();
            current_task->euid = p->uid = a;
            irq_restore(flags);
            return 0;
        }
        case 27:
            return p->gid;
        case 28: {
            if (current_task->euid && p->gid != a) return -1;
            uintptr_t flags = irq_save();
            current_task->egid = p->gid = a;
            irq_restore(flags);
            return 0;
        }
        case 29:
            return copy_string(path, sizeof(path), a) ? fs_chown(path, b, c) : -1;
        case 30:
            return copy_string(path, sizeof(path), a) ? fs_chmod(path, b) : -1;
        case 31: {
            return __atomic_exchange_n(&p->files.umask, a & 0777, __ATOMIC_RELAXED);
        }
        case 32:
            if (!copy_string(path, sizeof(path), a) || !user_buffer(b, sizeof(struct fs_stat), 1))
                return -1;
            return fs_stat(path, (struct fs_stat*)b);
        case 33:
            return current_task->euid;
        case 35: {
            if (!user_buffer(a, sizeof(struct system_info), 1)) return -1;
            struct system_info info = {
                .display_width = fb_is_active() ? fb_width() : VGA_WIDTH,
                .display_height = fb_is_active() ? fb_height() : VGA_HEIGHT,
                .framebuffer = fb_is_active(),
                .uptime_seconds = get_ticks() / PIT_TICKS_PER_SECOND,
                .memory_total_kib = memory_get_total() / 1024,
                .memory_used_kib = memory_get_used() / 1024,
            };
            memcpy((void*)a, &info, sizeof(info));
            return 0;
        }
        case 36:
            if (current_task->euid || c > 65536 || e > 65536 ||
                !copy_string(path, sizeof(path), a) || (c && !user_buffer(b, c, 0)) ||
                (e && !user_buffer(d, e, 0))) return -1;
            return fs_replace_file(path, (const char*)b, c, (const char*)d, e);
        case SYS_THREAD_CREATE:
            return thread_create_native(a, b, c);
        case SYS_THREAD_EXIT:
            thread_exit_native(a);
        case SYS_THREAD_JOIN:
            return a && a <= __INT_MAX__ ? thread_join_native(a) : (uintptr_t)-1;
        case SYS_THREAD_ID:
            return thread_id();
        case SYS_SET_TLS: {
            if ((a & 7) || !user_buffer(a, sizeof(uintptr_t), 1)) return -1;
            uintptr_t flags = irq_save();
            current_task->fs_base = a;
            set_fs_base(a);
            irq_restore(flags);
            return 0;
        }
        case SYS_FUTEX_WAIT:
            return futex_wait_native(a, b, c);
        case SYS_FUTEX_WAKE:
            return futex_wake_native(a, b);
        case SYS_CPU_COUNT:
            return quota_cpus(current_task->quota);
        case SYS_TCP_TRY:
            if (a > __INT_MAX__ || b > TCP_TRY_WRITE) return -1;
            if (b == TCP_TRY_ACCEPT ? c || d :
                !d || d > 8192 || !user_buffer(c, d, b == TCP_TRY_READ)) return -1;
            return fs_tcp_try(a, b, (void*)c, d);
        case SYS_NETWORK: {
            if (a > NET_RESOLVERS || (a != NET_STATUS && current_task->euid)) return -1;
            struct network_info info = {0};
            if (a == NET_STATUS || a == NET_RESOLVERS) {
                if (!user_buffer(b, sizeof(info), a == NET_STATUS)) return -1;
                if (a == NET_RESOLVERS) memcpy(&info, (void*)b, sizeof(info));
            } else if (b) return -1;
            int rc = network_control(a, &info);
            if (!rc && a == NET_STATUS) memcpy((void*)b, &info, sizeof(info));
            return rc;
        }
        case SYS_FIREWALL:
            if (current_task->euid || a > FW_RESET) return -1;
            if (a == FW_STATUS) {
                if (c != sizeof(struct fw_snapshot) || !user_buffer(b, c, 1)) return -1;
            } else if (a == FW_RELOAD || a == FW_RESET) {
                if (b || c) return -1;
            } else if (!c || c > FW_MAX_CONFIG || !user_buffer(b, c, 0)) return -1;
            return firewall_control(a, (void*)b, c);
        case SYS_LOG_SYNC:
            return current_task->euid ? -1 : journal_sync();
        case SYS_LOG_INFO: {
            struct log_info info;
            if (current_task->euid || a > SERVICE_MAX + 1 || !user_buffer(b, sizeof(info), 1)) return -1;
            int result = journal_info(a, &info);
            if (result > 0) memcpy((void*)b, &info, sizeof(info));
            return result;
        }
        case SYS_SERVICE_STOPPING:
            return services_stopping();
        case SYS_SERVICE_READY:
            return services_notify();
        case SYS_SERVICE_INFO: {
            struct service_info info;
            if (!services_can_manage() || a > SERVICE_MAX || !user_buffer(b, sizeof(info), 1)) return -1;
            int result = services_info(a, &info);
            if (result > 0) memcpy((void*)b, &info, sizeof(info));
            return result;
        }
        case SYS_SERVICE_CONTROL:
            if (!services_can_manage() || b > SERVICE_RESTART ||
                !copy_string(path, SERVICE_NAME_SIZE, a)) return -1;
            return services_control(path, b);
        case SYS_SERVICE_USAGE: {
            if (!current_task->quota || !user_buffer(a, sizeof(struct service_usage), 1)) return -1;
            uintptr_t flags = irq_save();
            struct service_usage usage = current_task->quota->usage;
            irq_restore(flags);
            memcpy((void*)a, &usage, sizeof(usage));
            return 0;
        }
        case SYS_STACK_CREATE:
            return user_stack_create(a, b);
        case SYS_STACK_RELEASE:
            return user_stack_release(a, b, frame->rsp);
        case SYS_SPRING_SHARE_FD:
            return fs_share_fd(a, b);
        case SYS_SPRING_REAP: {
            if (!a) return -1;
            unsigned requests = uring_reap_spring(a);
            return ((uint64_t)requests << 32) | fs_reap_spring(a);
        }
        case SYS_SPRING_BUFFER_BUSY:
            if (a < USER_IMAGE_BASE || a >= USER_BRK_LIMIT || b > USER_BRK_LIMIT - a)
                return -1;
            return uring_uses_range(a, a + b);
        case SYS_SPRING_TICK:
            return configure_spring_tick(a, b, c, d);
        case SYS_MONOTONIC_MS:
            return get_ticks64() * 1000 / PIT_TICKS_PER_SECOND;
        case SYS_URING_CREATE:
            return sys_uring_create(a);
        case SYS_URING_SUBMIT_MANAGED:
        case SYS_URING_SUBMIT_SPRING:
        case SYS_URING_SUBMIT:
        case SYS_URING_SUBMIT_TIMED: {
            struct uring_sqe sqe;
            if (!user_buffer(b, sizeof(sqe), 0)) return -1;
            memcpy(&sqe, (const void*)b, sizeof(sqe));
            return sys_uring_submit(a, sqe.op, sqe.fd, sqe.buf, sqe.len, sqe.uarg,
                                    frame->rax == SYS_URING_SUBMIT_TIMED ||
                                    frame->rax == SYS_URING_SUBMIT_MANAGED ? c : 0,
                                    frame->rax == SYS_URING_SUBMIT_MANAGED ? d :
                                    frame->rax == SYS_URING_SUBMIT_SPRING ? c : 0);
        }
        case SYS_URING_WAIT:
        case SYS_URING_TRY_WAIT:
            return sys_uring_wait(a, (struct uring_cqe*)b, c, d, frame->rax == SYS_URING_TRY_WAIT);
        case SYS_URING_PARK:
            return sys_uring_park(a, b, c, d);
        case SYS_URING_CANCEL:
            return sys_uring_cancel(a, b);
        case SYS_URING_FREE:
            return sys_uring_free(a);
        default:
            return -1;
    }
}

static void check_user_return(const struct interrupt_frame* frame) {
    if (current_task->signal) process_exit(128 + current_task->signal);
    if (frame->rip >= USER_STACK_TOP || frame->rsp >= USER_STACK_TOP ||
        frame->cs != USER_CS || frame->ss != USER_SS) process_exit(139);
}

int syscall_dispatch(struct interrupt_frame* frame) {
    irq_lock();
    check_user_return(frame);
    // An inline syscall may pass a freshly reserved output buffer before
    // touching the stack. Commit through RSP before validating arguments.
    if (current_task->process->stacks && frame->rsp >= USER_BRK_LIMIT &&
        frame->rsp < USER_STACK_ARENA)
        (void)user_stack_fault(frame->rsp, frame->rsp);
    irq_unlock();
    // Keep long copies and page walks preemptible. A pending termination
    // takes effect only after the syscall has released its temporary state.
    asm volatile("sti" ::: "memory");
    frame->rax = dispatch(frame);
    (void)irq_save();
    current_task->pin_count = 0;
    // exec may have replaced the whole frame. Validate with interrupts
    // disabled, while still on the kernel stack, before either return path.
    check_user_return(frame);
    irq_unlock();
    // IRETQ handles exec and debug flags with different SYSRET semantics.
    const uintptr_t trace_or_resume = (1ul << 8) | (1ul << 16);
    return frame->vector == SYSCALL_VECTOR && frame->rcx == frame->rip &&
           frame->r11 == frame->rflags && !(frame->rflags & trace_or_resume);
}
