#include "report.h"
#include "rm_profile.h"
#include "rm_channel_580.h"
#include <assert.h>
#include <class/clc06f.h>
#include <classes/dma-copy/clc1b5.h>
#include <class/clc1b0.h>
#include <class/clc2b0.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <class/clcfb0.h>

static void check_channel_layouts(void)
{
    /* Exercise both USERD ownership modes on both ABIs, even though the
     * two live machines only cover one combination each. */
    for (unsigned i = 0; i < 2; ++i) {
        NvHandle userd = i ? 0x42 : 0;
        NvU64 ring = 0x123456000ULL;
        union rm_channel_params params = {0};
        struct rm_channel_580 *old = rm_channel_init(&params, 580, 7, 8, ring, 64, userd, 0x13);
        assert(old->hObjectError == 7 && old->hObjectBuffer == 8);
        assert(old->gpFifoOffset == ring && old->gpFifoEntries == 64);
        assert(old->hUserdMemory[0] == userd && old->engineType == 0x13);
        NV_CHANNEL_ALLOC_PARAMS *cur = rm_channel_init(&params, 615, 7, 8, ring, 64, userd, 0x13);
        assert(cur->hObjectError == 7 && cur->hObjectBuffer == 8);
        assert(cur->gpFifoOffset == ring && cur->gpFifoEntries == 64);
        assert(cur->hUserdMemory[0] == userd && cur->engineType == 0x13);
        assert(!cur->hHandleVASpace && !cur->userdOffset[0]);
    }
    assert(rm_channel_uses_580(615, 0x170));
    assert(!rm_channel_uses_580(580, 0x178));
}

int main(void)
{
    check_channel_layouts();
    struct gpu_info gpu = {
        .arch = { .architecture = NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GB200,
                  .implementation = NV2080_CTRL_MC_ARCH_INFO_IMPLEMENTATION_GB205 },
        .classes = { .numClasses = 3, .classList = {
            HOPPER_USERMODE_A, NVCFB0_VIDEO_DECODER, BLACKWELL_CHANNEL_GPFIFO_B } },
        .engines = { .engineCount = 1, .engineList = { NV2080_ENGINE_TYPE_NVDEC0 } },
    };
    struct rm_profile p = rm_select_profile(&gpu, "615.78.08");
    assert(p.fifo == BLACKWELL_CHANNEL_GPFIFO_B && p.usermode == HOPPER_USERMODE_A);
    assert(p.suite == RM_FULL_SUITE && p.decoder == NVCFB0_VIDEO_DECODER);
    assert(p.video.native_nv12 == 9 && p.video.vp9_extension == 6);
    assert(p.video.extra_scratch && p.video.vp9_firmware_parser);
    assert(rm_select_profile(&gpu, "580.196.11").suite == RM_NO_CODECS);
    gpu.engines.engineCount = 0;
    assert(!rm_select_profile(&gpu, "615.78.08").fifo);
    gpu.engines.engineCount = 1;
    gpu.classes.numClasses = 2;
    assert(!rm_select_profile(&gpu, "615.78.08").fifo);

    gpu.arch = (NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS){0};
    gpu.classes.classList[0] = PASCAL_CHANNEL_GPFIFO_A;
    gpu.classes.classList[1] = NVC1B0_VIDEO_DECODER;
    p = rm_select_profile(&gpu, "580.196.11");
    assert(p.fifo && p.decoder == NVC1B0_VIDEO_DECODER && p.suite == RM_NO_CODECS);
    gpu.classes.classList[2] = NVC2B0_VIDEO_DECODER;
    gpu.classes.numClasses = 3;
    assert(rm_select_profile(&gpu, "580.196.11").decoder == NVC2B0_VIDEO_DECODER);
    gpu.arch.architecture = 0x130;
    gpu.arch.implementation = 6;
    p = rm_select_profile(&gpu, "580.196.11");
    assert(p.fifo == PASCAL_CHANNEL_GPFIFO_A && !p.usermode);
    assert(p.decoder == NVC2B0_VIDEO_DECODER);
    assert(!p.video.native_nv12 && !p.video.vp9_extension);
    assert(!p.video.extra_scratch && !p.video.vp9_firmware_parser);
    assert(p.suite == (RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_HEVC | RM_TEST_VP9_8 |
                       RM_TEST_VC1 | RM_TEST_MPEG4));
    assert(!p.copy_class);
    gpu.classes.classList[gpu.classes.numClasses++] = PASCAL_DMA_COPY_B;
    assert(!rm_select_profile(&gpu, "580.196.11").copy_class);
    gpu.engines.engineList[gpu.engines.engineCount++] = NV2080_ENGINE_TYPE_COPY0;
    assert(rm_select_profile(&gpu, "580.196.11").copy_class == PASCAL_DMA_COPY_B);
    p = rm_select_profile(&gpu, "580.196.07");
    assert(!p.copy_class);
    assert(p.fifo && p.suite == RM_NO_CODECS);
    gpu.classes.numClasses = 1;
    assert(!rm_select_profile(&gpu, "580.196.11").fifo);
}
