#ifndef PCI_H
#define PCI_H

// Minimal PCI Configuration Mechanism #1 helpers (bus 0 only).

#define PCI_CONFIG_ADDR 0x0CF8
#define PCI_CONFIG_DATA 0x0CFC

// dev: 0..31, func: 0..7, offset must be dword aligned.
// Configuration Mechanism #1 uses two 32-bit ports; 32-bit IN/OUT to a fixed
// port can only use DX (there is no imm32 form), so bind "d" explicitly.
static inline unsigned int pci_read_dword(unsigned int dev, unsigned int func, unsigned int offset) {
    unsigned int addr = 0x80000000u | (dev << 11) | (func << 8) | (offset & 0xFC);
    asm volatile("outl %0, %%dx" : : "a"(addr), "d"((unsigned short)PCI_CONFIG_ADDR));
    unsigned int val;
    asm volatile("inl %%dx, %0" : "=a"(val) : "d"((unsigned short)PCI_CONFIG_DATA));
    return val;
}

static inline void pci_write_dword(unsigned int dev, unsigned int func, unsigned int offset, unsigned int val) {
    unsigned int addr = 0x80000000u | (dev << 11) | (func << 8) | (offset & 0xFC);
    asm volatile("outl %0, %%dx" : : "a"(addr), "d"((unsigned short)PCI_CONFIG_ADDR));
    asm volatile("outl %0, %%dx" : : "a"(val), "d"((unsigned short)PCI_CONFIG_DATA));
}

// Returns device (0..31) matching vendor/device, or -1.
int pci_find_device(unsigned int vendor, unsigned int device);

#endif