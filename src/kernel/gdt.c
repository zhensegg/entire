#include "gdt.h"
#include "../memory/memory.h"
#include "../memory/paging.h"
#include "../drivers/serial/serial.h"

extern void gdt_flush(unsigned int);
extern void tss_flush(void);
extern void load_double_fault_gate(unsigned int selector);

static struct gdt_entry gdt[7];
static struct gdt_ptr gdt_p;
static struct tss_entry tss;
static struct tss_entry double_fault_tss;
static unsigned char double_fault_stack[PAGE_SIZE] __attribute__((aligned(16)));

static void gdt_set_gate(int num, unsigned int base, unsigned int limit, unsigned char access, unsigned char gran) {
    gdt[num].base_low    = (base & 0xFFFF);
    gdt[num].base_middle = (base >> 16) & 0xFF;
    gdt[num].base_high   = (base >> 24) & 0xFF;

    gdt[num].limit_low   = (limit & 0xFFFF);
    gdt[num].granularity = (limit >> 16) & 0x0F;

    gdt[num].granularity |= gran & 0xF0;
    gdt[num].access      = access;
}

static void write_tss(int num, unsigned short ss0, unsigned int esp0) {
    unsigned int base = (unsigned int)&tss;
    unsigned int limit = sizeof(tss) - 1;

    gdt_set_gate(num, base, limit, 0x89, 0x00);


    unsigned char* ptr = (unsigned char*)&tss;
    for(unsigned int i = 0; i < sizeof(tss); i++) {
        ptr[i] = 0;
    }

    tss.ss0  = ss0;
    tss.esp0 = esp0;
    tss.cs   = 0x0B; // User code segment with RPL 3.
    tss.ss = tss.ds = tss.es = tss.fs = tss.gs = 0x13; // User data segment with RPL 3.
    tss.iomap_base = sizeof(tss);
}

void gdt_init(void) {
    gdt_p.limit = sizeof(gdt) - 1;
    gdt_p.base  = (unsigned int)&gdt;

    gdt_set_gate(0, 0, 0, 0, 0);
    gdt_set_gate(1, 0, 0xFFFFFFFF, 0x9A, 0xCF);
    gdt_set_gate(2, 0, 0xFFFFFFFF, 0x92, 0xCF);
    gdt_set_gate(3, 0, 0xFFFFFFFF, 0xFA, 0xCF);
    gdt_set_gate(4, 0, 0xFFFFFFFF, 0xF2, 0xCF);
    
    write_tss(5, 0x10, 0x0);

    gdt_flush((unsigned int)&gdt_p);
    tss_flush();
}

static void double_fault_handler(void) {
    serial_write("PANIC: Double fault on emergency stack\n");
    for (;;) asm volatile("cli; hlt");
}

void gdt_install_double_fault_handler(unsigned int kernel_cr3) {
    // Delivery on the interrupted stack can fault again if it hit its guard.
    // A task gate switches both stacks and CR3 before calling the handler.
    double_fault_tss.cr3 = kernel_cr3;
    double_fault_tss.eip = (unsigned int)double_fault_handler;
    double_fault_tss.eflags = 2;
    double_fault_tss.esp = (unsigned int)(double_fault_stack + sizeof(double_fault_stack));
    double_fault_tss.cs = GDT_KERNEL_CODE;
    double_fault_tss.ss = double_fault_tss.ds = double_fault_tss.es =
        double_fault_tss.fs = double_fault_tss.gs = GDT_KERNEL_DATA;
    double_fault_tss.iomap_base = sizeof(double_fault_tss);
    gdt_set_gate(6, (unsigned int)&double_fault_tss, sizeof(double_fault_tss) - 1, 0x89, 0);
    load_double_fault_gate(6 << 3);
}

void set_kernel_stack(unsigned int stack) {
    tss.esp0 = stack;
}
