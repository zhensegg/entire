#ifndef URING_H
#define URING_H

#include "../abi/uring.h"
#include "stddef.h"

int sys_uring_create(unsigned int entries);
int sys_uring_submit(int ring_id, int op, int fd, void* user_buf, unsigned int len, unsigned int uarg, unsigned timeout_ms, uint64_t spring);
int sys_uring_wait(int ring_id, struct uring_cqe* cqes, int max, unsigned int timeout_ms, int probe);
uint64_t sys_uring_park(uint64_t mask, uintptr_t event, unsigned expected, unsigned ms);
int sys_uring_cancel(int ring_id, unsigned tag);
int sys_uring_free(int ring_id);

unsigned uring_reap_spring(uint64_t spring);
int uring_uses_range(uintptr_t start, uintptr_t end);
void uring_poll(void);
void uring_disk_worker(void);

struct task;
void uring_release_task(const struct task* task);

#endif
