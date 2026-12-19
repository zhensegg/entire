# Read-only boot programs, kept as complete files for the ELF loader.
.section .rodata
.balign 8
.globl hello_start, hello_end
hello_start:
    .incbin "bin/hello.elf"
hello_end:

.balign 8
.globl process_tests_start, process_tests_end
process_tests_start:
    .incbin "bin/process_tests.elf"
process_tests_end:
