OUTPUT_FORMAT(elf64-x86-64)
ENTRY(start)

SECTIONS {
    . = 0x100000;
    image_start = .;
    .multiboot : { KEEP(*(.multiboot)) }
    .text : { *(.text.boot) *(.text .text.*) }
    . = ALIGN(4096);
    kernel_text_end = .;
    .rodata : { *(.rodata .rodata.*) }
    .eh_frame : { *(.eh_frame .eh_frame.*) }

    . = ALIGN(4096);
    kernel_readonly_end = .;
    .data : { *(.data .data.*) }
    load_end = .;
    .bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) }
    kernel_end = ALIGN(4096);
    ASSERT(kernel_end <= 0x40000000, "Kernel exceeds bootstrap identity map")
}
