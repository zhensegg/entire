#include "user_stack.h"
#include "abi/stack.h"
#include "kernel/uring.h"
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
    child->stacks = pmm_alloc_page();
    if (!child->stacks) return -1;
    for (unsigned i = 0; i < LEAVES; i++) {
        if (!parent->stacks[i]) continue;
        child->stacks[i] = pmm_alloc_page();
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
    void* page = pmm_alloc_page();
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
    // Stage 2 has one native caller. No suspended sibling syscall may
    // retain a validated pointer across a release.
    if (p->threads || p->exiting) goto out;
    if (!p->stacks) p->stacks = pmm_alloc_page();
    if (!p->stacks) goto out;
    struct stack_range** leaf = &p->stacks[slot / RANGES];
    int fresh = !*leaf;
    if (fresh) *leaf = pmm_alloc_page();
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
    if (!r || !r->depth) return -1;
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

int user_stack_release(uintptr_t top, uintptr_t keep, uintptr_t sp) {
    if (keep > 1 || top <= USER_BRK_LIMIT || top > USER_STACK_ARENA ||
        (USER_STACK_ARENA - top) % STRIDE) return -1;
    struct process* p = current_task->process;
    struct stack_range* r = lookup(p, (USER_STACK_ARENA - top) / STRIDE);
    if (!r || !r->depth) return -1;
    uintptr_t bottom = top - r->limit * PAGE_SIZE;
    uintptr_t tls = current_task->fs_base;
    if ((sp >= bottom && sp <= top) || (tls >= bottom && tls < top) ||
        uring_uses_range(bottom, top)) return -1;

    // The only issuer is this thread. Once the range is idle, no new
    // operation can acquire it during the preemptible page teardown.
    while (r->depth > keep) {
        vmm_free_user_page(current_task->page_dir, top - r->depth * PAGE_SIZE);
        r->depth--;
    }
    if (!keep && !--p->stack_count) forget_user_stacks(p);
    return 0;
}
