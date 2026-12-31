OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
PHDRS {
    code PT_LOAD FLAGS(5);
    constants PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}
SECTIONS {
    . = 0x100000000;
    .text : {
        /* Timer upcalls may interrupt application instructions only.
           Exclude libc, allocator, scheduler and both switch paths. */
        *libspringtrap.a:*(.text .text.*)
        *libtls.a:*(.text .text.*)
        */lib/*.o(.text .text.*)
        __spring_text_begin = .;
        *(.text .text.*)
        __spring_text_end = .;
    } :code
    .rodata ALIGN(4096) : { *(.rodata .rodata.*) *(.eh_frame*) } :constants
    .tdata ALIGN(64) : {
        __tls_start = .;
        *(.tdata .tdata.*)
        BYTE(0)
        __tls_file_end = .;
    } :constants :tls
    .tbss : {
        *(.tbss .tbss.*)
        . = ALIGN(64);
        __tls_end = .;
    } :constants :tls
    ASSERT(ALIGNOF(.tdata) <= 64 && ALIGNOF(.tbss) <= 64, "Unsupported TLS alignment")
    ASSERT(__tls_end - __tls_start <= 8192, "Static TLS exceeds native thread budget")
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    .bss : {
        *(.bss .bss.*) *(COMMON)
        . = ALIGN(64);
        __initial_tls = .;
        . += (__tls_end - __tls_start) + 8;
    } :data
}
