#ifndef ENTIRE_ABI_STACK_H
#define ENTIRE_ABI_STACK_H

// Assembly offsets shared by the interrupt return path and Springtrap.
#define SPRING_TICK_FX 176
#define SPRING_TICK_SP 688
#define SPRING_TICK_SLOT_BYTES 696

#ifndef __ASSEMBLER__
enum {
    SYS_STACK_CREATE = 45,
    SYS_STACK_RELEASE,
    SYS_MONOTONIC_MS,
    SYS_SPRING_TICK,
    SYS_SPRING_OPEN,
    SYS_SPRING_PIPE,
    SYS_SPRING_DUP2,
    SYS_SPRING_SHARE_FD,
    SYS_SPRING_REAP,
    SYS_SPRING_BUFFER_BUSY
};

#endif

#define STACK_PAGE_BYTES 4096ul
#define STACK_MAX_BYTES (1024ul * 1024)
#define STACK_MAX_SLOTS (512ul * 1024)

#endif
