#include "pci.h"

int pci_find_device(unsigned int vendor, unsigned int device) {
    for (unsigned int dev = 0; dev < 32; dev++) {
        unsigned int id = pci_read_dword(dev, 0, 0);
        if ((id & 0xFFFF) == vendor && ((id >> 16) & 0xFFFF) == device) {
            return (int)dev;
        }
    }
    return -1;
}