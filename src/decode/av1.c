#include "codec.h"
#include "av1_stream.h"
#include <classes/video/nvdec_drv.h>
#include <errno.h>
#include <string.h>
#include <sys/mman.h>

/* Captured Blackwell keyframes. See docs/av1-nvdec.md for the firmware inputs. */
enum {
    H_SCRATCH = 0x70, H_DEST,
    SCRATCH_BYTES = 0x200000, CDF_WRITE = 0x2b000, CDF_READ = 0x2e000, CDF_BYTES = 0x3000,
    SETUP = 0x49000, TILE = SETUP + 0x300, GLOBAL_MODEL = SETUP + 0x1300,
    FILM_GRAIN = SETUP + 0x1400, STATUS = SETUP + 0x4700,
    COLOC = 0xe0000, SEGMENT_WRITE = 0xe4000, FILTER = 0x120000,
    FILTER_UNKNOWN = FILTER + 0x41a00, INTRA_TOP = FILTER + 0x43800, STREAM = 0x180000,
    AV1_APPLICATION = 0x12,
};

_Static_assert(sizeof(nvdec_av1_pic_s) == 572, "AV1 descriptor ABI");

static int read_fixture(const char *dir, const char *name, void *data, size_t bytes)
{
    FILE *f = fixture_open(dir, name);
    if (!f)
        return -errno;
    int rc = fread(data, 1, bytes, f) == bytes && fgetc(f) == EOF && !ferror(f) ? 0 : -EINVAL;
    fclose(f);
    return rc;
}

struct keyframe_input {
    uint8_t *scratch;
    unsigned depth;
    bool prepared;
};

static int prepare_keyframe(const struct av1_stream_picture *picture, void *opaque)
{
    struct keyframe_input *input = opaque;
    const GstAV1FrameHeaderOBU *h = picture->header;
    const GstAV1SequenceHeaderOBU *seq = picture->sequence;
    if (input->prepared || h->frame_type != GST_AV1_KEY_FRAME || h->show_existing_frame ||
        !h->show_frame || h->frame_width != TEST_WIDTH || h->frame_height != TEST_HEIGHT ||
        seq->bit_depth != input->depth || seq->num_planes != 3 ||
        picture->input_cdf.reconstruction || picture->input_cdf.default_category != 2 ||
        !seq->color_config.subsampling_x || !seq->color_config.subsampling_y ||
        picture->tile_bytes > SCRATCH_BYTES - STREAM)
        return -ENOTSUP;

    /* Preserve firmware-specific scaffold fields until their ABI is established. */
    nvdec_av1_pic_s *desc = (nvdec_av1_pic_s *)(input->scratch + SETUP);
    if (desc->tile_cols != 1 || desc->tile_rows != 1 || desc->base_qindex != h->quantization_params.base_q_idx)
        return -EINVAL;
    desc->stream_len = picture->tile_bytes;
    desc->bit_depth = seq->bit_depth;
    desc->chroma_format = 1;
    desc->use_128x128_superblock = seq->use_128x128_superblock;
    desc->frame_type = h->frame_type;
    desc->show_frame = h->show_frame;
    desc->allow_intrabc = h->allow_intrabc;
    desc->current_frame.width = h->frame_width;
    desc->current_frame.height = h->frame_height;
    /* Observed combined tile record (the header defines several versions). */
    uint32_t end = picture->tile_bytes;
    memcpy(input->scratch + TILE + 6, &end, sizeof end);
    memcpy(input->scratch + STREAM, picture->tile, picture->tile_bytes);
    input->prepared = true;
    return 0;
}

static int load_keyframe(const char *dir, uint8_t *scratch, unsigned depth)
{
    const bool high = depth == 10;
    int rc = read_fixture(dir, high ? "av1-key-10bit.setup" : "av1-key.setup",
                          scratch + SETUP, STATUS - SETUP);
    if (rc)
        return rc;
    FILE *file = fixture_open(dir, high ? "av1-key-10bit.ivf" : "av1-key.ivf");
    if (!file)
        return -errno;
    struct keyframe_input input = { .scratch = scratch, .depth = depth };
    rc = av1_read_ivf(file, prepare_keyframe, &input);
    fclose(file);
    if (rc || !input.prepared)
        return rc ? rc : -EINVAL;
    return read_fixture(dir, "av1-key.cdf", scratch + CDF_READ, CDF_BYTES);
}

struct av1_plan {
    unsigned coded, displays, existing, inherited;
};

static int count_picture(const struct av1_stream_picture *picture, void *opaque)
{
    struct av1_plan *plan = opaque;
    plan->coded += picture->tile != NULL;
    plan->displays += picture->display != 0;
    plan->existing += picture->header->show_existing_frame != 0;
    plan->inherited += picture->primary_reference != 0;
    return 0;
}

int av1_check_plan(const char *dir, unsigned depth)
{
    FILE *file = fixture_open(dir, depth == 10 ? "av1-inter-10bit.ivf" : "av1-inter-8bit.ivf");
    if (!file)
        return -errno;
    struct av1_plan plan = {0};
    int rc = av1_read_ivf(file, count_picture, &plan);
    fclose(file);
    if (!rc)
        printf("  AV1 %u-bit stream plan PASS coded=%u display=%u show-existing=%u inherited-CDF=%u\n",
               depth, plan.coded, plan.displays, plan.existing, plan.inherited);
    return rc;
}

static int submit_keyframe(struct channel *c, uint64_t scratch, uint64_t dest, unsigned bytes_per_sample)
{
    uint64_t done = c->fence_va + 0x40, uv = dest + TEST_UV_OFFSET * bytes_per_sample;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _AV1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) |
                  DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, _PROD_RUN),
    };
    _Static_assert(CONTROL == 0x5205a, "captured AV1 control word");
#define METHOD(method, data) PB_INC(SUBCH_NVDEC, method, 1), (data)
#define ADDRESS(method, va) \
    ((NVC46F_DMA_NONINCR_OPCODE_VALUE << 29) | (2u << 16) | (SUBCH_NVDEC << 13) | ((method) >> 2)), \
    (uint32_t)((va) >> 8), (uint32_t)((va) >> 40)
#define PLANE_PAIR(n) ADDRESS(NVC9B0_SET_PICTURE_LUMA_OFFSET##n, dest), \
                      ADDRESS(NVC9B0_SET_PICTURE_CHROMA_OFFSET##n, uv)
    const uint32_t words[] = {
        METHOD(NVC9B0_SET_APPLICATION_ID, AV1_APPLICATION),
        METHOD(NVC9B0_SET_CONTROL_PARAMS, CONTROL),
        ADDRESS(NVC9B0_SET_DRV_PIC_SETUP_OFFSET, scratch + SETUP),
        ADDRESS(NVC9B0_SET_IN_BUF_BASE_OFFSET, scratch + STREAM),
        PLANE_PAIR(0), PLANE_PAIR(1), PLANE_PAIR(2), PLANE_PAIR(3),
        PLANE_PAIR(4), PLANE_PAIR(5), PLANE_PAIR(6),
        ADDRESS(NVC9B0_SET_COLOC_DATA_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_SET_NVDEC_STATUS_OFFSET, scratch + STATUS),
        METHOD(NVC9B0_SET_PICTURE_INDEX, 0),
        ADDRESS(NVC9B0_SET_TILE_SIZE_BUF_OFFSET, scratch + TILE),
        ADDRESS(NVC9B0_AV1_SET_GLOBAL_MODEL_BUF_OFFSET, scratch + GLOBAL_MODEL),
        ADDRESS(NVC9B0_AV1_SET_FILM_GRAIN_BUF_OFFSET, scratch + FILM_GRAIN),
        ADDRESS(NVC9B0_AV1_SET_SEGMENT_READ_BUF_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_AV1_SET_SEGMENT_WRITE_BUF_OFFSET, scratch + SEGMENT_WRITE),
        ADDRESS(NVC9B0_AV1_SET_COL_MV0_READ_BUF_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_AV1_SET_COL_MV1_READ_BUF_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_AV1_SET_COL_MV2_READ_BUF_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_AV1_SET_COL_MVWRITE_BUF_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_SET_FILTER_BUFFER_OFFSET, scratch + FILTER),
        ADDRESS(NVC9B0_SET_INTRA_TOP_BUF_OFFSET, scratch + INTRA_TOP),
        ADDRESS(NVC9B0_AV1_SET_PROB_TAB_READ_BUF_OFFSET, scratch + CDF_READ),
        ADDRESS(NVC9B0_AV1_SET_PROB_TAB_WRITE_BUF_OFFSET, scratch + CDF_WRITE),
        /* Captured method with no public C9B0 name. */
        ADDRESS(0x4dc, scratch + FILTER_UNKNOWN),
        PLANE_PAIR(8),
        METHOD(NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)),
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_A, 3), done >> 32, (uint32_t)done, 1,
        METHOD(NVC9B0_SEMAPHORE_D, DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE)),
    };
#undef PLANE_PAIR
#undef ADDRESS
#undef METHOD
    _Static_assert(sizeof words <= PB_SLOT_BYTES, "AV1 replay command slot");
    int rc = channel_submit(c, words, sizeof words / sizeof *words);
    return rc ? rc : channel_wait(c, 0x40, 1);
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int av1_test(struct channel *c, const char *dir, unsigned depth, struct decode_result *result)
{
    result->step = "open AV1 reference";
    const unsigned bytes_per_sample = depth == 10 ? 2 : 1;
    FILE *expected = fixture_open(dir, depth == 10 ? "av1-key-10bit.p010" : "av1-key.nv12");
    if (!expected)
        return -errno;
    rm_mapping scratch = {0}, dest = {0};
    uint64_t scratch_va, dest_va;
    int rc;
    CHECK(channel_sysmem(c, H_SCRATCH, SCRATCH_BYTES, &scratch), "allocate AV1 scratch");
    memset(scratch.ptr, 0, SCRATCH_BYTES);
    CHECK(load_keyframe(dir, scratch.ptr, depth), "read AV1 keyframe replay inputs");
    CHECK(channel_map(c, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &scratch_va), "map AV1 scratch");
    CHECK(channel_surface(c, H_DEST, TEST_SURFACE_BYTES * bytes_per_sample, &dest, &dest_va), "allocate AV1 surface");
    CHECK(channel_invalidate(c), "invalidate AV1 GPU TLB");
    CHECK(submit_keyframe(c, scratch_va, dest_va, bytes_per_sample), "submit/wait AV1 keyframe");
    CHECK(compare_tiled_420(expected, dest.ptr, bytes_per_sample, result), "compare AV1 keyframe");
    CHECK(fgetc(expected) != EOF || ferror(expected) ? -EIO : 0, "check reference frame count");
done:
    fclose(expected);
    if (scratch.base)
        munmap(scratch.base, scratch.maplen);
    if (dest.base)
        munmap(dest.base, dest.maplen);
    return rc;
}
