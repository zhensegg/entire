# Test-only BIOS shim for the same 128 MiB guest in Bochs and QEMU.
# Load kernel.bin from the sectors after this boot sector on a 1.44 MB floppy.
.section .text
.code16
.globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ss
    movw $0x7c00, %sp
    movw %ax, %ds
    sti
    movw $0x1000, %ax
    movw %ax, %es
    movw $1, %si
read_sector:
    movw %si, %ax
    xorw %dx, %dx
    movw $18, %cx
    divw %cx
    movb %dl, %cl
    incb %cl                       # Sector (1..18)
    movb %al, %dh
    andb $1, %dh                   # Head
    shrw $1, %ax
    movb %al, %ch                  # Cylinder
    xorb %dl, %dl
    xorw %bx, %bx
    movw $0x0201, %ax
    int $0x13
    jc failed
    movw %es, %ax
    addw $32, %ax
    movw %ax, %es
    incw %si
    cmpw $(SECTORS+1), %si
    jb read_sector

    cli
    inb $0x92, %al
    orb $2, %al                    # Enable A20
    outb %al, $0x92
    lgdt descriptor
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $8, $protected
failed:
    cli
    hlt
    jmp failed

.code32
protected:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    cld
    # The host validates the flat Multiboot header before creating the image.
    movl $0x10000, %esi
    movl 16(%esi), %edi
    movl 20(%esi), %ecx
    subl %edi, %ecx
    rep movsb
    movl 0x10018, %ecx
    subl %edi, %ecx
    xorl %eax, %eax
    rep stosb
    movl $0x2badb002, %eax
    movl $info, %ebx
    jmp *0x1001c

.balign 8
gdt:
    .quad 0, 0x00cf9b000000ffff, 0x00cf93000000ffff
descriptor:
    .word descriptor - gdt - 1
    .long gdt
.balign 4
info:
    .long 0x44, 0, 0, 0, cmdline
    .space 24
    .long 24, mmap
mmap:
    .long 20
    .quad 0x100000, 0x07e00000    # Only use RAM between 1 and 127 MiB
    .long 1
cmdline:
    .asciz "entire xmtests"
.org 510
.word 0xaa55
