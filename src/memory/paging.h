#ifndef PAGING_H
#define PAGING_H

#include "../kernel/kernel.h"
#include "memory.h"

#define PAGE_SIZE 4096
#define PAGE_PRESENT  0x01
#define PAGE_WRITE    0x02
#define PAGE_USER     0x04
#define PAGE_COW      0x200

#include "../arch/x86_64/paging.h"
#endif
