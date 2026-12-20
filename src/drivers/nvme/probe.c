#include "probe.h"
#include "../pci/pci.h"

#define NVME_PCI_CLASS 0x010802u

int nvme_probe(struct nvme_pci_device* controller) {
    for (unsigned int dev = 0; dev < 32; dev++) {
        if ((pci_read_dword(dev, 0, 0) & 0xffff) == 0xffff) continue;
        unsigned int functions = pci_read_dword(dev, 0, 0x0c) & (1u << 23) ? 8 : 1;
        for (unsigned int fn = 0; fn < functions; fn++) {
            if ((pci_read_dword(dev, fn, 8) >> 8) != NVME_PCI_CLASS) continue;
            uint32_t low = pci_read_dword(dev, fn, 0x10);
            // BAR0 must be a memory BAR with a firmware-assigned address.
            if ((low & 7) != 0 && (low & 7) != 4) continue;
            uint64_t base = low & ~0xfull;
            if (low & 4) base |= (uint64_t)pci_read_dword(dev, fn, 0x14) << 32;
            if (!base || (base & 0xfff)) continue;
            *controller = (struct nvme_pci_device){dev, fn, base};
            return 0;
        }
    }
    return -1;
}
