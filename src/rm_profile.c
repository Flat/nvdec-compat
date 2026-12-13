#include "rm_profile.h"
#include "report.h"
#include "nvdec_classes.h"
#include <class/clc06f.h>
#include <classes/dma-copy/clc1b5.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <string.h>

/* The exact pairs we have run. New validated driver versions can reuse the
 * same FIFO and decoder classes without adding any codec parameters. */
static const struct {
    NvU32 arch, implementation;
    const char *version;
    NvU32 fifo, decoder;
} verified[] = {
    /* GP106 as reported by MC_GET_ARCH_INFO. */
    { 0x130, 6, "580.196.11", PASCAL_CHANNEL_GPFIFO_A, NVC2B0_VIDEO_DECODER },
    { NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GB200,
      NV2080_CTRL_MC_ARCH_INFO_IMPLEMENTATION_GB205, "615.78.08",
      BLACKWELL_CHANNEL_GPFIFO_B, NVCFB0_VIDEO_DECODER },
};

static bool gpu_has_class(const struct gpu_info *info, NvU32 cls)
{
    for (unsigned i = 0; i < info->classes.numClasses; ++i)
        if (info->classes.classList[i] == cls)
            return true;
    return false;
}

static bool gpu_has_engine(const struct gpu_info *gpu, NvU32 engine)
{
    for (unsigned i = 0; i < gpu->engines.engineCount; ++i)
        if (gpu->engines.engineList[i] == engine)
            return true;
    return false;
}

static bool available(const struct gpu_info *gpu, const struct rm_profile *profile)
{
    if (!gpu_has_class(gpu, profile->fifo) || !gpu_has_class(gpu, profile->decoder) ||
        (profile->usermode && !gpu_has_class(gpu, profile->usermode)))
        return false;
    return gpu_has_engine(gpu, profile->engine);
}

static void configure_decoder(struct rm_profile *profile)
{
    switch (profile->decoder) {
    case NVC2B0_VIDEO_DECODER:
        profile->suite = RM_COMMON_SUITE;
        break;
    case NVCFB0_VIDEO_DECODER:
        profile->suite = RM_FULL_SUITE;
        profile->video = (struct nvdec_config){
            .native_nv12 = 9, .vp9_extension = 6,
            .extra_scratch = true, .vp9_firmware_parser = true,
        };
        break;
    }
}

struct rm_profile rm_select_profile(const struct gpu_info *gpu, const char *version)
{
    struct rm_profile candidate = { .engine = NV2080_ENGINE_TYPE_NVDEC0 };
    for (size_t i = 0; i < sizeof verified / sizeof *verified; ++i) {
        if (gpu->arch.architecture != verified[i].arch ||
            gpu->arch.implementation != verified[i].implementation)
            continue;
        struct rm_profile p = {
            .fifo = verified[i].fifo, .decoder = verified[i].decoder,
            .engine = NV2080_ENGINE_TYPE_NVDEC0,
        };
        if (p.fifo == BLACKWELL_CHANNEL_GPFIFO_B)
            p.usermode = HOPPER_USERMODE_A;
        if (!available(gpu, &p))
            continue;
        if (!strcmp(version, verified[i].version)) {
            configure_decoder(&p);
            if (p.fifo == PASCAL_CHANNEL_GPFIFO_A && gpu_has_class(gpu, PASCAL_DMA_COPY_B) &&
                gpu_has_engine(gpu, NV2080_ENGINE_TYPE_COPY0))
                p.copy_class = PASCAL_DMA_COPY_B;
            return p;
        }
        candidate = p;
    }

    /* Discovery only. A matching class list alone never enables submission. */
    if (!candidate.fifo && gpu_has_class(gpu, PASCAL_CHANNEL_GPFIFO_A)) {
        candidate.fifo = PASCAL_CHANNEL_GPFIFO_A;
        for (size_t i = 0; i < sizeof vdpau_580_decoders / sizeof *vdpau_580_decoders; ++i) {
            candidate.decoder = vdpau_580_decoders[i];
            if (available(gpu, &candidate))
                return candidate;
        }
        return (struct rm_profile){0};
    }
    return candidate.fifo ? candidate : (struct rm_profile){0};
}
