#define _GNU_SOURCE
#include "submission.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vdpau/vdpau_x11.h>
#include "../rm_channel_580.h"
#include <class/clc06f.h>
#include <class/clca6f.h>
#include "../nvdec_classes.h"
#include <classes/video/clc9b0.h>
#include <classes/video/nvdec_drv.h>

enum { MAX_MAPS = 1024, MAX_CHANNELS = 32, MAX_ENTRIES = 1024, MAX_WORDS = 8192,
       MAX_SETUP = 0x4700, MAX_CAPTURES = 256 };

struct cpu_map {
    uint32_t client, memory;
    int pending_fd;
    uintptr_t ptr, base;
    uint64_t offset, length, delta;
};
struct gpu_map {
    uint32_t client, memory;
    uint64_t va, offset, length;
};
struct picture_methods {
    uint64_t setup, next, stream, cdf;
    unsigned codec;
};
struct fifo {
    uint32_t client, channel, decoder, entries, userd, put;
    uint64_t ring, userd_offset;
    uint64_t seen[MAX_ENTRIES];
    struct picture_methods subchannel[8];
};
static struct cpu_map cpu[MAX_MAPS];
static struct gpu_map gpu[MAX_MAPS];
static struct fifo fifos[MAX_CHANNELS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned captures, renders;
static VdpGetProcAddress *get_proc;
static VdpDecoderRender *render_picture;
static VdpDecoderGetParameters *decoder_parameters;

static uint32_t word(const uint8_t *buf, size_t offset)
{
    uint32_t v;
    memcpy(&v, buf + offset, sizeof v);
    return v;
}

static uint64_t quad(const uint8_t *buf, size_t offset)
{
    uint64_t v;
    memcpy(&v, buf + offset, sizeof v);
    return v;
}

static void remember_cpu(uint32_t client, uint32_t memory, int fd,
                         uint64_t offset, uint64_t length, uint64_t delta)
{
    for (unsigned i = 0; i < MAX_MAPS; ++i)
        if (!cpu[i].length) {
            cpu[i] = (struct cpu_map){ .client = client, .memory = memory, .pending_fd = fd,
                                      .offset = offset, .length = length, .delta = delta };
            return;
        }
}

static void forget_object(uint32_t client, uint32_t handle)
{
    bool root = client == handle;
    for (unsigned i = 0; i < MAX_MAPS; ++i) {
        if (cpu[i].client == client && (root || cpu[i].memory == handle))
            cpu[i].length = 0;
        if (gpu[i].client == client && (root || gpu[i].memory == handle))
            gpu[i].length = 0;
    }
    for (unsigned i = 0; i < MAX_CHANNELS; ++i)
        if (fifos[i].client == client) {
            if (root || fifos[i].channel == handle)
                fifos[i].entries = 0;
            if (fifos[i].decoder == handle)
                fifos[i].decoder = 0;
        }
}

/* R580 alloc_channel.h predates hHandleVASpace. params_size can be a
 * snapshot length when RM infers the allocation size from the class. */
static bool channel_uses_580_layout(const uint8_t *out, size_t size)
{
    uint32_t declared = size == 48 ? word(out, 32) : size == 32 ? word(out, 24) : 0;
    if (declared)
        return rm_channel_uses_580(0, declared);
    FILE *version = fopen("/sys/module/nvidia/version", "r");
    if (!version)
        return false;
    unsigned branch = 0;
    int parsed = fscanf(version, "%u", &branch);
    fclose(version);
    return parsed == 1 && rm_channel_uses_580(branch, 0);
}

void submission_ioctl(unsigned nr, const uint8_t *out, size_t size,
                      const uint8_t *params, size_t params_size)
{
    if (size < 16)
        return;
    uint32_t client = word(out, 0);
    pthread_mutex_lock(&lock);
    if (nr == 0x2b && (size == 32 || size == 40 || size == 48)) {
        /* The 40-byte envelope had two status offsets. Successful allocations
         * in either version have both words zero. */
        uint32_t status = size == 32 ? word(out, 28) : size == 40 ?
                          word(out, 32) | word(out, 36) : word(out, 40);
        uint32_t cls = word(out, 12), handle = word(out, 8);
        if (!status && decoder_class(cls)) {
            for (unsigned i = 0; i < MAX_CHANNELS; ++i)
                if (fifos[i].entries && fifos[i].client == client && fifos[i].channel == word(out, 4))
                    fifos[i].decoder = handle;
        } else if (!status && (cls & 0xff) == 0x6f &&
                   params_size >= offsetof(NV_CHANNEL_ALLOC_PARAMS, gpFifoEntries) + 4) {
            uint32_t entries = word(params, offsetof(NV_CHANNEL_ALLOC_PARAMS, gpFifoEntries));
            for (unsigned i = 0; entries && entries <= MAX_ENTRIES && i < MAX_CHANNELS; ++i)
                if (!fifos[i].entries) {
                    fifos[i] = (struct fifo){ .client = client, .channel = handle, .entries = entries,
                        .ring = quad(params, offsetof(NV_CHANNEL_ALLOC_PARAMS, gpFifoOffset)) };
                    bool old = channel_uses_580_layout(out, size);
                    size_t memory = old ? offsetof(struct rm_channel_580, hUserdMemory) :
                                          offsetof(NV_CHANNEL_ALLOC_PARAMS, hUserdMemory);
                    size_t offset = old ? offsetof(struct rm_channel_580, userdOffset) :
                                          offsetof(NV_CHANNEL_ALLOC_PARAMS, userdOffset);
                    if (params_size >= offset + 8) {
                        fifos[i].userd = word(params, memory);
                        fifos[i].userd_offset = quad(params, offset);
                    }
                    if (cls == PASCAL_CHANNEL_GPFIFO_A && !fifos[i].userd)
                        fifos[i].userd = handle;
                    for (unsigned j = 0; j < 8; ++j)
                        fifos[i].subchannel[j].codec = UINT32_MAX;
                    break;
                }
        }
    } else if (nr == 0x27 && size >= 52 && !word(out, 40) && quad(out, 32) != UINT64_MAX) {
        remember_cpu(client, word(out, 8), (int)word(out, 48), 0, quad(out, 32) + 1, 0);
    } else if (nr == 0x4e && size >= 52 && !word(out, 40)) {
        long page = sysconf(_SC_PAGESIZE);
        if (page > 0)
            remember_cpu(client, word(out, 8), (int)word(out, 48), quad(out, 16),
                         quad(out, 24), quad(out, 32) % (unsigned long)page);
    } else if (nr == 0x57 && size >= 60 && !word(out, 56)) {
        for (unsigned i = 0; i < MAX_MAPS; ++i)
            if (!gpu[i].length) {
                gpu[i] = (struct gpu_map){ client, word(out, 12), quad(out, 48),
                                          quad(out, 16), quad(out, 24) };
                break;
            }
    } else if (nr == 0x58 && size >= 44 && !word(out, 40)) {
        for (unsigned i = 0; i < MAX_MAPS; ++i)
            if (gpu[i].client == client && gpu[i].va == quad(out, 24))
                gpu[i].length = 0;
    } else if (nr == 0x29 && !word(out, 12)) {
        forget_object(client, word(out, 8));
    }
    pthread_mutex_unlock(&lock);
}

void submission_mmap(int fd, void *addr, size_t length)
{
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < MAX_MAPS; ++i) {
        struct cpu_map *m = &cpu[i];
        if (m->length && !m->ptr && m->pending_fd == fd && m->delta < length) {
            m->base = (uintptr_t)addr;
            m->ptr = m->base + m->delta;
            if (m->length > length - m->delta)
                m->length = length - m->delta;
        }
    }
    pthread_mutex_unlock(&lock);
}

void submission_close(int fd)
{
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < MAX_MAPS; ++i)
        if (!cpu[i].ptr && cpu[i].pending_fd == fd)
            cpu[i].length = 0;
    pthread_mutex_unlock(&lock);
}

void submission_unmap(const void *addr, size_t length)
{
    uintptr_t first = (uintptr_t)addr;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < MAX_MAPS; ++i)
        if (cpu[i].ptr && ((cpu[i].base >= first && cpu[i].base - first < length) ||
            (first >= cpu[i].ptr && first - cpu[i].ptr < cpu[i].length)))
            cpu[i].length = 0;
    pthread_mutex_unlock(&lock);
}

static size_t read_va(uint32_t client, uint64_t va, void *out, size_t len)
{
    for (unsigned i = 0; i < MAX_MAPS; ++i) {
        const struct gpu_map *g = &gpu[i];
        if (g->client != client || va < g->va || va - g->va >= g->length)
            continue;
        uint64_t offset = g->offset + (va - g->va);
        for (unsigned j = 0; j < MAX_MAPS; ++j) {
            const struct cpu_map *c = &cpu[j];
            if (c->client != client || c->memory != g->memory || !c->ptr ||
                offset < c->offset || offset - c->offset >= c->length)
                continue;
            uint64_t delta = offset - c->offset;
            size_t count = len;
            if (count > c->length - delta)
                count = c->length - delta;
            if (count > g->length - (va - g->va))
                count = g->length - (va - g->va);
            struct iovec local = { out, count }, remote = { (void *)(c->ptr + delta), count };
            ssize_t got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
            if (got > 0)
                return (size_t)got;
        }
    }
    return 0;
}

static bool read_put(const struct fifo *fifo, uint32_t *put)
{
    if (!fifo->userd || fifo->userd_offset > UINT64_MAX - offsetof(Nvca6fControl, GPPut))
        return false;
    uint64_t offset = fifo->userd_offset + offsetof(Nvca6fControl, GPPut);
    for (unsigned i = 0; i < MAX_MAPS; ++i) {
        const struct cpu_map *map = &cpu[i];
        if (map->client != fifo->client || map->memory != fifo->userd ||
            !map->ptr || offset < map->offset || map->length < sizeof *put ||
            offset - map->offset > map->length - sizeof *put)
            continue;
        struct iovec local = { put, sizeof *put };
        struct iovec remote = { (void *)(map->ptr + offset - map->offset), sizeof *put };
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == sizeof *put &&
            *put < fifo->entries)
            return true;
    }
    return false;
}

static void dump_buffer(FILE *f, uint32_t client, const char *name, uint64_t va, size_t want, const char *sizing)
{
    uint8_t bytes[MAX_SETUP];
    size_t got = read_va(client, va, bytes, want);
    fprintf(f, "  %s va=%#" PRIx64 " bytes=%zu requested=%zu sizing=%s%s\n",
            name, va, got, want, sizing, got ? "" : " unavailable");
    for (size_t i = 0; i < got; ++i) {
        if (i % 16 == 0)
            fprintf(f, "    %04zx:", i);
        fprintf(f, " %02x", bytes[i]);
        if (i % 16 == 15 || i + 1 == got)
            fputc('\n', f);
    }
}

static void decode_methods(FILE *f, struct fifo *fifo, const uint32_t *words, unsigned count)
{
    struct picture_methods *sub = fifo->subchannel;
    for (unsigned i = 0; i < count;) {
        uint32_t header = words[i++];
        unsigned opcode = header >> 29, method = (header & 0x1fff) * 4;
        unsigned n = (header >> 16) & 0x1fff, s = (header >> 13) & 7;
        if (!header || opcode == 4)
            continue;
        if ((opcode != 1 && opcode != 3 && opcode != 5) || n > count - i)
            break;
        for (unsigned j = 0; j < n; ++j) {
            unsigned m = method + (opcode == 1 ? j * 4 : opcode == 5 && j ? 4 : 0);
            uint32_t value = words[i + j];
            if (m == NVC9B0_SET_CONTROL_PARAMS)
                sub[s].codec = value & 15;
            if (m == NVC9B0_SET_DRV_PIC_SETUP_OFFSET && (opcode != 3 || j == 0))
                sub[s].setup = ((uint64_t)value << 8) |
                    (opcode == 3 && n == 2 ? (uint64_t)words[i + 1] << 40 : 0);
            if (m == NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET && (opcode != 3 || j == 0))
                sub[s].next = (uint64_t)value << 8;
            if (m == NVC9B0_SET_IN_BUF_BASE_OFFSET && (opcode != 3 || j == 0))
                sub[s].stream = (uint64_t)value << 8;
            if ((m == NVC9B0_AV1_SET_PROB_TAB_READ_BUF_OFFSET ||
                 m == NVC9B0_VP9_SET_PROB_TAB_BUF_OFFSET) && (opcode != 3 || j == 0))
                sub[s].cdf = (uint64_t)value << 8;
            if (m == NVC9B0_VP9_SET_TILE_SIZE_BUF_OFFSET && (opcode != 3 || j == 0))
                sub[s].next = (uint64_t)value << 8;
            if (m == NVC9B0_EXECUTE && sub[s].setup) {
                bool av1 = sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_AV1;
                bool vp9 = sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_VP9;
                size_t size = av1 ? MAX_SETUP : 4096;
                const char *sizing = "mapping-window";
                uint64_t next = av1 ? sub[s].stream : sub[s].next;
                if (sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_MPEG2 ||
                    sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_MPEG1) {
                    size = sizeof(nvdec_mpeg2_pic_s);
                    sizing = "mpeg2-struct";
                } else if (next > sub[s].setup && next - sub[s].setup <= size) {
                    size = next - sub[s].setup;
                    sizing = "next-buffer";
                }
                dump_buffer(f, fifo->client, "picture setup", sub[s].setup, size, sizing);
                if (av1 && renders == 1 && sub[s].cdf)
                    dump_buffer(f, fifo->client, "AV1 initial CDF", sub[s].cdf, 0x3000, "cdf-window");
                if (vp9 && sub[s].cdf)
                    dump_buffer(f, fifo->client, "VP9 probabilities", sub[s].cdf,
                                sizeof(nvdec_vp9EntropyProbs_t), "vp9-probability-struct");
                if (vp9 && sub[s].next)
                    dump_buffer(f, fifo->client, "VP9 tile records", sub[s].next, 256, "tile-window");
                if (vp9 && sub[s].stream)
                    dump_buffer(f, fifo->client, "VP9 stream prefix", sub[s].stream, 64, "prefix");
                sub[s].setup = 0;
                sub[s].next = 0;
                sub[s].stream = 0;
                sub[s].cdf = 0;
            }
        }
        i += n;
    }
}

static void snapshot(VdpStatus status)
{
    const char *path = getenv("RMTRACE_NVDEC");
    if (!path)
        return;
    /* Open with stdio's internal libc calls, which bypass the preload hooks. */
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    pthread_mutex_lock(&lock);
    ++renders;
    bool channel_found = false;
    for (unsigned i = 0; i < MAX_CHANNELS && captures < MAX_CAPTURES; ++i) {
        struct fifo *q = &fifos[i];
        if (!q->entries || !q->decoder)
            continue;
        channel_found = true;
        uint64_t ring[MAX_ENTRIES];
        size_t bytes = q->entries * sizeof *ring;
        if (read_va(q->client, q->ring, ring, bytes) != bytes) {
            fprintf(f, "render=%u channel=%#x GPFIFO va=%#" PRIx64 " unavailable\n",
                    renders, q->channel, q->ring);
            continue;
        }
        uint32_t put;
        bool have_put = read_put(q, &put);
        unsigned start = have_put ? q->put : 0;
        unsigned count_entries = have_put ? (put + q->entries - start) % q->entries : q->entries;
        for (unsigned k = 0; k < count_entries && captures < MAX_CAPTURES; ++k) {
            unsigned j = (start + k) % q->entries;
            uint64_t entry = ring[j], va = entry & UINT64_C(0xfffffffffc);
            unsigned count = (entry >> 42) & 0x1fffff;
            if (!va || !count || count > MAX_WORDS)
                continue;
            /* Without readable USERD, changes in the ring entry itself are
             * evidence of publication. Its old VA may now hold unrelated words. */
            if (!have_put && q->seen[j] == entry)
                continue;
            uint32_t words[MAX_WORDS];
            if (read_va(q->client, va, words, count * 4) != count * 4)
                continue;
            q->seen[j] = entry;
            fprintf(f, "submission=%u render=%u status=%u client=%#x channel=%#x "
                       "decoder=%#x ring_slot=%u va=%#" PRIx64 " dwords=%u source=%s\n",
                    ++captures, renders, status, q->client, q->channel, q->decoder, j, va, count,
                    have_put ? "userd-put" : "ring-change");
            for (unsigned k = 0; k < count; ++k)
                fprintf(f, "%s%08x%s", k % 8 == 0 ? "  " : " ", words[k],
                        k % 8 == 7 || k + 1 == count ? "\n" : "");
            decode_methods(f, q, words, count);
        }
        if (have_put)
            q->put = put;
    }
    if (!channel_found && captures < MAX_CAPTURES)
        fprintf(f, "render=%u status=%u no tracked NVDEC channel\n", renders, status);
    if (captures == MAX_CAPTURES) {
        fputs("submission capture limit reached\n", f);
        ++captures;
    }
    fclose(f);
    pthread_mutex_unlock(&lock);
}

static VdpStatus traced_render(VdpDecoder decoder, VdpVideoSurface surface,
                               const VdpPictureInfo *picture, uint32_t count,
                               const VdpBitstreamBuffer *buffers)
{
    pthread_mutex_lock(&lock);
    VdpDecoderRender *real = render_picture;
    VdpDecoderGetParameters *parameters = decoder_parameters;
    pthread_mutex_unlock(&lock);
    VdpPictureInfoAV1 av1;
    VdpDecoderProfile profile;
    uint32_t width, height;
    if (picture && parameters &&
        parameters(decoder, &profile, &width, &height) == VDP_STATUS_OK &&
        profile == VDP_DECODER_PROFILE_AV1_MAIN) {
        const VdpPictureInfoAV1 *info = (const VdpPictureInfoAV1 *)picture;
        if (info->allow_intrabc && (info->frame_type == 0 || info->frame_type == 2)) {
            av1 = *info;
            bool replaced = false;
            /* This driver reads a reference pitch even for IntraBC, whose
             * prediction source is the current reconstruction. */
            for (unsigned i = 0; i < 7; ++i)
                if (av1.ref_frame[i].index == VDP_INVALID_HANDLE) {
                    av1.ref_frame[i].index = surface;
                    av1.ref_frame[i].width = width;
                    av1.ref_frame[i].height = height;
                    replaced = true;
                }
            if (replaced) {
                fputs("rmtrace: NVIDIA AV1 IntraBC uses the destination for missing reference slots\n", stderr);
                picture = (const VdpPictureInfo *)&av1;
            }
        }
    }
    VdpStatus status = real(decoder, surface, picture, count, buffers);
    int saved = errno;
    snapshot(status);
    errno = saved;
    return status;
}

static VdpStatus traced_get_proc(VdpDevice device, VdpFuncId function, void **address)
{
    pthread_mutex_lock(&lock);
    VdpGetProcAddress *real = get_proc;
    pthread_mutex_unlock(&lock);
    VdpStatus status = real(device, function, address);
    if (status == VDP_STATUS_OK && function == VDP_FUNC_ID_DECODER_RENDER && *address) {
        void *parameters = NULL, *info_address = NULL;
        const char *information = NULL;
        if (real(device, VDP_FUNC_ID_GET_INFORMATION_STRING, &info_address) == VDP_STATUS_OK &&
            info_address && ((VdpGetInformationString *)info_address)(&information) == VDP_STATUS_OK &&
            information && strstr(information, "NVIDIA VDPAU Driver Shared Library  615.78.08 "))
            real(device, VDP_FUNC_ID_DECODER_GET_PARAMETERS, &parameters);
        pthread_mutex_lock(&lock);
        if (!decoder_parameters)
            decoder_parameters = (VdpDecoderGetParameters *)parameters;
        if (!render_picture)
            render_picture = (VdpDecoderRender *)*address;
        if ((void *)render_picture == *address)
            *address = (void *)traced_render;
        pthread_mutex_unlock(&lock);
    }
    return status;
}

VdpStatus vdp_device_create_x11(Display *display, int screen, VdpDevice *device,
                               VdpGetProcAddress **address)
{
    VdpDeviceCreateX11 *real = (VdpDeviceCreateX11 *)dlsym(RTLD_NEXT, "vdp_device_create_x11");
    if (!real)
        return VDP_STATUS_NO_IMPLEMENTATION;
    VdpStatus status = real(display, screen, device, address);
    if (status == VDP_STATUS_OK && getenv("RMTRACE_NVDEC")) {
        pthread_mutex_lock(&lock);
        if (!get_proc)
            get_proc = *address;
        if (get_proc == *address)
            *address = traced_get_proc;
        pthread_mutex_unlock(&lock);
    }
    return status;
}
