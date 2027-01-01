#include "abi/random.h"
#include "lib/crypto.h"
#include "lib/lib.h"

struct allocation {
    void* base;
    size_t size;
};

void* XMALLOC(size_t size, void* heap, int kind) {
    (void)heap; (void)kind;
    const size_t overhead = sizeof(struct allocation) + 15;
    if (size > (size_t)-1 - overhead) return NULL;
    void* base = malloc(size + overhead);
    if (!base) return NULL;
    uintptr_t aligned = ((uintptr_t)base + overhead) & ~(uintptr_t)15;
    struct allocation* entry = (struct allocation*)aligned - 1;
    entry->base = base;
    entry->size = size;
    return entry + 1;
}

void XFREE(void* ptr, void* heap, int kind) {
    (void)heap; (void)kind;
    if (!ptr) return;
    struct allocation* entry = (struct allocation*)ptr - 1;
    secure_clear(ptr, entry->size);
    free(entry->base);
}

void* XREALLOC(void* ptr, size_t size, void* heap, int kind) {
    if (!size) { XFREE(ptr, heap, kind); return NULL; }
    void* next = XMALLOC(size, heap, kind);
    if (next && ptr) {
        size_t old = ((struct allocation*)ptr - 1)->size;
        memcpy(next, ptr, old < size ? old : size);
        XFREE(ptr, heap, kind);
    }
    return next;
}

int entire_ssh_seed(unsigned char* data, unsigned size) {
    unsigned used = 0;
    while (used < size) {
        unsigned word;
        if (random_word(&word)) {
            secure_clear(data, used);
            return -1;
        }
        unsigned n = size - used;
        if (n > sizeof(word)) n = sizeof(word);
        memcpy(data + used, &word, n);
        used += n;
    }
    return 0;
}
