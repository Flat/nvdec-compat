/*
 * nvdec_stagea.c - stage A of a direct NVDEC driver:
 *     create an NVDEC channel with raw RM calls, submit a push buffer through the
 *     GPFIFO + usermode doorbell, and prove it ran by watching semaphore writes.
 *     Optionally decode an MPEG-2 transport stream and write packed NV12.
 *
 *   make nvdec_stagea
 *   ./nvdec_stagea                  run both semaphore tests
 *   ./nvdec_stagea --mpeg2 out.nv12  decode the repository transport stream from the repo root
 *   make nvdec_preview               build the optional EGL/X11 preview
 *   ./nvdec_preview --display       display decoded frames via NV12 DMA-BUF
 *   --verify FILE.nv12              compare displayed pixels against a raw NV12 reference
 *   --input FILE.ts                 override the MPEG-2 transport stream input
 *   ./nvdec_stagea --host-only      host-class semaphore only (no NVDEC object involved)
 *   ./nvdec_stagea -v               print every object, VA and push-buffer word
 *   ./nvdec_stagea --no-wait        submit but do not poll (for debugging / mock runs)
 *   options: --minor N  --driver-version V  --timeout-ms N
 *
 * Channel setup and MPEG-2 packets were traced from libvdpau_nvidia.so 615.78.08
 * on an RTX 5070 (Blackwell). See docs/mpeg2-nvdec.md for the trace and validation.
 *
 * Object graph created (library handle numbers in brackets):
 *   NV01_ROOT -> NV01_DEVICE_0 [1] -> NV20_SUBDEVICE_0 [3]
 *   device:    NV01_MEMORY_VIRTUAL [2]              the VA space used by every mapping
 *   subdevice: USERMODE class 0xC661 [8]            doorbell page, CPU mapped (64 KiB)
 *   device:    error notifier  sysmem [0x3f]  + class 0x0002 ctx-dma [0x40]
 *   device:    NV50 virtual    class 0x50a0 [0x42] + push buffer sysmem 64 KiB [0x41]
 *   device:    USERD           local-user 0x200 [0x43], CPU mapped
 *   device:    CHANNEL_GPFIFO 0xCA6F [0x44]   engineType 0x13 = NVDEC0
 *                bind {0x13}, schedule {1,0,0}, token notif index 3, work-submit token
 *   channel:   NVDEC class 0xCFB0 [0x63]   params {0xC, 0, engineInstance}
 *   device:    fence memory sysmem 4 KiB [0x45] mapped via the subdevice, flags 0x110
 *
 * SUBMIT (from libvdpau_nvidia.so 0x33920 / 0x33690):
 *   GPFIFO entry:  lo = va & ~3;  hi = (va >> 32 & 0xff) | (dwords << 10)
 *   then  USERD[0x8c] = new GPPut;  sfence;  usermode[0x90] = work-submit token.
 *
 * Push-buffer methods (INC header = 0x20000000 | count<<16 | subch<<13 | method>>2):
 *   host class, subchannel 0:  SEM_ADDR_LO/HI, SEM_PAYLOAD_LO/HI, SEM_EXECUTE  (0x5c..0x6c)
 *   NVDEC, subchannel 2:       SET_OBJECT(0x0) = classEngineID from control 0x906f0101,
 *                              SEMAPHORE_A/B/C (0x240..0x248) = addr hi, addr lo, payload,
 *                              SEMAPHORE_D (0x304) = 1 (release)
 */
#include "nvrm.c"

#include <time.h>

#include "src/decode/mpeg2_ts.h"

/* The captured CFB0 packets use the method offsets published for C9B0. */
#include "open-gpu-doc/classes/video/clc9b0.h"
#include "open-gpu-doc/classes/host/clc46f.h"
#include <nvmisc.h>
#include <nvos.h>
#include <alloc/alloc_channel.h>
#include <class/cl0002.h>
#include <class/cl0040.h>
#include <class/cl0070.h>
#include <class/cl2080_notification.h>
#include <class/cl50a0.h>
#include <class/clc361.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <class/clcfb0.h>
#include <ctrl/ctrl0080/ctrl0080dma.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>
#include <ctrl/ctrlc36f.h>
#ifdef NVDEC_PREVIEW
#include "nv12_display.h"
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <nvidia-drm-ioctl.h>
#include <nvkms-kapi-private.h>
#include <ctrl/ctrl0000/ctrl0000unix.h>
#endif

/* ---- handles (mirroring the trace) ---- */
#define H_DEV       0x01u
#define H_VA        0x02u
#define H_SUB       0x03u
#define H_USERMODE  0x08u
#define H_ERRMEM    0x3fu
#define H_ERRCTX    0x40u
#define H_PBMEM     0x41u
#define H_PBVIRT    0x42u
#define H_USERD     0x43u
#define H_CHAN      0x44u
#define H_FENCEMEM  0x45u
#define H_NVDEC     0x63u

enum {
    ERROR_NOTIFIER_BYTES = 0xb0,
    PUSHBUFFER_BYTES = 0x10000,
    PUSHBUFFER_VIRTUAL_BYTES = 0x1500,
    USERD_BYTES = 0x200,
    FENCE_BYTES = 0x1000,
    WORK_SUBMIT_NOTIF_INDEX = 3, /* Captured channel configuration. */
    SYS_NONCONTIGUOUS = DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS),
    SYS_CACHED = SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _CACHED),
    DMA_4KB = DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB),
    DMA_COHERENT = DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE),
    DMA_DEFER_TLB = DRF_DEF(OS46, _FLAGS, _DEFER_TLB_INVALIDATION, _TRUE),
};

/* ---- layout inside the 64 KiB push-buffer allocation (from the trace) ---- */
#define PB_RING_OFF   0x1000u     /* GPFIFO ring: gpFifoOffset = va + 0x1000 */
#define PB_CMD_OFF    0x2000u     /* where we place command words */
#define RING_ENTRIES  0x40u
#define PB_SLOT_BYTES 0x100u

/* ---- push-buffer encoding ---- */
#define PB_INC(subch, method, count) \
    (0x20000000u | ((uint32_t)(count) << 16) | ((uint32_t)(subch) << 13) | ((uint32_t)(method) >> 2))

#define SUBCH_HOST   0u
#define SUBCH_NVDEC  2u
#define SUBCH_HOST_ACQUIRE 4u

/* These blocks are copied by RM using the class ABI when paramsSize is zero. */
_Static_assert(sizeof(NV_CHANNEL_ALLOC_PARAMS) == 0x178, "RM channel allocation ABI");
_Static_assert(offsetof(NV_CHANNEL_ALLOC_PARAMS, hUserdMemory) == 0x24 &&
               offsetof(NV_CHANNEL_ALLOC_PARAMS, engineType) == 0x88 &&
               offsetof(NV_CHANNEL_ALLOC_PARAMS, cid) == 0x8c, "RM channel field offsets");
_Static_assert(sizeof(NV_MEMORY_ALLOCATION_PARAMS) == 0x80 &&
               offsetof(NV_MEMORY_ALLOCATION_PARAMS, size) == 0x40 &&
               offsetof(NV_MEMORY_ALLOCATION_PARAMS, numaNode) == 0x78, "RM memory allocation ABI");
_Static_assert(sizeof(NV_CONTEXT_DMA_ALLOCATION_PARAMS) == 0x20, "RM ctx-DMA allocation ABI");
_Static_assert(sizeof(NV_NVDEC_ALLOCATION_PARAMETERS) == 0x0c, "RM NVDEC allocation ABI");
_Static_assert(sizeof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS) == 3, "RM channel scheduling ABI");

static int verbose;

#define VLOG(...) do { if (verbose) printf(__VA_ARGS__); } while (0)

#define CHECK(call, what) do { int _rc = (call); if (_rc) { \
    fprintf(stderr, "FAILED: %s -> rc=%d (0x%x)\n", what, _rc, (unsigned)_rc); goto fail; } \
    else VLOG("ok   %s\n", what); } while (0)

struct chan {
    int ctl, gpu_fd, minor;
    nvrm_handle hClient;
    nvrm_cpu_map_t usermode, userd, pb, fence, errnote;
    uint64_t pb_va, fence_va, err_va, ring_va;
    uint32_t token, put, cid, classEngineID;
    uint32_t engine_type, engine_instance;
#ifdef NVDEC_PREVIEW
    nvrm_card_info_t card;
#endif
};

static inline void wmb(void) { __asm__ volatile("sfence" ::: "memory"); }

/* Submit one command segment: GPFIFO entry, GPPut in USERD, doorbell. */
static void submit(struct chan *c, const uint32_t *w, unsigned n)
{
    unsigned offset = PB_CMD_OFF + c->put * PB_SLOT_BYTES;
    uint64_t va = c->pb_va + offset;
    uint32_t *ring = (uint32_t *)((uint8_t *)c->pb.ptr + PB_RING_OFF);
    Nvca6fControl *userd = c->userd.ptr;
    volatile uint32_t *door  = (volatile uint32_t *)c->usermode.ptr;

    memcpy((uint8_t *)c->pb.ptr + offset, w, n * sizeof(*w));
    if (verbose)
        for (unsigned i = 0; i < n; i++)
            printf("     pb[%04x] 0x%08x\n", offset + i * 4u, w[i]);
    ring[c->put * 2 + 0] = (uint32_t)va & ~3u;
    ring[c->put * 2 + 1] = (uint32_t)((va >> 32) & 0xffu) | (n << 10);
    VLOG("     gpfifo[%u] = %08x %08x  (va 0x%llx, %u dwords)\n", c->put,
         ring[c->put * 2], ring[c->put * 2 + 1], (unsigned long long)va, n);
    c->put = (c->put + 1u) % RING_ENTRIES;
    wmb();
    userd->GPPut = c->put;
    wmb();
    door[NVC361_NOTIFY_CHANNEL_PENDING / sizeof(*door)] = c->token;
}

static int wait_fence(volatile uint32_t *p, uint32_t want, int timeout_ms)
{
    struct timespec ts = { 0, 1000000 };
    for (int i = 0; i < timeout_ms; i++) {
        if (*p == want)
            return 0;
        nanosleep(&ts, NULL);
    }
    return -ETIMEDOUT;
}

enum {
    WIDTH = 640, HEIGHT = 360, LUMA_FIELD_ROWS = 192, CHROMA_FIELD_ROWS = 96,
    CHROMA_OFFSET = WIDTH * LUMA_FIELD_ROWS * 2,
    SURFACE_BYTES = CHROMA_OFFSET + WIDTH * CHROMA_FIELD_ROWS * 2,
    SLICE_TABLE_OFFSET = 0x200, SETUP_BYTES = 0x4400, STREAM_BYTES = 0x100000,
    H_PICTURE = 0x70, H_STREAM = 0x71, H_SURFACE = 0x72,
    SURFACE_COUNT = 3
};

_Static_assert(sizeof(nvdec_mpeg2_pic_s) == 0x158, "NVDEC MPEG-2 setup ABI");
_Static_assert(offsetof(nvdec_mpeg2_pic_s, stream_len) == 0x48, "NVDEC stream length ABI");
_Static_assert(offsetof(nvdec_mpeg2_pic_s, quant_mat_8x8intra) == 0xa8, "NVDEC matrix ABI");

static int set_surface_layout(nvdec_mpeg2_pic_s *picture)
{
    if (picture->FrameWidth != WIDTH || picture->FrameHeight != HEIGHT)
        return -ENOTSUP;
    picture->tileFormat = 1;
    picture->gob_height = 0;
    picture->PicWidthInMbs = (WIDTH + 15) / 16;
    picture->FrameHeightInMbs = (HEIGHT + 15) / 16;
    picture->pitch_luma = WIDTH;
    picture->pitch_chroma = WIDTH;
    picture->luma_bot_offset = WIDTH * LUMA_FIELD_ROWS / 256;
    picture->chroma_top_offset = CHROMA_OFFSET / 256;
    picture->chroma_bot_offset = (CHROMA_OFFSET + WIDTH * CHROMA_FIELD_ROWS) / 256;
    picture->chroma_frame_offset = CHROMA_OFFSET / 256;
    picture->output_memory_layout = 0;
    picture->ref_memory_layout[0] = 0;
    picture->ref_memory_layout[1] = 0;
    return 0;
}

/* Diagnostic file output only. The preview imports the tiled surface as-is.
 * Each 64-byte by 16-row block contains two 512-byte GOBs.
 */
static void copy_nv12_plane(uint8_t *dst, const uint8_t *src, unsigned height,
                            unsigned tile_width)
{
    for (unsigned y = 0; y < height; ++y) {
        unsigned band = (y / 16) * 16 * WIDTH;
        unsigned gob_row = (y % 16) / 8;
        unsigned tile_row = (y % 8) * tile_width;
        for (unsigned x = 0; x < WIDTH; x += tile_width) {
            unsigned block = (x / 64) * 1024;
            unsigned tile = (x % 64) * 8;
            memcpy(dst + x, src + band + block + gob_row * 512 + tile + tile_row,
                   tile_width);
        }
        dst += WIDTH;
    }
}

enum { NV12_Y_BYTES = WIDTH * HEIGHT, NV12_UV_BYTES = NV12_Y_BYTES / 2,
       NV12_FRAME_BYTES = NV12_Y_BYTES + NV12_UV_BYTES };

struct mpeg2_output {
    FILE *file;
    uint8_t *frame;
#ifdef NVDEC_PREVIEW
    nvrm_cpu_map_t reference_map;
    struct nv12_dmabuf surfaces[SURFACE_COUNT], reference_buffer;
    int drm_fd, rm_fds[SURFACE_COUNT];
    struct nv12_display *preview;
    FILE *reference;
    uint8_t *rendered, *expected;
    struct timespec playback_start;
    unsigned presented;
#endif
};

#ifdef NVDEC_PREVIEW
/* Keep the exported range 64 KiB aligned and the plane offset page-aligned. */
enum { REFERENCE_UV_OFFSET = 0x39000, REFERENCE_BYTES = 0x60000,
       H_REFERENCE = 0x76, RGBA_BYTES = WIDTH * HEIGHT * 4 };

enum { VRAM_SURFACE_BYTES = (SURFACE_BYTES + 0xffff) & ~0xffff };

static int allocate_preview_vram(const struct chan *c, nvrm_handle handle)
{
    NV_MEMORY_ALLOCATION_PARAMS params = {
        .owner = c->hClient,
        .type = NVOS32_TYPE_IMAGE,
        .flags = NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM |
                 NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED |
                 NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT,
        .attr = DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) |
                DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG) |
                DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR),
        .size = VRAM_SURFACE_BYTES,
    };
    return nvrm_alloc(c->ctl, c->hClient, H_DEV, &handle, NV01_MEMORY_LOCAL_USER, &params, 0);
}

static int open_render_node(const nvrm_pci_info_t *pci)
{
    drmDevicePtr devices[32];
    int count = drmGetDevices2(0, devices, sizeof devices / sizeof *devices);
    if (count < 0)
        return count;
    int fd = -ENODEV;
    for (int i = 0; i < count; ++i) {
        drmDevicePtr device = devices[i];
        if (device->bustype != DRM_BUS_PCI || !(device->available_nodes & (1 << DRM_NODE_RENDER)))
            continue;
        drmPciBusInfoPtr bus = device->businfo.pci;
        if (bus->domain != pci->domain || bus->bus != pci->bus ||
            bus->dev != pci->slot || bus->func != pci->function)
            continue;
        fd = open(device->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
        if (fd < 0)
            fd = -errno;
        break;
    }
    drmFreeDevices(devices, count);
    return fd;
}

static int export_vram_surface(const struct chan *c, int drm_fd, nvrm_handle memory,
                               int *rm_fd, int *prime_fd)
{
    *rm_fd = nvrm_open_ctl();
    if (*rm_fd < 0)
        return *rm_fd;
    uint32_t gpu_id = c->card.gpu_id;
    int rc = nvrm_ioctl(*rm_fd, NV_ESC_ATTACH_GPUS_TO_FD, &gpu_id, sizeof gpu_id);
    if (rc)
        return rc;
    NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS export = {
        .fd = *rm_fd,
        .object = {
            .type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM,
            .data.rmObject = { .hDevice = H_DEV, .hParent = H_DEV, .hObject = memory },
        },
    };
    rc = nvrm_control(c->ctl, c->hClient, c->hClient,
                      NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD, &export, sizeof export);
    if (rc)
        return rc;
    struct NvKmsKapiPrivImportMemoryParams layout = {
        .memFd = *rm_fd,
        .surfaceParams = {
            .layout = NvKmsSurfaceMemoryLayoutBlockLinear,
            .blockLinear = { .log2GobsPerBlock.y = 1, .pitchInBlocks = WIDTH / 64 },
        },
    };
    struct drm_nvidia_gem_import_nvkms_memory_params gem = {
        .mem_size = VRAM_SURFACE_BYTES,
        .nvkms_params_ptr = (uintptr_t)&layout,
        .nvkms_params_size = sizeof layout,
    };
    if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_IMPORT_NVKMS_MEMORY, &gem))
        return -errno;

    rc = drmPrimeHandleToFD(drm_fd, gem.handle, DRM_CLOEXEC | DRM_RDWR, prime_fd);
    if (rc)
        rc = -errno;
    struct drm_gem_close close_gem = { .handle = gem.handle };
    if (drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &close_gem) && !rc)
        rc = -errno;
    return rc;
}

static int open_preview(struct mpeg2_output *out, const struct chan *c, const char *reference)
{
    out->drm_fd = open_render_node(&c->card.pci_info);
    if (out->drm_fd < 0)
        return out->drm_fd;
    struct drm_nvidia_get_dev_info_params_575 info = {0};
    if (drmIoctl(out->drm_fd, DRM_IOCTL_NVIDIA_GET_DEV_INFO_575, &info))
        return -errno;
    if (!info.supports_alloc || info.gpu_id != c->card.gpu_id)
        return -ENODEV;
    uint64_t modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, info.sector_layout,
                            info.page_kind_generation, info.generic_page_kind, 1);
    int rc;
    for (unsigned i = 0; i < SURFACE_COUNT; ++i) {
        struct nv12_dmabuf *surface = &out->surfaces[i];
        surface->pitch = WIDTH;
        surface->chroma_offset = CHROMA_OFFSET;
        surface->modifier = modifier;
        rc = export_vram_surface(c, out->drm_fd, H_SURFACE + i,
                                 &out->rm_fds[i], &surface->fd);
        if (rc)
            return rc;
    }
    if (reference) {
        rc = nvrm_sysmem_alloc(c->gpu_fd, c->hClient, H_DEV, H_REFERENCE,
                              REFERENCE_BYTES, SYS_CACHED, &out->reference_map);
        if (rc)
            return rc;
        out->reference_buffer.pitch = WIDTH;
        out->reference_buffer.chroma_offset = REFERENCE_UV_OFFSET;
        out->reference_buffer.modifier = DRM_FORMAT_MOD_LINEAR;
        rc = nvrm_export_dmabuf_one(c->gpu_fd, c->hClient, H_REFERENCE,
                                   0, REFERENCE_BYTES, 0, &out->reference_buffer.fd);
        if (rc)
            return rc;
        out->reference = fopen(reference, "rb");
        if (!out->reference)
            return -errno;
        out->rendered = malloc(RGBA_BYTES);
        out->expected = malloc(RGBA_BYTES);
        if (!out->rendered || !out->expected)
            return -ENOMEM;
    }
    out->preview = nv12_display_open(out->surfaces, SURFACE_COUNT,
                                    reference ? &out->reference_buffer : NULL, WIDTH, HEIGHT);
    if (!out->preview)
        return -EIO;
    clock_gettime(CLOCK_MONOTONIC, &out->playback_start);
    return 0;
}

static void close_preview(struct mpeg2_output *out)
{
    nv12_display_close(out->preview);
    for (unsigned i = 0; i < SURFACE_COUNT; ++i) {
        if (out->surfaces[i].fd >= 0)
            close(out->surfaces[i].fd);
        if (out->rm_fds[i] >= 0)
            close(out->rm_fds[i]);
    }
    if (out->drm_fd >= 0)
        close(out->drm_fd);
    if (out->reference_buffer.fd >= 0)
        close(out->reference_buffer.fd);
    if (out->reference_map.base)
        munmap(out->reference_map.base, out->reference_map.maplen);
    if (out->reference)
        fclose(out->reference);
    free(out->rendered);
    free(out->expected);
}

static int display_frame(struct mpeg2_output *out, unsigned surface)
{
    /* The bundled sample is 30 fps. Pace against an absolute monotonic clock. */
    struct timespec deadline = out->playback_start;
    unsigned long long elapsed = out->presented * 1000000000ull / 30;
    unsigned long long ns = deadline.tv_nsec + elapsed;
    deadline.tv_sec += ns / 1000000000;
    deadline.tv_nsec = ns % 1000000000;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL) == EINTR)
        ;

    int rc = nv12_display_draw(out->preview, surface, out->rendered);
    if (rc)
        return rc > 0 ? -ECANCELED : rc;
    ++out->presented;
    if (!out->reference)
        return 0;

    /* Render the independent reference into the back buffer, without presenting it. */
    uint8_t *staging = out->reference_map.ptr;
    if (fread(staging, 1, NV12_Y_BYTES, out->reference) != NV12_Y_BYTES ||
        fread(staging + REFERENCE_UV_OFFSET, 1, NV12_UV_BYTES, out->reference) != NV12_UV_BYTES)
        return -EIO;
    wmb();
    rc = nv12_display_draw(out->preview, -1, out->expected);
    if (rc)
        return rc > 0 ? -ECANCELED : rc;
    if (memcmp(out->rendered, out->expected, RGBA_BYTES)) {
        fprintf(stderr, "Rendered RGBA differs from reference at frame %u\n", out->presented);
        return -EILSEQ;
    }
    return 0;
}
#endif

static int output_frame(struct mpeg2_output *out, const nvrm_cpu_map_t *surfaces,
                        unsigned surface)
{
    if (out->file) {
        const uint8_t *pixels = surfaces[surface].ptr;
        uint8_t *chroma = out->frame + NV12_Y_BYTES;
        copy_nv12_plane(out->frame, pixels, HEIGHT, 8);
        copy_nv12_plane(chroma, pixels + CHROMA_OFFSET, HEIGHT / 2, 16);
        if (fwrite(out->frame, 1, NV12_FRAME_BYTES, out->file) != NV12_FRAME_BYTES)
            return -EIO;
    }
#ifdef NVDEC_PREVIEW
    if (out->preview) {
        int rc = display_frame(out, surface);
        if (rc == -ECANCELED && !out->reference) {
            nv12_display_close(out->preview);
            out->preview = NULL;
            return 0;
        }
        return rc;
    }
#endif
    return 0;
}

static int submit_mpeg2_picture(struct chan *c, int timeout_ms, uint32_t index,
                               uint64_t picture_va, uint64_t stream_va,
                               uint64_t dest_va, uint64_t forward_va, uint64_t backward_va)
{
    uint64_t slot_va = c->fence_va + 0x20;
    uint64_t done_va = c->fence_va + 0x40;
    volatile uint32_t *fence = c->fence.ptr;
    enum {
        MPEG2_CONTROL =
            DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG2) |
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
    _Static_assert(MPEG2_CONTROL == 0x20d1 && SLOT_ACQUIRE == 0x1000 &&
                   SLOT_RELEASE == 1 && COMPLETION_RELEASE == 0x101,
                   "MPEG-2 semaphore and control payloads from the trace");
    const uint32_t words[] = {
        PB_INC(SUBCH_HOST_ACQUIRE, NVCA6F_SEM_ADDR_LO, 5),           (uint32_t)slot_va, slot_va >> 32, index - 1, 0, SLOT_ACQUIRE,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_CONTROL_PARAMS, 1),           MPEG2_CONTROL,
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
    submit(c, words, sizeof words / sizeof words[0]);
    int rc = wait_fence(&fence[0x40 / 4], index, timeout_ms);
    if (rc) {
        const uint32_t *err = c->errnote.ptr;
        fprintf(stderr, "picture %u slot=%x done=%x notifier=%08x %08x %08x %08x\n",
                index, fence[0x20 / 4], fence[0x40 / 4], err[0], err[1], err[2], err[3]);
    }
    return rc;
}

static int decode_mpeg2(struct chan *c, int timeout_ms, const char *input, const char *output,
                        int display, const char *reference)
{
    nvrm_cpu_map_t picture = {0}, stream = {0}, surfaces[SURFACE_COUNT] = {0};
    uint64_t picture_va = 0, stream_va = 0, surface_va[SURFACE_COUNT] = {0};
    struct mpeg2_reader reader = {0};
    struct mpeg2_picture parsed;
    struct mpeg2_output out = {0};
#ifdef NVDEC_PREVIEW
    for (unsigned i = 0; i < SURFACE_COUNT; ++i)
        out.surfaces[i].fd = out.rm_fds[i] = -1;
    out.reference_buffer.fd = out.drm_fd = -1;
#endif
    int older = -1, latest = -1;
    uint32_t index = 0;
    int rc = 1;

    CHECK(mpeg2_read_ts(input, &reader), "read MPEG-2 transport stream");
    int next = mpeg2_next_picture(&reader, &parsed);
    CHECK(next == 0 ? -EINVAL : next < 0 ? next : 0, "parse first MPEG-2 picture");
    CHECK(set_surface_layout(&parsed.setup), "configure MPEG-2 surface layout");
    CHECK(nvrm_sysmem_alloc(c->gpu_fd, c->hClient, H_DEV, H_PICTURE,
                          SETUP_BYTES, SYS_CACHED, &picture), "allocate MPEG-2 setup");
    CHECK(nvrm_sysmem_alloc(c->gpu_fd, c->hClient, H_DEV, H_STREAM,
                          STREAM_BYTES, SYS_CACHED, &stream), "allocate MPEG-2 bitstream");
    CHECK(nvrm_map_memory_dma(c->ctl, c->hClient, H_DEV, H_VA, H_PICTURE,
                             0, SETUP_BYTES, DMA_DEFER_TLB | DMA_4KB, &picture_va), "map MPEG-2 setup");
    CHECK(nvrm_map_memory_dma(c->ctl, c->hClient, H_DEV, H_VA, H_STREAM,
                             0, STREAM_BYTES, DMA_DEFER_TLB | DMA_4KB | DMA_COHERENT, &stream_va), "map MPEG-2 bitstream");
    for (unsigned i = 0; i < SURFACE_COUNT; ++i) {
        nvrm_handle handle = H_SURFACE + i;
        size_t allocation_size = SURFACE_BYTES;
#ifdef NVDEC_PREVIEW
        if (display) {
            CHECK(allocate_preview_vram(c, handle), "allocate MPEG-2 VRAM surface");
            allocation_size = VRAM_SURFACE_BYTES;
        } else
#endif
        {
            NV_MEMORY_ALLOCATION_PARAMS params = {
                .owner = 0xf00, /* Owner tag from the VDPAU surface allocation trace. */
                .type = NVOS32_TYPE_IMAGE,
                .flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE |
                         NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
                         NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
                .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) |
                        DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR) |
                        DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE),
                .size = SURFACE_BYTES,
                .alignment = 0x100,
            };
            CHECK(nvrm_alloc(c->ctl, c->hClient, H_DEV, &handle, NV01_MEMORY_LOCAL_USER,
                             &params, 0), "allocate MPEG-2 surface");
            CHECK(nvrm_map_cpu(c->ctl, c->minor, c->hClient, H_SUB, handle,
                               SURFACE_BYTES, &surfaces[i]), "CPU-map MPEG-2 surface");
        }
        CHECK(nvrm_map_memory_dma(c->ctl, c->hClient, H_DEV, H_VA, handle,
                                 0, allocation_size, DMA_DEFER_TLB | DMA_4KB, &surface_va[i]), "map MPEG-2 surface");
    }

    NV0080_CTRL_DMA_INVALIDATE_TLB_PARAMS tlb = {
        .flags = DRF_DEF(0080, _CTRL_DMA_INVALIDATE_TLB, _ALL, _TRUE),
    };
    CHECK(nvrm_control(c->ctl, c->hClient, H_DEV, NV0080_CTRL_CMD_DMA_INVALIDATE_TLB, &tlb, sizeof tlb),
          "invalidate GPU TLB");
    const uint32_t init[] = {
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_APPLICATION_ID, 1), NVC9B0_SET_APPLICATION_ID_ID_MPEG12,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_WATCHDOG_TIMER, 1), 0x0fffffff,
    };
    submit(c, init, sizeof init / sizeof init[0]);

#ifdef NVDEC_PREVIEW
    if (display)
        CHECK(open_preview(&out, c, reference), "open NV12 DMA-BUF preview");
#else
    (void)display;
    (void)reference;
#endif
    if (output) {
        out.frame = malloc(NV12_FRAME_BYTES);
        CHECK(out.frame ? 0 : -ENOMEM, "allocate packed NV12 frame");
        out.file = fopen(output, "wb");
        if (!out.file) {
            perror(output);
            goto fail;
        }
    }
    do {
        unsigned type = parsed.setup.picture_coding_type;
        if ((type == MPEG2_PICTURE_P && latest < 0) ||
            (type == MPEG2_PICTURE_B && older < 0)) {
            fprintf(stderr, "missing MPEG-2 reference for picture %u\n", index + 1);
            goto fail;
        }
        /* Use the third surface while both anchor pictures are live. */
        int dest = 0;
        while (dest == older || dest == latest)
            ++dest;
        int forward = dest, backward = dest;
        if (type == MPEG2_PICTURE_P)
            forward = backward = latest;
        if (type == MPEG2_PICTURE_B) {
            forward = older;
            backward = latest;
        }
        CHECK(set_surface_layout(&parsed.setup), "configure MPEG-2 picture");
        uint32_t *offsets = (uint32_t *)((uint8_t *)picture.ptr + SLICE_TABLE_OFFSET);
        int bytes = mpeg2_fill_slices(&parsed, offsets, (SETUP_BYTES - SLICE_TABLE_OFFSET) / 4,
                                     stream.ptr, STREAM_BYTES);
        CHECK(bytes < 0 ? bytes : 0, "fill MPEG-2 slices");
        parsed.setup.stream_len = bytes;
        memcpy(picture.ptr, &parsed.setup, sizeof parsed.setup);
#ifdef NVDEC_PREVIEW
        if (out.preview)
            CHECK(nv12_display_wait_surface(out.preview, dest, timeout_ms),
                  "wait for EGL sampling before reusing decode surface");
#endif
        CHECK(submit_mpeg2_picture(c, timeout_ms, ++index, picture_va, stream_va,
                                  surface_va[dest], surface_va[forward], surface_va[backward]),
              "decode MPEG-2 picture");

        /* A new anchor makes the previous anchor displayable. B pictures
         * arrive after both of their anchors and can be written immediately.
         */
        if (type == MPEG2_PICTURE_B) {
            CHECK(output_frame(&out, surfaces, dest), "write B picture");
        } else {
            if (latest >= 0)
                CHECK(output_frame(&out, surfaces, latest), "write anchor picture");
            older = latest;
            latest = dest;
        }
        next = mpeg2_next_picture(&reader, &parsed);
        CHECK(next < 0 ? next : 0, "parse MPEG-2 picture");
    } while (next);
    CHECK(output_frame(&out, surfaces, latest), "flush final anchor picture");
    if (out.file) {
        int close_rc = fclose(out.file);
        out.file = NULL;
        if (close_rc) {
            perror(output);
            goto fail;
        }
        printf("Decoded %u MPEG-2 pictures to %dx%d NV12 at %s\n", index, WIDTH, HEIGHT, output);
    }
#ifdef NVDEC_PREVIEW
    if (out.reference) {
        CHECK(fgetc(out.reference) == EOF && !ferror(out.reference) ? 0 : -EIO,
              "check NV12 reference length");
        printf("Verified rendered RGBA for all %u frames against %s\n", out.presented, reference);
    }
    if (out.presented)
        printf("Presented %u NV12 DMA-BUF frames\n", out.presented);
#endif
    rc = 0;

fail:
#ifdef NVDEC_PREVIEW
    close_preview(&out);
#endif
    if (out.file)
        fclose(out.file);
    free(out.frame);
    for (unsigned i = 0; i < SURFACE_COUNT; ++i)
        if (surfaces[i].base) munmap(surfaces[i].base, surfaces[i].maplen);
    if (stream.base) munmap(stream.base, stream.maplen);
    if (picture.base) munmap(picture.base, picture.maplen);
    free(reader.data);
    return rc;
}

int main(int argc, char **argv)
{
    struct chan c;
    nvrm_card_info_t cards[NVRM_MAX_DEVICES];
    nvrm_handle hClient = 0, hDev = H_DEV, hSub = H_SUB, hVA = H_VA, h;
    char ver[64];
    const char *ver_override = NULL, *mpeg2_output = NULL, *reference = NULL;
    int display = 0;
    const char *mpeg2_input = "samples/smptebars_mpeg2.ts";
    int minor = 0, host_only = 0, no_wait = 0, timeout_ms = 2000, rc, found = 0;

    memset(&c, 0, sizeof(c));
    c.ctl = c.gpu_fd = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--mpeg2") && i + 1 < argc) mpeg2_output = argv[++i];
        else if (!strcmp(argv[i], "--display")) display = 1;
        else if (!strcmp(argv[i], "--verify") && i + 1 < argc) reference = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) mpeg2_input = argv[++i];
        else if (!strcmp(argv[i], "--host-only")) host_only = 1;
        else if (!strcmp(argv[i], "--no-wait")) no_wait = 1;
        else if (!strcmp(argv[i], "--minor") && i + 1 < argc) minor = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--driver-version") && i + 1 < argc) ver_override = argv[++i];
        else if (!strcmp(argv[i], "--timeout-ms") && i + 1 < argc) timeout_ms = atoi(argv[++i]);
        else { fprintf(stderr, "see the header of nvdec_stagea.c for usage\n"); return 2; }
    }
#ifndef NVDEC_PREVIEW
    if (display) {
        fprintf(stderr, "Build and run nvdec_preview to use --display\n");
        return 2;
    }
#endif
    if (display && mpeg2_output) {
        fprintf(stderr, "--display uses GPU-only import. Run --mpeg2 separately to dump NV12\n");
        return 2;
    }
    if (reference && !display) {
        fprintf(stderr, "--verify requires --display\n");
        return 2;
    }
    if ((mpeg2_output || display) && (host_only || no_wait)) {
        fprintf(stderr, "MPEG-2 decoding requires the NVDEC object and a completion wait\n");
        return 2;
    }
    c.minor = minor;

    /* ---- 1. client, device, subdevice (same order as the library) ---- */
    c.ctl = nvrm_open_ctl();
    if (c.ctl < 0) { fprintf(stderr, "open /dev/nvidiactl: %s\n", strerror(-c.ctl)); return 1; }
    if (ver_override) snprintf(ver, sizeof ver, "%s", ver_override);
    else if (nvrm_read_driver_version(ver, sizeof ver)) { fprintf(stderr, "use --driver-version\n"); return 1; }
    CHECK(nvrm_check_version(c.ctl, ver, 0), "check_version");
    CHECK(nvrm_card_info(c.ctl, cards), "card_info");
    for (int i = 0; i < NVRM_MAX_DEVICES; i++) {
        if (!cards[i].valid || (int)cards[i].minor_number != minor)
            continue;
        found = 1;
#ifdef NVDEC_PREVIEW
        c.card = cards[i];
#endif
        break;
    }
    if (!found) { fprintf(stderr, "no GPU with minor %d\n", minor); goto fail; }

    c.gpu_fd = nvrm_open_gpu(minor);                       /* kept open: grants access */
    if (c.gpu_fd < 0) { fprintf(stderr, "open gpu: %s\n", strerror(-c.gpu_fd)); goto fail; }
    CHECK(nvrm_register_fd(c.gpu_fd, c.ctl), "register_fd");
    CHECK(nvrm_alloc_root(c.ctl, &hClient), "alloc root");
    c.hClient = hClient;

    CHECK(nvrm_alloc_device(c.ctl, hClient, &hDev, minor), "alloc device");
    {   nvrm_nv2080_alloc_t sp = { 0 };
        CHECK(nvrm_alloc(c.ctl, hClient, hDev, &hSub, NV20_SUBDEVICE_0, &sp, sizeof(sp)), "alloc subdevice"); }

    NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS engines = {0};
    CHECK(nvrm_control(c.ctl, hClient, hSub, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2,
                       &engines, sizeof engines), "engine list");
    for (uint32_t i = 0; i < engines.engineCount && i < NV2080_GPU_MAX_ENGINES_LIST_SIZE; ++i) {
        if (NV2080_ENGINE_TYPE_IS_NVDEC(engines.engineList[i])) {
            c.engine_type = engines.engineList[i];
            break;
        }
    }
    if (!c.engine_type) { fprintf(stderr, "no NVDEC engine in the engine list\n"); goto fail; }
    c.engine_instance = NV2080_ENGINE_TYPE_NVDEC_IDX(c.engine_type);
    VLOG("     NVDEC engine type 0x%x (instance %u)\n", c.engine_type, c.engine_instance);

    /* ---- 2. VA space and usermode (doorbell) ---- */
    NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS va_space = {0};
    CHECK(nvrm_alloc(c.ctl, hClient, hDev, &hVA, NV01_MEMORY_VIRTUAL, &va_space, 0),
          "alloc NV01_MEMORY_VIRTUAL");
    NV_HOPPER_USERMODE_A_PARAMS usermode = { .bBar1Mapping = NV_TRUE };
    h = H_USERMODE;
    CHECK(nvrm_alloc(c.ctl, hClient, hSub, &h, HOPPER_USERMODE_A, &usermode, 0), "alloc usermode");
    CHECK(nvrm_map_cpu(c.ctl, minor, hClient, hSub, H_USERMODE, NVC361_NV_USERMODE__SIZE,
                       &c.usermode), "map usermode");

    /* ---- 3. error notifier: sysmem + VA map + ctx-dma ---- */
    CHECK(nvrm_sysmem_alloc(c.gpu_fd, hClient, hDev, H_ERRMEM, ERROR_NOTIFIER_BYTES,
                           SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _WRITE_BACK),
                           &c.errnote), "alloc error notifier");
    CHECK(nvrm_map_memory_dma(c.ctl, hClient, hDev, hVA, H_ERRMEM, 0, ERROR_NOTIFIER_BYTES,
                             DMA_COHERENT, &c.err_va), "map error notifier");
    NV_CONTEXT_DMA_ALLOCATION_PARAMS error_dma = {
        .flags = DRF_DEF(OS03, _FLAGS, _TYPE, _NOTIFIER) |
                 DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
        .hMemory = H_ERRMEM,
        .limit = ERROR_NOTIFIER_BYTES - 1,
    };
    h = H_ERRCTX;
    CHECK(nvrm_alloc(c.ctl, hClient, hDev, &h, NV01_CONTEXT_DMA_FROM_MEMORY, &error_dma, 0),
          "alloc ctx-dma");

    /* ---- 4. push buffer: NV50 virtual range + 64 KiB sysmem mapped into it ---- */
    NV_MEMORY_ALLOCATION_PARAMS pb_virtual = {
        .owner = 0x70757368u, /* 'push' owner tag from the trace. */
        .type = NVOS32_TYPE_DMA,
        .flags = NVOS32_ALLOC_FLAGS_VIRTUAL |
                 NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
                 NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE,
        .size = PUSHBUFFER_VIRTUAL_BYTES,
        .alignment = 0x2000,
    };
    h = H_PBVIRT;
    CHECK(nvrm_alloc(c.ctl, hClient, hDev, &h, NV50_MEMORY_VIRTUAL, &pb_virtual, 0),
          "alloc push-buffer virtual range");
    VLOG("     virtual range at 0x%llx size 0x%llx\n",
         (unsigned long long)pb_virtual.offset, (unsigned long long)pb_virtual.size);
    CHECK(nvrm_sysmem_alloc(c.gpu_fd, hClient, hDev, H_PBMEM, PUSHBUFFER_BYTES,
                           SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _WRITE_COMBINE),
                           &c.pb), "alloc push-buffer sysmem");
    CHECK(nvrm_map_memory_dma(c.ctl, hClient, hDev, H_PBVIRT, H_PBMEM, 0,
                             PUSHBUFFER_BYTES, 0, &c.pb_va), "map push buffer");
    c.ring_va = c.pb_va + PB_RING_OFF;
    memset(c.pb.ptr, 0, PUSHBUFFER_BYTES);

    /* ---- 5. USERD ---- */
    NV_MEMORY_ALLOCATION_PARAMS userd = {
        .owner = hClient,
        .type = NVOS32_TYPE_DMA,
        .flags = NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE,
        .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB),
        .size = USERD_BYTES,
        .alignment = USERD_BYTES,
    };
    h = H_USERD;
    CHECK(nvrm_alloc(c.ctl, hClient, hDev, &h, NV01_MEMORY_LOCAL_USER, &userd, 0), "alloc USERD");
    CHECK(nvrm_map_cpu(c.ctl, minor, hClient, hSub, H_USERD, USERD_BYTES, &c.userd), "map USERD");

    /* ---- 6. the channel ---- */
    NV_CHANNEL_ALLOC_PARAMS channel = {
        .hObjectError = H_ERRCTX,
        .hObjectBuffer = hVA, /* Keep the legacy field as observed in the trace. */
        .gpFifoOffset = c.ring_va,
        .gpFifoEntries = RING_ENTRIES,
        .hUserdMemory = {H_USERD},
        .engineType = c.engine_type,
    };
    h = H_CHAN;
    CHECK(nvrm_alloc(c.ctl, hClient, hDev, &h, BLACKWELL_CHANNEL_GPFIFO_B, &channel, 0),
          "alloc channel");
    c.cid = channel.cid;
    VLOG("     channel id 0x%x, GPFIFO ring va 0x%llx\n", c.cid, (unsigned long long)c.ring_va);
    NVA06F_CTRL_BIND_PARAMS bind = { .engineType = c.engine_type };
    CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NVA06F_CTRL_CMD_BIND, &bind, sizeof bind), "channel bind");
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS schedule = { .bEnable = NV_TRUE };
    CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE,
                       &schedule, sizeof schedule), "channel schedule");
    NVC36F_CTRL_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX_PARAMS notify = { .index = WORK_SUBMIT_NOTIF_INDEX };
    CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NVC36F_CTRL_CMD_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX,
                       &notify, sizeof notify), "set token notif index");
    NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS token = {0};
    CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN,
                       &token, sizeof token), "get work-submit token");
    c.token = token.workSubmitToken;
    VLOG("     work-submit token 0x%x\n", c.token);

    /* ---- 7. NVDEC object on the channel ---- */
    NV_NVDEC_ALLOCATION_PARAMETERS decoder = {
        .size = sizeof decoder,
        .engineInstance = c.engine_instance,
    };
    h = H_NVDEC;
    CHECK(nvrm_alloc(c.ctl, hClient, H_CHAN, &h, NVCFB0_VIDEO_DECODER, &decoder, 0),
          "alloc NVDEC object");
    NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS engine_id = { .hObject = H_NVDEC };
    CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NV906F_CTRL_GET_CLASS_ENGINEID,
                       &engine_id, sizeof engine_id), "get class engine id");
    c.classEngineID = engine_id.classEngineID;
    VLOG("     classEngineID 0x%x classID 0x%x engineID 0x%x\n",
         engine_id.classEngineID, engine_id.classID, engine_id.engineID);

    /* ---- 8. fence memory ---- */
    CHECK(nvrm_sysmem_alloc(c.gpu_fd, hClient, hDev, H_FENCEMEM, FENCE_BYTES, SYS_CACHED, &c.fence),
          "alloc fence memory");
    CHECK(nvrm_map_memory_dma(c.ctl, hClient, hSub, hVA, H_FENCEMEM, 0, FENCE_BYTES,
                             DMA_4KB | DMA_COHERENT, &c.fence_va), "map fence memory");
    memset(c.fence.ptr, 0, FENCE_BYTES);
    VLOG("     fence va 0x%llx\n", (unsigned long long)c.fence_va);

    /* ---- TEST 1: host-class semaphore release (no engine object involved) ---- */
    {
        volatile uint32_t *f = (volatile uint32_t *)c.fence.ptr;
        const uint32_t payload = 0x600d0001u;
        uint32_t w[6] = {
            PB_INC(SUBCH_HOST, NVCA6F_SEM_ADDR_LO, 5),
            (uint32_t)c.fence_va, (uint32_t)(c.fence_va >> 32),   /* SEM_ADDR_LO/HI */
            payload, 0,                                           /* SEM_PAYLOAD_LO/HI */
            0x00000001u,                                          /* SEM_EXECUTE: release */
        };
        printf("test 1: host semaphore release ... ");
        fflush(stdout);
        submit(&c, w, 6);
        if (no_wait) printf("submitted (not waiting)\n");
        else if (wait_fence(f, payload, timeout_ms)) { printf("TIMEOUT (fence=0x%x)\n", *f); goto fail; }
        else printf("OK (fence=0x%x)\n", *f);
    }

    /* ---- TEST 2: NVDEC SET_OBJECT + engine semaphore release ---- */
    if (!host_only) {
        volatile uint32_t *f = (volatile uint32_t *)((uint8_t *)c.fence.ptr + 8);
        const uint32_t payload = 0x600d0002u;
        uint64_t fva = c.fence_va + 8;
        uint32_t w[8] = {
            PB_INC(SUBCH_NVDEC, NVCA6F_SET_OBJECT, 1), c.classEngineID,
            PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_A, 3),                        /* SEMAPHORE_A/B/C */
            (uint32_t)(fva >> 32), (uint32_t)fva, payload,
            PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_D, 1), 0x1,                   /* SEMAPHORE_D: release */
        };
        printf("test 2: NVDEC engine semaphore  ... ");
        fflush(stdout);
        submit(&c, w, 8);
        if (no_wait) printf("submitted (not waiting)\n");
        else if (wait_fence(f, payload, timeout_ms)) { printf("TIMEOUT (fence=0x%x)\n", *f); goto fail; }
        else printf("OK (fence=0x%x)\n", *f);
    }
    if ((mpeg2_output || display) &&
        decode_mpeg2(&c, timeout_ms, mpeg2_input, mpeg2_output, display, reference))
        goto fail;
    printf("GP_GET=%u GP_PUT=%u\n", ((volatile uint32_t *)c.userd.ptr)[0x88 / 4], c.put);
    rc = 0;
    goto done;
fail:
    rc = 1;
done:
    if (c.ctl >= 0 && hClient) nvrm_free(c.ctl, hClient, hClient, hClient);
    if (c.gpu_fd >= 0) close(c.gpu_fd);
    if (c.ctl >= 0) close(c.ctl);
    return rc;
}