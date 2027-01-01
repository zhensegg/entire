#include "lib/lib.h"

int main(int argc, char** argv) {
    if (argc != 3) {
        print("usage: mv SOURCE DESTINATION\n");
        return 1;
    }
    if (rename(argv[1], argv[2])) {
        print("mv: rename failed\n");
        return 1;
    }
    return 0;
}
