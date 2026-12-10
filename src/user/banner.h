#ifndef USER_BANNER_H
#define USER_BANNER_H

#include "../lib/lib.h"

static inline void print_entire_banner(void) {
    print("\033[2J\033[H");
    print("\033[96m"
          " _____       _   _\n"
          "| ____|_ __ | |_(_)_ __ ___\n"
          "|  _| | '_ \\| __| | '__/ _ \\\n"
          "| |___| | | | |_| | | |  __/\n"
          "|_____|_| |_|\\__|_|_|  \\___|\n"
          "\033[0m\n");
}

#endif
