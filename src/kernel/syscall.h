#ifndef SYSCALL_H
#define SYSCALL_H

#include "kernel.h"

int validate_user_buffer(const void* ptr, unsigned int size, int writable);
int prepare_user_write(void* ptr, unsigned int size);

// Software-saved registers followed by the hardware interrupt frame.
// The final two fields are present only when entering from ring 3.
struct registers {
    unsigned int gs;
    unsigned int fs;
    unsigned int es;
    unsigned int ds;
    unsigned int edi;
    unsigned int esi;
    unsigned int ebp;
    unsigned int esp;
    unsigned int ebx;
    unsigned int edx;
    unsigned int ecx;
    unsigned int eax;
    // Hardware-pushed registers during interrupt.
    unsigned int eip;
    unsigned int cs;
    unsigned int eflags;
    unsigned int useresp;
    unsigned int ss;
};

_Static_assert(offsetof(struct registers, eip) == 48, "interrupt frame does not match boot.asm");

void syscall_handler(struct registers* regs);
void sys_exit(int status);
int sys_mkdir(const char* path);
int sys_listdir(const char* path, char* buf, int size);
int sys_unlink(const char* path);
int sys_chdir(const char* path);
int sys_getcwd(char* buf, int size);

#endif
