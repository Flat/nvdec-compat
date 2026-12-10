#include "codec.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

FILE *fixture_open(const char *dir, const char *name)
{
    char *path;
    if (asprintf(&path, "%s/%s", dir, name) < 0)
        return NULL;
    FILE *file = fopen(path, "rb");
    free(path);
    return file;
}

static void detile_plane(uint8_t *dst, const uint8_t *src, unsigned pitch, unsigned height, unsigned tile_width)
{
    for (unsigned y = 0; y < height; ++y) {
        unsigned row = y / 16 * 16 * pitch + y % 16 / 8 * 512 + y % 8 * tile_width;
        for (unsigned x = 0; x < pitch; x += tile_width)
            memcpy(dst + x, src + row + x / 64 * 1024 + x % 64 * 8, tile_width);
        dst += pitch;
    }
}

static void detile_4row_gob(uint8_t *dst, const uint8_t *src, unsigned pitch, unsigned height)
{
    /* A 32-byte half-GOB contains two 16-byte tiles over four rows. */
    for (unsigned y = 0; y < height; ++y) {
        unsigned band = y / 16 * 16 * pitch + y % 16 / 8 * 512;
        unsigned row = y % 8 / 4 * 128 + y % 4 * 16;
        for (unsigned x = 0; x < pitch; x += 16) {
            unsigned column = x / 64 * 1024 + x % 64 / 32 * 256 + x % 32 / 16 * 64;
            memcpy(dst + x, src + band + row + column, 16);
        }
        dst += pitch;
    }
}

static int compare_420(FILE *reference, const void *surface, unsigned bytes_per_sample,
                       bool luma_4row, struct decode_result *result)
{
    unsigned pitch = TEST_WIDTH * bytes_per_sample;
    uint8_t frame[TEST_NV12_BYTES * bytes_per_sample], expected[sizeof frame];
    if (fread(expected, 1, sizeof expected, reference) != sizeof expected)
        return -EIO;
    unsigned ysize = pitch * TEST_HEIGHT;
    if (luma_4row)
        detile_4row_gob(frame, surface, pitch, TEST_HEIGHT);
    else
        detile_plane(frame, surface, pitch, TEST_HEIGHT, 8 * bytes_per_sample);
    const uint8_t *uv = (const uint8_t *)surface + TEST_UV_OFFSET * bytes_per_sample;
    if (luma_4row || bytes_per_sample == 2)
        detile_4row_gob(frame + ysize, uv, pitch, TEST_HEIGHT / 2);
    else
        detile_plane(frame + ysize, uv, pitch, TEST_HEIGHT / 2, 16);
    for (size_t i = 0; i < sizeof frame; ++i) {
        unsigned delta = abs((int)frame[i] - expected[i]);
        result->different += delta != 0;
        if (delta > result->max_delta)
            result->max_delta = delta;
    }
    ++result->frames;
    return 0;
}

int compare_tiled_420(FILE *reference, const void *surface, unsigned bytes_per_sample,
                      struct decode_result *result)
{
    return compare_420(reference, surface, bytes_per_sample, false, result);
}

int compare_tiled_420_4row_gob(FILE *reference, const void *surface, unsigned bytes_per_sample,
                              struct decode_result *result)
{
    return compare_420(reference, surface, bytes_per_sample, true, result);
}

int compare_nv12(FILE *reference, const void *surface, struct decode_result *result)
{
    return compare_tiled_420(reference, surface, 1, result);
}
