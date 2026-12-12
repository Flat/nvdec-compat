#include "report.h"
#include "rm_profile.h"
#include <assert.h>
#include <class/clc06f.h>
#include <class/clc1b0.h>
#include <class/clc2b0.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <class/clcfb0.h>

int main(void)
{
    struct gpu_info gpu = {
        .arch = { .architecture = NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GB200,
                  .implementation = NV2080_CTRL_MC_ARCH_INFO_IMPLEMENTATION_GB205 },
        .classes = { .numClasses = 3, .classList = {
            HOPPER_USERMODE_A, NVCFB0_VIDEO_DECODER, BLACKWELL_CHANNEL_GPFIFO_B } },
        .engines = { .engineCount = 1, .engineList = { NV2080_ENGINE_TYPE_NVDEC0 } },
    };
    struct rm_profile p = rm_select_profile(&gpu, "615.78.08");
    assert(p.fifo && p.submission == RM_CA6F_TOKEN);
    assert(rm_select_profile(&gpu, "580.196.11").submission == RM_DISCOVERY_ONLY);
    gpu.engines.engineCount = 0;
    assert(!rm_select_profile(&gpu, "615.78.08").fifo);
    gpu.engines.engineCount = 1;
    gpu.classes.numClasses = 2;
    assert(!rm_select_profile(&gpu, "615.78.08").fifo);

    gpu.arch = (NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS){0};
    gpu.classes.classList[0] = PASCAL_CHANNEL_GPFIFO_A;
    gpu.classes.classList[1] = NVC1B0_VIDEO_DECODER;
    p = rm_select_profile(&gpu, "580.196.11");
    assert(p.fifo && p.decoder == NVC1B0_VIDEO_DECODER && p.submission == RM_DISCOVERY_ONLY);
    gpu.classes.classList[2] = NVC2B0_VIDEO_DECODER;
    gpu.classes.numClasses = 3;
    assert(rm_select_profile(&gpu, "580.196.11").decoder == NVC2B0_VIDEO_DECODER);
    gpu.classes.numClasses = 1;
    assert(!rm_select_profile(&gpu, "580.196.11").fifo);
}
