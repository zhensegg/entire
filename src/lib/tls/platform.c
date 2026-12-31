#include "lib/lib.h"
#include "lib/heap_owner.h"
#include "lib/syscall_raw.h"
#include "abi/stack.h"
#include <cpuid.h>
#include <time.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include "platform.h"

_Noreturn void abort(void) {
    exit(125);
    __builtin_unreachable();
}

void* memchr(const void* ptr, int c, size_t n) {
    const unsigned char* b = ptr;
    for (size_t i = 0; i < n; i++) if (b[i] == (unsigned char)c) return (void*)(b + i);
    return NULL;
}

char* strstr(const char* s, const char* pattern) {
    size_t n = strlen(pattern);
    if (!n) return (char*)s;
    while (*s) {
        if (!strncmp(s, pattern, n)) return (char*)s;
        s++;
    }
    return NULL;
}

// PSA can keep process-wide state beyond a Spring's lifetime. Pair each
// allocation with an explicit wipe, including on a failed handshake.
struct allocation { size_t bytes; } __attribute__((aligned(16)));

void* tls_calloc(size_t count, size_t size) {
    if (!size || !count || count > (SIZE_MAX - sizeof(struct allocation)) / size) return NULL;
    size_t n = count * size;
    struct allocation* a = heap_alloc_shared(sizeof(*a) + n);
    if (!a) return NULL;
    a->bytes = n;
    return memset(a + 1, 0, n);
}

void tls_free(void* ptr) {
    if (!ptr) return;
    struct allocation* a = (struct allocation*)ptr - 1;
    mbedtls_platform_zeroize(a, sizeof(*a) + a->bytes);
    free(a);
}

// No process-local generator state to duplicate on fork. Require an
// advertised, working random source, including for every later request.
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t* ctx,
                                             uint8_t* out, size_t n, size_t* produced) {
    (void)ctx;
    *produced = 0;
    for (size_t off = 0; off < n;) {
        unsigned long word;
        unsigned char ok;
        for (unsigned attempt = 0; ; attempt++) {
            asm volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
            if (ok) break;
            if (attempt == 9) {
                mbedtls_platform_zeroize(out, off);
                return PSA_ERROR_INSUFFICIENT_ENTROPY;
            }
            asm volatile("pause");
        }
        size_t k = n - off < sizeof(word) ? n - off : sizeof(word);
        memcpy(out + off, &word, k);
        off += k;
    }
    *produced = n;
    return PSA_SUCCESS;
}

mbedtls_ms_time_t mbedtls_ms_time(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

static int days(int year, int month) {
    static const int lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    return lengths[month] + (month == 1 && !(year % 4) && (year % 100 || !(year % 400)));
}

time_t time(time_t* out) {
    int t[6];
    long result = -1;
    if (!raw_syscall1(SYS_TIME_UTC, (uintptr_t)t) &&
        t[0] >= 2020 && t[0] < 2080 && t[1] >= 1 && t[1] <= 12 &&
        t[2] >= 1 && t[2] <= days(t[0], t[1]-1) && (unsigned)t[3] < 24 &&
        (unsigned)t[4] < 60 && (unsigned)t[5] < 60) {
        long d = t[2] - 1;
        for (int year = 1970; year < t[0]; year++) d += 337 + days(year, 1);
        for (int m = 0; m < t[1]-1; m++) d += days(t[0], m);
        result = ((d * 24 + t[3]) * 60 + t[4]) * 60 + t[5];
    }
    if (out) *out = result;
    return result;
}

struct tm* mbedtls_platform_gmtime_r(const time_t* t, struct tm* out) {
    if (*t < 0 || *t > 4102444799L) return NULL;
    int d = *t / 86400, y = 1970, m = 0;
    *out = (struct tm){ .tm_sec = *t % 60, .tm_min = (*t / 60) % 60,
        .tm_hour = (*t / 3600) % 24, .tm_wday = (d + 4) % 7 };
    while (d >= 337 + days(y, 1)) { d -= 337 + days(y, 1); y++; }
    out->tm_yday = d;
    while (d >= days(y, m)) { d -= days(y, m); m++; }
    out->tm_year = y - 1900;
    out->tm_mon = m;
    out->tm_mday = d + 1;
    return out;
}

typedef mbedtls_platform_condition_variable_t condition;
static int lock_init(thread_mutex* m) { m->state = 0; return 0; }
static void lock_destroy(thread_mutex* m) { (void)m; }
static int lock(thread_mutex* m) { thread_mutex_lock(m); return 0; }
static int unlock(thread_mutex* m) { thread_mutex_unlock(m); return 0; }
static int cond_init(condition* c) { *c = 0; return 0; }
static void cond_destroy(condition* c) { (void)c; }
static int signal_one(condition* c) { (*c)++; futex_wake(c, 1); return 0; }
static int signal_all(condition* c) { (*c)++; futex_wake(c, ~0u); return 0; }
static int cond_wait(condition* c, thread_mutex* m) {
    unsigned ticket = *c;
    unlock(m);
    futex_wait(c, ticket, FUTEX_FOREVER);
    return lock(m);
}

int tls_platform_init(void) {
    static thread_mutex init = THREAD_MUTEX_INIT;
    static int state;
    unsigned a,b,c,d;
    __cpuid(1, a,b,c,d);
    unsigned required = bit_RDRND | bit_AES | bit_PCLMUL;
    if ((c & required) != required || time(NULL) < 0) return -1;
    lock(&init);
    if (!state) {
        mbedtls_threading_set_alt(lock_init, lock_destroy, lock, unlock, cond_init,
                                  cond_destroy, signal_one, signal_all, cond_wait);
        state = psa_crypto_init() == PSA_SUCCESS ? 1 : -1;
    }
    unlock(&init);
    return state == 1 ? 0 : -1;
}
