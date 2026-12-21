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

uint64_t nvme_claim_bar(const struct nvme_pci_device* pci);
void nvme_bus_master(const struct nvme_pci_device* pci, int enable);

#endif
