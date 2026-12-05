/* Test helper for scripts/test-witnessd.sh: /dev/silicon-witness must refuse
 * lseek (ESPIPE) and still be readable afterwards.
 * SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/dev/silicon-witness";
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open"); return 2; }
    off_t r = lseek(fd, 0, SEEK_END);
    int seek_errno = errno;
    char c;
    ssize_t n = read(fd, &c, 1);
    close(fd);
    if (r != -1 || seek_errno != ESPIPE) { printf("lseek did not fail with ESPIPE\n"); return 1; }
    if (n != 1 || c != '{') { printf("read after lseek failed\n"); return 1; }
    printf("lseek refused with ESPIPE; read still works\n");
    return 0;
}
