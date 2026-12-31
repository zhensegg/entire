#include "user_stack.h"
#include "drivers/serial/serial.h"

struct gate {
    uint16_t offset_low, selector;
    uint8_t ist, flags;
    uint16_t offset_middle;
    uint32_t offset_high, reserved;
} __attribute__((packed));

struct descriptor {
    uint16_t limit;
    uintptr_t base;
} __attribute__((packed));

struct task_state_segment {
    uint32_t reserved;
    uintptr_t rsp[3];
    uint64_t reserved2;
    uintptr_t ist[7];
    uint64_t reserved3;
    uint16_t reserved4, iomap;
} __attribute__((packed));

_Static_assert(sizeof(struct task_state_segment) == 104, "Long-mode TSS size");
_Static_assert(offsetof(struct task_state_segment, rsp) == TSS_RSP0, "SYSCALL stack offset");
_Static_assert(USER_CS == USER_SS + 8, "SYSRET requires data immediately before code");
static struct cpu_tables {
    struct task_state_segment tss;
    uint64_t gdt[7];
    unsigned char emergency[3][2 * PAGE_SIZE];
} tables[MAX_CPUS] __attribute__((aligned(16)));

static struct gate idt[256] __attribute__((aligned(16)));
extern const uintptr_t interrupt_vectors[256];
extern volatile uint64_t timer_ticks;

void set_kernel_stack(uintptr_t top) {
    struct cpu* cpu = local_cpu();
    cpu->stack_top = top;
    tables[cpu->id].tss.rsp[0] = top;
}

uintptr_t kernel_stack_top(void) {
    return tables[local_cpu()->id].tss.rsp[0];
}

static void install_tss(unsigned id, uintptr_t top) {
    // LTR sets a busy bit. Each logical CPU needs its own descriptor.
    struct cpu_tables* tab = &tables[id];
    uint64_t* gdt = tab->gdt;
    gdt[1] = 0x00af9b000000ffff;
    gdt[2] = 0x00cf93000000ffff;
    gdt[USER_CS >> 3] = 0x00affb000000ffff;
    gdt[USER_SS >> 3] = 0x00cff3000000ffff;
    set_kernel_stack(top);
    tab->tss.iomap = sizeof(tab->tss);
    for (int i = 0; i < 3; i++)
        tab->tss.ist[i] = (uintptr_t)tab->emergency[i] + sizeof(tab->emergency[i]);

    uintptr_t base = (uintptr_t)&tab->tss;
    gdt[3] = (sizeof(tab->tss) - 1) | ((base & 0xffffff) << 16) |
             (0x89ul << 40) | ((base & 0xff000000) << 32);
    gdt[4] = base >> 32;
    struct descriptor gdtr = {sizeof(tab->gdt) - 1, (uintptr_t)gdt};
    asm volatile("lgdt %0; ltr %1" :: "m"(gdtr), "r"((uint16_t)0x18) : "memory");
}

#define MSR_EFER  0xc0000080u
#define MSR_STAR  0xc0000081u
#define MSR_LSTAR 0xc0000082u
#define MSR_FMASK 0xc0000084u
#define EFER_SCE  1ul
// SYSCALL loads CS and SS from STAR[47:32] and that selector + 8.
// SYSRETQ adds 16 for CS and 8 for SS, forcing user privilege.
#define STAR_VALUE (((uintptr_t)(USER_CS - 16) << 48) | ((uintptr_t)KERNEL_CS << 32))
// Clear TF, IF, DF, IOPL, NT and AC before touching any kernel state.
#define ENTRY_MASK 0x47700ul

extern void syscall_entry(void);

static uintptr_t read_msr(uint32_t index) {
    uint32_t low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return ((uintptr_t)high << 32) | low;
}

static void write_msr(uint32_t index, uintptr_t value) {
    asm volatile("wrmsr" :: "c"(index), "a"((uint32_t)value), "d"(value >> 32) : "memory");
}

void set_fs_base(uintptr_t base) {
    // User TLS only. GS and the SWAPGS pair remain CPU-local.
    write_msr(0xc0000100u, base);
}

static void install_syscall(void) {
    set_fs_base(0);
    write_msr(MSR_STAR, STAR_VALUE);
    write_msr(MSR_LSTAR, (uintptr_t)syscall_entry);
    write_msr(MSR_FMASK, ENTRY_MASK);
    write_msr(MSR_EFER, read_msr(MSR_EFER) | EFER_SCE);
}

void init_cpu_interrupts(unsigned id, uintptr_t top) {
    cpus[id].id = id;
    cpus[id].self = &cpus[id];
    write_msr(0xc0000101u, (uintptr_t)&cpus[id]); // GS_BASE
    write_msr(0xc0000102u, 0);                   // KERNEL_GS_BASE after SWAPGS
    install_tss(id, top);
    struct descriptor idtr = {sizeof(idt) - 1, (uintptr_t)idt};
    asm volatile("lidt %0" :: "m"(idtr) : "memory");
    install_syscall();
}

void interrupts_init(void) {
    // All IDT gates are DPL 0. Ring 3 enters the syscall dispatcher via LSTAR only.
    for (int i = 0; i < 256; i++) {
        uintptr_t handler = interrupt_vectors[i];
        idt[i] = (struct gate){
            .offset_low = handler, .selector = 8, .flags = 0x8e,
            .offset_middle = handler >> 16, .offset_high = handler >> 32,
        };
    }
    idt[8].ist = 1;    // Double fault, including kernel stack overflow
    idt[2].ist = 2;    // NMI
    idt[18].ist = 3;   // Machine check
    init_cpu_interrupts(0, (uintptr_t)&stack_top);
    pic_remap();
}

static int user_exception_status(unsigned int vector) {
    if (vector == 6) return 132; // SIGILL
    if (vector == 0 || vector == 16 || vector == 19) return 136; // SIGFPE
    if (vector == 1 || vector == 3) return 133; // SIGTRAP
    return 139; // SIGSEGV
}

// Verify the installed tables, independently of the emulator's delivery of
// floating-point exceptions. xmtests exercises actual operations in Ring 3.
int interrupt_tests(void) {
    struct cpu_tables* tab = &tables[local_cpu()->id];
    struct descriptor loaded;
    uintptr_t cr4;
    uint16_t tr;
    asm volatile("sidt %0" : "=m"(loaded));
    asm volatile("str %0" : "=r"(tr));
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    if (!(read_msr(MSR_EFER) & EFER_SCE) || read_msr(MSR_STAR) != STAR_VALUE ||
        read_msr(MSR_LSTAR) != (uintptr_t)syscall_entry || read_msr(MSR_FMASK) != ENTRY_MASK)
        return 0;
    if (loaded.base != (uintptr_t)idt || loaded.limit != sizeof(idt) - 1 ||
        tr != 0x18 || tab->tss.iomap != sizeof(tab->tss) || (cr4 & 0x600) != 0x600) return 0;
    for (unsigned int i = 0; i < 256; i++) {
        const struct gate* g = &idt[i];
        uintptr_t handler = g->offset_low | ((uintptr_t)g->offset_middle << 16) |
                            ((uintptr_t)g->offset_high << 32);
        unsigned int ist = i == 8 ? 1 : i == 2 ? 2 : i == 18 ? 3 : 0;
        if (handler != interrupt_vectors[i] || g->selector != 8 || g->reserved ||
            g->flags != 0x8e || g->ist != ist) return 0;
        if (ist && tab->tss.ist[ist - 1] != (uintptr_t)&tab->emergency[ist - 1][2 * PAGE_SIZE])
            return 0;
    }
    return user_exception_status(19) == 136 && user_exception_status(16) == 136 &&
           user_exception_status(6) == 132 && user_exception_status(13) == 139;
}

static void print_hex(uintptr_t value) {
    for (int shift = 60; shift >= 0; shift -= 4)
        serial_putc("0123456789abcdef"[(value >> shift) & 15]);
}

struct interrupt_frame* interrupt_dispatch(struct interrupt_frame* frame) {
    unsigned int vector = frame->vector;
    int user = frame->cs == USER_CS && !idt[vector].ist;
    int bad_return = user && (frame->rsp >= USER_STACK_TOP || frame->rip >= USER_STACK_TOP);
    if (vector == TLB_VECTOR) {
        // The sender holds the scheduler lock. Acknowledge before taking
        // it, even when a pending signal or a bad IRETQ frame needs work.
        smp_tlb_interrupt();
        if (!bad_return && (!user || !current_task->signal)) return NULL;
    }
    if (frame->rflags & FLAGS_IF) irq_lock();
    if (vector == AP_TICK_VECTOR) {
        smp_eoi();
        local_cpu()->tick_pending = 0;
        __atomic_fetch_add(&local_cpu()->ticks, 1, __ATOMIC_RELAXED);
    }
    int hardware = vector >= 32 && vector < 48;
    if (hardware) {
        if (vector == 32) {
            __atomic_fetch_add(&timer_ticks, 1, __ATOMIC_RELAXED);
            smp_tick();
        }
        irq_handler_c(vector - 32, frame);
    }
    if ((vector == 32 || vector == AP_TICK_VECTOR) && current_task->quota) {
        struct service_usage* u = &current_task->quota->usage;
        u->cpu_ticks++;
        u->cpu_mask |= 1u << current_task->cpu;
    }
    if (user && current_task->signal)
        process_exit(128 + current_task->signal);
    // Reject invalid user return addresses before IRETQ faults in Ring 0.
    if (bad_return) process_exit(139);
    if (user && (vector == 32 || vector == AP_TICK_VECTOR)) spring_tick(frame);
    if (vector == 32 || vector == AP_TICK_VECTOR || vector == 129) return schedule(frame);
    if (hardware || vector == SPURIOUS_VECTOR) return frame;
    if (vector == 14) {
        uintptr_t address;
        asm volatile("mov %%cr2, %0" : "=r"(address));
        if (user && (frame->error == 4 || frame->error == 6) &&
            user_stack_fault(address, frame->rsp) == 0) return frame;
        if ((frame->error & ~4ul) == 3 && resolve_write_fault(address) == 0) return frame;
        if (frame->cs == 8 && recover_test_fault(address, frame->rip, frame->error)) {
            extern void probe_recovered(void);
            frame->rip = (uintptr_t)probe_recovered;
            return frame;
        }
        if (frame->cs == USER_CS) process_exit(139);
        serial_write("CR2=");
        print_hex(address);
    }
    if (user) {
        process_exit(user_exception_status(vector));
    }
    serial_write(" unhandled interrupt vector=");
    print_hex(vector);
    serial_write(" error=");
    print_hex(frame->error);
    serial_write(" RIP=");
    print_hex(frame->rip);
    serial_write("\n");
    outb(0xf4, 0x11);
    for (;;) asm volatile("cli; hlt");
}
