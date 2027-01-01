#ifndef ENTIRE_SERVICES_H
#define ENTIRE_SERVICES_H

#include "quota.h"

int services_start(void);
int services_notify(void);
int services_stopping(void);
int services_can_manage(void);
void services_watchdog(void);
int services_info(unsigned index, struct service_info* info);
int services_control(const char* name, unsigned action);

// Process publication, exit and stop are serialized by the scheduler lock.
int services_publish(struct service_quota* q, int pid);
void services_exited(struct service_quota* q);
void stop_service_group(struct service_quota* q);

#endif
