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

static const unsigned branches[] = { 580, 590, 595, 610, 615, 620 };

static void check_channel_layouts(void)
{
    /* Exercise both USERD ownership modes on both ABIs, even though the
     * two live machines only cover one combination each. */
    for (unsigned i = 0; i < 2; ++i) {
        NvHandle userd = i ? 0x42 : 0;
        NvU64 ring = 0x123456000ULL;
        union rm_channel_params params = {0};
        struct rm_channel_580 *old = rm_channel_init(&params, 595, 7, 8, ring, 64, userd, 0x13);
        assert(old->hObjectError == 7 && old->hObjectBuffer == 8);
        assert(old->gpFifoOffset == ring && old->gpFifoEntries == 64);
        assert(old->hUserdMemory[0] == userd && old->engineType == 0x13);
        NV_CHANNEL_ALLOC_PARAMS *cur = rm_channel_init(&params, 610, 7, 8, ring, 64, userd, 0x13);
        assert(cur->hObjectError == 7 && cur->hObjectBuffer == 8);
        assert(cur->gpFifoOffset == ring && cur->gpFifoEntries == 64);
        assert(cur->hUserdMemory[0] == userd && cur->engineType == 0x13);
        assert(!cur->hHandleVASpace && !cur->userdOffset[0]);
    }
    union rm_channel_params params = {0};
    assert(rm_channel_init(&params, 620, 1, 2, 3, 4, 5, 6) == &params.current);
    assert(params.current.engineType == 6 && params.current.hUserdMemory[0] == 5);
    assert(!rm_channel_init(&params, 999, 1, 2, 3, 4, 5, 6));
    /* Unsized trace allocations use the same branch mapping as submission. */
    for (size_t i = 0; i < sizeof branches / sizeof *branches; ++i) {
        bool legacy = branches[i] < 610;
        assert(rm_channel_abi_for_branch(branches[i]) ==
               (legacy ? RM_CHANNEL_580 : RM_CHANNEL_610));
        assert(rm_channel_uses_580(branches[i], 0) == legacy);
    }
    assert(rm_channel_uses_580(610, 0x170));
    assert(!rm_channel_uses_580(595, 0x178));
    /* R575 shares R580's channel layout but requires a 56-byte DMA map. */
    assert(rm_channel_abi_for_branch(575) == RM_CHANNEL_UNKNOWN);
    assert(rm_channel_abi_for_branch(600) == RM_CHANNEL_UNKNOWN);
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
    struct rm_profile p;
    for (unsigned i = 0; i < sizeof branches / sizeof *branches; ++i) {
        p = rm_select_profile(&gpu, branches[i]);
        assert(p.fifo == BLACKWELL_CHANNEL_GPFIFO_B && p.usermode == HOPPER_USERMODE_A);
        assert(p.suite == RM_FULL_SUITE && p.decoder == NVCFB0_VIDEO_DECODER);
        assert(p.video.native_nv12 == 9 && p.video.vp9_extension == 6);
        assert(p.video.extra_scratch && p.video.vp9_firmware_parser);
    }
    /* Architecture and chip IDs are inventory only. */
    gpu.arch = (NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS){0};
    assert(rm_select_profile(&gpu, 620).suite == RM_FULL_SUITE);
    p = rm_select_profile(&gpu, 999);
    assert(p.fifo == BLACKWELL_CHANNEL_GPFIFO_B && p.suite == RM_NO_CODECS);
    assert(!p.copy_class && !p.video.vp9_firmware_parser);
    gpu.engines.engineCount = 0;
    assert(!rm_select_profile(&gpu, 615).fifo);
    gpu.engines.engineCount = 1;
    gpu.classes.numClasses = 2;
    assert(!rm_select_profile(&gpu, 615).fifo);
    gpu.classes.numClasses = 3;
    gpu.classes.classList[0] = PASCAL_CHANNEL_GPFIFO_A;
    assert(rm_select_profile(&gpu, 620).suite == RM_NO_CODECS); /* missing C661 */
    gpu.classes.classList[3] = HOPPER_USERMODE_A;
    gpu.classes.classList[4] = NVC2B0_VIDEO_DECODER;
    gpu.classes.numClasses = 5;
    assert(rm_select_profile(&gpu, 580).decoder == NVCFB0_VIDEO_DECODER);

    gpu.classes.numClasses = 2;
    gpu.classes.classList[0] = PASCAL_CHANNEL_GPFIFO_A;
    gpu.classes.classList[1] = NVC1B0_VIDEO_DECODER;
    p = rm_select_profile(&gpu, 580);
    assert(p.fifo && p.decoder == NVC1B0_VIDEO_DECODER && p.suite == RM_NO_CODECS);
    gpu.classes.classList[2] = NVC2B0_VIDEO_DECODER;
    gpu.classes.numClasses = 3;
    assert(rm_select_profile(&gpu, 580).decoder == NVC2B0_VIDEO_DECODER);
    for (size_t i = 0; i < sizeof branches / sizeof *branches; ++i)
        assert(rm_select_profile(&gpu, branches[i]).suite == RM_COMMON_SUITE);
    p = rm_select_profile(&gpu, 580);
    assert(p.fifo == PASCAL_CHANNEL_GPFIFO_A && !p.usermode);
    assert(p.decoder == NVC2B0_VIDEO_DECODER);
    assert(!p.video.native_nv12 && !p.video.vp9_extension);
    assert(!p.video.extra_scratch && !p.video.vp9_firmware_parser);
    assert(p.suite == (RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_HEVC | RM_TEST_VP9_8 |
                       RM_TEST_VC1 | RM_TEST_MPEG4));
    assert(!p.copy_class);
    gpu.classes.classList[gpu.classes.numClasses++] = PASCAL_DMA_COPY_B;
    assert(!rm_select_profile(&gpu, 580).copy_class);
    gpu.engines.engineList[gpu.engines.engineCount++] = NV2080_ENGINE_TYPE_COPY0;
    assert(rm_select_profile(&gpu, 580).copy_class == PASCAL_DMA_COPY_B);
    p = rm_select_profile(&gpu, 999);
    assert(!p.copy_class);
    assert(p.fifo && p.suite == RM_NO_CODECS);
    gpu.classes.numClasses = 1;
    assert(!rm_select_profile(&gpu, 580).fifo);
}
