extern char __initial_tls[];
extern void thread_init_tls(void* storage);
extern int main(int argc, char** argv);
extern void exit(int status);

void _start(int argc, char** argv);

void _start(int argc, char** argv) {
    thread_init_tls(__initial_tls);
    int ret = main(argc, argv);
    exit(ret);
}
