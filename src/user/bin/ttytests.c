#include "../../lib/lib.h"
#include "../../lib/process.h"
#include "entire/springtrap.h"

static int input_ok;

static void spring_input(void* arg) {
    int tty = *(int*)arg;
    char line[8];
    int n = read(tty, line, sizeof(line));
    input_ok = n == 2 && line[0] == 's' && line[1] == '\n';
}

static void spring_ready(void* arg) {
    struct st_stats stats;
    int tty = *(int*)arg;
    if (st_stats(&stats) || stats.io_waiting != 1 || write(tty, ">", 1) != 1) exit(1);
    print("TTYTEST_SPRING_READY\n");
}

static void denied(void* arg) {
    char c;
    input_ok = read(*(int*)arg, &c, 1) == -1;
}


static int has_state(int pid, process_state_t state) {
    struct process_info tasks[32];
    int count = get_processes(tasks, 32);
    for (int i = 0; i < count; i++) {
        if (tasks[i].id == (unsigned int)pid && tasks[i].state == state) return 1;
    }
    return 0;
}

static int await_state(int pid, process_state_t state) {
    for (int i = 0; i < 300; i++) {
        if (has_state(pid, state)) return 1;
        sleep(10);
    }
    return 0;
}

static void read_tty(void) {
    int tty = open("/dev/tty0");
    char byte;
    if (tty < 0 || read(tty, &byte, 1) != 1) exit(1);
    exit(byte == 'x' ? 0 : 2);
}

static int test_shell_pipeline(void) {
    int input[2];
    if (pipe(input) < 0) return 0;
    int shell = fork_foreground();
    if (shell == 0) {
        close(input[1]);
        if (dup2(input[0], 0) < 0) exit(1);
        close(input[0]);
        int sink = open("/dev/null");
        if (sink < 0 || dup2(sink, 1) < 0) exit(1);
        close(sink);
        exec("/bin/shell.elf", "shell");
        exit(1);
    }

    close(input[0]);
    const char script[] = "sleep 60000 | cat\necho resumed > /t_ctrl_c\nexit\n";
    int sent = shell > 0 && write(input[1], script, sizeof(script) - 1) == sizeof(script) - 1;
    close(input[1]);
    if (!sent) return 0;
    for (int attempt = 0; attempt < 300; attempt++) {
        struct process_info tasks[32];
        int count = get_processes(tasks, 32);
        int sleeper = 0, reader = 0;
        for (int i = 0; i < count; i++) {
            if (tasks[i].state != TASK_SLEEPING) continue;
            if (strcmp(tasks[i].name, "/bin/sleep.elf") == 0) sleeper = 1;
            if (strcmp(tasks[i].name, "/bin/cat.elf") == 0) reader = 1;
        }
        if (sleeper && reader) {
            print("TTYTEST_PIPELINE_READY\n");
            if (!await_state(shell, TASK_ZOMBIE) || wait(shell) != 0) return 0;
            int fd = open("/t_ctrl_c");
            char result[8];
            int resumed = fd >= 0 && read(fd, result, sizeof(result)) == sizeof(result) &&
                          memcmp(result, "resumed\n", sizeof(result)) == 0;
            if (fd >= 0) close(fd);
            return resumed;
        }
        sleep(10);
    }
    return 0;
}

int main(void) {
    int background = fork();
    if (background == 0) {
        int tty = open("/dev/tty0");
        char byte;
        if (tty < 0 || read(tty, &byte, 1) >= 0 || st_init(1) ||
            !st_spawn(denied, &tty) || st_run() || st_shutdown()) exit(1);
        exit(input_ok ? 0 : 1);
    }
    if (background < 0 || !await_state(background, TASK_ZOMBIE) || wait(background) != 0) {
        print("TTYTEST_FAIL background process could read console input\n");
        return 1;
    }
    background = fork();
    if (background == 0) {
        sleep(60000);
        exit(3);
    }

    int sleeper = fork_foreground();
    if (sleeper == 0) {
        sleep(60000);
        exit(3);
    }

    int reader = fork_foreground();
    if (reader == 0) read_tty();

    if (background < 0 || sleeper < 0 || reader < 0 ||
        !await_state(background, TASK_SLEEPING) || !await_state(sleeper, TASK_SLEEPING) ||
        !await_state(reader, TASK_SLEEPING)) {
        print("TTYTEST_FAIL tasks did not block\n");
        return 1;
    }
    print("TTYTEST_FOREGROUND_READY\n");
    if (!await_state(sleeper, TASK_ZOMBIE) || !await_state(reader, TASK_ZOMBIE) ||
        wait(sleeper) != 130 || wait(reader) != 130 || !has_state(background, TASK_SLEEPING)) {
        print("TTYTEST_FAIL Ctrl+C reached the wrong tasks\n");
        return 1;
    }

    print("TTYTEST_IDLE_READY\n");
    // Ctrl+C at the idle console must leave background work alive.
    int tty = open("/dev/tty0");
    char byte;
    if (tty < 0 || read(tty, &byte, 1) != 1 || byte != 'x' ||
        !has_state(background, TASK_SLEEPING) || kill(background, 9) < 0 ||
        wait(background) != 137) {
        print("TTYTEST_FAIL idle console interrupted a background job\n");
        return 1;
    }
    if (st_init(1) || !st_spawn(spring_input, &tty) || !st_spawn(spring_ready, &tty) ||
        st_run() || !input_ok || st_shutdown()) {
        print("TTYTEST_FAIL Spring terminal I/O\n");
        return 1;
    }
    close(tty);
    if (!test_shell_pipeline()) {
        print("TTYTEST_FAIL shell did not resume after interrupting its pipeline\n");
        return 1;
    }
    print("TTYTEST_OK\n");
    return 0;
}
