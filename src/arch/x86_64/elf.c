#include "task.h"
#include "kernel/elf.h"
#include "lib/lib.h"

enum { PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3 };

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

static int read_at(int fd, void* dst, unsigned int offset, unsigned int size) {
    return fs_seek(fd, offset) == 0 && fs_read(fd, dst, size) == (int)size;
}

static void* new_page(pte_t* root, uintptr_t addr, pte_t flags) {
    void* page = pmm_alloc_owned(1, pmm_owner(root));
    if (!page) return NULL;
    if (vmm_map_page_ex(root, addr, pmm_physical(page), flags | PAGE_USER) < 0) {
        pmm_free_page(page);
        return NULL;
    }
    return page;
}

static int load_segment(struct image* image, const struct program_header* ph,
                        int fd, size_t size) {
    if (ph->filesz > ph->memsz || ph->offset > size || ph->filesz > size - ph->offset ||
        ph->vaddr < USER_IMAGE_BASE || ph->vaddr >= USER_BRK_LIMIT ||
        ph->memsz > USER_BRK_LIMIT - ph->vaddr) return 0;
    if (ph->align > 1 && ((ph->align & (ph->align - 1)) ||
        ((ph->vaddr ^ ph->offset) & (ph->align - 1)))) return 0;

    int executable = ph->flags & 1;
    int writable = ph->flags & 2;
    if (executable && writable) return 0;
    pte_t flags = (writable ? PAGE_WRITE : 0) | (executable ? 0 : PAGE_NX);
    uintptr_t end = ph->vaddr + ph->memsz;
    for (uintptr_t addr = ph->vaddr; addr < end; ) {
        if (current_task->signal) return 0;
        uintptr_t base = addr & ~(PAGE_SIZE - 1ul);
        uint8_t* page = new_page(image->page_dir, base, flags);
        if (!page) return 0;
        // The direct map allows filling even RX pages without changing CR3.
        size_t offset = addr - ph->vaddr;
        if (offset < ph->filesz) {
            size_t bytes = ph->filesz - offset;
            if (bytes > base + PAGE_SIZE - addr) bytes = base + PAGE_SIZE - addr;
            if (!read_at(fd, page + (addr - base), ph->offset + offset, bytes)) return 0;
        }
        addr = base + PAGE_SIZE;
        if (addr > image->heap) image->heap = addr;
    }
    return 1;
}

static int load_segments(struct image* image, int fd, size_t size) {
    struct elf_header header;
    if (size < sizeof(header) || !read_at(fd, &header, 0, sizeof(header))) return 0;
    if (memcmp(header.ident, "\177ELF\2\1\1", 7) || header.type != 2 ||
        header.machine != 62 || header.version != 1 || header.size != sizeof(header) ||
        header.phsize != sizeof(struct program_header) || header.phoff > size ||
        header.phnum > (size - header.phoff) / header.phsize) return 0;

    for (size_t i = 0; i < header.phnum; i++) {
        struct program_header ph;
        if (!read_at(fd, &ph, header.phoff + i * sizeof(ph), sizeof(ph))) return 0;
        if (ph.type == PT_DYNAMIC || ph.type == PT_INTERP) return 0;
        if (ph.type != PT_LOAD || (!ph.memsz && !ph.filesz)) continue;
        if (!load_segment(image, &ph, fd, size)) return 0;
        if ((ph.flags & 1) && header.entry >= ph.vaddr && header.entry < ph.vaddr + ph.filesz)
            image->entry = header.entry;
    }
    return image->entry != 0;
}

static int build_stack(struct image* image, const char* path, const char* args) {
    uint8_t* top = NULL;
    for (uintptr_t addr = USER_STACK_BASE; addr < USER_STACK_TOP; addr += PAGE_SIZE) {
        top = new_page(image->page_dir, addr, PAGE_WRITE | PAGE_NX);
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

int load_image(struct image* image, const char* path, const char* args, struct service_quota* quota) {
    *image = (struct image){0};
    struct fs_stat* st = &image->stat;
    int ok = 0;
    // Keep permission checks, headers and all segment reads on the same image.
    fs_lock_disk();
    if (fs_stat(path, st) < 0 || (st->mode & 0170000u) != 0100000u) goto done;
    unsigned int shift = st->uid == current_task->euid ? 6 : st->gid == current_task->egid ? 3 : 0;
    if (current_task->euid && !(st->mode & (1u << shift))) goto done;
    int fd = fs_open(path);
    if (fd < 0) goto done;
    image->page_dir = create_address_space_owned(quota);
    ok = image->page_dir && load_segments(image, fd, st->size) && build_stack(image, path, args);
    fs_close(fd);
    if (!ok) destroy_address_space(image->page_dir);
done:
    fs_unlock_disk();
    return ok;
}

int elf_load(const char* path) {
    return launch_process(path, "", 0);
}

int elf_load_console(const char* path) {
    return launch_process(path, "", 1);
}
