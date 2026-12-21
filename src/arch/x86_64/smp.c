#include "task.h"
#include "drivers/pit/pit.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

#define APIC_BASE (FB_VIRT_BASE + 34 * 1024 * 1024)
#define AP_VECTOR 8
enum { LAPIC_ID = 0x20, EOI = 0xb0, SVR = 0xf0, ICR = 0x300, DEST = 0x310,
       LINT0 = 0x350, LINT1 = 0x360, DELIVERY_PENDING = 1u << 12 };

struct cpu cpus[2];
uintptr_t ap_root, ap_stack;
extern const uint8_t ap_start[], ap_end[];
static unsigned online = 1, started;
static unsigned ticket, serving;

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

// The PIT remains the only time source. A scheduling IPI gives the AP a
// preemption point even when it runs a userspace loop with no syscalls.
void smp_tick(void) {
    if (cpu_count() == 2) send_ipi(1, AP_TICK_VECTOR);
}

static void service_flush(void) {
    struct cpu* cpu = local_cpu();
    if (__atomic_load_n(&cpu->flush, __ATOMIC_ACQUIRE)) {
        activate_address_space(active_root());
        __atomic_store_n(&cpu->flush, 0, __ATOMIC_RELEASE);
    }
}

// The ticket lock protects existing IRQ-off sections across processors.
// A peer can already be spinning here with IF clear when a shootdown
// arrives. Service its mailbox without waiting for the interrupt gate.
void irq_lock(void) {
    unsigned mine = __atomic_fetch_add(&ticket, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&serving, __ATOMIC_ACQUIRE) != mine) {
        service_flush();
        asm volatile("pause");
    }
}

void irq_unlock(void) {
    __atomic_fetch_add(&serving, 1, __ATOMIC_RELEASE);
}

// Caller holds the IRQ lock. No other invalidation can be in flight.
void smp_flush_peer(void) {
    if (cpu_count() != 2) return;
    struct cpu* peer = &cpus[local_cpu()->id ^ 1];
    __atomic_store_n(&peer->flush, 1, __ATOMIC_RELEASE);
    send_ipi(peer->id, TLB_VECTOR);
    uint64_t start = cycles();
    while (__atomic_load_n(&peer->flush, __ATOMIC_ACQUIRE)) wait_for_peer(start);
}

void ap_main(void) {
    init_cpu_interrupts(1, ap_stack);
    write_apic(LINT0, 1u << 16);
    write_apic(LINT1, 1u << 16);
    write_apic(SVR, 0x100 | SPURIOUS_VECTOR);
    if ((read_apic(LAPIC_ID) >> 24) != 1 || !init_secondary_task() || !interrupt_tests()) return;
    __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
    for (;;) asm volatile("sti; hlt");
}

// QEMU PC fw_cfg reports the number of present CPUs, unlike CPUID which
// can include empty topology slots. This port targets APIC IDs 0 and 1.
static unsigned present_cpus(void) {
    outw(0x510, 0);
    for (unsigned i = 0; i < 4; i++)
        if (inb(0x511) != "QEMU"[i]) return 1;
    outw(0x510, 5);
    unsigned count = inb(0x511);
    return count | ((unsigned)inb(0x511) << 8);
}

int smp_init(void) {
    if (present_cpus() < 2) {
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
    cpus[1].idle = allocate_task(NULL, NULL, NULL);
    if (!cpus[1].idle) return 0;
    ap_stack = cpus[1].idle->stack_top;
    ap_root = pmm_physical(kernel_page_dir);

    send_ipi(1, 0xc500); // INIT assert
    sleep(20);
    send_ipi(1, 0x8500); // INIT deassert
    for (int attempt = 0; attempt < 2 && !__atomic_load_n(&started, __ATOMIC_ACQUIRE); attempt++) {
        send_ipi(1, 0x4600 | AP_VECTOR);
        sleep(10);
    }
    unsigned start = get_ticks();
    while (!__atomic_load_n(&started, __ATOMIC_ACQUIRE)) {
        if (get_ticks() - start > PIT_TICKS_PER_SECOND) return 0;
        sleep(10);
    }
    __atomic_store_n(&online, 2, __ATOMIC_RELEASE);
    unsigned before = __atomic_load_n(&cpus[1].ticks, __ATOMIC_RELAXED);
    while (__atomic_load_n(&cpus[1].ticks, __ATOMIC_RELAXED) == before) {
        if (get_ticks() - start > 2 * PIT_TICKS_PER_SECOND) return 0;
        sleep(10);
    }
    serial_write("entire: cpus=2\n");
    return 1;
}

// QEMU reserves the low conventional memory outside the frame allocator.
// Copy while bootstrap identity mappings are still active.
void prepare_ap(void) {
    if (present_cpus() >= 2)
        memcpy((void*)(AP_VECTOR * PAGE_SIZE), ap_start, ap_end - ap_start);
}
