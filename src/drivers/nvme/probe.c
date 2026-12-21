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

// Only boot code accesses PCI configuration here. Write zeroes to the
// write-one-to-clear status bits in the high half of the command register.
#define PCI_MEMORY 2u
#define PCI_MASTER 4u
#define PCI_INTX_DISABLE (1u << 10)

void nvme_bus_master(const struct nvme_pci_device* pci, int enable) {
    unsigned dev = pci->device, fn = pci->function;
    unsigned command = pci_read_dword(dev, fn, 4) & 0xffff;
    pci_write_dword(dev, fn, 4, enable ? command | PCI_MASTER : command & ~PCI_MASTER);
}

// Measure BAR0 while address decoding is off, then restore its firmware
// address. Leave DMA disabled until the old controller has stopped.
uint64_t nvme_claim_bar(const struct nvme_pci_device* pci) {
    unsigned dev = pci->device, fn = pci->function;
    unsigned command = pci_read_dword(dev, fn, 4) & 0xffff;
    unsigned low = pci_read_dword(dev, fn, 0x10);
    int wide = (low & 4) != 0;
    unsigned high = wide ? pci_read_dword(dev, fn, 0x14) : 0;
    command = (command | PCI_INTX_DISABLE) & ~(PCI_MEMORY | PCI_MASTER);
    pci_write_dword(dev, fn, 4, command);
    pci_write_dword(dev, fn, 0x10, ~0u);
    if (wide) pci_write_dword(dev, fn, 0x14, ~0u);
    uint64_t mask = pci_read_dword(dev, fn, 0x10) & ~15u;
    mask |= (uint64_t)(wide ? pci_read_dword(dev, fn, 0x14) : ~0u) << 32;
    pci_write_dword(dev, fn, 0x10, low);
    if (wide) pci_write_dword(dev, fn, 0x14, high);
    uint64_t size = ~mask + 1;
    if (!size || (size & (size - 1)) || (pci->bar0 & (size - 1))) return 0;
    pci_write_dword(dev, fn, 4, command | PCI_MEMORY);
    return size;
}
