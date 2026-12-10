#ifndef COMPAT_CHANNEL_H
#define COMPAT_CHANNEL_H
#include "rm.h"
#include <nvmisc.h>
#include <class/clca6f.h>
#include <classes/video/clc9b0.h>
#include <classes/host/clc46f.h>

#define PB_INC(subch, method, count) \
    ((NVC46F_DMA_INCR_OPCODE_VALUE << 29) | ((uint32_t)(count) << 16) | \
     ((uint32_t)(subch) << 13) | ((uint32_t)(method) >> 2))
#define SUBCH_HOST 0u
#define SUBCH_NVDEC 2u
#define SUBCH_HOST_ACQUIRE 4u

enum {
    SYS_NONCONTIGUOUS = DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS),
    SYS_CACHED = SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _CACHED),
    DMA_4KB = DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB),
    DMA_COHERENT = DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE),
    DMA_DEFER_TLB = DRF_DEF(OS46, _FLAGS, _DEFER_TLB_INVALIDATION, _TRUE),
    PB_SLOT_BYTES = 0x200,
};

struct channel {
    const struct rm_device *rm;
    const char *step;
    rm_mapping usermode, userd, pb, fence, errnote;
    uint64_t pb_va, fence_va, err_va;
    uint32_t token, put;
};

int channel_open(struct channel *c, const struct rm_device *rm, NvU32 engine);
void channel_close(struct channel *c);
/* Serial suite only. Wait for each picture release before submitting another. */
int channel_submit(struct channel *c, const uint32_t *words, size_t count);
int channel_wait(const struct channel *c, size_t offset, uint32_t value);
int channel_invalidate(const struct channel *c);
int channel_map(const struct channel *c, NvHandle handle, size_t bytes, NvU32 flags, uint64_t *va);
int channel_sysmem(const struct channel *c, NvHandle handle, size_t size, rm_mapping *map);
int channel_surface(const struct channel *c, NvHandle handle, size_t size, rm_mapping *map, uint64_t *va);
#endif
