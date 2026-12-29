#ifndef ENTIRE_USER_STACK_H
#define ENTIRE_USER_STACK_H

#include "process.h"

int configure_spring_tick(uintptr_t first, uintptr_t end, uintptr_t handler, uintptr_t slot);
void spring_tick(struct interrupt_frame* frame);
uintptr_t user_stack_create(uintptr_t slot, uintptr_t bytes);
int user_stack_release(uintptr_t top, uintptr_t keep, uintptr_t sp);
int pin_user_stack(uintptr_t address, size_t size);
int user_stack_fault(uintptr_t address, uintptr_t sp);
int clone_user_stacks(struct process* child, const struct process* parent);
void forget_user_stacks(struct process* p);

#endif
