OUTPUT_FORMAT(elf32-i386)
ENTRY(start)

SECTIONS {
    . = 0x100000;
    
    kernel_readonly_start = .;
    .text : {
        KEEP(*(.multiboot))
        *(.text .text.*)
    }
    .rodata : {
        *(.rodata .rodata.*)
        *(.eh_frame .eh_frame.*)
    }

    . = ALIGN(4096);
    kernel_readonly_end = .;
    .data : {
        *(.data .data.*)
    }

    .bss : {
        *(COMMON)
        *(.bss .bss.*)
    }
    
    kernel_end = .;
}
