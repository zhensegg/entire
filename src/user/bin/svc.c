#include "lib/lib.h"

static const char* states[] = {
    [SERVICE_STOPPED] = "stopped", [SERVICE_BLOCKED] = "blocked",
    [SERVICE_STARTING] = "starting", [SERVICE_RUNNING] = "running",
    [SERVICE_STOPPING] = "stopping", [SERVICE_BACKOFF] = "backoff",
    [SERVICE_FAILED] = "failed", [SERVICE_DONE] = "done"
};

static void field(const char* label, unsigned long value) {
    char text[21];
    char* p = text + sizeof(text);
    *--p = 0;
    do {
        *--p = '0' + value % 10;
        value /= 10;
    } while (value);
    print(label);
    print(p);
}

static int show(const char* name) {
    for (unsigned i = 0; ; i++) {
        struct service_info info;
        int n = service_info(i, &info);
        if (n < 0) return 1;
        if (!n) return name != NULL;
        if (name && strcmp(name, info.name)) continue;
        print(info.name);
        print("  ");
        print(states[info.state]);
        field("  pid=", info.pid);
        field("  attempts=", info.attempts);
        field("  failures=", info.failures);
        field(info.status < 0 ? "  exit=-" : "  exit=",
              info.status < 0 ? 0u - (unsigned)info.status : (unsigned)info.status);
        print("\n");
        if (!name) continue;
        struct service_usage* u = &info.usage;
        field("uid=", info.uid);
        field("  processes=", info.members);
        field("  cpu_limit_pct=", u->cpu_percent);
        field("  ticks=", u->cpu_ticks);
        field("  throttles=", u->throttles);
        field("\nmemory_pages=", u->pages);
        field("/", u->page_limit);
        field("  fds=", u->fds);
        field("/", u->fd_limit);
        field("  page_denials=", u->page_denials);
        field("  fd_denials=", u->fd_denials);
        print("\n");
        for (unsigned bits = info.dependencies; bits; bits &= bits - 1) {
            struct service_info dep;
            if (service_info(__builtin_ctz(bits), &dep) != 1) return 1;
            print("requires ");
            print(dep.name);
            print(" (");
            print(states[dep.state]);
            print(")\n");
        }
        return 0;
    }
}

int main(int argc, char** argv) {
    if (geteuid()) {
        print("svc: root required\n");
        return 1;
    }
    int result;
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "list"))) result = show(NULL);
    else if (argc == 3 && !strcmp(argv[1], "status")) result = show(argv[2]);
    else if (argc == 3 && !strcmp(argv[1], "start")) result = service_control(argv[2], SERVICE_START);
    else if (argc == 3 && !strcmp(argv[1], "stop")) result = service_control(argv[2], SERVICE_STOP);
    else if (argc == 3 && !strcmp(argv[1], "restart")) result = service_control(argv[2], SERVICE_RESTART);
    else {
        print("usage: svc list | svc status|start|stop|restart NAME\n");
        return 1;
    }
    if (result) print("svc: manager unavailable or unknown service\n");
    return result != 0;
}
