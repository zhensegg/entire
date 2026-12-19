# QEMU enters Multiboot in 32-bit protected mode. Use explicit load addresses
# so it can load the flat image while we keep the ELF64 file for debugging.
.set MB_MAGIC, 0x1badb002
.set MB_FLAGS, (1 << 16) | (1 << 1)
.set EFER, 0xc0000080

.section .multiboot,"a"
.balign 4
header:
    .long MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)
    .long header, image_start, load_end, kernel_end, start

.section .text.boot,"ax"
.code32
.globl start
start:
    cli
    cld
    # Keep the Multiboot magic and info pointer for the SysV AMD64 call.
    movl %eax, %edi
    movl %ebx, %esi

    movl $0x80000000, %eax
    cpuid
    cmpl $0x80000001, %eax
    jb unsupported
    movl $0x80000001, %eax
    cpuid
    andl $((1 << 29) | (1 << 20)), %edx
    cmpl $((1 << 29) | (1 << 20)), %edx  # Long mode and NX
    jne unsupported

    lgdt gdt_ptr
    movl %cr4, %eax
    orl $(1 << 5), %eax                 # PAE
    movl %eax, %cr4
    movl $pml4, %eax
    movl %eax, %cr3
    movl $EFER, %ecx
    rdmsr
    orl $((1 << 8) | (1 << 11)), %eax   # LME | NXE
    wrmsr
    movl %cr0, %eax
    orl $0x80010000, %eax               # PG | WP
    movl %eax, %cr0
    ljmp $0x08, $long_mode

unsupported:
    hlt
    jmp unsupported

.code64
long_mode:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    leaq stack_top(%rip), %rsp
    xorl %ebp, %ebp
    call OSmain
1:
    hlt
    jmp 1b

# Hardware pushes error, RIP, CS, RFLAGS, RSP and SS. Preserve every
# caller-saved register so a resolved COW write can retry unchanged.
.globl page_fault_entry
page_fault_entry:
    cld
    pushq %rbp
    movq %rsp, %rbp
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    movq %cr2, %rdi
    leaq 8(%rbp), %rsi
    call page_fault_handler
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    popq %rbp
    addq $8, %rsp
    iretq

# Test probes return zero when the operation succeeds. The exception
# handler redirects only these specific fault sites to probe_recovered.
.globl probe_write, probe_execute, probe_recovered, probe_store
probe_write:
    xorl %eax, %eax
probe_store:
    movb $0, (%rdi)
    ret
probe_execute:
    xorl %eax, %eax
    jmp nx_probe
probe_recovered:
    movl $1, %eax
    ret

.section .rodata
.balign 8
gdt:
    .quad 0
    .quad 0x00af9b000000ffff           # Pre-set accessed bits for read-only GDT
    .quad 0x00cf93000000ffff
gdt_ptr:
    .word gdt_ptr - gdt - 1
    .long gdt

# Bootstrap identity mapping of the first GiB with 2 MiB supervisor pages.
.section .data
.balign 4096
pml4:
    .quad pdpt + 3
    .skip 255 * 8
    .quad pdpt + 3                     # Bootstrap the high direct map too
.balign 4096
pdpt:
    .quad page_directory + 3
.balign 4096
page_directory:
    .set phys, 0
    .rept 512
        .quad phys + 0x83
        .set phys, phys + 0x200000
    .endr

.section .bss
.balign 4096
.globl boot_stack_guard
boot_stack_guard:
    .skip 4096
    .skip 16384
stack_top:
