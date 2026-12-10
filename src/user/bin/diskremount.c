#include "../../lib/lib.h"

#define FILE_BYTES 2048
#define GOOD_BYTES 1024
#define NEIGHBOR_BYTES 4099

static char bytes[NEIGHBOR_BYTES];

static int read_exact(const char* path, unsigned int length) {
    int fd = open(path);
    if (fd < 0) return -1;
    int count = read(fd, bytes, sizeof(bytes));
    close(fd);
    return count == (int)length ? 0 : -1;
}

static int verify(const char* target, const char* size_file, const char* neighbor,
                  const char* probe) {
    if (read_exact(neighbor, NEIGHBOR_BYTES) < 0) return 1;
    for (unsigned int i = 0; i < NEIGHBOR_BYTES; i++) {
        if ((unsigned char)bytes[i] != (i * 13 + (i >> 8)) % 251) return 2;
    }
    if (read_exact(target, FILE_BYTES) < 0) return 3;
    for (unsigned int i = 0; i < FILE_BYTES; i++) {
        if (bytes[i] != (i < GOOD_BYTES ? 'Y' : 'A')) return 4;
    }
    if (read_exact(size_file, 1) < 0) return 5;

    if (create_file(probe) != 0) return 6;
    int fd = open(probe);
    if (fd < 0 || write(fd, "remounted", 9) != 9) return 7;
    close(fd);
    if (read_exact(probe, 9) < 0 || memcmp(bytes, "remounted", 9) != 0) return 8;
    if (unlink(probe) != 0 || open(probe) >= 0) return 9;
    return 0;
}

int main(void) {
    int result = verify("/fault.bin", "/size.bin", "/neighbor.bin", "/probe.bin");
    if (result) return 10 + result;
    print("EXT2_REMOUNT_OK\n");
    result = verify("/fat32/fault.bin", "/fat32/size.bin",
                    "/fat32/neighbor.bin", "/fat32/probe.bin");
    if (result) return 20 + result;
    print("FAT32_REMOUNT_OK\n");
    return 0;
}
