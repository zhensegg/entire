#ifndef ENTIRE_KERNEL_LOG_H
#define ENTIRE_KERNEL_LOG_H

#include "abi/log.h"

struct task;
struct service_quota;

int journal_start(void);
void journal_register(struct service_quota* q, const char* name);
void journal_system(const char* message);
void journal_service(struct service_quota* q, int pid, const char* event, int value);
void journal_output(const struct task* task, int error, const char* data, unsigned length);
int journal_info(unsigned index, struct log_info* info);
int journal_sync(void);

#endif
