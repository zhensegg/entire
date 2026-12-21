#ifndef ENTIRE_NVME_H
#define ENTIRE_NVME_H

#include "../block/block.h"

// Boot-time only. Binds the first active namespace of the first controller.
const struct block_device* nvme_init(void);

#endif
