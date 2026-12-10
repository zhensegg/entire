.section .multiboot
.align 4
.long 0x1BADB002
.long 0x00
.long -(0x1BADB002 + 0x00)

.globl start
.globl load_idt
.extern OSmain
.extern keyboard_handler_main
.extern page_fault_handler

.extern timer_handler
.extern irq_handler_c

# IDT entry structure
.set IDT_ENTRY_OFFSET_LOW, 0
.set IDT_ENTRY_SELECTOR, 2
.set IDT_ENTRY_ZERO, 4
.set IDT_ENTRY_FLAGS, 5
.set IDT_ENTRY_OFFSET_HIGH, 6
.set IDT_ENTRY_SIZE, 8

.section .text

load_idt:
    movl 4(%esp), %eax
    lidt (%eax)
    ret

.globl load_double_fault_gate
load_double_fault_gate:
    movw 4(%esp), %ax
    movw $0, idt + 8 * 8 + IDT_ENTRY_OFFSET_LOW
    movw %ax, idt + 8 * 8 + IDT_ENTRY_SELECTOR
    movw $0, idt + 8 * 8 + IDT_ENTRY_OFFSET_HIGH
    movw $0x8500, idt + 8 * 8 + IDT_ENTRY_ZERO
    ret

.extern gdt_flush
.globl gdt_flush
gdt_flush:
    movl 4(%esp), %eax
    lgdt (%eax)
    
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    
    ljmp $0x08, $flush_cs
flush_cs:
    ret

.globl tss_flush
tss_flush:
    movw $0x28, %ax
    ltr %ax
    ret

.extern syscall_handler

syscall_interrupt:
    pusha
    # We will pass registers to syscall_handler
    pushl %esp
    call syscall_handler
    addl $4, %esp
    popa
    iret

timer_interrupt:
    incl timer_ticks
    pushl %eax
    movb $0x20, %al
    outb %al, $0x20
    popl %eax
schedule_interrupt:
    pusha
    pushl %esp
    call timer_handler
    movl %eax, %esp
    popa
    iret

keyboard_interrupt:
    pusha
    call keyboard_handler_main
    popa
    iret

page_fault_interrupt:
    pusha
    movl 36(%esp), %eax
    pushl %eax
    movl %cr2, %eax
    pushl %eax
    movl 40(%esp), %eax
    pushl %eax
    call page_fault_handler
    addl $12, %esp
    popa
    addl $4, %esp
    iret

# Generic CPU exception stubs: call exception_handler_c(vector, frame_ptr).
# frame_ptr points at the error-code slot (dummy zero pushed for exceptions
# without one); the C side reads err/eip/cs/eflags relative to it, which is
# independent of whether the fault came from ring 0 or ring 3.
.macro EXCSTUB num has_err
exc_\num:
    pusha
.if \has_err
.else
    pushl $0
.endif
    pushl %esp
    pushl $\num
    call exception_handler_c
    addl $8, %esp
.if \has_err
.else
    addl $4, %esp
.endif
    popa
    iret
.endm

EXCSTUB 0  0   # 0  #DE divide error
EXCSTUB 6  0   # 6  #UD invalid opcode
EXCSTUB 8  1   # 8  #DF double fault
EXCSTUB 10 1   # 10 #T invalid TSS
EXCSTUB 11 1   # 11 #NP segment not present
EXCSTUB 12 1   # 12 #SS stack fault
EXCSTUB 13 1   # 13 #GP general protection
EXCSTUB 16 0   # 16 #MF x87 FPU error

default_interrupt:
    iret

# Generic IRQ stubs (IRQ 2..15 -> vectors 34..47). They push the IRQ number
# and a pointer to the pusha frame, then call the C dispatcher which invokes a
# registered handler for that IRQ and EOI's the PIC.
.macro IRQSTUB num
irq_stub\num:
    pusha
    pushl $\num
    pushl %esp
    call irq_handler_c
    addl $8, %esp
    popa
    iret
.endm

IRQSTUB 2
IRQSTUB 3
IRQSTUB 4
IRQSTUB 5
IRQSTUB 6
IRQSTUB 7
IRQSTUB 8
IRQSTUB 9
IRQSTUB 10
IRQSTUB 11
IRQSTUB 12
IRQSTUB 13
IRQSTUB 14
IRQSTUB 15

.section .data
.globl idt
idt:
    .fill 256 * 8, 1, 0

idt_descriptor:
    .word 256 * 8 - 1
    .long idt

.section .text
start:
    cli
    movl $stack_top, %esp
    
    movl %eax, multiboot_magic
    movl %ebx, multiboot_info
    
    movl $timer_interrupt, %eax
    movl $idt, %edi
    addl $32 * 8, %edi
    
    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0x8E, IDT_ENTRY_FLAGS(%edi)
    
    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)

    movl $schedule_interrupt, %eax
    movl $idt, %edi
    addl $129 * 8, %edi

    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0x8E, IDT_ENTRY_FLAGS(%edi)

    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)

    movl $keyboard_interrupt, %eax
    movl $idt, %edi
    addl $33 * 8, %edi
    
    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0x8E, IDT_ENTRY_FLAGS(%edi)
    
    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)

    movl $page_fault_interrupt, %eax
    movl $idt, %edi
    addl $14 * 8, %edi
    
    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0x8E, IDT_ENTRY_FLAGS(%edi)
    
    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)

    movl $syscall_interrupt, %eax
    movl $idt, %edi
    addl $128 * 8, %edi
    
    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0xEE, IDT_ENTRY_FLAGS(%edi)  # DPL = 3
    
    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)

    # CPU exception gates (ring 0): #DE #UD #DF #T #NP #SS #GP #MF
    .macro SETEXC vec
    movl $exc_\vec, %eax
    movl $idt, %edi
    addl $\vec * 8, %edi
    
    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0x8E, IDT_ENTRY_FLAGS(%edi)
    
    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)
    .endm

    SETEXC 0
    SETEXC 6
    SETEXC 8
    SETEXC 10
    SETEXC 11
    SETEXC 12
    SETEXC 13
    SETEXC 16
    
    # Generic IRQ gates (IRQ 2..15 -> vectors 34..47)
    .macro SETIRQ n
    movl $irq_stub\n, %eax
    movl $idt, %edi
    movl $(\n + 32) * 8, %ecx
    addl %ecx, %edi
    
    movw %ax, IDT_ENTRY_OFFSET_LOW(%edi)
    movw $0x08, IDT_ENTRY_SELECTOR(%edi)
    movb $0, IDT_ENTRY_ZERO(%edi)
    movb $0x8E, IDT_ENTRY_FLAGS(%edi)
    
    shrl $16, %eax
    movw %ax, IDT_ENTRY_OFFSET_HIGH(%edi)
    .endm
    
    SETIRQ 2
    SETIRQ 3
    SETIRQ 4
    SETIRQ 5
    SETIRQ 6
    SETIRQ 7
    SETIRQ 8
    SETIRQ 9
    SETIRQ 10
    SETIRQ 11
    SETIRQ 12
    SETIRQ 13
    SETIRQ 14
    SETIRQ 15
    
    pushl $idt_descriptor
    call load_idt
    addl $4, %esp
    
    call remap_pic
    
    sti
    
    pushl multiboot_info
    pushl multiboot_magic
    call OSmain
    addl $8, %esp
    
    jmp .

remap_pic:
    movb $0x11, %al
    outb %al, $0x20
    outb %al, $0xA0
    
    movb $0x20, %al
    outb %al, $0x21
    movb $0x28, %al
    outb %al, $0xA1
    
    movb $0x04, %al
    outb %al, $0x21
    movb $0x02, %al
    outb %al, $0xA1
    
    movb $0x01, %al
    outb %al, $0x21
    outb %al, $0xA1
    
    movb $0xFD, %al
    outb %al, $0x21
    movb $0xFF, %al
    outb %al, $0xA1
    
    ret

.section .bss
.align 16
multiboot_magic:
    .long 0
multiboot_info:
    .long 0
.balign 4096
.globl boot_stack_guard
boot_stack_guard:
    .skip 4096
    .skip 16384
stack_top:
