#ifndef TASK_H
#define TASK_H

#include "../arch/x86_64/task.h"

static inline int task_interrupted(void) {
    return current_task->signal != 0;
}
#endif
