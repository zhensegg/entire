#include "task.h"
#include "drivers/pit/pit.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

#define APIC_BASE (FB_VIRT_BASE + 34 * 1024 * 1024)
#define AP_VECTOR 8
enum { LAPIC_ID = 0x20, EOI = 0xb0, SVR = 0xf0, ICR = 0x300, DEST = 0x310,
       LINT0 = 0x350, LINT1 = 0x360, DELIVERY_PENDING = 1u << 12 };

#define ALL_OTHERS (3u << 18)
_Static_assert(MAX_CPUS <= 32, "TLB target mask width");
struct cpu cpus[MAX_CPUS];
// Published before INIT. The trampoline claims one slot with LOCK XADD.
uintptr_t ap_root, ap_stacks[MAX_CPUS];
unsigned ap_next = 1, ap_limit;
extern const uint8_t ap_start[], ap_end[];
static unsigned online = 1;
static uint64_t ticket __attribute__((aligned(64)));
static uint64_t serving __attribute__((aligned(64)));

unsigned cpu_count(void) {
    return __atomic_load_n(&online, __ATOMIC_ACQUIRE);
}

static uint32_t read_apic(unsigned reg) {
    return *(volatile uint32_t*)(APIC_BASE + reg);
}

static void write_apic(unsigned reg, uint32_t value) {
    *(volatile uint32_t*)(APIC_BASE + reg) = value;
}

// IRQs are masked during shootdowns, so the PIT cannot bound these waits.
// Continuing after an unacknowledged invalidation could expose a freed frame.
static uint64_t cycles(void) {
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void wait_for_peer(uint64_t start) {
    if (cycles() - start > 30000000000ull) {
        serial_write("entire: APIC coordination timeout\n");
        outb(0xf4, 0x11);
        for (;;) asm volatile("cli; hlt");
    }
    asm volatile("pause");
}

static void send_ipi(unsigned id, unsigned command) {
    uint64_t start = cycles();
    while (read_apic(ICR) & DELIVERY_PENDING) wait_for_peer(start);
    write_apic(DEST, id << 24);
    write_apic(ICR, command);
}

void smp_eoi(void) {
    write_apic(EOI, 0);
}

// Called on CPU 0 under the scheduler lock. Empty queues can stay halted
// after the startup tick. Include sleeping tasks so deadlines still fire.
void smp_tick(void) {
    unsigned count = cpu_count();
    for (unsigned i = 1; i < count; i++) {
        struct cpu* cpu = &cpus[i];
        if (cpu->tick_pending) continue;
        if (!__atomic_load_n(&cpu->ticks, __ATOMIC_RELAXED) || cpu->idle->next != cpu->idle) {
            cpu->tick_pending = 1;
            send_ipi(cpu->apic_id, AP_TICK_VECTOR);
        }
    }
}

static void service_flush(void) {
    struct cpu* cpu = local_cpu();
    uintptr_t address = __atomic_load_n(&cpu->flush, __ATOMIC_ACQUIRE);
    if (address) {
        asm volatile("invlpg (%0)" :: "r"(address) : "memory");
        __atomic_store_n(&cpu->flush, 0, __ATOMIC_RELEASE);
    }
}

void smp_tlb_interrupt(void) {
    service_flush();
    smp_eoi();
}

// A short uncontended handoff avoids queuing behind descheduled vCPUs.
// After bounded contention reserve a ticket unconditionally. Once queued,
// no fast-path caller can bypass us. Keep servicing shootdowns with IF clear.
void irq_lock(void) {
    for (unsigned attempt = 0; attempt < 4096; attempt++) {
        uint64_t head = __atomic_load_n(&serving, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&ticket, __ATOMIC_RELAXED) == head &&
            __atomic_compare_exchange_n(&ticket, &head, head + 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        service_flush();
        asm volatile("pause");
    }
    uint64_t mine = __atomic_fetch_add(&ticket, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&serving, __ATOMIC_ACQUIRE) != mine) {
        service_flush();
        asm volatile("pause");
    }
}

void irq_unlock(void) {
    uint64_t head = __atomic_load_n(&serving, __ATOMIC_RELAXED);
    __atomic_store_n(&serving, head + 1, __ATOMIC_RELEASE);
}

// The scheduler lock stabilizes every current task and serializes senders.
// NULL denotes a shared kernel mapping. Workers borrow a user CR3 only
// under this same lock, so no remote borrowed root can escape this scan.
void smp_invalidate(uintptr_t address, const pte_t* root) {
    unsigned count = cpu_count();
    if (count < 2) return;
    struct cpu* self = local_cpu();
    unsigned targets = 0;
    for (unsigned i = 0; i < count; i++) {
        struct cpu* cpu = &cpus[i];
        if (cpu == self || (root && cpu->current->page_dir != root)) continue;
        targets |= 1u << i;
        __atomic_store_n(&cpu->flush, address, __ATOMIC_RELEASE);
    }
    if (!targets) return;
    if (!root) {
        send_ipi(0, ALL_OTHERS | TLB_VECTOR);
    } else {
        for (unsigned i = 0; i < count; i++)
            if (targets & (1u << i)) send_ipi(cpus[i].apic_id, TLB_VECTOR);
    }

    uint64_t start = cycles();
    for (unsigned i = 0; i < count; i++)
        if (targets & (1u << i))
            while (__atomic_load_n(&cpus[i].flush, __ATOMIC_ACQUIRE)) wait_for_peer(start);
}

void ap_main(unsigned id) {
    struct cpu* cpu = &cpus[id];
    init_cpu_interrupts(id, ap_stacks[id]);
    write_apic(LINT0, 1u << 16);
    write_apic(LINT1, 1u << 16);
    write_apic(SVR, 0x100 | SPURIOUS_VECTOR);
    cpu->apic_id = read_apic(LAPIC_ID) >> 24;
    if (!init_secondary_task() || !interrupt_tests()) return;
    __atomic_store_n(&cpu->started, 1, __ATOMIC_RELEASE);
    for (;;) asm volatile("sti; hlt");
}

// QEMU PC fw_cfg reports the number of present CPUs, unlike CPUID which
// can include empty topology slots.
static unsigned present_cpus(void) {
    outw(0x510, 0);
    for (unsigned i = 0; i < 4; i++)
        if (inb(0x511) != "QEMU"[i]) return 1;
    outw(0x510, 5);
    unsigned count = inb(0x511);
    return count | ((unsigned)inb(0x511) << 8);
}

int smp_init(void) {
    unsigned count = present_cpus();
    if (!count || count > MAX_CPUS) {
        serial_write("entire: unsupported CPU count\n");
        return 0;
    }
    if (count == 1) {
        serial_write("entire: cpus=1\n");
        return 1;
    }
    unsigned features;
    asm volatile("cpuid" : "=d"(features) : "a"(1) : "rbx", "rcx");
    if (!(features & (1u << 9))) return 0;
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1bu));
    if ((lo & 0xd00) != 0x900) return 0; // Enabled BSP xAPIC, not x2APIC.
    uintptr_t base = (((uintptr_t)hi << 32) | lo) & PAGE_FRAME;
    if (map_device_page(APIC_BASE, base) < 0 || (read_apic(LAPIC_ID) >> 24)) return 0;
    write_apic(SVR, 0x100 | SPURIOUS_VECTOR);
    for (unsigned i = 1; i < count; i++) {
        cpus[i].idle = allocate_task(NULL, NULL, NULL);
        if (!cpus[i].idle) return 0;
        ap_stacks[i] = cpus[i].idle->stack_top;
    }
    ap_limit = count;
    ap_root = pmm_physical(kernel_page_dir);
    asm volatile("mfence" ::: "memory");
    send_ipi(0, ALL_OTHERS | 0xc500); // INIT assert
    sleep(20);
    send_ipi(0, ALL_OTHERS | 0x8500); // INIT deassert
    send_ipi(0, ALL_OTHERS | 0x4600 | AP_VECTOR);
    sleep(10);
    send_ipi(0, ALL_OTHERS | 0x4600 | AP_VECTOR);

    unsigned start = get_ticks();
    for (unsigned i = 1; i < count; i++) {
        while (!__atomic_load_n(&cpus[i].started, __ATOMIC_ACQUIRE)) {
            if (get_ticks() - start > 5 * PIT_TICKS_PER_SECOND) return 0;
            sleep(10);
        }
        // Physical 0xff is the xAPIC broadcast destination.
        if (cpus[i].apic_id == 0xff) return 0;
        for (unsigned j = 0; j < i; j++)
            if (cpus[i].apic_id == cpus[j].apic_id) return 0;
    }
    __atomic_store_n(&online, count, __ATOMIC_RELEASE);
    for (unsigned i = 1; i < count; i++) {
        while (!__atomic_load_n(&cpus[i].ticks, __ATOMIC_ACQUIRE)) {
            if (get_ticks() - start > 10 * PIT_TICKS_PER_SECOND) return 0;
            sleep(10);
        }
    }
    char line[32];
    sprintf(line, "entire: cpus=%d\n", (int)count);
    serial_write(line);
    return 1;
}

// QEMU reserves the low conventional memory outside the frame allocator.
// Copy while bootstrap identity mappings are still active.
void prepare_ap(void) {
    if (present_cpus() >= 2)
        memcpy((void*)(AP_VECTOR * PAGE_SIZE), ap_start, ap_end - ap_start);
}
