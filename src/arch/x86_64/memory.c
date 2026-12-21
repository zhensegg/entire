#include "memory/paging.h"

struct mmap_entry {
    uint32_t size;
    uint64_t base, length;
    uint32_t type;
} __attribute__((packed));

// Each usable range owns its reference counters. Holes cost no metadata.
struct region {
    uintptr_t start, end, frames;
    uint32_t* refs;
    size_t count, hint;
};

static struct region regions[128];
static size_t region_count, total, used;

static int add_region(uintptr_t start, uintptr_t end) {
    if (end <= start) return 1;
    if (region_count == sizeof(regions) / sizeof(*regions)) return 0;
    struct region* r = &regions[region_count++];
    r->start = start;
    r->end = end;
    return 1;
}

static void online(struct region* r) {
    size_t pages = (r->end - r->start) / PAGE_SIZE;
    size_t metadata = (pages * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE;
    r->refs = pmm_address(r->start);
    r->frames = r->start + metadata * PAGE_SIZE;
    r->count = pages - metadata;
    for (size_t i = 0; i < r->count; i++) r->refs[i] = 0;
    total += pages * PAGE_SIZE;
    used += metadata * PAGE_SIZE;
}

static int read_map(struct multiboot_info* info) {
    if ((uintptr_t)info > BOOT_MAP_END - sizeof(*info) || !(info->flags & (1u << 6)))
        return 0;
    uintptr_t cursor = info->mmap_addr;
    uintptr_t end = cursor + info->mmap_length;
    if (!cursor || end > BOOT_MAP_END || ((info->flags & 8) && info->mods_count)) return 0;

    uintptr_t reserved = (uintptr_t)&kernel_end;
    if ((uintptr_t)(info + 1) > reserved) reserved = (uintptr_t)(info + 1);
    if (end > reserved) reserved = end;
    if (info->flags & (1u << 2)) {
        uintptr_t cmd = info->cmdline;
        if (!cmd) return 0;
        while (cmd < BOOT_MAP_END && *(const char*)cmd) cmd++;
        if (cmd >= BOOT_MAP_END) return 0;
        if (cmd + 1 > reserved) reserved = cmd + 1;
    }
    reserved = (reserved + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul);

    // QEMU supplies ordered, disjoint E820 entries. Reject an inconsistent
    // map before handing any frames to the allocator.
    uintptr_t previous_end = 0;
    while (cursor < end) {
        const struct mmap_entry* entry = (const void*)cursor;
        if (end - cursor < sizeof(*entry)) return 0;
        size_t bytes = sizeof(entry->size) + entry->size;
        if (bytes < sizeof(*entry) || bytes > end - cursor) return 0;
        cursor += bytes;
        uintptr_t limit = entry->base + entry->length;
        if (limit < entry->base || entry->base < previous_end) return 0;
        previous_end = limit;
        if (entry->type != 1 || limit <= reserved) continue;
        if (limit > (1ul << 47)) return 0;
        uintptr_t start = (entry->base + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul);
        if (start < reserved) start = reserved;
        limit &= ~(PAGE_SIZE - 1ul);
        // Only the first GiB is reachable while building the permanent map.
        if (start < BOOT_MAP_END && limit > BOOT_MAP_END) {
            if (!add_region(start, BOOT_MAP_END)) return 0;
            start = BOOT_MAP_END;
        }
        if (!add_region(start, limit)) return 0;
    }
    return 1;
}

void memory_init(struct multiboot_info* info) {
    if (!read_map(info)) {
        region_count = 0;
        return;
    }
    for (size_t i = 0; i < region_count; i++)
        if (regions[i].end <= BOOT_MAP_END) online(&regions[i]);
}

int map_physical_memory(void) {
    for (size_t i = 0; i < region_count; i++)
        if (!map_ram_range(regions[i].start, regions[i].end)) return 0;
    return 1;
}

void enable_high_memory(void) {
    for (size_t i = 0; i < region_count; i++)
        if (regions[i].start >= BOOT_MAP_END && !regions[i].refs) online(&regions[i]);
}

static uint32_t* reference(uintptr_t physical) {
    if (physical & (PAGE_SIZE - 1)) return NULL;
    for (size_t i = 0; i < region_count; i++) {
        struct region* r = &regions[i];
        if (r->refs && physical >= r->frames && physical < r->end)
            return &r->refs[(physical - r->frames) / PAGE_SIZE];
    }
    return NULL;
}

int pmm_page_allocated(uintptr_t physical) {
    uint32_t* refs = reference(physical);
    return refs && *refs;
}

void* pmm_alloc_pages(unsigned int count) {
    if (!count) return NULL;
    uintptr_t flags = irq_save();
    // Prefer high frames, keeping low memory available for constrained devices.
    for (size_t index = region_count; index; index--) {
        struct region* r = &regions[index - 1];
        if (count > r->count - r->hint) continue;
        while (r->hint < r->count && r->refs[r->hint]) r->hint++;
        size_t run = 0;
        for (size_t i = r->hint; i < r->count; i++) {
            run = r->refs[i] ? 0 : run + 1;
            if (run != count) continue;
            size_t first = i + 1 - count;
            for (size_t j = first; j <= i; j++) r->refs[j] = 1;
            size_t bytes = (size_t)count * PAGE_SIZE;
            used += bytes;
            irq_restore(flags);
            void* ptr = pmm_address(r->frames + first * PAGE_SIZE);
            void* dest = ptr;
            size_t words = bytes / 8;
            asm volatile("rep stosq" : "+D"(dest), "+c"(words) : "a"(0ul) : "memory");
            return ptr;
        }
    }
    irq_restore(flags);
    return NULL;
}

void* pmm_alloc_page(void) {
    return pmm_alloc_pages(1);
}

void pmm_free_page(void* ptr) {
    uintptr_t physical = pmm_physical(ptr);
    if (physical & (PAGE_SIZE - 1)) return;
    uintptr_t flags = irq_save();
    for (size_t i = 0; i < region_count; i++) {
        struct region* r = &regions[i];
        if (!r->refs || physical < r->frames || physical >= r->end) continue;
        size_t page = (physical - r->frames) / PAGE_SIZE;
        if (r->refs[page] && --r->refs[page] == 0) {
            if (page < r->hint) r->hint = page;
            used -= PAGE_SIZE;
        }
        break;
    }
    irq_restore(flags);
}

void pmm_retain_page(void* ptr) {
    uintptr_t flags = irq_save();
    uint32_t* refs = reference(pmm_physical(ptr));
    if (refs && *refs) (*refs)++;
    irq_restore(flags);
}

int pmm_page_is_shared(void* ptr) {
    uint32_t* refs = reference(pmm_physical(ptr));
    return refs && *refs > 1;
}

size_t memory_get_total(void) { return total; }
size_t memory_get_used(void) {
    uintptr_t flags = irq_save();
    size_t snapshot = used;
    irq_restore(flags);
    return snapshot;
}
size_t memory_get_free(void) { return total - memory_get_used(); }
