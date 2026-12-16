/* gpuheat: logs which parts of the card's memory were touched, from the GPU's own access bits
 * (MMU_VIDMEM_ACCESS_BIT_BUFFER 0xc763, ctrlc763.h; GA102 and later). Read-only: it moves nothing.
 * Build: gcc -O2 -Wall -o gpuheat gpuheat.c
 * Usage: gpuheat [interval ms, default 1000] [seconds, default until SIGINT or SIGTERM]
 * First line: "gpuheat piece <bytes per bit> bits <bits given> first <bit>". Then one line per read:
 *   t <CLOCK_MONOTONIC ms> us <read time> touched <bits set> <hex, 4 bits per digit, lowest address first, from bit 0>
 * A read returns what was touched since the one before it (NVC763_CTRL_VIDMEM_ACCESS_BIT_BUFFER_OP_CURRENT). */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

typedef struct { uint32_t root, parent, obj, cls; uint64_t params __attribute__((aligned(8))); uint32_t psz, status; } nvos21;
typedef struct { uint32_t client, obj, cmd, flags; uint64_t params __attribute__((aligned(8))); uint32_t psz, status; } nvos54;
typedef struct { uint8_t dirty; uint32_t gran; uint64_t mask[64]; uint32_t entries, space; } alloc_t;
typedef struct { uint8_t meta; uint32_t op; uint64_t bits[64], gpc; uint32_t hub; uint16_t hsce; uint8_t link; } dump_t;
_Static_assert(sizeof(alloc_t) == 528 && sizeof(dump_t) == 536, "ctrlc763.h / nvos.h layout");

static int fd;
static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }
static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ull + t.tv_nsec / 1000; }

static uint32_t alloc(uint32_t root, uint32_t parent, uint32_t *h, uint32_t cls, void *p, uint32_t sz) {
    nvos21 a = {root, parent, *h, cls, (uint64_t)(uintptr_t)p, sz, 0};
    if (ioctl(fd, _IOWR('F', 0x2b, nvos21), &a) < 0) return ~0u;
    *h = a.obj;
    return a.status;
}

int main(int argc, char **argv) {
    long ms = argc > 1 ? atol(argv[1]) : 1000, secs = argc > 2 ? atol(argv[2]) : 0;
    if (ms < 10) { fprintf(stderr, "gpuheat: the interval must be at least 10 ms\n"); return 2; }
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL);
    int gpu = open("/dev/nvidia0", O_RDWR | O_CLOEXEC);
    fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (gpu < 0 || fd < 0) { perror("gpuheat: open"); return 1; }
    uint32_t c = 0, dev = 0xcaf00001, sub = 0xcaf00002, heat = 0xcaf00003, dp[14] = {0}, sp = 0, st;
    alloc_t a; memset(&a, 0, sizeof a);
    if ((st = alloc(0, 0, &c, 0x41, NULL, 0)) || (st = alloc(c, c, &dev, 0x80, dp, sizeof dp)) || (st = alloc(c, dev, &sub, 0x2080, &sp, 4)) ||
        (st = alloc(c, sub, &heat, 0xc763, &a, sizeof a))) {
        fprintf(stderr, "gpuheat: the driver refused, status %x\n", st);
        return 1;
    }
    int given = 0, first = -1, last = 0;
    for (int i = 0; i < 4096; i++) if (a.mask[i / 64] >> (i % 64) & 1) { given++; last = i; if (first < 0) first = i; }
    printf("gpuheat piece %llu bits %d first %d\n", 65536ull << a.gran, given, first);
    uint64_t end = secs ? now_us() + secs * 1000000ull : ~0ull, next = now_us();
    while (!stop && now_us() < end) {
        dump_t d; memset(&d, 0, sizeof d); d.op = 2;
        nvos54 ctl = {c, heat, 0xc7630103, 0, (uint64_t)(uintptr_t)&d, sizeof d, 0};
        uint64_t t0 = now_us();
        if (ioctl(fd, _IOWR('F', 0x2a, nvos54), &ctl) < 0 || ctl.status) { fprintf(stderr, "gpuheat: read failed, status %x\n", ctl.status); return 1; }
        uint64_t t1 = now_us();
        int n = 0;
        for (int i = 0; i < 64; i++) n += __builtin_popcountll(d.bits[i]);
        printf("t %llu us %llu touched %d ", (unsigned long long)(t1 / 1000), (unsigned long long)(t1 - t0), n);
        for (int i = 0; i <= last; i += 4) putchar("0123456789abcdef"[d.bits[i / 64] >> (i % 64) & 15]);
        putchar('\n'); fflush(stdout);
        next += ms * 1000ull;
        int64_t left = (int64_t)(next - now_us());
        if (left > 0) usleep(left); else next = now_us();
    }
    return 0;
}
