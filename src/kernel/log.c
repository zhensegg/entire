#include "log_store.h"
#include "arch/x86_64/process.h"
#include "drivers/pit/pit.h"
#include "drivers/rtc/rtc.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

// Start flushing well before the queue fills. Leave room for bursts while
// a slow disk commits this or another stream's batch.
#define RECORDS 256u
#define HIGH_WATER 32u
#define PAYLOAD 192u
#define BATCH (LOG_SEGMENT - LOG_HEADER)
#define RETRY_TICKS PIT_TICKS_PER_SECOND

struct record {
    uint64_t ticks;
    unsigned pid, length;
    const char* channel;
    char data[PAYLOAD];
};

struct log_source {
    struct log_info info;
    struct log_store store;
    struct record* queue;
    unsigned head, inflight;
    unsigned long force, reported;
    uint64_t due;
    int retrying;
};

// One producer queue per service. The IRQ lock protects indices, publication
// and snapshots. The single consumer owns inflight records until disk commit.
// Records never retain a user address, task, file or service-owned allocation.
static struct log_source sources[SERVICE_MAX + 1];
static _Atomic unsigned count;
static char bootstamp[32];
static struct fs_context files = { .cwd = "/", .umask = 0077 };
static char batch[BATCH];
static int progress;

static void put(struct log_source* s, const char* channel, unsigned pid,
                const char* data, unsigned length) {
    if (!s || !length) return;
    if (length > PAYLOAD) length = PAYLOAD;
    uintptr_t flags = irq_save();
    if (!s->queue || s->info.queued == RECORDS) {
        s->info.dropped++;
    } else {
        unsigned index = (s->head + s->info.queued) % RECORDS;
        struct record* r = &s->queue[index];
        r->ticks = get_ticks64();
        r->pid = pid;
        r->channel = channel;
        r->length = length;
        memcpy(r->data, data, length);
        if (!s->info.queued++) {
            s->due = r->ticks + 5;
            wakeup_tasks_waiting_for_io(sources);
        } else if (s->info.queued == HIGH_WATER && !s->inflight) {
            s->due = r->ticks;
            wakeup_tasks_waiting_for_io(sources);
        }
    }
    irq_restore(flags);
}

void journal_system(const char* message) {
    // A disk timeout in the writer must not recursively generate disk work.
    if (count && current_task->files != &files)
        put(sources, "kernel", 0, message, strlen(message));
}

void journal_service(struct service_quota* q, int pid, const char* event, int value) {
    if (!q || !q->log) return;
    char text[128];
    int n = sprintf(text, "%s %s %s%u", q->log->info.name, event, value < 0 ? "-" : "",
                    value < 0 ? 0u - (unsigned)value : (unsigned)value);
    put(sources, "manager", pid, text, n);
    put(q->log, "manager", pid, text, n);
}

void journal_output(const struct task* task, int error, const char* data, unsigned length) {
    if (!task->quota || !task->process || !task->quota->log) return;
    for (unsigned offset = 0; offset < length; ) {
        unsigned n = length - offset;
        if (n > PAYLOAD) n = PAYLOAD;
        put(task->quota->log, error ? "stderr" : "stdout", task->process->pid, data + offset, n);
        offset += n;
    }
}

static void init_source(struct log_source* s, const char* name) {
    strcpy(s->info.name, name);
    if (s == sources) strcpy(s->store.base, "/var/log/system");
    else sprintf(s->store.base, "/var/log/svc-%s", name);
    s->queue = kmalloc(RECORDS * sizeof(*s->queue));
    if (!s->queue) s->info.errors++;
}

void journal_register(struct service_quota* q, const char* name) {
    if (!count || count > SERVICE_MAX) return;
    struct log_source* s = &sources[count];
    init_source(s, name);
    uintptr_t flags = irq_save();
    q->log = s;
    count++;
    irq_restore(flags);
}

static char* decimal(char* dst, unsigned long value) {
    char digits[20];
    unsigned n = 0;
    do {
        digits[n++] = '0' + value % 10;
        value /= 10;
    } while (value);
    while (n) *dst++ = digits[--n];
    return dst;
}

// Untrusted service output stays on one physical line. In particular it
// cannot inject a new header, terminal command or apparent manager event.
static unsigned encode(char* line, const struct record* r) {
    char* p = line;
    p += sprintf(p, "boot=%s +", bootstamp);
    p = decimal(p, r->ticks * 1000 / PIT_TICKS_PER_SECOND);
    p += sprintf(p, "ms pid=%u %s ", r->pid, r->channel);
    unsigned n = r->length;
    if (n && r->data[n - 1] == '\n') n--;
    for (unsigned i = 0; i < n; i++) {
        unsigned char c = r->data[i];
        if (c >= ' ' && c <= '~' && c != '\\') *p++ = c;
        else {
            *p++ = '\\';
            *p++ = 'x';
            *p++ = "0123456789abcdef"[c >> 4];
            *p++ = "0123456789abcdef"[c & 15];
        }
    }
    *p++ = '\n';
    return p - line;
}

static void drain(struct log_source* s) {
    uintptr_t flags = irq_save();
    unsigned limit = s->inflight ? s->inflight : s->info.queued;
    s->inflight = limit;
    irq_restore(flags);
    unsigned length = 0, n = 0;
    char line[PAYLOAD * 4 + 144];
    while (n < limit) {
        unsigned len = encode(line, &s->queue[(s->head + n) % RECORDS]);
        if (length + len > BATCH) break;
        memcpy(batch + length, line, len);
        length += len;
        n++;
    }
    int result = log_store_commit(&s->store, batch, length);
    flags = irq_save();
    s->info.damaged = s->store.damaged;
    int warn = result < 0 && !s->retrying;
    s->retrying = result < 0;
    if (result < 0) {
        s->inflight = n;
        s->info.errors++;
        s->due = get_ticks64() + RETRY_TICKS;
    } else {
        s->head = (s->head + n) % RECORDS;
        s->info.queued -= n;
        s->info.written += n;
        s->info.generation = s->store.generation;
        s->inflight = 0;
        s->due = get_ticks64();
        if (s->info.dropped != s->reported) {
            char message[64];
            strcpy(message, "queue overflow dropped=");
            char* end = decimal(message + strlen(message), s->info.dropped - s->reported);
            s->reported = s->info.dropped;
            put(s, "logger", 0, message, end - message);
        }
    }
    wakeup_tasks_waiting_for_io(&progress);
    irq_restore(flags);
    if (warn) serial_write("entire: journal write failed, retrying\n");
}

static void writer(void* arg) {
    (void)arg;
    unsigned cursor = 0;
    for (;;) {
        uintptr_t flags = irq_save();
        uint64_t now = get_ticks64(), next = 0;
        struct log_source* ready = NULL;
        for (unsigned i = 0; i < count; i++) {
            unsigned index = (cursor + i) % count;
            struct log_source* s = &sources[index];
            if (!s->info.queued) continue;
            if (s->due <= now || (!s->inflight && s->force > s->info.written)) {
                ready = s;
                cursor = index + 1;
                break;
            }
            if (!next || s->due < next) next = s->due;
        }
        if (!ready) {
            if (next) sleep_on_io_until(sources, (unsigned)next);
            else sleep_on_io(sources);
        }
        irq_restore(flags);
        if (ready) drain(ready);
    }
}

int journal_info(unsigned index, struct log_info* info) {
    uintptr_t flags = irq_save();
    int result = !count ? -1 : index < count;
    if (result == 1) *info = sources[index].info;
    irq_restore(flags);
    return result;
}

int journal_sync(void) {
    unsigned long target[SERVICE_MAX + 1];
    uintptr_t flags = irq_save();
    unsigned streams = count;
    uint64_t deadline = get_ticks64() + 10 * PIT_TICKS_PER_SECOND;
    for (unsigned i = 0; i < streams; i++) {
        struct log_source* s = &sources[i];
        target[i] = s->force = s->info.written + s->info.queued;
    }
    wakeup_tasks_waiting_for_io(sources);
    int ok = streams != 0;
    for (unsigned i = 0; ok && i < streams; i++) {
        struct log_source* s = &sources[i];
        if (!s->queue) ok = 0;
        while (s->info.written < target[i]) {
            if (current_task->signal || get_ticks64() >= deadline ||
                (s->retrying && s->due > get_ticks64())) {
                ok = 0;
                break;
            }
            sleep_on_io_until(&progress, (unsigned)deadline);
        }
    }
    irq_restore(flags);
    return ok ? 0 : -1;
}

int journal_start(void) {
    struct task* worker = allocate_task(writer, NULL, NULL);
    if (!worker) return -1;
    worker->files = &files;
    init_source(sources, "system");
    int year, month, day, hour, minute, second;
    rtc_getDate(&day, &month, &year);
    rtc_getTimeUTC(&hour, &minute, &second);
    sprintf(bootstamp, "%d-%d-%dT%d:%d:%dZ", year, month, day, hour, minute, second);
    uintptr_t flags = irq_save();
    count = 1;
    enqueue_task(worker);
    irq_restore(flags);
    char text[96];
    sprintf(text, "boot Entire " ENTIRE_VERSION " cpus=%u", cpu_count());
    journal_system(text);
    return sources->queue ? 0 : -1;
}
