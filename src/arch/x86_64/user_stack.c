#include "user_stack.h"
#include "abi/stack.h"
#include "kernel/uring.h"
#include "kernel/syscall.h"
#include "lib/lib.h"

// Sparse two-level index. Zero depth means unreserved. A slot always has
// at least one guard page and never shares mappings with the native pool.
struct stack_range {
    uint16_t limit, depth;
};

#define RANGES (PAGE_SIZE / sizeof(struct stack_range))
#define LEAVES (PAGE_SIZE / sizeof(struct stack_range*))
#define STRIDE (STACK_MAX_BYTES + PAGE_SIZE)
_Static_assert(PAGE_SIZE == STACK_PAGE_BYTES, "Stack ABI page size");
_Static_assert(LEAVES * RANGES == STACK_MAX_SLOTS, "Stack index capacity");
_Static_assert(USER_STACK_ARENA - STACK_MAX_SLOTS * STRIDE == USER_BRK_LIMIT,
               "Stack arena layout");

static uintptr_t slot_top(uintptr_t slot) {
    return USER_STACK_ARENA - slot * STRIDE;
}

static struct stack_range* lookup(struct process* p, uintptr_t slot) {
    if (!p->stacks || slot >= STACK_MAX_SLOTS) return NULL;
    struct stack_range* leaf = p->stacks[slot / RANGES];
    return leaf ? &leaf[slot % RANGES] : NULL;
}

_Static_assert(sizeof(struct interrupt_frame) == SPRING_TICK_FX, "tick register frame");

// Restrict both the entry point and the capture slot to the fixed ELF
// image. Heap shrink and stack retirement cannot invalidate either one.
int configure_spring_tick(uintptr_t first, uintptr_t end, uintptr_t handler, uintptr_t slot) {
    struct task* t = current_task;
    uintptr_t limit = t->process->heap_start;
    uintptr_t flags = irq_save();
    int result = -1;
    if (first || end || handler || slot) {
        if (first < USER_IMAGE_BASE || first >= end || end > limit ||
            handler < USER_IMAGE_BASE || handler >= limit ||
            (handler >= first && handler < end) ||
            slot < USER_IMAGE_BASE || slot > limit - SPRING_TICK_SLOT_BYTES ||
            (slot & 15)) goto out;
        pte_t entry = vmm_lookup(t->page_dir, handler);
        if ((entry & (PAGE_PRESENT | PAGE_USER | PAGE_NX)) != (PAGE_PRESENT | PAGE_USER) ||
            !prepare_user_write((void*)slot, SPRING_TICK_SLOT_BYTES)) goto out;
    }
    t->tick = (struct spring_tick){first, end, handler, slot};
    result = 0;
out:
    irq_restore(flags);
    return result;
}

// Called with the scheduler lock held, before the native scheduling
// decision. Do not push anything onto a possibly full Spring stack.
// The interrupted Ring 3 code and the trampoline share an address space.
void spring_tick(struct interrupt_frame* frame) {
    const struct spring_tick* tick = &current_task->tick;
    if (!tick->handler || frame->rip < tick->first || frame->rip >= tick->end ||
        frame->rsp < USER_BRK_LIMIT || frame->rsp >= USER_STACK_ARENA) return;
    uintptr_t slot = (USER_STACK_ARENA - 1 - frame->rsp) / STRIDE;
    const struct stack_range* range = lookup(current_task->process, slot);
    if (!range || !range->limit || frame->rsp < slot_top(slot) - range->limit * PAGE_SIZE)
        return;
    // Fork can have installed COW since registration.
    if (!prepare_user_write((void*)tick->slot, sizeof(*frame))) process_exit(139);
    memcpy((void*)tick->slot, frame, sizeof(*frame));
    frame->rdi = tick->slot;
    frame->rip = tick->handler;
    frame->rflags = 0x202;
}

// Address-space destruction handles all mapped frames independently.
void forget_user_stacks(struct process* p) {
    if (!p->stacks) return;
    for (unsigned i = 0; i < LEAVES; i++)
        if (p->stacks[i]) pmm_free_page(p->stacks[i]);
    pmm_free_page(p->stacks);
    p->stacks = NULL;
    p->stack_count = 0;
}

int clone_user_stacks(struct process* child, const struct process* parent) {
    if (!parent->stacks) return 0;
    child->stacks = pmm_alloc_owned(1, current_task->quota);
    if (!child->stacks) return -1;
    for (unsigned i = 0; i < LEAVES; i++) {
        if (!parent->stacks[i]) continue;
        child->stacks[i] = pmm_alloc_owned(1, current_task->quota);
        if (!child->stacks[i]) {
            forget_user_stacks(child);
            return -1;
        }
        memcpy(child->stacks[i], parent->stacks[i], PAGE_SIZE);
    }
    child->stack_count = parent->stack_count;
    return 0;
}

static int commit_page(uintptr_t address) {
    void* page = pmm_alloc_owned(1, current_task->quota);
    if (!page) return -1;
    if (vmm_map_page_ex(current_task->page_dir, address, pmm_physical(page),
                        PAGE_USER | PAGE_WRITE | PAGE_NX) < 0) {
        pmm_free_page(page);
        return -1;
    }
    return 0;
}

uintptr_t user_stack_create(uintptr_t slot, uintptr_t bytes) {
    if (slot >= STACK_MAX_SLOTS || !bytes || bytes > STACK_MAX_BYTES ||
        (bytes & (PAGE_SIZE - 1))) return 0;
    struct process* p = current_task->process;
    uintptr_t flags = irq_save();
    uintptr_t result = 0;
    if (p->exiting) goto out;
    if (!p->stacks) p->stacks = pmm_alloc_owned(1, current_task->quota);
    if (!p->stacks) goto out;
    struct stack_range** leaf = &p->stacks[slot / RANGES];
    int fresh = !*leaf;
    if (fresh) *leaf = pmm_alloc_owned(1, current_task->quota);
    struct stack_range* r = lookup(p, slot);
    if (!r || r->depth || commit_page(slot_top(slot) - PAGE_SIZE) < 0) {
        if (fresh && *leaf) {
            pmm_free_page(*leaf);
            *leaf = NULL;
        }
        if (!p->stack_count) forget_user_stacks(p);
        goto out;
    }
    *r = (struct stack_range){.limit = bytes / PAGE_SIZE, .depth = 1};
    p->stack_count++;
    result = slot_top(slot);
out:
    irq_restore(flags);
    return result;
}

// Called under the scheduler lock on a Ring 3 data fault or on syscall
// entry for a new, untouched frame. Commit the gap down to RSP,
// allowing a push or call to fault just below the pre-instruction RSP.
int user_stack_fault(uintptr_t address, uintptr_t sp) {
    if (address < USER_BRK_LIMIT || address >= USER_STACK_ARENA) return -1;
    uintptr_t slot = (USER_STACK_ARENA - 1 - address) / STRIDE;
    struct stack_range* r = lookup(current_task->process, slot);
    if (!r || !r->depth || !r->limit) return -1;
    uintptr_t top = slot_top(slot);
    uintptr_t bottom = top - r->limit * PAGE_SIZE;
    if (sp < bottom || sp > top || address < bottom || address + 128 < sp ||
        address >= top - r->depth * PAGE_SIZE) return -1;
    uintptr_t low = (address < sp ? address : sp) & ~(PAGE_SIZE - 1ul);
    while (top - r->depth * PAGE_SIZE > low) {
        if (commit_page(top - (r->depth + 1) * PAGE_SIZE) < 0) return -1;
        r->depth++;
    }
    return 0;
}

// Pin before walking page tables. Consecutive reservations always have
// a guard between them, so a valid nonempty buffer fits in one slot.
// Pins survive sleeping syscalls and are dropped on the return path.
int pin_user_stack(uintptr_t address, size_t size) {
    uintptr_t slot = (USER_STACK_ARENA - 1 - address) / STRIDE;
    uintptr_t top = slot_top(slot);
    uintptr_t flags = irq_save();
    struct task* t = current_task;
    struct stack_range* r = lookup(t->process, slot);
    int ok = 0;
    if (!r || !r->limit || address < top - r->depth * PAGE_SIZE ||
        size > top - address) goto done;
    for (unsigned i = 0; i < t->pin_count; i++)
        if (t->stack_pins[i] == top) {
            ok = 1;
            goto done;
        }
    if (t->pin_count < sizeof(t->stack_pins) / sizeof(*t->stack_pins)) {
        t->stack_pins[t->pin_count++] = top;
        ok = 1;
    }
done:
    irq_restore(flags);
    return ok;
}

int user_stack_release(uintptr_t top, uintptr_t keep, uintptr_t sp) {
    if (keep > 1 || top <= USER_BRK_LIMIT || top > USER_STACK_ARENA ||
        (USER_STACK_ARENA - top) % STRIDE) return -1;
    struct process* p = current_task->process;
    uintptr_t flags = irq_save();
    struct stack_range* r = lookup(p, (USER_STACK_ARENA - top) / STRIDE);
    if (!r || !r->depth || !r->limit) goto busy;
    uintptr_t bottom = top - r->limit * PAGE_SIZE;
    if ((sp >= bottom && sp <= top) || stack_in_use(p, bottom, top) ||
        uring_uses_range(bottom, top)) goto busy;

    // A one-page cache trim still checks outstanding references. It
    // must not transiently reject a racing pin when nothing is unmapped.
    if (r->depth == keep) {
        irq_restore(flags);
        return 0;
    }

    // Nonzero depth with zero limit is a closing reservation. Neither a
    // new pin, a fault, a second release nor a create can race teardown.
    // Keep it counted until the final shootdown, even if preempted.
    unsigned limit = r->limit, depth = r->depth;
    r->limit = 0;
    irq_restore(flags);
    while (depth > keep) {
        vmm_free_user_page(current_task->page_dir, top - depth * PAGE_SIZE);
        depth--;
    }
    flags = irq_save();
    r->depth = keep;
    r->limit = keep ? limit : 0;
    if (!keep && !--p->stack_count) forget_user_stacks(p);
    irq_restore(flags);
    return 0;
busy:
    irq_restore(flags);
    return -1;
}
