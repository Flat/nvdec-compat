#include "rm_profile.h"
#include "report.h"
#include "nvdec_classes.h"
#include <class/clc06f.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <string.h>

static const struct rm_profile blackwell = {
    .fifo = BLACKWELL_CHANNEL_GPFIFO_B, .usermode = HOPPER_USERMODE_A,
    .decoder = NVCFB0_VIDEO_DECODER, .engine = NV2080_ENGINE_TYPE_NVDEC0,
    .submission = RM_CA6F_TOKEN,
};

static bool gpu_has_class(const struct gpu_info *info, NvU32 cls)
{
    for (unsigned i = 0; i < info->classes.numClasses; ++i)
        if (info->classes.classList[i] == cls)
            return true;
    return false;
}

static bool available(const struct gpu_info *gpu, const struct rm_profile *profile)
{
    if (!gpu_has_class(gpu, profile->fifo) || !gpu_has_class(gpu, profile->decoder) ||
        (profile->usermode && !gpu_has_class(gpu, profile->usermode)))
        return false;
    for (unsigned i = 0; i < gpu->engines.engineCount; ++i)
        if (gpu->engines.engineList[i] == profile->engine)
            return true;
    return false;
}

struct rm_profile rm_select_profile(const struct gpu_info *gpu, const char *version)
{
    if (gpu->arch.architecture == NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GB200 &&
        gpu->arch.implementation == NV2080_CTRL_MC_ARCH_INFO_IMPLEMENTATION_GB205 &&
        available(gpu, &blackwell)) {
        struct rm_profile profile = blackwell;
        if (strcmp(version, "615.78.08"))
            profile.submission = RM_DISCOVERY_ONLY;
        return profile;
    }

    if (gpu_has_class(gpu, PASCAL_CHANNEL_GPFIFO_A)) {
        struct rm_profile candidate = {
            .fifo = PASCAL_CHANNEL_GPFIFO_A, .engine = NV2080_ENGINE_TYPE_NVDEC0,
            .submission = RM_DISCOVERY_ONLY,
        };
        for (unsigned i = 0; i < sizeof vdpau_580_decoders / sizeof *vdpau_580_decoders; ++i) {
            candidate.decoder = vdpau_580_decoders[i];
            if (available(gpu, &candidate))
                return candidate;
        }
    }
    return (struct rm_profile){0};
}
