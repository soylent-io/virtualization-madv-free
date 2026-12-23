// Fills MIB of memory with random data for SECONDS; stops early below 14 GiB of free disk.
// usage: squeeze MIB SECONDS
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mount.h>
int main(int c, char **v) {
    if (c != 3)
        return 2;
    size_t n = strtoul(v[1], 0, 10);
    int hold = atoi(v[2]);
    char **p = calloc(n, sizeof *p);
    struct statfs s;
    size_t i;
    for (i = 0; i < n; i++) {
        statfs("/System/Volumes/Data", &s);
        if ((s.f_bavail * (unsigned long long)s.f_bsize >> 30) < 14) {
            puts("disk guard");
            break;
        }
        p[i] = malloc(1 << 20);
        arc4random_buf(p[i], 1 << 20);
    }
    unsigned long sum = 0;
    for (int t = 0; t < hold; t++) {
        sleep(1);
    }
    for (size_t j = 0; j < i; j++)
        sum += p[j][j & 0xfffff];
    printf("squeezed %zu MiB (%lu)\n", i, sum);
}
