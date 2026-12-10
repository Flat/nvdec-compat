#ifndef COMPAT_CODEC_H
#define COMPAT_CODEC_H
#include "channel.h"
#include <stdio.h>

enum { TEST_WIDTH = 640, TEST_HEIGHT = 360, TEST_UV_OFFSET = 0x3c000,
       TEST_SURFACE_BYTES = 0x5a000, TEST_NV12_BYTES = TEST_WIDTH * TEST_HEIGHT * 3 / 2 };

struct decode_result {
    unsigned frames;
    unsigned types[4];
    unsigned max_delta;
    uint64_t different;
    const char *step;
};

FILE *fixture_open(const char *dir, const char *name);
int compare_tiled_420(FILE *reference, const void *surface, unsigned bytes_per_sample,
                      struct decode_result *result);
int compare_nv12(FILE *reference, const void *surface, struct decode_result *result);
int mpeg2_test(struct channel *c, const char *dir, const char *sample, const char *reference,
               struct decode_result *result);
int av1_check_plan(const char *dir, unsigned depth);
int av1_test(struct channel *c, const char *dir, unsigned depth, struct decode_result *result);
#endif
