#include "lib/lib.h"
#include "lib/crypto.h"
#include "webby.h"

#define QUEUE_UID 65531
#define STATE "/var/queue/state"
#define TEMP "/var/queue/.new"
#define MAGIC "ENTIRE-QUEUE-1\n"
enum { CAPACITY = 64, ID_MAX = 48, DIGEST = 64, PREFIX = sizeof(MAGIC)-1 + DIGEST + 1 };
static char jobs[CAPACITY][ID_MAX + 1];
static char snapshot[PREFIX + CAPACITY * (ID_MAX + 1) + 1];
static unsigned count;
static int unavailable;

static int valid_id(const char* id, unsigned n) {
    if (!n || n > ID_MAX) return 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) return 0;
    }
    return 1;
}

static void digest(char* hex, const char* data, unsigned size) {
    static const char digits[] = "0123456789abcdef";
    unsigned char hash[32];
    SHA256_CTX ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, (const unsigned char*)data, size);
    sha256_final(&ctx, hash);
    for (unsigned i = 0; i < sizeof(hash); i++) {
        hex[2*i] = digits[hash[i] >> 4];
        hex[2*i+1] = digits[hash[i] & 15];
    }
}

static int load_state(void) {
    struct fs_stat st;
    if (stat("/var/queue", &st) || st.uid != QUEUE_UID || st.mode != 0040700) return -1;
    if (stat(STATE, &st) || st.uid != QUEUE_UID || st.mode != 0100600 ||
        st.size < PREFIX || st.size >= sizeof(snapshot)) return -1;
    int fd = open(STATE);
    if (fd < 0) return -1;
    int n = read(fd, snapshot, st.size + 1);
    close(fd);
    if (n != (int)st.size || memcmp(snapshot, MAGIC, sizeof(MAGIC)-1) ||
        snapshot[PREFIX-1] != '\n') return -1;
    char computed[DIGEST];
    digest(computed, snapshot + PREFIX, n - PREFIX);
    if (memcmp(computed, snapshot + sizeof(MAGIC)-1, DIGEST)) return -1;
    for (unsigned pos = PREFIX; pos < (unsigned)n;) {
        const char* end = memchr(snapshot + pos, '\n', n - pos);
        if (!end || count == CAPACITY || !valid_id(snapshot + pos, end - (snapshot + pos))) return -1;
        unsigned length = end - (snapshot + pos);
        for (unsigned i = 0; i < count; i++)
            if (strlen(jobs[i]) == length && !memcmp(jobs[i], snapshot + pos, length)) return -1;
        memcpy(jobs[count], snapshot + pos, length);
        jobs[count++][length] = 0;
        pos += length + 1;
    }
    return 0;
}

static int publish(void) {
    memcpy(snapshot, MAGIC, sizeof(MAGIC)-1);
    unsigned size = PREFIX;
    for (unsigned i = 0; i < count; i++) {
        unsigned n = strlen(jobs[i]);
        memcpy(snapshot + size, jobs[i], n);
        size += n;
        snapshot[size++] = '\n';
    }
    digest(snapshot + sizeof(MAGIC)-1, snapshot + PREFIX, size - PREFIX);
    snapshot[PREFIX-1] = '\n';

    // Reuse the temporary name only after unlinking any previous attempt.
    struct fs_stat st;
    if (!stat(TEMP, &st) && (st.mode != 0100600 || st.uid != QUEUE_UID || unlink(TEMP))) return -1;
    if (create_file(TEMP)) return -1;
    int fd = open(TEMP);
    if (fd < 0) return -1;
    int ok = write(fd, snapshot, size) == (int)size && !fsync(fd);
    if (close(fd) || !ok) return -1;
    // Ext4 commits and checkpoints the namespace update before returning.
    return rename(TEMP, STATE);
}

static void reply(struct WebbyConnection* c, int status, const char* data) {
    static const struct WebbyHeader headers[] = {
        { "Connection", "close" }, { "Content-Type", "text/plain" },
        { "Cache-Control", "no-store" }
    };
    unsigned length = strlen(data);
    if (!WebbyBeginResponse(c, status, length, headers, sizeof(headers)/sizeof(headers[0]))) {
        if (length) WebbyWrite(c, data, length);
        WebbyEndResponse(c);
    }
}

static int dispatch(struct WebbyConnection* c) {
    const char* path = c->request.uri;
    const char* method = c->request.method;
    if (unavailable) {
        reply(c, 503, "queue unavailable\n");
    } else if (!strcmp(path, "/tasks") && !strcmp(method, "GET")) {
        reply(c, count ? 200 : 204, count ? jobs[0] : "");
    } else if (!strncmp(path, "/tasks/", 7) && !c->request.query_params &&
               valid_id(path + 7, strlen(path + 7))) {
        const char* id = path + 7;
        int status = 405;
        if (!strcmp(method, "POST")) {
            for (unsigned i = 0; i < count; i++) {
                if (!strcmp(jobs[i], id)) { reply(c, 200, "already queued\n"); return 0; }
            }
            if (count == CAPACITY) { reply(c, 503, "queue full\n"); return 0; }
            strcpy(jobs[count++], id);
            status = 201;
        } else if (!strcmp(method, "DELETE")) {
            if (!count || strcmp(jobs[0], id)) { reply(c, 409, "queue head changed\n"); return 0; }
            --count;
            memmove(jobs, jobs + 1, count * sizeof(jobs[0]));
            status = 204;
        }
        if (status == 405) reply(c, status, "method not allowed\n");
        else if (publish()) {
            // A failed commit may have reached disk. Never serve mutated RAM
            // as durable state or accept another mutation on this generation.
            unavailable = 1;
            reply(c, 503, "storage error\n");
        } else reply(c, status, status == 201 ? "queued\n" : "");
    } else reply(c, 404, "not found\n");
    return 0;
}

int main(void) {
    if (getuid() != QUEUE_UID || geteuid() != QUEUE_UID || getgid() != QUEUE_UID) return 1;
    umask(0077);
    if (load_state()) {
        print("queued: invalid or unreadable snapshot\n");
        return 2;
    }
    // A rename to the same name is a no-op on Ext4. Refuse to start
    // accepting work on a filesystem without the required operation.
    if (rename(STATE, STATE)) {
        print("queued: journaled rename required\n");
        return 2;
    }
    struct WebbyServerConfig config = {
        .bind_address = "0.0.0.0", .listening_port = 8082, .connection_max = 16,
        .request_buffer_size = 2048, .io_buffer_size = 512, .dispatch = dispatch
    };
    size_t size = WebbyServerMemoryNeeded(&config);
    void* memory = malloc(size + 15);
    if (!memory) return 2;
    void* aligned = (void*)(((uintptr_t)memory + 15) & ~(uintptr_t)15);
    struct WebbyServer* server = WebbyServerInit(&config, aligned, size);
    if (!server) { free(memory); return 2; }
    int ready = service_ready();
    if (!ready) {
        print("queued: ready port=8082\n");
        int draining = 0;
        while (!unavailable) {
            if (!draining && service_stopping()) {
                WebbyServerDrain(server);
                draining = 1;
                print("queued: draining\n");
            }
            if (draining && !WebbyServerDrain(server)) break;
            WebbyServerUpdate(server);
            sleep(10);
        }
        if (draining && !unavailable) print("queued: drained\n");
    }
    WebbyServerShutdown(server);
    free(memory);
    return ready || unavailable;
}
