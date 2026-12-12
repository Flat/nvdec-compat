#include "codec.h"
#include "mpeg2_ts.h"
#include "dmabuf.h"
#include "dmabuf_display.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { LUMA_FIELD_ROWS = 192, CHROMA_FIELD_ROWS = 96, SLICE_TABLE_OFFSET = 0x200,
       SETUP_BYTES = 0x4400, STREAM_BYTES = 0x100000, H_PICTURE = 0x70,
       H_STREAM, H_SURFACE, SURFACE_COUNT = 3 };

_Static_assert(sizeof(nvdec_mpeg2_pic_s) == 0x158, "MPEG-2 descriptor ABI");

static int set_surface_layout(nvdec_mpeg2_pic_s *picture)
{
    if (picture->FrameWidth != TEST_WIDTH || picture->FrameHeight != TEST_HEIGHT)
        return -ENOTSUP;
    picture->tileFormat = 1;
    picture->gob_height = 0;
    picture->PicWidthInMbs = (TEST_WIDTH + 15) / 16;
    picture->FrameHeightInMbs = (TEST_HEIGHT + 15) / 16;
    picture->pitch_luma = TEST_WIDTH;
    picture->pitch_chroma = TEST_WIDTH;
    picture->luma_bot_offset = TEST_WIDTH * LUMA_FIELD_ROWS / 256;
    picture->chroma_top_offset = TEST_UV_OFFSET / 256;
    picture->chroma_bot_offset = (TEST_UV_OFFSET + TEST_WIDTH * CHROMA_FIELD_ROWS) / 256;
    picture->chroma_frame_offset = TEST_UV_OFFSET / 256;
    picture->output_memory_layout = 0;
    picture->ref_memory_layout[0] = 0;
    picture->ref_memory_layout[1] = 0;
    return 0;
}

static int submit_mpeg_picture(struct channel *c, uint32_t index, bool mpeg1,
                               uint64_t picture_va, uint64_t stream_va,
                               uint64_t dest_va, uint64_t forward_va, uint64_t backward_va)
{
    if ((picture_va | stream_va | dest_va | forward_va | backward_va) >> 40)
        return -EOVERFLOW;
    uint64_t slot_va = c->fence_va + 0x20;
    uint64_t done_va = c->fence_va + 0x40;
    enum {
        COMMON_CONTROL =
            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX, 1) |
            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1),
        /* The CA6F header omits bit 12. C46F names it for the same SEM_EXECUTE method. */
        SLOT_ACQUIRE =
            DRF_DEF(CA6F, _SEM_EXECUTE, _OPERATION, _ACQUIRE) |
            DRF_DEF(CA6F, _SEM_EXECUTE, _PAYLOAD_SIZE, _32BIT) |
            DRF_DEF(C46F, _SEM_EXECUTE, _ACQUIRE_SWITCH_TSG, _EN),
        SLOT_RELEASE =
            DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE) |
            DRF_DEF(C9B0, _SEMAPHORE_D, _STRUCTURE_SIZE, _FOUR),
        COMPLETION_RELEASE = SLOT_RELEASE |
            DRF_DEF(C9B0, _SEMAPHORE_D, _AWAKEN_ENABLE, _TRUE),
    };
    _Static_assert((COMMON_CONTROL | NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_MPEG2) == 0x20d1 &&
                   (COMMON_CONTROL | NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_MPEG1) == 0x20d0 &&
                   SLOT_ACQUIRE == 0x1000 &&
                   SLOT_RELEASE == 1 && COMPLETION_RELEASE == 0x101,
                   "MPEG-2 semaphore and control payloads from the trace");
    uint32_t control = COMMON_CONTROL | (mpeg1
        ? DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG1)
        : DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG2));
    const uint32_t words[] = {
        PB_INC(SUBCH_HOST,  NVCA6F_SEM_ADDR_LO, 5),           (uint32_t)slot_va, slot_va >> 32, index - 1, 0, SLOT_ACQUIRE,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_CONTROL_PARAMS, 1),           control,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_IN_BUF_BASE_OFFSET, 1),       stream_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, 1),     picture_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET, 1), (picture_va + SLICE_TABLE_OFFSET) >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_LUMA_OFFSET0, 1),     dest_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_CHROMA_OFFSET0, 1),   dest_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_LUMA_OFFSET1, 1),     forward_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_CHROMA_OFFSET1, 1),   forward_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_LUMA_OFFSET2, 1),     backward_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_CHROMA_OFFSET2, 1),   backward_va >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_INDEX, 1),            index,
        PB_INC(SUBCH_NVDEC, NVC9B0_EXECUTE, 1),                      DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE),
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_A, 3),                  slot_va >> 32, (uint32_t)slot_va, index,
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_D, 1),                  SLOT_RELEASE,
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_A, 3),                  done_va >> 32, (uint32_t)done_va, index,
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_D, 1),                  COMPLETION_RELEASE,
    };
    _Static_assert(sizeof words <= PB_SLOT_BYTES, "MPEG-2 command slot");
    int rc = channel_submit(c, words, sizeof words / sizeof *words);
    return rc ? rc : channel_wait(c, 0x40, index);
}

static int compare_picture(struct dmabuf_display *display, const rm_mapping *surface,
                           unsigned slot, FILE *expected, struct decode_result *result)
{
    return display ? dmabuf_display_compare(display, slot, H_SURFACE + slot, expected, result)
                   : compare_nv12(expected, surface[slot].ptr, result);
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int mpeg2_test(struct channel *c, const char *dir, const char *sample, const char *reference,
               bool mpeg1, struct decode_result *result)
{
    /* Each suite case uses a fresh RM client/channel so handles and fences start clean. */
    rm_mapping picture = {0}, stream = {0}, surface[SURFACE_COUNT] = {0};
    uint64_t picture_va, stream_va, va[SURFACE_COUNT];
    struct mpeg2_reader reader = {0};
    struct mpeg2_picture parsed;
    char *path = NULL;
    FILE *expected = NULL;
    struct dmabuf_display *display = NULL;
    enum { VRAM_SURFACE_BYTES = 0x60000 };
    int rc, next, older = -1, latest = -1;
    uint32_t index = 0;
    result->step = "open fixture";
    if (asprintf(&path, "%s/%s", dir, sample) < 0)
        return -ENOMEM;
    expected = fixture_open(dir, reference);
    if (!expected) {
        rc = -errno;
        goto done;
    }
    CHECK(mpeg2_read_ts(path, &reader), "parse transport stream");
    reader.mpeg1 = mpeg1;
    CHECK(channel_sysmem(c, H_PICTURE, SETUP_BYTES, &picture), "allocate picture setup");
    CHECK(channel_sysmem(c, H_STREAM, STREAM_BYTES, &stream), "allocate bitstream");
    CHECK(channel_map(c, H_PICTURE, SETUP_BYTES, DMA_DEFER_TLB | DMA_4KB, &picture_va), "map picture setup");
    CHECK(channel_map(c, H_STREAM, STREAM_BYTES, DMA_DEFER_TLB | DMA_4KB | DMA_COHERENT, &stream_va), "map bitstream");
    for (unsigned i = 0; i < SURFACE_COUNT; ++i) {
        if (mpeg1) {
            CHECK(dmabuf_alloc_vram(c->rm, H_SURFACE + i, VRAM_SURFACE_BYTES), "allocate MPEG-1 VRAM");
            CHECK(channel_map(c, H_SURFACE + i, VRAM_SURFACE_BYTES, DMA_DEFER_TLB | DMA_4KB,
                              &va[i]), "map MPEG-1 VRAM");
        } else {
            CHECK(channel_surface(c, H_SURFACE + i, TEST_SURFACE_BYTES, &surface[i], &va[i]),
                  "allocate surface");
        }
    }
    CHECK(channel_invalidate(c), "invalidate GPU TLB");
    if (mpeg1)
        CHECK(dmabuf_display_open(&display, c, TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET, 8,
                                  SURFACE_COUNT, VRAM_SURFACE_BYTES, &result->display_native_modifier,
                                  true, false), "open MPEG-1 EGL renderer");
    const uint32_t init[] = {
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_APPLICATION_ID, 1), NVC9B0_SET_APPLICATION_ID_ID_MPEG12,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_WATCHDOG_TIMER, 1), 0x0fffffff,
    };
    CHECK(channel_submit(c, init, sizeof init / sizeof *init), "select MPEG-1/2 application");
    while ((next = mpeg2_next_picture(&reader, &parsed)) > 0) {
        unsigned type = parsed.setup.picture_coding_type;
        if ((type == MPEG2_PICTURE_P && latest < 0) || (type == MPEG2_PICTURE_B && older < 0))
            CHECK(-EINVAL, "missing MPEG-1/2 references");
        int dest = 0;
        while (dest == older || dest == latest)
            ++dest;
        int forward = type == MPEG2_PICTURE_B ? older : type == MPEG2_PICTURE_P ? latest : dest;
        int backward = type == MPEG2_PICTURE_I ? dest : latest;
        CHECK(set_surface_layout(&parsed.setup), "configure picture");
        uint32_t *offsets = (uint32_t *)((char *)picture.ptr + SLICE_TABLE_OFFSET);
        int bytes = mpeg2_fill_slices(&parsed, offsets, (SETUP_BYTES - SLICE_TABLE_OFFSET) / 4,
                                     stream.ptr, STREAM_BYTES);
        CHECK(bytes < 0 ? bytes : 0, "copy slices");
        parsed.setup.stream_len = bytes;
        memcpy(picture.ptr, &parsed.setup, sizeof parsed.setup);
        CHECK(submit_mpeg_picture(c, ++index, mpeg1, picture_va, stream_va, va[dest],
                                   va[forward], va[backward]), "submit/wait picture");
        ++result->types[type];
        if (type == MPEG2_PICTURE_B) {
            CHECK(compare_picture(display, surface, dest, expected, result), "compare B picture");
        } else {
            if (latest >= 0)
                CHECK(compare_picture(display, surface, latest, expected, result), "compare anchor picture");
            older = latest;
            latest = dest;
        }
    }
    CHECK(next, "parse picture");
    CHECK(mpeg1 && (!result->types[1] || !result->types[2] || !result->types[3]) ? -EINVAL : 0,
          "check MPEG-1 I/P/B coverage");
    CHECK(latest < 0 ? -EINVAL : 0, "check final anchor");
    CHECK(compare_picture(display, surface, latest, expected, result), "compare final anchor");
    CHECK(fgetc(expected) != EOF || ferror(expected) ? -EIO : 0, "check reference frame count");
done:
    dmabuf_display_close(display);
    if (expected)
        fclose(expected);
    free(path);
    free(reader.data);
    rm_mapping *maps[] = { &picture, &stream, &surface[0], &surface[1], &surface[2] };
    for (size_t i = 0; i < sizeof maps / sizeof *maps; ++i)
        if (maps[i]->base)
            munmap(maps[i]->base, maps[i]->maplen);
    return rc;
}
