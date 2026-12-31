#include "nvme.h"
#include "probe.h"
#include "../pit/pit.h"
#include "../serial/serial.h"
#include "../../kernel/task.h"
#include "kernel/log.h"
#include "../../lib/lib.h"

enum {
    CAP = 0, INTMS = 0x0c, CC = 0x14, CSTS = 0x1c, AQA = 0x24,
    ASQ = 0x28, ACQ = 0x30, DOORBELLS = 0x1000,
    CC_ENABLE = 1, CSTS_READY = 1, CSTS_FATAL = 2,
    ADMIN_CREATE_SQ = 1, ADMIN_CREATE_CQ = 5, ADMIN_IDENTIFY = 6,
    ADMIN_SET_FEATURES = 9, FEATURE_QUEUE_COUNT = 7,
    IO_FLUSH = 0, IO_WRITE = 1, IO_READ = 2,
    MAX_DEPTH = 64, COMMAND_TICKS = 5 * PIT_TICKS_PER_SECOND,
    SECTORS_PER_PAGE = PAGE_SIZE / BLOCK_SECTOR_SIZE
};

struct command {
    uint8_t opcode, flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t reserved, metadata, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};

struct completion {
    uint32_t result, reserved;
    uint16_t sq_head, sq_id, cid, status;
};

_Static_assert(sizeof(struct command) == 64 && offsetof(struct command, cdw10) == 40, "NVMe SQE");
_Static_assert(sizeof(struct completion) == 16 && offsetof(struct completion, status) == 14, "NVMe CQE");
_Static_assert(PAGE_SIZE == 4096 && MAX_DEPTH * sizeof(struct command) <= PAGE_SIZE, "NVMe page size");

struct queue {
    struct command* sq;
    volatile struct completion* cq;
    unsigned id, tail, head, phase;
    uint16_t cid;
};

// One controller, one namespace and one outstanding command. These pages
// stay pinned for the boot lifetime, even on an unrecoverable device fault.
static struct nvme_pci_device pci;
static struct queue admin, io;
static unsigned depth, stride;
static uint8_t* data;
static uint32_t nsid;
static int volatile_cache, offline, io_lock;
static unsigned timeouts;
static int pending_write;

static uint32_t reg_read(unsigned offset) {
    return *(volatile uint32_t*)(NVME_VIRT_BASE + offset);
}

static void reg_write(unsigned offset, uint32_t value) {
    *(volatile uint32_t*)(NVME_VIRT_BASE + offset) = value;
}

static void reg_address(unsigned offset, const void* ptr) {
    uint64_t address = pmm_physical(ptr);
    reg_write(offset, (uint32_t)address);
    reg_write(offset + 4, address >> 32);
}

static int map_registers(void) {
    uint64_t size = nvme_claim_bar(&pci);
    // Keep MMIO out of RAM and reject addresses outside MAXPHYADDR.
    unsigned bits, max_leaf;
    asm volatile("cpuid" : "=a"(max_leaf) : "a"(0x80000000u) : "rbx", "rcx", "rdx");
    if (max_leaf < 0x80000008u) return -1;
    asm volatile("cpuid" : "=a"(bits) : "a"(0x80000008u) : "rbx", "rcx", "rdx");
    bits &= 255;
    if (bits < 32 || bits > 52 || size < 2 * PAGE_SIZE ||
        pci.bar0 < (uintptr_t)&kernel_end || size > (1ull << bits) ||
        pci.bar0 > (1ull << bits) - size) return -1;

    // Map the register page first. CAP.DSTRD determines the last doorbell.
    unsigned last = 0;
    for (unsigned off = 0; off <= last; off += PAGE_SIZE) {
        uintptr_t phys = pci.bar0 + off;
        if ((phys < (1ull << 47) && vmm_lookup(kernel_page_dir, DIRECT_BASE + phys)) ||
            map_device_page(NVME_VIRT_BASE + off, phys) < 0) return -1;
        if (!off) {
            uint32_t high = reg_read(CAP + 4);
            // Require the NVM command set and support for 4 KiB pages.
            if (!(high & (1u << 5)) || ((high >> 16) & 15)) return -1;
            stride = 4u << (high & 15);
            last = DOORBELLS + 3 * stride;
            if (last + 4 > size) return -1;
        }
    }
    return 0;
}

static int wait_ready(unsigned ready) {
    unsigned start = get_ticks();
    unsigned ticks = ((reg_read(CAP) >> 24) + 1) * (PIT_TICKS_PER_SECOND / 2);
    for (;;) {
        unsigned status = reg_read(CSTS);
        if (status == ~0u || (ready && (status & CSTS_FATAL))) return -1;
        if ((status & CSTS_READY) == ready) return 0;
        if (get_ticks() - start >= ticks) return -1;
        sleep(1000u / PIT_TICKS_PER_SECOND);
    }
}

static void stop_controller(void) {
    offline = 1;
    reg_write(CC, reg_read(CC) & ~CC_ENABLE);
    nvme_bus_master(&pci, 0);
    serial_write("nvme: controller offline\n");
    journal_system("nvme: controller offline");
}

static void init_queue(struct queue* q, unsigned id, uint8_t* pages) {
    q->sq = (void*)pages;
    q->cq = (void*)(pages + PAGE_SIZE);
    q->id = id;
    q->phase = 1;
}

enum result { DONE, FAILED, EXPIRED, FATAL };

static enum result complete(struct queue* q) {
    unsigned start = get_ticks();
    volatile struct completion* c = &q->cq[q->head];
    for (;;) {
        unsigned status = 0;
        unsigned polls = timeouts >= 2 ? 1 : 2048;
        for (unsigned i = 0; i < polls; i++) {
            // The phase bit publishes the rest of the CQE and read data.
            status = __atomic_load_n(&c->status, __ATOMIC_ACQUIRE);
            if ((status & 1) == q->phase) break;
            asm volatile("pause");
        }
        if ((reg_read(CSTS) & (CSTS_READY | CSTS_FATAL)) != CSTS_READY) return FATAL;
        if ((status & 1) == q->phase) {
            if (c->sq_id != q->id || c->cid != q->cid || c->sq_head != q->tail)
                return FATAL;
            if (++q->head == depth) {
                q->head = 0;
                q->phase ^= 1;
            }
            reg_write(DOORBELLS + (2 * q->id + 1) * stride, q->head);
            timeouts = 0;
            return (status & 0x0ffe) ? FAILED : DONE; // SCT and SC
        }
        // One deadline for the request, one for subsequent recovery.
        // Then fail fast until this exact command finally completes.
        if (timeouts >= 2) return EXPIRED;
        unsigned elapsed = get_ticks() - start;
        if (elapsed >= COMMAND_TICKS) {
            timeouts++;
            serial_write("nvme: device wait timed out\n");
            journal_system("nvme: device wait timed out");
            return EXPIRED;
        }
        if (elapsed) sleep(1000u / PIT_TICKS_PER_SECOND);
        else yield();
    }
}

static enum result submit(struct queue* q, struct command cmd) {
    cmd.cid = ++q->cid;
    q->sq[q->tail] = cmd;
    if (++q->tail == depth) q->tail = 0;
    // PCI DMA is cache coherent on x86. Publish data and the entire SQE
    // before the uncached doorbell write.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    reg_write(DOORBELLS + 2 * q->id * stride, q->tail);
    enum result result = complete(q);
    if (result == FATAL) stop_controller();
    return result;
}

static int identify(unsigned cns, unsigned id) {
    memset(data, 0, PAGE_SIZE);
    return submit(&admin, (struct command){
        .opcode = ADMIN_IDENTIFY, .nsid = id, .prp1 = pmm_physical(data), .cdw10 = cns
    }) == DONE;
}

static int supports_entry_size(unsigned sizes, unsigned exponent) {
    return (sizes & 15) <= exponent && (sizes >> 4) >= exponent;
}

// Byte offsets in the 4096-byte Identify Controller and Namespace pages.
enum {
    ID_SQES = 512, ID_CQES = 513, ID_VWC = 525,
    NS_SIZE = 0, NS_CAPACITY = 8, NS_NLBAF = 25, NS_FLBAS = 26, NS_DPS = 29, NS_LBAF = 128
};

static uint64_t identify_disk(void) {
    if (!identify(1, 0) || !supports_entry_size(data[ID_SQES], 6) ||
        !supports_entry_size(data[ID_CQES], 4)) return 0;
    volatile_cache = data[ID_VWC] & 1;
    // The first active namespace need not be NSID 1.
    if (!identify(2, 0)) return 0;
    memcpy(&nsid, data, sizeof(nsid));
    if (!nsid || nsid == ~0u) {
        serial_write("nvme: no active namespace\n");
        return 0;
    }
    if (!identify(0, nsid)) return 0;
    uint64_t size, capacity;
    memcpy(&size, data + NS_SIZE, sizeof(size));
    memcpy(&capacity, data + NS_CAPACITY, sizeof(capacity));
    if (!capacity || capacity > size) return 0;
    unsigned format = (data[NS_FLBAS] & 15) | ((data[NS_FLBAS] >> 1) & 0x30);
    const uint8_t* lbaf = data + NS_LBAF + 4 * format;
    if (format > data[NS_NLBAF] || lbaf[0] || lbaf[1] || lbaf[2] != 9 || (data[NS_DPS] & 7)) {
        serial_write("nvme: unsupported namespace format\n");
        return 0;
    }
    return size;
}

static int create_io_queue(void) {
    // All queue counts and sizes are zero based. Request one pair before
    // creating CQ 1 (polling only) and its associated contiguous SQ 1.
    unsigned spec = ((depth - 1) << 16) | io.id;
    return submit(&admin, (struct command){
               .opcode = ADMIN_SET_FEATURES, .cdw10 = FEATURE_QUEUE_COUNT
           }) == DONE &&
           submit(&admin, (struct command){
               .opcode = ADMIN_CREATE_CQ, .prp1 = pmm_physical((const void*)io.cq),
               .cdw10 = spec, .cdw11 = 1
           }) == DONE &&
           submit(&admin, (struct command){
               .opcode = ADMIN_CREATE_SQ, .prp1 = pmm_physical(io.sq),
               .cdw10 = spec, .cdw11 = (io.id << 16) | 1
           }) == DONE;
}

static int flush(void) {
    return !volatile_cache || submit(&io, (struct command){.opcode = IO_FLUSH, .nsid = nsid}) == DONE;
}

static int recover(void) {
    // No new SQE, buffer reuse or retry until the outstanding DMA is over.
    // Discard late reads. A successful late write still needs its flush.
    enum result result = complete(&io);
    if (result == FATAL) stop_controller();
    if (result != DONE && result != FAILED) return 0;
    int written = pending_write && result == DONE;
    pending_write = 0;
    return !written || flush();
}

static int transfer(uint64_t lba, uint8_t* dst, const uint8_t* src, uint32_t count) {
    uintptr_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags) :: "memory");
    if (!current_task || !(flags & (1ul << 9))) return -1;
    while (__sync_lock_test_and_set(&io_lock, 1)) yield();
    int result = -1;
    if (offline || (timeouts && !recover())) goto out;

    // One page-aligned PRP per command works even at the minimum MDTS.
    // Callers may pass unaligned, virtually mapped or short-lived buffers.
    while (count) {
        unsigned n = count > SECTORS_PER_PAGE ? SECTORS_PER_PAGE : count;
        unsigned bytes = n * BLOCK_SECTOR_SIZE;
        if (src) memcpy(data, src, bytes);
        enum result status = submit(&io, (struct command){
            .opcode = src ? IO_WRITE : IO_READ, .nsid = nsid, .prp1 = pmm_physical(data),
            .cdw10 = (uint32_t)lba, .cdw11 = lba >> 32, .cdw12 = n - 1
        });
        if (status != DONE) {
            pending_write = src && status == EXPIRED;
            goto out;
        }
        if (src) src += bytes;
        else {
            memcpy(dst, data, bytes);
            dst += bytes;
        }
        count -= n;
        lba += n;
    }
    if (!src || flush()) result = 0;
out:
    __sync_lock_release(&io_lock);
    return result;
}

static int read_sectors(uint64_t lba, uint8_t* buffer, uint32_t count) {
    return transfer(lba, buffer, NULL, count);
}

static int write_sectors(uint64_t lba, const uint8_t* buffer, uint32_t count) {
    return transfer(lba, NULL, buffer, count);
}

const struct block_device* nvme_init(void) {
    static struct block_device disk = {
        .name = "nvme", .sector_size = BLOCK_SECTOR_SIZE,
        .read = read_sectors, .write = write_sectors
    };
    if (nvme_probe(&pci) < 0) {
        serial_write("nvme: no controller\n");
        return NULL;
    }
    if (map_registers() < 0) {
        serial_write("nvme: unsupported controller or BAR\n");
        return NULL;
    }
    depth = (reg_read(CAP) & 0xffff) + 1;
    if (depth < 2) return NULL;
    if (depth > MAX_DEPTH) depth = MAX_DEPTH;
    reg_write(CC, reg_read(CC) & ~CC_ENABLE);
    if (wait_ready(0) < 0) return NULL;

    uint8_t* pages = pmm_alloc_pages(5);
    if (!pages) return NULL;
    init_queue(&admin, 0, pages);
    init_queue(&io, 1, pages + 2 * PAGE_SIZE);
    data = pages + 4 * PAGE_SIZE;
    reg_write(INTMS, ~0u);
    reg_write(AQA, ((depth - 1) << 16) | (depth - 1));
    reg_address(ASQ, admin.sq);
    reg_address(ACQ, (const void*)admin.cq);
    nvme_bus_master(&pci, 1);
    // 64-byte commands, 16-byte completions, 4 KiB pages, NVM command set.
    reg_write(CC, (6u << 16) | (4u << 20) | CC_ENABLE);
    if (wait_ready(CSTS_READY) == 0) disk.sector_limit = identify_disk();
    if (!disk.sector_limit || !create_io_queue()) {
        if (!offline) stop_controller();
        return NULL;
    }
    serial_write("nvme: I/O queue ready\n");
    return &disk;
}
