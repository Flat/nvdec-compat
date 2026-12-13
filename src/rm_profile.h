#ifndef COMPAT_RM_PROFILE_H
#define COMPAT_RM_PROFILE_H

#include "rm.h"

struct gpu_info;

/* Validated direct paths, independent of the hardware capability bits. */
enum rm_suite {
    RM_NO_CODECS = 0,
    RM_TEST_MPEG12 = 1u << 0,
    RM_TEST_H264 = 1u << 1,
    RM_TEST_HEVC = 1u << 2,
    RM_TEST_VP9_8 = 1u << 3,
    RM_TEST_VC1 = 1u << 4,
    RM_TEST_MPEG4 = 1u << 5,
    RM_TEST_VP9_HIGH = 1u << 6,
    RM_TEST_VP8 = 1u << 7,
    RM_TEST_AV1 = 1u << 8,
    RM_COMMON_SUITE = RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_HEVC | RM_TEST_VP9_8 |
                      RM_TEST_VC1 | RM_TEST_MPEG4,
    RM_FULL_SUITE = RM_COMMON_SUITE | RM_TEST_VP9_HIGH | RM_TEST_VP8 | RM_TEST_AV1,
};

/* Only the observed differences in HEVC and VP9 picture submission. */
struct nvdec_config {
    uint8_t native_nv12; /* HEVC reserved6 and VP9 reserved5 */
    uint8_t vp9_extension;
    bool extra_scratch; /* SET_INTRA_TOP_BUF_OFFSET and method 0x4dc */
    bool vp9_firmware_parser;
};

struct rm_profile {
    NvU32 fifo, usermode, decoder, engine, copy_class;
    struct nvdec_config video;
    enum rm_suite suite;
};

struct rm_profile rm_select_profile(const struct gpu_info *gpu, const char *version);
#endif
