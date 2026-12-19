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
    testl $(1 << 29), %edx
    jz unsupported

    lgdt gdt_ptr
    movl %cr4, %eax
    orl $(1 << 5), %eax                 # PAE
    movl %eax, %cr4
    movl $pml4, %eax
    movl %eax, %cr3
    movl $EFER, %ecx
    rdmsr
    orl $(1 << 8), %eax                 # LME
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

.section .rodata
.balign 8
gdt:
    .quad 0
    .quad 0x00af9a000000ffff           # 64-bit code
    .quad 0x00cf92000000ffff           # data
gdt_ptr:
    .word gdt_ptr - gdt - 1
    .long gdt

# Bootstrap identity mapping of the first GiB with 2 MiB supervisor pages.
.section .data
.balign 4096
pml4:
    .quad pdpt + 3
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
.balign 16
    .skip 16384
stack_top:
