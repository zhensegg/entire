#include "elf.h"
#include "task.h"
#include "../fs/fs.h"
#include "../memory/memory.h"
#include "../memory/paging.h"
#include "../drivers/vga/vga.h"
#include "../lib/lib.h"
#include "syscall.h"
#include "uring.h"

static int valid_elf_header(const Elf32_Ehdr* header) {
    return memcmp(header->e_ident, "\177ELF\1\1\1", 7) == 0 &&
           header->e_type == 2 && header->e_machine == 3 && header->e_version == 1 &&
           header->e_phentsize == sizeof(Elf32_Phdr) && header->e_phnum &&
           header->e_phoff <= 0xffffffffu - header->e_phnum * sizeof(Elf32_Phdr);
}

static int prepare_pages(unsigned int* pd, unsigned int start, unsigned int end) {
    for (unsigned int addr = start & ~(PAGE_SIZE - 1); addr < end; addr += PAGE_SIZE) {
        if (pd[addr >> 22] & PAGE_PRESENT) {
            unsigned int* table = pmm_address(pd[addr >> 22] & ~0xfffu);
            if (table[(addr >> 12) & 1023] & PAGE_PRESENT) continue;
        }
        void* page = pmm_alloc_page();
        if (!page) return -1;
        if (vmm_map_page_ex(pd, addr, pmm_physical(page), PAGE_PRESENT | PAGE_USER | PAGE_WRITE) < 0) {
            pmm_free_page(page);
            return -1;
        }
    }
    return 0;
}

static unsigned int prepare_elf(unsigned int* pd, const Elf32_Ehdr* header,
                                const Elf32_Phdr* phdrs, unsigned int file_size) {
    unsigned int top = 0;
    int valid_entry = 0;
    for (unsigned int i = 0; i < header->e_phnum; i++) {
        const Elf32_Phdr* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_filesz > ph->p_memsz || ph->p_offset > file_size ||
            ph->p_filesz > file_size - ph->p_offset || ph->p_vaddr < USER_IMAGE_BASE ||
            ph->p_vaddr >= USER_HEAP_LIMIT || ph->p_memsz > USER_HEAP_LIMIT - ph->p_vaddr)
            return 0;
        unsigned int end = ph->p_vaddr + ph->p_memsz;
        if (!ph->p_memsz) continue;
        if ((ph->p_flags & 1) && header->e_entry >= ph->p_vaddr && header->e_entry < end)
            valid_entry = 1;
        if (prepare_pages(pd, ph->p_vaddr, end) < 0) return 0;
        if (end > top) top = end;
    }
    if (!valid_entry || prepare_pages(pd, USER_STACK_BASE, USER_STACK_TOP) < 0) return 0;
    return (top + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

static int read_segments(int fd, const Elf32_Ehdr* header, const Elf32_Phdr* phdrs) {
    for (unsigned int i = 0; i < header->e_phnum; i++) {
        const Elf32_Phdr* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || !ph->p_filesz) continue;
        if (fs_seek(fd, ph->p_offset) < 0 ||
            fs_read(fd, (char*)ph->p_vaddr, ph->p_filesz) != (int)ph->p_filesz) return -1;
    }
    return 0;
}

static unsigned int write_entry_frame(unsigned int esp, unsigned int argc, char** argv) {
    char** stack_argv = (char**)(esp & ~3u) - argc - 1;
    memcpy(stack_argv, argv, argc * sizeof(char*));
    stack_argv[argc] = NULL;

    // _start is a C function. Align the argument area as a normal caller
    // would, then place the dummy return address immediately below it.
    unsigned int call_sp = ((unsigned int)stack_argv - 2 * sizeof(unsigned int)) & ~15u;
    unsigned int* frame = (unsigned int*)call_sp - 1;
    frame[0] = 0;
    frame[1] = argc;
    frame[2] = (unsigned int)stack_argv;
    return (unsigned int)frame;
}

static int load_process(const char* filename, int console) {
    // The load syscall can receive a path from the caller's user address space.
    char load_path[FS_PATH_MAX];
    size_t path_len = strnlen(filename, sizeof(load_path));
    if (path_len == sizeof(load_path)) return -1;
    memcpy(load_path, filename, path_len + 1);
    filename = load_path;

    int fd = fs_open(filename);
    if (fd < 0) {
        vga_print("ELF: Failed to open file.\n");
        return -1;
    }
    
    struct fs_stat st;
    int has_stat = fs_stat(filename, &st) == 0;
    if (has_stat) {
        extern struct task* current_task;
        if (current_task && current_task->euid != 0) {
            if (st.uid == current_task->euid) {
                if (!(st.mode & 0x0040)) { fs_close(fd); return -1; } // EXT2_S_IXUSR
            } else if (st.gid == current_task->egid) {
                if (!(st.mode & 0x0008)) { fs_close(fd); return -1; } // EXT2_S_IXGRP
            } else {
                if (!(st.mode & 0x0001)) { fs_close(fd); return -1; } // EXT2_S_IXOTH
            }
        }
    }
    
    Elf32_Ehdr ehdr;
    if (fs_read(fd, (char*)&ehdr, sizeof(Elf32_Ehdr)) != sizeof(Elf32_Ehdr)) {
        vga_print("ELF: Failed to read ELF header.\n");
        fs_close(fd);
        return -1;
    }
    
    if (!has_stat || (st.mode & 0170000u) != 0100000u || !valid_elf_header(&ehdr)) {
        vga_print("ELF: Invalid magic number or type.\n");
        fs_close(fd);
        return -1;
    }
    
    int phdr_size = ehdr.e_phnum * sizeof(Elf32_Phdr);
    Elf32_Phdr* phdrs = (Elf32_Phdr*)kmalloc(phdr_size);
    if (!phdrs) {
        fs_close(fd);
        return -1;
    }
    
    fs_seek(fd, ehdr.e_phoff);
    if (fs_read(fd, (char*)phdrs, phdr_size) != phdr_size) {
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }
    
    vga_print("ELF: Loading ");
    vga_print(filename);
    vga_print("...\n");
    
    unsigned int* new_pd = create_address_space();
    if (!new_pd) {
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }
    
    unsigned int heap_start = prepare_elf(new_pd, &ehdr, phdrs, st.size);
    if (!heap_start) {
        destroy_address_space(new_pd);
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }

    unsigned int current_pd;
    asm volatile("mov %%cr3, %0" : "=r"(current_pd));
    // The following section dereferences user-space virtual addresses
    // directly, which is only valid while new_pd is loaded. A timer tick
    // would reschedule and restore another CR3 underneath us, so this
    // window must be non-preemptible.
    fs_lock_disk();
    unsigned int irq_flags = irq_save();
    asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(new_pd)) : "memory");
    
    if (read_segments(fd, &ehdr, phdrs) < 0) {
        asm volatile("mov %0, %%cr3" :: "r"(current_pd) : "memory");
        fs_unlock_disk();
        irq_restore(irq_flags);
        destroy_address_space(new_pd);
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }

    char* arg0 = (char*)(USER_STACK_TOP - path_len - 1);
    memcpy(arg0, load_path, path_len + 1);
    unsigned int esp = write_entry_frame((unsigned int)arg0, 1, &arg0);

    asm volatile("mov %0, %%cr3" :: "r"(current_pd) : "memory");
    fs_unlock_disk();
    irq_restore(irq_flags);
    
    kfree(phdrs);
    fs_close(fd);
    
    unsigned int flags = irq_save();
    struct task* t = create_process(new_pd, ehdr.e_entry, esp, heap_start);
    if (t) {
        if (st.mode & 0x0800) t->euid = st.uid;
        if (st.mode & 0x0400) t->egid = st.gid;
        if (console) task_set_console_root(t->id);
    }
    irq_restore(flags);
    if (!t) destroy_address_space(new_pd);

    return t ? (int)t->id : -1;
}

int elf_load(const char* filename) {
    return load_process(filename, 0);
}

int elf_load_console(const char* filename) {
    return load_process(filename, 1);
}

int elf_exec(const char* filename, const char* args, struct registers* regs) {
    extern struct task* current_task;
    int fn_len = strlen(filename);
    if (fn_len > 31) fn_len = 31;
    for (int i = 0; i < fn_len; i++) {
        current_task->name[i] = filename[i];
    }
    current_task->name[fn_len] = '\0';

    int fd = fs_open(filename);
    if (fd < 0) {
        return -1;
    }
    
    struct fs_stat st;
    int has_stat = fs_stat(filename, &st) == 0;
    if (has_stat) {
        if (current_task && current_task->euid != 0) {
            if (st.uid == current_task->euid) {
                if (!(st.mode & 0x0040)) { fs_close(fd); return -1; }
            } else if (st.gid == current_task->egid) {
                if (!(st.mode & 0x0008)) { fs_close(fd); return -1; }
            } else {
                if (!(st.mode & 0x0001)) { fs_close(fd); return -1; }
            }
        }
    }
    
    Elf32_Ehdr ehdr;
    if (fs_read(fd, (char*)&ehdr, sizeof(Elf32_Ehdr)) != sizeof(Elf32_Ehdr)) {
        fs_close(fd);
        return -1;
    }
    
    if (!has_stat || (st.mode & 0170000u) != 0100000u || !valid_elf_header(&ehdr)) {
        fs_close(fd);
        return -1;
    }
    
    int phdr_size = ehdr.e_phnum * sizeof(Elf32_Phdr);
    Elf32_Phdr* phdrs = (Elf32_Phdr*)kmalloc(phdr_size);
    if (!phdrs) {
        fs_close(fd);
        return -1;
    }
    
    fs_seek(fd, ehdr.e_phoff);
    if (fs_read(fd, (char*)phdrs, phdr_size) != phdr_size) {
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }
    
    unsigned int* new_pd = create_address_space();
    if (!new_pd) {
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }
    
    unsigned int heap_start = prepare_elf(new_pd, &ehdr, phdrs, st.size);
    if (!heap_start) {
        destroy_address_space(new_pd);
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }

    // The syscall path belongs to the old address space. Keep a kernel copy
    // for argv[0] before switching page directories.
    char exec_path[FS_PATH_MAX];
    strcpy(exec_path, filename);

    char temp_args[256];
    temp_args[0] = '\0';
    if (args) {
        strncpy(temp_args, args, 255);
        temp_args[255] = '\0';
    }
    
    extern struct task* current_task;
    unsigned int* old_pd = current_task->page_dir;
    
    // Everything below dereferences user virtual addresses or frees the
    // old address space; a reschedule mid-way would switch CR3 under us.
    // Run the whole replacement non-preemptibly.
    fs_lock_disk();
    unsigned int irq_flags = irq_save();
    
    asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(new_pd)) : "memory");
    if (read_segments(fd, &ehdr, phdrs) < 0) {
        asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(old_pd)) : "memory");
        fs_unlock_disk();
        irq_restore(irq_flags);
        destroy_address_space(new_pd);
        kfree(phdrs);
        fs_close(fd);
        return -1;
    }

    uring_release_task(current_task);
    current_task->page_dir = new_pd;

    unsigned int esp = USER_STACK_TOP;
    
    // Parse arguments from temp_args (which contains the full command string)
    int argc = 0;
    char* argv[32];
    
    if (temp_args[0] != '\0') {
        char* token = temp_args;
        while (*token) {
            while (*token == ' ') token++;
            if (!*token) break;
            
            char* start = token;
            while (*token && *token != ' ') token++;
            
            if (*token == ' ') {
                *token = '\0';
                token++;
            }
            
            int len = strlen(start) + 1;
            esp -= len;
            strcpy((char*)esp, start);
            argv[argc++] = (char*)esp;
            if (argc >= 31) break;
        }
    }
    
    // Fallback if no args provided at all
    if (argc == 0) {
        int filename_len = strlen(exec_path) + 1;
        esp -= filename_len;
        strcpy((char*)esp, exec_path);
        argv[argc++] = (char*)esp;
    }
    esp = write_entry_frame(esp, argc, argv);

    current_task->heap_start = heap_start;
    current_task->heap_end = heap_start;
    destroy_address_space(old_pd);

    fs_unlock_disk();
    irq_restore(irq_flags);
    
    kfree(phdrs);
    fs_close(fd);
    
    regs->eip = ehdr.e_entry;
    regs->useresp = esp;
    regs->eax = 0;
    regs->eflags = 0x202;
    regs->gs = regs->fs = regs->es = regs->ds = GDT_USER_DATA | 3;
    task_reset_fpu();
    
    if (has_stat) {
        if (st.mode & 0x0800) current_task->euid = st.uid; // SUID
        if (st.mode & 0x0400) current_task->egid = st.gid; // SGID
    }
    
    return 0;
}
