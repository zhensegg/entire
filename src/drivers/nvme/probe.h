#ifndef ENTIRE_NVME_PROBE_H
#define ENTIRE_NVME_PROBE_H

#include "../../kernel/stddef.h"

struct nvme_pci_device {
    unsigned int device;
    unsigned int function;
    uint64_t bar0;
};

// Read-only discovery on PCI bus 0. No MMIO mapping, DMA or controller reset.
int nvme_probe(struct nvme_pci_device* controller);

#endif
