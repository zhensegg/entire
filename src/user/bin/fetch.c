#include "../../lib/lib.h"
#include "../../lib/pwd.h"

static const char* const flower[] = {
    "     _     ",
    "   _( )_   ",
    "  (_(o)_)  ",
    "    (_)    ",
    "     | /   ",
    "  \\  |/    ",
    "   \\ |     ",
    "     |     ",
    "    _|_    ",
};

static void row(unsigned int index, const char* label) {
    print("\033[97m");
    print(flower[index]);
    print("\033[0m  \033[96m");
    print(label);
    print("\033[0m");
}

static void number(unsigned int value) {
    char text[11];
    char* digit = text + sizeof(text) - 1;
    *digit = '\0';
    do {
        *--digit = '0' + value % 10;
        value /= 10;
    } while (value);
    print(digit);
}

static void cpu_id(unsigned int leaf, unsigned int id[4]) {
    asm volatile("cpuid" : "=a"(id[0]), "=b"(id[1]), "=c"(id[2]), "=d"(id[3])
                 : "a"(leaf), "c"(0));
}

static void cpu_name(char name[49]) {
    unsigned int id[4];
    cpu_id(0x80000000u, id);
    if (id[0] >= 0x80000004u) {
        for (unsigned int i = 0; i < 3; i++) {
            cpu_id(0x80000002u + i, id);
            memcpy(name + i * sizeof(id), id, sizeof(id));
        }
        name[48] = '\0';
    } else {
        cpu_id(0, id);
        memcpy(name, &id[1], 4);
        memcpy(name + 4, &id[3], 4);
        memcpy(name + 8, &id[2], 4);
        name[12] = '\0';
    }
}

int main(void) {
    struct system_info info;
    if (get_system_info(&info) < 0) {
        print("fetch: system information unavailable\n");
        return 1;
    }

    struct passwd user;
    char cpu[49];
    cpu_name(cpu);
    const char* model = cpu;
    while (*model == ' ') model++;
    print("\n");
    row(0, getpwuid(getuid(), &user) == 0 ? user.pw_name : "user");
    print("@entire\n");
    row(1, "OS: ");
#ifdef __x86_64__
    print("Zhensegg Entire (x86_64)\n");
#else
    print("Zhensegg Entire (i686)\n");
#endif
    row(2, "Kernel: ");
    print("Entire " ENTIRE_VERSION "\n");
    row(3, "Uptime: ");
    if (info.uptime_seconds >= 3600) {
        number(info.uptime_seconds / 3600);
        print("h ");
    }
    number(info.uptime_seconds / 60 % 60);
    print("m ");
    number(info.uptime_seconds % 60);
    print("s\n");
    row(4, "Shell: ");
    print("Entire shell\n");
    row(5, "Terminal: ");
    print(info.framebuffer ? "Framebuffer console\n" : "VGA text console\n");
    row(6, "Display: ");
    number(info.display_width);
    print("x");
    number(info.display_height);
    print(info.framebuffer ? " px\n" : " cells\n");
    row(7, "CPU: ");
    print(model);
    print("\n");
    row(8, "Memory: ");
    number(info.memory_used_kib / 1024);
    print(" MiB / ");
    number(info.memory_total_kib / 1024);
    print(" MiB\n\n");
    print("             \033[90m##\033[91m##\033[92m##\033[93m##"
          "\033[94m##\033[95m##\033[96m##\033[97m##\033[0m\n\n");
    return 0;
}
