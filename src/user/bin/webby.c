#include "lib/lib.h"
#include "webby.h"

static int dispatch(struct WebbyConnection* conn) {
    static const struct WebbyHeader headers[] = {
        { "Content-Type", "text/plain; charset=utf-8" },
        { "Connection", "close" },
        { "Allow", "GET, HEAD" }
    };
    const char* method = conn->request.method;
    const char* path = conn->request.uri;
    int head = !strcmp(method, "HEAD");
    int status = 200;
    const char* body;
    if (!head && strcmp(method, "GET")) {
        status = 405;
        body = "method not allowed\n";
    } else if (!strcmp(path, "/")) {
        body = "Webby on Zhensegg Entire\n";
    } else if (!strcmp(path, "/health")) {
        body = "ok\n";
    } else {
        status = 404;
        body = "not found\n";
    }
    int length = strlen(body);
    if (!WebbyBeginResponse(conn, status, length, headers, sizeof(headers)/sizeof(headers[0]))) {
        if (!head) WebbyWrite(conn, body, length);
        WebbyEndResponse(conn);
    }
    return 0;
}

int main(void) {
    unsigned uid = getuid();
    if (!service_identity(uid) || uid != (unsigned)geteuid() || uid != (unsigned)getgid())
        return 1;
    struct WebbyServerConfig config = {
        .bind_address = "0.0.0.0",
        .listening_port = 8081,
        .connection_max = 24,
        .request_buffer_size = 4096,
        .io_buffer_size = 1024,
        .dispatch = dispatch
    };
    size_t size = WebbyServerMemoryNeeded(&config);
    // Keep ownership of the original allocation while meeting Webby's alignment.
    void* memory = malloc(size + 15);
    if (!memory) return 2;
    void* aligned = (void*)(((uintptr_t)memory + 15) & ~(uintptr_t)15);
    struct WebbyServer* server = WebbyServerInit(&config, aligned, size);
    if (!server) { free(memory); return 2; }
    int ready = service_ready();
    if (!ready) {
        print("webby: ready port=8081\n");
        int draining = 0;
        for (;;) {
            if (!draining && service_stopping()) {
                WebbyServerDrain(server);
                draining = 1;
                print("webby: draining\n");
            }
            if (draining && !WebbyServerDrain(server)) break;
            WebbyServerUpdate(server);
            sleep(10);
        }
        print("webby: drained\n");
    }
    WebbyServerShutdown(server);
    free(memory);
    return ready != 0;
}
