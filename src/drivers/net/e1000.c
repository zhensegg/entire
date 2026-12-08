#include "e1000.h"
#include "../../memory/memory.h"
#include "../../memory/paging.h"
#include "../../kernel/kernel.h"
#include "../pci/pci.h"
#include "../serial/serial.h"
#include "../../lib/lib.h"

// Intel 82540EM ("e1000") driver for QEMU. All DMA structures live in the
// identity-mapped low memory (0..128MB), which the kernel maps at boot, so
// physical addresses are used directly by the NIC and by the CPU.

#define E1000_VENDOR 0x8086
#define E1000_DEVICE 0x100E

// MMIO registers
#define REG_CTRL   0x0000
#define REG_STATUS 0x0008
#define REG_EERD   0x0014
#define REG_ICR    0x00C0
#define REG_IMS    0x00D0
#define REG_IMC    0x00D8
#define REG_RCTL   0x0100
#define REG_RDBAL  0x2800
#define REG_RDBAH  0x2804
#define REG_RDLEN  0x2808
#define REG_RDH    0x2810
#define REG_RDT    0x2818
#define REG_TCTL   0x0400
#define REG_TIPG   0x0410
#define REG_TDBAL  0x3800
#define REG_TDBAH  0x3804
#define REG_TDLEN  0x3808
#define REG_TDH    0x3810
#define REG_TDT    0x3818
#define REG_MTA    0x5200
#define REG_RA     0x5400

#define CTRL_SLU   0x0400
#define CTRL_RST   0x04000000

#define RCTL_EN    0x00000002
#define RCTL_SBP   0x00000004
#define RCTL_LPE   0x00000800
#define RCTL_SECRC 0x00001000
#define RCTL_BAM   0x00008000

#define TCTL_EN    0x00000002
#define TCTL_PSP   0x00000008

struct rx_desc {
    unsigned long long addr;     // 64-bit buffer address (high dword = 0)
    unsigned short length;       // offset 8
    unsigned short checksum;     // offset 10
    unsigned char status;        // offset 12
    unsigned char errors;        // offset 13
    unsigned short special;      // offset 14
} __attribute__((packed));

struct tx_desc {
    unsigned long long addr;     // 64-bit buffer address (high dword = 0)
    unsigned short length;       // offset 8
    unsigned char cso;           // offset 10
    unsigned char cmd;           // offset 11
    unsigned char status;        // offset 12
    unsigned char css;           // offset 13
    unsigned short special;      // offset 14
} __attribute__((packed));

#define RX_DESC_DD  0x01
#define RX_DESC_EOP 0x02
#define TX_CMD_EOP  0x01
#define TX_CMD_IFCS 0x02
#define TX_CMD_RS   0x08
#define TX_DESC_DD  0x01

static volatile unsigned int* mmio = NULL;
static unsigned char mac[6];
static unsigned int rx_buffers[E1000_RX_DESC_COUNT];
static unsigned int tx_buffers[E1000_TX_DESC_COUNT];
static struct rx_desc* rx_ring = NULL;
static struct tx_desc* tx_ring = NULL;
static int rx_next = 0;
static int tx_head = 0;
static int tx_tail = 0;
static int net_active = 0;
static int tx_dbg = 3;

static inline unsigned int reg_read(unsigned int off) {
    return mmio[off >> 2];
}
static inline void reg_write(unsigned int off, unsigned int val) {
    mmio[off >> 2] = val;
}

static void dbg_regs(const char* tag) {
    char b[64];
    int n = sprintf(b, "net[%s] ctrl=%x status=%x tctl=%x tipg=%x txdctl=%x tdh=%x tdt=%x",
                    tag, reg_read(0x0000), reg_read(0x0008), reg_read(0x0400),
                    reg_read(0x0410), reg_read(0x3820), reg_read(0x3810), reg_read(0x3818));
    b[n] = 0;
    serial_write(b);
    serial_write("\n");
}

static void e1000_read_mac(void) {
    int ok = 0;
    // EEPROM (EERD) reads: start bit, wait for done, then data in bits 16..31.
    reg_write(REG_EERD, (0u << 8) | 0x1);
    for (int i = 0; i < 1000; i++) {
        if (reg_read(REG_EERD) & 0x2) break;
    }
    unsigned int w0 = reg_read(REG_EERD) >> 16;
    reg_write(REG_EERD, (1u << 8) | 0x1);
    for (int i = 0; i < 1000; i++) {
        if (reg_read(REG_EERD) & 0x2) break;
    }
    unsigned int w1 = reg_read(REG_EERD) >> 16;
    reg_write(REG_EERD, (2u << 8) | 0x1);
    for (int i = 0; i < 1000; i++) {
        if (reg_read(REG_EERD) & 0x2) break;
    }
    unsigned int w2 = reg_read(REG_EERD) >> 16;

    unsigned char tmp[6];
    tmp[0] = w0 & 0xFF;
    tmp[1] = (w0 >> 8) & 0xFF;
    tmp[2] = w1 & 0xFF;
    tmp[3] = (w1 >> 8) & 0xFF;
    tmp[4] = w2 & 0xFF;
    tmp[5] = (w2 >> 8) & 0xFF;

    int all_ff = 1, all_zero = 1;
    for (int i = 0; i < 6; i++) {
        if (tmp[i] != 0xFF) all_ff = 0;
        if (tmp[i] != 0x00) all_zero = 0;
    }
    if (!all_ff && !all_zero) {
        for (int i = 0; i < 6; i++) mac[i] = tmp[i];
        ok = 1;
    }
    if (!ok) {
        unsigned int ra0 = reg_read(REG_RA);
        unsigned int ra1 = reg_read(REG_RA + 4);
        mac[0] = ra0 & 0xFF;
        mac[1] = (ra0 >> 8) & 0xFF;
        mac[2] = (ra0 >> 16) & 0xFF;
        mac[3] = (ra0 >> 24) & 0xFF;
        mac[4] = ra1 & 0xFF;
        mac[5] = (ra1 >> 8) & 0xFF;
    }
}

int e1000_init(void) {
    serial_write("net: init start\n");
    int dev = pci_find_device(E1000_VENDOR, E1000_DEVICE);
    serial_write("net: pci scan done\n");
    if (dev < 0) {
        serial_write("net: e1000 not found\n");
        return -1;
    }

    unsigned int bar0 = pci_read_dword(dev, 0, 0x10);
    serial_write("net: bar0 read\n");
    if (bar0 & 0x1) {
        serial_write("net: e1000 BAR0 is IO space, unsupported\n");
        return -1;
    }
    unsigned int phys = bar0 & 0xFFFFFFF0u;

    // Ensure MMIO range is mapped (identity map if it isn't already).
    // The e1000 register space spans ~0x6000 bytes (RDBAL 0x2800, TDBAL 0x3800,
    // MTA 0x5200, RA 0x5400), so map the whole window page by page. Mapping is
    // idempotent, so do it unconditionally (a single mapped page does not imply
    // the rest of the 4MB PDE window is present).
    for (unsigned int a = phys; a < phys + 0x9000u; a += 4096) {
        vmm_map_page(a, a, PAGE_PRESENT | PAGE_WRITE);
    }
    mmio = (volatile unsigned int*)(phys);

    unsigned int cmd_reg = pci_read_dword(dev, 0, 0x04);
    cmd_reg |= 0x6; // enable MMIO + bus mastering
    pci_write_dword(dev, 0, 0x04, cmd_reg);

    // Interrupt line (typically legacy INTx -> IRQ 10 or 11 on QEMU).
    unsigned int intr_line = reg_read(REG_STATUS) >> 24; // fallback
    unsigned int cfg_irq = (pci_read_dword(dev, 0, 0x3C) >> 16) & 0xFF;
    if (cfg_irq != 0 && cfg_irq < 16) intr_line = cfg_irq;

    // Reset the controller.
    reg_write(REG_CTRL, CTRL_RST);
    for (int i = 0; i < 1000000; i++) {
        if (!(reg_read(REG_CTRL) & CTRL_RST)) break;
        asm volatile("pause");
    }

    reg_write(REG_CTRL, (1u << 6) | 0x1);      // LRST clear, FD (full duplex)
    reg_write(REG_CTRL, CTRL_SLU | (1u << 6) | 0x1);   // link up
    reg_write(REG_CTRL, CTRL_SLU | 0x1);       // full duplex, link up

    rx_buffers[rx_next] = 0;
    // Allocate RX/TX rings and buffers (identity-mapped DMA memory).
    rx_ring = (struct rx_desc*)pmm_alloc_page();
    tx_ring = (struct tx_desc*)pmm_alloc_page();
    if (!rx_ring || !tx_ring) {
        serial_write("net: e1000 ring alloc failed\n");
        return -1;
    }
    for (int i = 0; i < E1000_RX_DESC_COUNT; i++) {
        rx_buffers[i] = (unsigned int)pmm_alloc_page();
        if (!rx_buffers[i]) return -1;
        rx_ring[i].addr = rx_buffers[i];
        rx_ring[i].status = 0;
    }
    for (int i = 0; i < E1000_TX_DESC_COUNT; i++) {
        tx_buffers[i] = (unsigned int)pmm_alloc_page();
        if (!tx_buffers[i]) return -1;
        tx_ring[i].addr = tx_buffers[i];
        tx_ring[i].status = 0;
    }

    // RX ring config
    reg_write(REG_RDBAL, (unsigned int)rx_ring);
    reg_write(REG_RDBAH, 0);
    reg_write(REG_RDLEN, E1000_RX_DESC_COUNT * 16);
    reg_write(REG_RDH, 0);
    reg_write(REG_RDT, E1000_RX_DESC_COUNT - 1);
    reg_write(REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC | RCTL_LPE);

    // TX ring config
    reg_write(REG_TDBAL, (unsigned int)tx_ring);
    reg_write(REG_TDBAH, 0);
    reg_write(REG_TDLEN, E1000_TX_DESC_COUNT * 16);
    reg_write(REG_TDH, 0);
    reg_write(REG_TDT, 0);
    reg_write(0x3820, 0x01000F0F);  // TXDCTL: enable, ideal queue threshold
    reg_write(REG_TCTL, TCTL_EN | TCTL_PSP | (0x0F << 4) | (0x40 << 12));
    reg_write(REG_TIPG, 0x0060200A);
    reg_write(0x3828, 0x01000800);  // RXDCTL: receive threshold

    // Zero the multicast table so we only get our unicast + broadcast.
    for (int i = 0; i < 128; i++) reg_write(REG_MTA + i * 4, 0);

    e1000_read_mac();
    reg_write(REG_RA, (unsigned int)(mac[0] | (mac[1] << 8) | (mac[2] << 16) | (mac[3] << 24)));
    reg_write(REG_RA + 4, (unsigned int)(mac[4] | (mac[5] << 8) | 0x80000000u));

    // Unmask receive-ready + link status interrupts.
    reg_write(REG_IMC, 0xFFFFFFFF);
    reg_write(REG_IMS, 0x40 | 0x10 | 0x4);

    // Clear any pending interrupt.
    reg_read(REG_ICR);

    if (intr_line < 16) {
        irq_register_handler((int)intr_line, e1000_poll);
        irq_enable((int)intr_line);
    }

    serial_write("net: e1000 up mac=");
    char macbuf[32];
    for (int i = 0; i < 6; i++) {
        int n = sprintf(macbuf, "%x%x", mac[i] >> 4, mac[i] & 0xF);
        serial_write(macbuf);
        n = n;
        macbuf[n] = 0;
        if (i < 5) serial_write(":");
    }
    serial_write(" irq=");
    {
        char num[8];
        int idx = 0;
        unsigned int v = intr_line;
        if (v == 0) { num[idx++] = '0'; }
        while (v > 0) { num[idx++] = '0' + (v % 10); v /= 10; }
        // num is reversed; copy into macbuf forward.
        for (int k = 0; k < idx; k++) macbuf[k] = num[idx - 1 - k];
        macbuf[idx] = 0;
        serial_write(macbuf);
    }
    serial_write("\n");
    dbg_regs("init");

    net_active = 1;
    return 0;
}

int e1000_active(void) { return net_active; }

void e1000_get_mac(unsigned char out[6]) {
    for (int i = 0; i < 6; i++) out[i] = mac[i];
}

// Pull as many received frames as possible out of the RX ring and queue them
// for the network stack. Returns the number of packets queued.
void e1000_poll(void) {
    if (!net_active || !rx_ring) return;
    int taken = 0;
    unsigned int flags = irq_save();
    int cnt = 0;
    // Process up to 64 frames per call.
    while (cnt++ < 64) {
        struct rx_desc* d = &rx_ring[rx_next];
        if (!(d->status & RX_DESC_DD)) break;
        unsigned int len = d->length;
        // Accept only whole frames and drop overlong ones.
        if ((d->status & RX_DESC_EOP) && len > 0 && len <= E1000_RING_BUFSIZE) {
            extern int net_queue_rx(const unsigned char* data, unsigned int len);
            if (net_queue_rx((const unsigned char*)(unsigned int)(d->addr >> 0), len) == 0) {
                taken++;
            }
        }
        d->status = 0;
        rx_next = (rx_next + 1) % E1000_RX_DESC_COUNT;
        // Give the descriptor back to the NIC.
        reg_write(REG_RDT, rx_next == 0 ? E1000_RX_DESC_COUNT - 1 : rx_next - 1);
    }
    irq_restore(flags);
    (void)taken;
}

int e1000_send(const unsigned char* data, unsigned int len) {
    if (!net_active || !tx_ring) return -1;
    if (len == 0 || len > E1000_RING_BUFSIZE) return -1;

    unsigned int flags = irq_save();

    unsigned int free_slots = (tx_tail + E1000_TX_DESC_COUNT - 1 - tx_head) % E1000_TX_DESC_COUNT;
    if (free_slots < 1) {
        // Spin a little for the NIC to drain a slot.
        for (int i = 0; i < 2000000 && free_slots < 1; i++) {
            volatile unsigned int nh;
            (void)nh;
            if (tx_ring[tx_tail].status & TX_DESC_DD) {
                tx_ring[tx_tail].status = 0;
                tx_tail = (tx_tail + 1) % E1000_TX_DESC_COUNT;
                free_slots = (tx_tail + E1000_TX_DESC_COUNT - 1 - tx_head) % E1000_TX_DESC_COUNT;
            }
            asm volatile("pause");
        }
        if (free_slots < 1) {
            irq_restore(flags);
            return -1;
        }
    }

    memcpy((void*)tx_buffers[tx_head], data, len);
    tx_ring[tx_head].length = (unsigned short)len;
    tx_ring[tx_head].cmd = TX_CMD_EOP | TX_CMD_IFCS | TX_CMD_RS;
    tx_ring[tx_head].status = 0;
    asm volatile("mfence");
    tx_head = (tx_head + 1) % E1000_TX_DESC_COUNT;
    reg_write(REG_TDT, tx_head);

    if (tx_dbg-- > 0) {
        char b[64];
        int n = sprintf(b, "net[send] desc=%x tdh=%x tdt=%x", tx_ring[0].status,
                        reg_read(0x3810), reg_read(0x3818));
        b[n] = 0;
        serial_write(b);
        serial_write("\n");
    }

    irq_restore(flags);
    return (int)len;
}