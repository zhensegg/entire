#ifndef SYSCALL_H
#define SYSCALL_H

#include "kernel.h"

int validate_user_buffer(const void* ptr, unsigned int size, int writable);
int prepare_user_write(void* ptr, unsigned int size);

#endif
