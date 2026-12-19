#include "task.h"
#include "kernel/elf.h"
#include "lib/lib.h"

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t size, phsize, phnum, shsize, shnum, shstrndx;
};

struct program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

_Static_assert(sizeof(struct elf_header) == 64, "ELF64 header layout");
_Static_assert(sizeof(struct program_header) == 56, "ELF64 program header layout");

extern const uint8_t hello_start[], hello_end[], process_tests_start[], process_tests_end[];

static const struct {
    const char* path;
    const uint8_t *start, *end;
} programs[] = {
    {"/bin/hello.elf", hello_start, hello_end},
    {"/bin/process_tests.elf", process_tests_start, process_tests_end},
};

static void* new_page(pte_t* root, uintptr_t addr, pte_t flags) {
    void* page = pmm_alloc_page();
    if (!page) return NULL;
    if (vmm_map_page_ex(root, addr, pmm_physical(page), flags | PAGE_USER) < 0) {
        pmm_free_page(page);
        return NULL;
    }
    return page;
}

static int load_segment(struct image* image, const struct program_header* ph,
                        const uint8_t* file, size_t size) {
    if (ph->filesz > ph->memsz || ph->offset > size || ph->filesz > size - ph->offset ||
        ph->vaddr < USER_IMAGE_BASE || ph->vaddr >= USER_HEAP_LIMIT ||
        ph->memsz > USER_HEAP_LIMIT - ph->vaddr) return 0;
    if (ph->align > 1 && ((ph->align & (ph->align - 1)) ||
        ((ph->vaddr ^ ph->offset) & (ph->align - 1)))) return 0;

    int executable = ph->flags & 1;
    int writable = ph->flags & 2;
    if (executable && writable) return 0;
    pte_t flags = (writable ? PAGE_WRITE : 0) | (executable ? 0 : PAGE_NX);
    uintptr_t end = ph->vaddr + ph->memsz;
    for (uintptr_t addr = ph->vaddr; addr < end; ) {
        uintptr_t base = addr & ~(PAGE_SIZE - 1ul);
        uint8_t* page = new_page(image->root, base, flags);
        if (!page) return 0;
        // The direct map allows filling even RX pages without changing CR3.
        size_t offset = addr - ph->vaddr;
        if (offset < ph->filesz) {
            size_t bytes = ph->filesz - offset;
            if (bytes > base + PAGE_SIZE - addr) bytes = base + PAGE_SIZE - addr;
            memcpy(page + (addr - base), file + ph->offset + offset, bytes);
        }
        addr = base + PAGE_SIZE;
        if (addr > image->heap) image->heap = addr;
    }
    return 1;
}

static int load_segments(struct image* image, const uint8_t* file, size_t size) {
    struct elf_header header;
    if (size < sizeof(header)) return 0;
    memcpy(&header, file, sizeof(header));
    if (memcmp(header.ident, "\177ELF\2\1\1", 7) || header.type != 2 ||
        header.machine != 62 || header.version != 1 || header.size != sizeof(header) ||
        header.phsize != sizeof(struct program_header) || header.phoff > size ||
        header.phnum > (size - header.phoff) / header.phsize) return 0;

    for (size_t i = 0; i < header.phnum; i++) {
        struct program_header ph;
        memcpy(&ph, file + header.phoff + i * sizeof(ph), sizeof(ph));
        if (ph.type == PT_DYNAMIC || ph.type == PT_INTERP) return 0;
        if (ph.type != PT_LOAD || (!ph.memsz && !ph.filesz)) continue;
        if (!load_segment(image, &ph, file, size)) return 0;
        if ((ph.flags & 1) && header.entry >= ph.vaddr && header.entry < ph.vaddr + ph.filesz)
            image->entry = header.entry;
    }
    return image->entry != 0;
}

static int build_stack(struct image* image, const char* path, const char* args) {
    uint8_t* top = NULL;
    for (uintptr_t addr = USER_STACK_BASE; addr < USER_STACK_TOP; addr += PAGE_SIZE) {
        top = new_page(image->root, addr, PAGE_WRITE | PAGE_NX);
        if (!top) return 0;
    }

    // Entire passes a full command line to exec. Keep argv and its strings
    // in the last stack page, with the C entry point's return slot below.
    uintptr_t argv[32] = {0};
    size_t cursor = PAGE_SIZE;
    const uintptr_t base = USER_STACK_TOP - PAGE_SIZE;
    while (*args == ' ') args++;
    if (!*args) args = path;
    while (*args) {
        const char* word = args;
        while (*args && *args != ' ') args++;
        size_t len = args - word;
        if (image->argc >= 31 || len + 1 > cursor) return 0;
        cursor -= len + 1;
        memcpy(top + cursor, word, len);
        argv[image->argc++] = base + cursor;
        while (*args == ' ') args++;
    }
    size_t bytes = (image->argc + 1) * sizeof(uintptr_t);
    if (cursor < bytes + 32) return 0;
    cursor = (cursor - bytes) & ~15ul;
    memcpy(top + cursor, argv, bytes);
    image->argv = base + cursor;
    image->stack = image->argv - 8;
    return 1;
}

int load_image(struct image* image, const char* path, const char* args) {
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); i++) {
        if (strcmp(programs[i].path, path)) continue;
        *image = (struct image){.root = create_address_space()};
        if (!image->root) return 0;
        size_t size = (uintptr_t)programs[i].end - (uintptr_t)programs[i].start;
        if (load_segments(image, programs[i].start, size) && build_stack(image, path, args))
            return 1;
        destroy_address_space(image->root);
        return 0;
    }
    return 0;
}
