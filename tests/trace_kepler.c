/* Exercise R470 ioctl layouts and three independent USERD-backed video
 * channels without a GPU. Addresses in the fake DMA mapping exceed 4 GiB. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/trace/submission.h"
#include "../src/trace/rm_layout.h"

#define EVENT(nr, out, params, length) \
    submission_ioctl(470, nr, (const uint8_t *)(out), sizeof(out), (const uint8_t *)(params), length)

static void map_cpu(unsigned memory, void *ptr, unsigned length, unsigned delta)
{
    uint32_t map[14] = {1, 2, memory, [6] = length, [8] = delta, [12] = 23};
    EVENT(0x4e, map, NULL, 0);
    submission_mmap(23, ptr, length + delta);
}

int main(void)
{
    assert(alloc_layout(32, 470).params_size == 0);
    assert(alloc_layout(32, 580).status == 28);
    assert(alloc_layout(40, 525).status == 36);
    assert(alloc_layout(48, 620).status == 40);
    char path[] = "trace-kepler-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(setenv("RMTRACE_NVDEC", path, 1) == 0);

    uint32_t device[8] = {1, 1, 2, 0x80, [7] = 0xdeadbeef};
    uint32_t instance = 7;
    EVENT(0x2b, device, &instance, sizeof instance);
    uint32_t memory[4096] = {0}, userd[3][1024] = {0};
    map_cpu(3, memory, sizeof memory, 0);
    uint32_t dma[14] = {1, 2, 4, 3, [6] = sizeof memory, [11] = 1};
    EVENT(0x57, dma, NULL, 0);

    const unsigned classes[] = {GK104_MSVLD, GK104_MSPDEC, GF100_MSPPP};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned channel = 10 + i, delta = 0x400 + 0x200 * i;
        uint32_t alloc[10] = {1, 2, channel, 0xa06f, [9] = 0xdeadbeef};
        uint32_t ring[5] = {0, 4, i * 32, 1, 4};
        EVENT(0x2b, alloc, ring, sizeof ring);
        map_cpu(channel, userd[i], 0x200, delta);
        userd[i][(delta + 0x8c) / 4] = i != 2;
        if (i == 1) {
            uint32_t ctrl[8] = {1, channel, 0x906f0101, [6] = 16};
            uint32_t reply[4] = {20 + i, classes[i], classes[i], 0x1e};
            EVENT(0x2a, ctrl, reply, sizeof reply);
        } else {
            uint32_t engine[10] = {1, channel, 20 + i, classes[i], [9] = 0xdeadbeef};
            EVENT(0x2b, engine, NULL, 0);
        }

        /* MSPDEC and MSPPP both write 0x710. Only MSPDEC uses it for setup. */
        uint32_t *pb = memory + 128 + i * 16;
        unsigned n = i ? 5 : 1;
        pb[0] = (1u << 29) | (n << 16) | (i ? 0x700 : 0x400) / 4;
        pb[n] = 0x1000000 + (i + 1) * 16;
        pb[n + 1] = (4u << 29) | (1 << 16) | (0x300 / 4);
        memory[(i + 1) * 1024] = 0xabcd0000 + i;
        memory[i * 8] = (pb - memory) * 4;
        memory[i * 8 + 1] = 1 | ((n + 2) << 10);
    }
    uint32_t unmap[10] = {1, 2, 4, 3, [7] = 1, [8] = 1};
    EVENT(0x58, unmap, NULL, 0); /* Failed unmap leaves the ring visible. */
    submission_snapshot(0);
    userd[2][(0x800 + 0x8c) / 4] = 1;
    submission_after_map(0);
    submission_snapshot(0);
    unmap[8] = 0;
    EVENT(0x58, unmap, NULL, 0);
    submission_snapshot(0);

    char log[32768];
    ssize_t n = read(fd, log, sizeof log - 1);
    close(fd);
    unlink(path);
    assert(n > 0);
    log[n] = 0;
    assert(strstr(log, "source=userd-put rm-instance=7 engine=MSVLD class=0x95b1"));
    assert(strstr(log, "engine=MSPDEC class=0x95b2"));
    assert(strstr(log, "engine=MSPPP class=0x90b3 callback=map"));
    assert(strstr(log, "sizing=MSVLD-window\n    0000: 00 00 cd ab"));
    assert(strstr(log, "sizing=MSPDEC-window\n    0000: 01 00 cd ab"));
    assert(!strstr(log, "picture setup va=0x100003000"));
    assert(!strstr(log, "submission=4"));
    assert(strstr(log, "render=3 channel=0xa GPFIFO va=0x100000000 unavailable"));
}
