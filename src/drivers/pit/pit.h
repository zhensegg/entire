#ifndef PIT_H
#define PIT_H

#include "../../kernel/kernel.h"

#define PIT_TICKS_PER_SECOND 100u

void pit_init(unsigned int frequency);
unsigned int get_ticks(void);
uint64_t get_ticks64(void);

#endif
