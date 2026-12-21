#include "task.h"
#include "drivers/pit/pit.h"
#include "drivers/serial/serial.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        serial_write("memory test failed: " #condition "\n"); \
        return 0; \
    } \
} while (0)

extern char boot_stack_guard, kernel_text_end;
extern int probe_write(uintptr_t address);
extern int probe_execute(void);
extern void probe_store(void);
unsigned char nx_probe = 0xc3; // ret, if execution unexpectedly succeeds
static volatile uintptr_t expected_address, expected_error;

int recover_test_fault(uintptr_t address, uintptr_t rip, uintptr_t error) {
    if (!expected_error || error != expected_error || address != expected_address) return 0;
    uintptr_t site = error == 0x11 ? (uintptr_t)&nx_probe : (uintptr_t)probe_store;
    return rip == site;
}

static int write_fault(uintptr_t address, uintptr_t error) {
    expected_address = address;
    expected_error = error;
    int caught = probe_write(address);
    expected_error = 0;
    return caught;
}

// No other work is scheduled on the APs during this test. Warm the same
// translation on all CPUs, then block AP interrupt delivery until they
// have serviced the invalidation while contending for the scheduler lock.
static _Atomic unsigned ready, go, caught;

static void guard_worker(void* page) {
    uintptr_t flags = irq_save();
    *(volatile unsigned char*)page = 1;
    irq_unlock();
    ready++;
    while (!go) asm volatile("pause");
    irq_lock();
    if (write_fault((uintptr_t)page, 2)) caught++;
    irq_restore(flags);
}

int shootdown_test(void) {
    size_t before = memory_get_used();
    unsigned peers = cpu_count() - 1;
    void* page = pmm_alloc_page();
    CHECK(page);
    uintptr_t flags = irq_save();
    for (unsigned i = 1; i <= peers; i++) {
        struct task* task = allocate_task(guard_worker, page, NULL);
        if (!task) {
            irq_restore(flags);
            return 0;
        }
        task->cpu = i;
        enqueue_task(task);
    }
    irq_restore(flags);
    unsigned start = get_ticks();
    while (ready != peers) {
        CHECK(get_ticks() - start < 5 * PIT_TICKS_PER_SECOND);
        sleep(10);
    }
    flags = irq_save();
    go = 1;
    int guarded = set_stack_guard(page, 1) == 0 && write_fault((uintptr_t)page, 2);
    irq_restore(flags);
    CHECK(guarded);
    while (memory_get_used() != before + PAGE_SIZE) {
        CHECK(get_ticks() - start < 10 * PIT_TICKS_PER_SECOND);
        sleep(10);
    }
    CHECK(caught == peers);
    CHECK(set_stack_guard(page, 0) == 0 && !probe_write((uintptr_t)page));
    pmm_free_page(page);
    serial_write("SMP_GUARD_SHOOTDOWN_OK\n");
    return 1;
}

static int protections(void) {
    uintptr_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    CHECK(cr0 & (1ul << 16));
    CHECK(write_fault((uintptr_t)memory_tests, 3));
    CHECK(write_fault((uintptr_t)&kernel_text_end, 3));
    CHECK(write_fault((uintptr_t)&boot_stack_guard, 2));
    CHECK(write_fault(DIRECT_BASE + KERNEL_START, 2));
    expected_address = (uintptr_t)&nx_probe;
    expected_error = 0x11;
    CHECK(probe_execute());
    expected_error = 0;
    void* guard = pmm_alloc_pages(2);
    CHECK(guard && set_stack_guard(guard, 1) == 0);
    CHECK(write_fault((uintptr_t)guard, 2));
    CHECK(!probe_write((uintptr_t)guard + PAGE_SIZE));
    CHECK(set_stack_guard(guard, 0) == 0 && !probe_write((uintptr_t)guard));
    pmm_free_page(guard);
    pmm_free_page((char*)guard + PAGE_SIZE);
    serial_write("PAGING_PROTECTION_OK\n");
    return 1;
}

// Exhaust only small guests. Link the free list through the allocated frames.
static int cow_oom(pte_t* child, uintptr_t address) {
    pte_t original = vmm_lookup(child, address);
    void* list = NULL;
    void** page;
    while ((page = pmm_alloc_page())) {
        *page = list;
        list = page;
    }
    CHECK(memory_get_free() == 0);
    CHECK(vmm_resolve_cow(child, address) < 0);
    CHECK(vmm_lookup(child, address) == original);
    // Leave just enough for the root, low PDPT and first leaf table.
    // Cloning the next PDPT slot must unwind the first shared mapping.
    for (int i = 0; i < 4; i++) {
        CHECK(list);
        page = list;
        list = *page;
        pmm_free_page(page);
    }
    CHECK(!clone_address_space(child, 0, NULL));
    CHECK(memory_get_free() == 4 * PAGE_SIZE);
    CHECK(vmm_lookup(child, address) == original);
    while (list) {
        page = list;
        list = *page;
        pmm_free_page(page);
    }
    serial_write("COW_OOM_OK\n");
    return 1;
}

static int address_spaces(void) {
    const uintptr_t low = USER_IMAGE_BASE + PAGE_SIZE;
    const uintptr_t high = (1ul << 32) + low;
    const uintptr_t stack = USER_STACK_TOP - PAGE_SIZE;
    const pte_t rw = PAGE_USER | PAGE_WRITE | PAGE_NX;
    size_t before = memory_get_used();
    pte_t* parent = create_address_space();
    CHECK(parent);
    uintptr_t* page = pmm_alloc_page();
    void* readonly = pmm_alloc_page();
    void* stack_page = pmm_alloc_page();
    CHECK(page && readonly && stack_page);
    uintptr_t physical = pmm_physical(page);
    size_t unmapped = memory_get_used();
    CHECK(vmm_map_page_ex(parent, high, physical, PAGE_USER | PAGE_WRITE) < 0);
    CHECK(vmm_map_page_ex(parent, high, physical, PAGE_WRITE | PAGE_NX) < 0);
    CHECK(vmm_map_page_ex(parent, high, physical, rw | PAGE_COW) < 0);
    CHECK(vmm_map_page_ex(parent, high + 1, physical, rw) < 0);
    CHECK(vmm_map_page_ex(parent, high, physical + 1, rw) < 0);
    CHECK(vmm_map_page_ex(parent, USER_STACK_TOP, physical, rw) < 0);
    CHECK(vmm_map_page_ex(parent, DIRECT_BASE, physical, rw) < 0);
    CHECK(vmm_map_page_ex(parent, KERNEL_START, physical, rw) < 0);
    CHECK(vmm_map_page_ex(parent, USER_HEAP_LIMIT, physical, rw) < 0);
    CHECK(memory_get_used() == unmapped && !vmm_lookup(parent, high));
    CHECK(vmm_map_page_ex(parent, high, physical, rw) == 0);
    CHECK(vmm_map_page_ex(parent, high, physical, rw) < 0);
    CHECK(vmm_map_page_ex(parent, low, pmm_physical(readonly), PAGE_USER) == 0);
    CHECK(vmm_map_page_ex(parent, stack, pmm_physical(stack_page), rw) == 0);

    activate_address_space(parent);
    volatile uintptr_t* data = (void*)high;
    data[0] = 0x1122334455667788ul;
    data[511] = 0x8877665544332211ul;
    CHECK(*(volatile uintptr_t*)low == 0);
    CHECK(page[0] == data[0] && page[511] == data[511]);
    CHECK((vmm_lookup(parent, high) & PAGE_FRAME) == physical);
    CHECK(!(vmm_lookup(parent, (uintptr_t)page) & PAGE_USER));
    CHECK(write_fault(USER_HEAP_LIMIT, 2));

    pte_t* child = clone_address_space(parent, stack + 32, NULL);
    CHECK(child && pmm_page_is_shared(page));
    CHECK((vmm_lookup(child, stack) & PAGE_FRAME) != pmm_physical(stack_page));
    CHECK((vmm_lookup(child, high) & (PAGE_COW | PAGE_WRITE | PAGE_NX | PAGE_FRAME)) ==
          (PAGE_COW | PAGE_NX | physical));
    CHECK((vmm_lookup(parent, high) & (PAGE_COW | PAGE_WRITE)) == PAGE_COW);
    activate_address_space(child);
    CHECK(write_fault(low, 3));
    if (memory_get_total() <= 16ul * 1024 * 1024) CHECK(cow_oom(child, high));

    // Both stores fault and retry through the installed #PF gate. The first
    // needs a private copy, the last owner only needs permission restored.
    size_t shared = memory_get_used();
    data[0] = 123;
    CHECK(data[0] == 123 && data[511] == 0x8877665544332211ul);
    CHECK(memory_get_used() == shared + PAGE_SIZE && !pmm_page_is_shared(page));
    CHECK((vmm_lookup(child, high) & PAGE_FRAME) != physical);
    CHECK(vmm_lookup(child, high) & PAGE_NX);
    activate_address_space(parent);
    CHECK(data[0] == 0x1122334455667788ul);
    data[0] = 456;
    CHECK(memory_get_used() == shared + PAGE_SIZE && page[0] == 456);
    activate_address_space(child);
    CHECK(data[0] == 123);
    vmm_free_user_page(child, high);
    CHECK(write_fault(high, 2));
    activate_address_space(kernel_page_dir);
    destroy_address_space(child);
    destroy_address_space(parent);
    CHECK(memory_get_used() == before);
    serial_write("COW_OK\n");
    if (physical > 0xfffffffful) serial_write("PHYSICAL_ABOVE_4G_OK\n");
    return 1;
}

extern char kernel_readonly_end;
static int page_permissions(void) {
    const uintptr_t text_end = (uintptr_t)&kernel_text_end;
    const uintptr_t ro_end = (uintptr_t)&kernel_readonly_end;
    const pte_t mask = PAGE_USER | PAGE_PRESENT | PAGE_WRITE | PAGE_NX;
    for (uintptr_t a = KERNEL_START; a < (uintptr_t)&kernel_end; a += PAGE_SIZE) {
        pte_t expected = PAGE_PRESENT;
        if (a >= text_end) expected |= PAGE_NX;
        if (a >= ro_end) expected |= PAGE_WRITE;
        if (a == (uintptr_t)&boot_stack_guard) expected = 0;
        CHECK((vmm_lookup(kernel_page_dir, a) & mask) == expected);
        CHECK(!vmm_lookup(kernel_page_dir, DIRECT_BASE + a));
    }
    CHECK((vmm_lookup(kernel_page_dir, VGA_MEMORY) & mask) == (PAGE_PRESENT | PAGE_WRITE | PAGE_NX));
    serial_write("KERNEL_PAGE_FLAGS_OK\n");
    return 1;
}

int memory_tests(void) {
    CHECK(sizeof(size_t) == 8 && sizeof(uintptr_t) == 8 && sizeof(ptrdiff_t) == 8);
    CHECK(protections());
    CHECK(page_permissions());
    CHECK(address_spaces());
    CHECK(!kmalloc((size_t)-1));
    unsigned char* buffer = kmalloc(PAGE_SIZE + 17);
    CHECK(buffer && (uintptr_t)buffer >= DIRECT_BASE);
    buffer[PAGE_SIZE + 16] = 42;
    kfree(buffer);
    CHECK(kmalloc(PAGE_SIZE + 17) == buffer);
    kfree(buffer);
    serial_write("MEMORY_OK\n");
    return 1;
}
