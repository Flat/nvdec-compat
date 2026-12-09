/*
 * nvrm.c - single-file userspace wrappers for the NVIDIA Linux kernel module
 *          escape ioctls ('F' magic) and the Resource Manager (RM) API.
 *
 * Build check:   gcc -std=gnu11 -Wall -Wextra -c nvrm.c
 * Self test:     gcc -std=gnu11 -Wall -Wextra -DNVRM_SELFTEST nvrm.c -o nvrm_test
 *
 * PROVENANCE / CONFIDENCE
 * -----------------------
 * Request codes, payload sizes and the field offsets marked [BIN] were measured
 * from libvdpau_nvidia.so 615.78.08 (every _Static_assert below that cites a
 * number is a value seen in that binary). Struct member names follow the public
 * open-gpu-kernel-modules headers (MIT/GPL), which are NOT included here; they
 * are given as "== NAME" comments so you can diff against your vendored copy.
 * Structs marked [UNVERIFIED] have layouts written from memory whose total
 * size could not be cross-checked against the binary.
 *
 * Not included on purpose: NV_MEMORY_ALLOCATION_PARAMS,
 * NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS and the other large class alloc
 * parameter structs. They are version-sensitive; take them from the headers
 * matching the installed kernel module.
 *
 * Return convention for every function that talks to the kernel:
 *     0   success
 *    >0   NV_STATUS reported by RM / the kernel module
 *    <0   -errno from the underlying syscall
 *
 * The kernel module requires the userspace version string to match exactly
 * (see nvrm_check_version()), so build against matching headers/driver.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define NV_A8 __attribute__((aligned(8)))

typedef uint32_t nvrm_handle;
typedef uint64_t nvrm_p64;                       /* user pointer as u64 */
#define NVRM_P64(p) ((nvrm_p64)(uintptr_t)(p))

/* ------------------------------------------------------------------------ */
/* ioctl numbers                                                            */
/* ------------------------------------------------------------------------ */

#define NVRM_IOCTL_MAGIC 'F'
#define NVRM_IOCTL_BASE  200

/* kernel-module escapes (nvidia.ko "nv-ioctl-numbers.h") */
#define NV_ESC_CARD_INFO            (NVRM_IOCTL_BASE + 0)    /* 0xc8 */
#define NV_ESC_REGISTER_FD          (NVRM_IOCTL_BASE + 1)    /* 0xc9 */
#define NV_ESC_ALLOC_OS_EVENT       (NVRM_IOCTL_BASE + 6)    /* 0xce */
#define NV_ESC_FREE_OS_EVENT        (NVRM_IOCTL_BASE + 7)    /* 0xcf */
#define NV_ESC_STATUS_CODE          (NVRM_IOCTL_BASE + 9)    /* 0xd1 */
#define NV_ESC_CHECK_VERSION_STR    (NVRM_IOCTL_BASE + 10)   /* 0xd2 */
#define NV_ESC_IOCTL_XFER_CMD       (NVRM_IOCTL_BASE + 11)   /* 0xd3 */
#define NV_ESC_ATTACH_GPUS_TO_FD    (NVRM_IOCTL_BASE + 12)   /* 0xd4 */
#define NV_ESC_QUERY_DEVICE_INTR    (NVRM_IOCTL_BASE + 13)   /* 0xd5 */
#define NV_ESC_SYS_PARAMS           (NVRM_IOCTL_BASE + 14)   /* 0xd6 */
#define NV_ESC_NUMA_INFO            (NVRM_IOCTL_BASE + 15)   /* 0xd7 */
#define NV_ESC_EXPORT_TO_DMABUF_FD  (NVRM_IOCTL_BASE + 17)   /* 0xd9 */
#define NV_ESC_WAIT_OPEN_COMPLETE   (NVRM_IOCTL_BASE + 18)   /* 0xda */

/* RM escapes ("nv_escape.h") */
#define NV_ESC_RM_ALLOC_MEMORY      0x27
#define NV_ESC_RM_FREE              0x29
#define NV_ESC_RM_CONTROL           0x2a
#define NV_ESC_RM_ALLOC             0x2b
#define NV_ESC_RM_DUP_OBJECT        0x34
#define NV_ESC_RM_MAP_MEMORY        0x4e
#define NV_ESC_RM_UNMAP_MEMORY      0x4f
#define NV_ESC_RM_GET_EVENT_DATA    0x52
#define NV_ESC_RM_MAP_MEMORY_DMA    0x57
#define NV_ESC_RM_UNMAP_MEMORY_DMA  0x58
#define NV_ESC_RM_UPDATE_DEVICE_MAPPING_INFO 0x5e

#define NVRM_REQ(nr, size) _IOC(_IOC_READ | _IOC_WRITE, NVRM_IOCTL_MAGIC, (nr), (size))

/* The library sends payloads larger than this through NV_ESC_IOCTL_XFER_CMD. */
#define NVRM_XFER_THRESHOLD 0x1000

#define NV_OK 0u
#define NV_ERR_INVALID_ARGUMENT 0x1fu            /* [BIN] seen in error paths */
#define NV_ERR_INVALID_OBJECT_HANDLE 0x22u       /* [BIN] seen in error paths */

/* ------------------------------------------------------------------------ */
/* Kernel-module escape structs                                             */
/* ------------------------------------------------------------------------ */

#define NVRM_MAX_DEVICES 32

typedef struct {                                 /* == nv_pci_info_t */
    uint32_t domain;
    uint8_t  bus, slot, function;
    uint16_t vendor_id, device_id;
} nvrm_pci_info_t;

typedef struct {                                 /* == nv_ioctl_card_info_t */
    uint8_t  valid;
    nvrm_pci_info_t pci_info;
    uint32_t gpu_id;
    uint16_t interrupt_line;
    uint64_t reg_address NV_A8;
    uint64_t reg_size    NV_A8;
    uint64_t fb_address  NV_A8;
    uint64_t fb_size     NV_A8;
    uint32_t minor_number;
    uint8_t  dev_name[10];
} nvrm_card_info_t;                              /* escape payload = 32 of these */

typedef struct { int32_t ctl_fd; } nvrm_register_fd_t;       /* == nv_ioctl_register_fd_t */

typedef struct {                                 /* == nv_ioctl_alloc_os_event_t (and free) */
    nvrm_handle hClient;
    nvrm_handle hDevice;
    uint32_t    fd;
    uint32_t    Status;
} nvrm_os_event_t;

typedef struct {                                 /* == nv_ioctl_status_code_t */
    uint32_t domain;
    uint8_t  bus;
    uint8_t  slot;
    uint32_t status;
} nvrm_status_code_t;

#define NVRM_API_VERSION_STRING_LENGTH 64
#define NVRM_VERSION_CMD_STRICT   0
#define NVRM_VERSION_CMD_RELAXED  '1'
#define NVRM_VERSION_CMD_OVERRIDE '2'
#define NVRM_VERSION_REPLY_UNRECOGNIZED 0
#define NVRM_VERSION_REPLY_RECOGNIZED   1
typedef struct {                                 /* == nv_ioctl_rm_api_version_t */
    uint32_t cmd;
    uint32_t reply;
    char     versionString[NVRM_API_VERSION_STRING_LENGTH];
} nvrm_api_version_t;

typedef struct {                                 /* == nv_ioctl_xfer_t */
    uint32_t cmd;
    uint32_t size;
    nvrm_p64 ptr NV_A8;
} nvrm_xfer_t;

typedef struct { uint32_t gpu_ids[NVRM_MAX_DEVICES]; } nvrm_attach_gpus_t;

typedef struct { uint32_t intrStatus; uint32_t status; } nvrm_query_device_intr_t;
typedef struct { uint64_t memblock_size NV_A8; } nvrm_sys_params_t;
typedef struct { int32_t rc; uint32_t adapterStatus; } nvrm_wait_open_complete_t;

typedef struct {                                 /* == nv_blacklist_addresses_t */
    uint64_t addresses[64] NV_A8;
    uint32_t numEntries;
} nvrm_blacklist_addresses_t;

typedef struct {                                 /* == nv_ioctl_numa_info_t */
    uint32_t nid;
    uint32_t status;
    uint64_t memblock_size  NV_A8;
    uint64_t numa_mem_addr  NV_A8;
    uint64_t numa_mem_size  NV_A8;
    uint8_t  use_auto_online;
    uint32_t num_online_memory_blocks;
    nvrm_blacklist_addresses_t offline_addresses;
} nvrm_numa_info_t;

#define NVRM_DMABUF_EXPORT_MAX_HANDLES 128
#define NVRM_DMABUF_MAPPING_DEFAULT    0
#define NVRM_DMABUF_MAPPING_FORCE_PCIE 1
typedef struct {                                 /* == nv_ioctl_export_to_dma_buf_fd_t */
    int32_t  fd;                                 /* in: -1 for first call; out: dma-buf fd */
    nvrm_handle hClient;
    uint32_t totalObjects;
    uint32_t numObjects;
    uint32_t index;
    uint64_t totalSize NV_A8;
    uint8_t  mappingType;
    uint8_t  bAllowMmap;
    nvrm_handle handles[NVRM_DMABUF_EXPORT_MAX_HANDLES];
    uint64_t offsets[NVRM_DMABUF_EXPORT_MAX_HANDLES] NV_A8;
    uint64_t sizes[NVRM_DMABUF_EXPORT_MAX_HANDLES]   NV_A8;
    uint32_t status;
} nvrm_export_dmabuf_t;

/* ------------------------------------------------------------------------ */
/* RM escape structs ("nvos.h")                                             */
/* ------------------------------------------------------------------------ */

typedef struct {                                 /* == NVOS00_PARAMETERS (RM_FREE) */
    nvrm_handle hRoot;
    nvrm_handle hObjectParent;
    nvrm_handle hObjectOld;
    uint32_t    status;
} nvrm_free_t;

typedef struct {                                 /* == NVOS02_PARAMETERS (legacy ALLOC_MEMORY) */
    nvrm_handle hRoot;
    nvrm_handle hObjectParent;
    nvrm_handle hObjectNew;
    uint32_t    hClass;
    uint32_t    flags;
    uint32_t    pad0;
    nvrm_p64    pMemory NV_A8;
    uint64_t    limit   NV_A8;
    uint32_t    status;
} nvrm_alloc_memory_t;

typedef struct {                                 /* == nv_ioctl_nvos02_parameters_with_fd */
    nvrm_alloc_memory_t params;
    int32_t fd;
} nvrm_alloc_memory_fd_t;

typedef struct {                                 /* == NVOS64_PARAMETERS (RM_ALLOC) */
    nvrm_handle hRoot;
    nvrm_handle hObjectParent;
    nvrm_handle hObjectNew;
    uint32_t    hClass;
    nvrm_p64    pAllocParms       NV_A8;
    nvrm_p64    pRightsRequested  NV_A8;
    uint32_t    paramsSize;
    uint32_t    flags;
    uint32_t    status;
} nvrm_alloc64_t;

typedef struct {                                 /* == NVOS54_PARAMETERS (RM_CONTROL) */
    nvrm_handle hClient;
    nvrm_handle hObject;
    uint32_t    cmd;
    uint32_t    flags;
    nvrm_p64    params NV_A8;
    uint32_t    paramsSize;
    uint32_t    status;
} nvrm_control_t;

typedef struct {                                 /* == NVOS55_PARAMETERS (DUP_OBJECT) */
    nvrm_handle hClient;
    nvrm_handle hParent;
    nvrm_handle hObject;
    nvrm_handle hClientSrc;
    nvrm_handle hObjectSrc;
    uint32_t    flags;
    uint32_t    status;
} nvrm_dup_t;

typedef struct {                                 /* == NVOS33_PARAMETERS (MAP_MEMORY) */
    nvrm_handle hClient;
    nvrm_handle hDevice;
    nvrm_handle hMemory;
    uint32_t    pad0;
    uint64_t    offset NV_A8;
    uint64_t    length NV_A8;
    nvrm_p64    pLinearAddress NV_A8;            /* out: cookie, NOT a usable pointer */
    uint32_t    status;
    uint32_t    flags;
} nvrm_map_memory_t;

typedef struct {                                 /* == nv_ioctl_nvos33_parameters_with_fd */
    nvrm_map_memory_t params;
    int32_t fd;                                  /* fd that will be mmap()ed afterwards */
} nvrm_map_memory_fd_t;

typedef struct {                                 /* == NVOS34_PARAMETERS (UNMAP_MEMORY) */
    nvrm_handle hClient;
    nvrm_handle hDevice;
    nvrm_handle hMemory;
    uint32_t    pad0;
    nvrm_p64    pLinearAddress NV_A8;
    uint32_t    status;
    uint32_t    flags;
} nvrm_unmap_memory_t;

typedef struct {                                 /* == NVOS46_PARAMETERS (MAP_MEMORY_DMA), 64 bytes */
    nvrm_handle hClient;                         /* +0x00 [OBS] */
    nvrm_handle hDevice;                         /* +0x04 device, or subdevice for some maps */
    nvrm_handle hDma;                            /* +0x08 virtual-memory object (VA space) */
    nvrm_handle hMemory;                         /* +0x0c physical-memory object */
    uint64_t    offset NV_A8;                    /* +0x10 */
    uint64_t    length NV_A8;                    /* +0x18 */
    uint32_t    flags;                           /* +0x20 seen: 0, 0x10, 0x110, 0x80000100, 0x80000110 */
    uint32_t    flags2;                          /* +0x24 always 0 in the trace */
    uint64_t    aux NV_A8;                       /* +0x28 always 0 in the trace */
    uint64_t    dmaOffset NV_A8;                 /* +0x30 OUT: assigned GPU VA (input 0) */
    uint32_t    status;                          /* +0x38 position assumed; rc already reports failure */
    uint32_t    pad;                             /* +0x3c */
} nvrm_map_dma_t;
/* Layout confirmed from raw payload dumps in a decode trace of libvdpau_nvidia.so
 * 615.78.08 (VA outputs 0x120000000, 0x120001000, ... appear at +0x30). The 64-byte
 * ioctl is this struct itself, not NVOS46+fd. Field names after +0x1f are guesses. */

typedef struct {                                 /* == NVOS47_PARAMETERS (UNMAP_MEMORY_DMA) */
    nvrm_handle hClient;
    nvrm_handle hDevice;
    nvrm_handle hDma;
    nvrm_handle hMemory;
    uint32_t    flags;
    uint64_t    dmaOffset NV_A8;
    uint64_t    size      NV_A8;
    uint32_t    status;
} nvrm_unmap_dma_t;   /* layout confirmed from raw dumps in a decode trace: hMemory is 0, flags at +0x10,
                       * GPU VA at +0x18, size at +0x20 (0 in the trace), status at +0x28 */

typedef struct {                                 /* == NVOS41_PARAMETERS (GET_EVENT_DATA) */
    nvrm_p64 pEvent NV_A8;                       /* -> nvrm_unix_event_t */
    uint32_t MoreEvents;
    uint32_t status;
} nvrm_get_event_t;                              /* [UNVERIFIED layout; size 16 BIN] */

typedef struct {                                 /* == NvUnixEvent */
    nvrm_handle hObject;
    uint32_t    NotifyIndex;
    uint32_t    info32;
    uint16_t    info16;
    uint32_t    status;
} nvrm_unix_event_t;                             /* [UNVERIFIED] */

typedef struct {                                 /* == NVOS56_PARAMETERS */
    nvrm_handle hClient;
    nvrm_handle hDevice;
    nvrm_handle hMemory;
    uint32_t    pad0;
    nvrm_p64    pOldCpuAddress NV_A8;
    nvrm_p64    pNewCpuAddress NV_A8;
    uint32_t    status;
} nvrm_update_mapping_t;                         /* [UNVERIFIED field names; size 40 BIN] */

/* NVOS33 flags, as used by the library [BIN]: bits 1:0 access, 18, 19 */
#define NVRM_MAP_ACCESS_RW           0u
#define NVRM_MAP_ACCESS_RO           1u
#define NVRM_MAP_ACCESS_WO           2u
#define NVRM_MAP_FIXED_ADDR_ALLOWED  (1u << 18)
#define NVRM_MAP_PERSISTENT          (1u << 19)

/* ------------------------------------------------------------------------ */
/* Class / control IDs seen in libvdpau_nvidia.so [BIN]                     */
/* ------------------------------------------------------------------------ */

#define NV01_ROOT                    0x0000u
#define NV01_DEVICE_0                0x0080u     /* [BIN-adjacent] */
#define NV20_SUBDEVICE_0             0x2080u     /* [BIN] hClass at 0x5dfe8 */
#define NV01_EVENT_OS_EVENT          0x0079u

/* NVDEC class priority table in .rodata at 0x69404 [BIN] */
static const uint32_t nvrm_nvdec_classes[] __attribute__((unused)) = {
    0xD1B0, 0xCFB0, 0xCDB0, 0xC9B0, 0xB8B0, 0xC7B0, 0xC6B0, 0xC4B0
};

/* GPFIFO channel classes referenced in code [BIN] */
#define NVRM_CHANNEL_GPFIFO_C46F 0xC46Fu
#define NVRM_CHANNEL_GPFIFO_C56F 0xC56Fu
#define NVRM_CHANNEL_GPFIFO_C86F 0xC86Fu
#define NVRM_CHANNEL_GPFIFO_C96F 0xC96Fu
#define NVRM_CHANNEL_GPFIFO_CA6F 0xCA6Fu
#define NVRM_USERMODE_C361       0xC361u         /* referenced near channel setup */

/* RM control commands issued by the library [BIN] */
#define NV0080_CTRL_CMD_GPU_GET_NUM_SUBDEVICES 0x00800280u  /* params: u32, size 4 [BIN] */
#define NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2   0x00800292u  /* params size 0x324 [BIN] */
#define NVA06F_CTRL_CMD_GPFIFO_SCHEDULE        0xa06f0103u
#define NVA06F_CTRL_CMD_BIND                   0xa06f0104u

typedef struct { uint32_t numSubDevices; } nvrm_get_num_subdevices_t;

#define NVRM_CLASSLIST_V2_MAX 200                /* 4 + 4*200 == 0x324 [BIN] */
typedef struct {
    uint32_t numClasses;
    uint32_t classList[NVRM_CLASSLIST_V2_MAX];
} nvrm_get_classlist_v2_t;

typedef struct {                                 /* == NV0080_ALLOC_PARAMETERS [UNVERIFIED size] */
    uint32_t    deviceId;
    nvrm_handle hClientShare;
    nvrm_handle hTargetClient;
    nvrm_handle hTargetDevice;
    uint32_t    flags;
    uint64_t    vaSpaceSize     NV_A8;
    uint64_t    vaStartInternal NV_A8;
    uint64_t    vaLimitInternal NV_A8;
    uint32_t    vaMode;
} nvrm_nv0080_alloc_t;

typedef struct { uint32_t subDeviceId; } nvrm_nv2080_alloc_t;   /* == NV2080_ALLOC_PARAMETERS */

/* Legacy V1 call (NOT used by libvdpau_nvidia; layout from memory) [UNVERIFIED]:
 * call once with classList == NULL to get the count, then again with a buffer. */
#define NV0080_CTRL_CMD_GPU_GET_CLASSLIST 0x00800201u
typedef struct {
    uint32_t numClasses;
    nvrm_p64 classList NV_A8;
} nvrm_get_classlist_v1_t;

/* ------------------------------------------------------------------------ */
/* Compile-time verification against values measured in the binary          */
/* ------------------------------------------------------------------------ */

#define NVRM_ASSERT_REQ(nr, T, val) \
    _Static_assert(NVRM_REQ(nr, sizeof(T)) == (val), #T " request mismatch")

_Static_assert(sizeof(nvrm_card_info_t) * NVRM_MAX_DEVICES == 2304, "card info");
NVRM_ASSERT_REQ(NV_ESC_REGISTER_FD,         nvrm_register_fd_t,      0xc00446c9u);
NVRM_ASSERT_REQ(NV_ESC_ALLOC_OS_EVENT,      nvrm_os_event_t,         0xc01046ceu);
NVRM_ASSERT_REQ(NV_ESC_FREE_OS_EVENT,       nvrm_os_event_t,         0xc01046cfu);
NVRM_ASSERT_REQ(NV_ESC_STATUS_CODE,         nvrm_status_code_t,      0xc00c46d1u);
NVRM_ASSERT_REQ(NV_ESC_CHECK_VERSION_STR,   nvrm_api_version_t,      0xc04846d2u);
NVRM_ASSERT_REQ(NV_ESC_IOCTL_XFER_CMD,      nvrm_xfer_t,             0xc01046d3u);
NVRM_ASSERT_REQ(NV_ESC_ATTACH_GPUS_TO_FD,   nvrm_attach_gpus_t,      0xc08046d4u);
NVRM_ASSERT_REQ(NV_ESC_QUERY_DEVICE_INTR,   nvrm_query_device_intr_t,0xc00846d5u);
NVRM_ASSERT_REQ(NV_ESC_SYS_PARAMS,          nvrm_sys_params_t,       0xc00846d6u);
NVRM_ASSERT_REQ(NV_ESC_NUMA_INFO,           nvrm_numa_info_t,        0xc23046d7u);
NVRM_ASSERT_REQ(NV_ESC_EXPORT_TO_DMABUF_FD, nvrm_export_dmabuf_t,    0xca3046d9u);
NVRM_ASSERT_REQ(NV_ESC_WAIT_OPEN_COMPLETE,  nvrm_wait_open_complete_t,0xc00846dau);
_Static_assert(NVRM_REQ(NV_ESC_CARD_INFO, sizeof(nvrm_card_info_t) * NVRM_MAX_DEVICES)
               == 0xc90046c8u, "card info request");

NVRM_ASSERT_REQ(NV_ESC_RM_FREE,             nvrm_free_t,             0xc0104629u);
NVRM_ASSERT_REQ(NV_ESC_RM_ALLOC_MEMORY,     nvrm_alloc_memory_fd_t,  0xc0384627u);
NVRM_ASSERT_REQ(NV_ESC_RM_CONTROL,          nvrm_control_t,          0xc020462au);
NVRM_ASSERT_REQ(NV_ESC_RM_ALLOC,            nvrm_alloc64_t,          0xc030462bu);
NVRM_ASSERT_REQ(NV_ESC_RM_DUP_OBJECT,       nvrm_dup_t,              0xc01c4634u);
NVRM_ASSERT_REQ(NV_ESC_RM_MAP_MEMORY,       nvrm_map_memory_fd_t,    0xc038464eu);
NVRM_ASSERT_REQ(NV_ESC_RM_UNMAP_MEMORY,     nvrm_unmap_memory_t,     0xc020464fu);
NVRM_ASSERT_REQ(NV_ESC_RM_GET_EVENT_DATA,   nvrm_get_event_t,        0xc0104652u);
NVRM_ASSERT_REQ(NV_ESC_RM_MAP_MEMORY_DMA,   nvrm_map_dma_t,          0xc0404657u);
_Static_assert(offsetof(nvrm_map_dma_t, dmaOffset) == 0x30, "MAP_DMA VA @+0x30 [BIN trace]");
_Static_assert(offsetof(nvrm_map_dma_t, flags)     == 0x20, "MAP_DMA flags @+0x20 [BIN trace]");
NVRM_ASSERT_REQ(NV_ESC_RM_UNMAP_MEMORY_DMA, nvrm_unmap_dma_t,        0xc0304658u);
NVRM_ASSERT_REQ(NV_ESC_RM_UPDATE_DEVICE_MAPPING_INFO, nvrm_update_mapping_t, 0xc028465eu);

/* offsets read directly from the disassembly [BIN] */
_Static_assert(offsetof(nvrm_alloc64_t, pRightsRequested) == 0x18, "NVOS64 rights @+0x18");
_Static_assert(offsetof(nvrm_alloc64_t, status)           == 0x28, "NVOS64 status @+0x28");
_Static_assert(offsetof(nvrm_alloc64_t, hObjectNew)       == 0x08, "NVOS64 hObjectNew @+8");
_Static_assert(offsetof(nvrm_map_memory_fd_t, fd)         == 0x30, "NVOS33+fd: fd @+0x30");
_Static_assert(offsetof(nvrm_map_memory_t, status)        == 0x28, "NVOS33 status @+0x28");
_Static_assert(offsetof(nvrm_map_memory_t, flags)         == 0x2c, "NVOS33 flags @+0x2c");
_Static_assert(offsetof(nvrm_map_memory_t, pLinearAddress)== 0x20, "NVOS33 linaddr @+0x20");
_Static_assert(offsetof(nvrm_export_dmabuf_t, totalSize)  == 0x18, "dmabuf totalSize");
_Static_assert(offsetof(nvrm_export_dmabuf_t, mappingType)== 0x20, "dmabuf mappingType");
_Static_assert(offsetof(nvrm_export_dmabuf_t, bAllowMmap) == 0x21, "dmabuf bAllowMmap");
_Static_assert(offsetof(nvrm_export_dmabuf_t, handles)    == 0x24, "dmabuf handles");
_Static_assert(offsetof(nvrm_export_dmabuf_t, offsets)    == 0x228,"dmabuf offsets");
_Static_assert(offsetof(nvrm_export_dmabuf_t, sizes)      == 0x628,"dmabuf sizes");
_Static_assert(offsetof(nvrm_export_dmabuf_t, status)     == 0xa28,"dmabuf status");
_Static_assert(sizeof(nvrm_get_classlist_v2_t)            == 0x324,"classlist v2");
_Static_assert(sizeof(nvrm_get_num_subdevices_t)          == 4,    "num subdevices");

/* ------------------------------------------------------------------------ */
/* Low level                                                                */
/* ------------------------------------------------------------------------ */

/*
 * ioctl with the same behavior as the library's wrapper [BIN, 0x58ce0]:
 * retry on EINTR/EAGAIN; payloads above 0x1000 bytes go through XFER_CMD.
 */
int nvrm_ioctl(int fd, unsigned nr, void *arg, size_t size)
{
    unsigned long req = NVRM_REQ(nr, size);
    nvrm_xfer_t xfer;
    int rc;

    if (size > NVRM_XFER_THRESHOLD) {
        xfer.cmd  = nr;
        xfer.size = (uint32_t)size;
        xfer.ptr  = NVRM_P64(arg);
        req = NVRM_REQ(NV_ESC_IOCTL_XFER_CMD, sizeof(xfer));
        arg = &xfer;
    }
    do {
        rc = ioctl(fd, req, arg);
    } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
    return rc < 0 ? -errno : 0;
}

/* ------------------------------------------------------------------------ */
/* Device nodes                                                             */
/* ------------------------------------------------------------------------ */

/* /dev/nvidiactl; flags match the library (O_RDWR|O_CLOEXEC = 0x80002) [BIN]. */
int nvrm_open_ctl(void)
{
    int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

int nvrm_open_gpu(int minor)
{
    char path[32];
    int fd;
    snprintf(path, sizeof(path), "/dev/nvidia%d", minor);
    fd = open(path, O_RDWR | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

/* Parses "/proc/driver/nvidia/version" for the version token (e.g. 615.78.08). */
int nvrm_read_driver_version(char *out, size_t outlen)
{
    char line[512];
    FILE *f = fopen("/proc/driver/nvidia/version", "r");
    if (!f)
        return -errno;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "NVRM version:", 13) != 0)
            continue;
        for (char *tok = strtok(line + 13, " \t\n"); tok; tok = strtok(NULL, " \t\n")) {
            if (tok[0] >= '0' && tok[0] <= '9' && strchr(tok, '.')) {
                snprintf(out, outlen, "%s", tok);
                fclose(f);
                return 0;
            }
        }
    }
    fclose(f);
    return -ENOENT;
}

/* ------------------------------------------------------------------------ */
/* Kernel-module escape wrappers                                            */
/* ------------------------------------------------------------------------ */

/* Strict version handshake. The kernel module rejects a mismatched string. */
int nvrm_check_version(int ctl_fd, const char *version, int relaxed)
{
    nvrm_api_version_t v;
    int rc;
    memset(&v, 0, sizeof(v));
    v.cmd = relaxed ? NVRM_VERSION_CMD_RELAXED : NVRM_VERSION_CMD_STRICT;
    snprintf(v.versionString, sizeof(v.versionString), "%s", version);
    rc = nvrm_ioctl(ctl_fd, NV_ESC_CHECK_VERSION_STR, &v, sizeof(v));
    if (rc)
        return rc;
    return v.reply == NVRM_VERSION_REPLY_RECOGNIZED ? 0 : (int)NV_ERR_INVALID_ARGUMENT;
}

/* cards[] must have room for NVRM_MAX_DEVICES entries. */
int nvrm_card_info(int ctl_fd, nvrm_card_info_t cards[NVRM_MAX_DEVICES])
{
    memset(cards, 0, sizeof(*cards) * NVRM_MAX_DEVICES);
    return nvrm_ioctl(ctl_fd, NV_ESC_CARD_INFO, cards, sizeof(*cards) * NVRM_MAX_DEVICES);
}

/* Called on a per-GPU fd, naming the control fd it belongs to. */
int nvrm_register_fd(int gpu_fd, int ctl_fd)
{
    nvrm_register_fd_t a = { .ctl_fd = ctl_fd };
    return nvrm_ioctl(gpu_fd, NV_ESC_REGISTER_FD, &a, sizeof(a));
}

int nvrm_attach_gpus_to_fd(int fd, const uint32_t *gpu_ids, unsigned count)
{
    nvrm_attach_gpus_t a;
    if (count > NVRM_MAX_DEVICES)
        return -EINVAL;
    memset(&a, 0, sizeof(a));
    memcpy(a.gpu_ids, gpu_ids, count * sizeof(uint32_t));
    return nvrm_ioctl(fd, NV_ESC_ATTACH_GPUS_TO_FD, &a, sizeof(a));
}

int nvrm_status_code(int fd, uint32_t domain, uint8_t bus, uint8_t slot, uint32_t *status)
{
    nvrm_status_code_t s = { .domain = domain, .bus = bus, .slot = slot };
    int rc = nvrm_ioctl(fd, NV_ESC_STATUS_CODE, &s, sizeof(s));
    if (!rc)
        *status = s.status;
    return rc;
}

int nvrm_query_device_intr(int fd, uint32_t *intr_status)
{
    nvrm_query_device_intr_t q;
    int rc;
    memset(&q, 0, sizeof(q));
    rc = nvrm_ioctl(fd, NV_ESC_QUERY_DEVICE_INTR, &q, sizeof(q));
    if (rc)
        return rc;
    *intr_status = q.intrStatus;
    return (int)q.status;
}

int nvrm_sys_params(int fd, uint64_t memblock_size)
{
    nvrm_sys_params_t p = { .memblock_size = memblock_size };
    return nvrm_ioctl(fd, NV_ESC_SYS_PARAMS, &p, sizeof(p));
}

int nvrm_numa_info(int fd, nvrm_numa_info_t *info)
{
    return nvrm_ioctl(fd, NV_ESC_NUMA_INFO, info, sizeof(*info));
}

int nvrm_wait_open_complete(int fd, int32_t *rc_out, uint32_t *adapter_status)
{
    nvrm_wait_open_complete_t w;
    int rc;
    memset(&w, 0, sizeof(w));
    rc = nvrm_ioctl(fd, NV_ESC_WAIT_OPEN_COMPLETE, &w, sizeof(w));
    if (rc)
        return rc;
    *rc_out = w.rc;
    *adapter_status = w.adapterStatus;
    return 0;
}

/* Register an fd the kernel will signal for RM events; poll() it for POLLIN. */
int nvrm_alloc_os_event(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice, int event_fd)
{
    nvrm_os_event_t e = { .hClient = hClient, .hDevice = hDevice, .fd = (uint32_t)event_fd };
    int rc = nvrm_ioctl(ctl_fd, NV_ESC_ALLOC_OS_EVENT, &e, sizeof(e));
    return rc ? rc : (int)e.Status;
}

int nvrm_free_os_event(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice, int event_fd)
{
    nvrm_os_event_t e = { .hClient = hClient, .hDevice = hDevice, .fd = (uint32_t)event_fd };
    int rc = nvrm_ioctl(ctl_fd, NV_ESC_FREE_OS_EVENT, &e, sizeof(e));
    return rc ? rc : (int)e.Status;
}

/*
 * Export RM memory objects as one dma-buf. The ioctl is issued on the control
 * fd the client was created on. n <= NVRM_DMABUF_EXPORT_MAX_HANDLES.
 * On success *dmabuf_fd holds the new fd.
 */
int nvrm_export_dmabuf(int ctl_fd, nvrm_handle hClient, unsigned n,
                       const nvrm_handle *handles, const uint64_t *offsets,
                       const uint64_t *sizes, int allow_mmap, int *dmabuf_fd)
{
    nvrm_export_dmabuf_t e;
    uint64_t total = 0;
    int rc;

    if (n == 0 || n > NVRM_DMABUF_EXPORT_MAX_HANDLES)
        return -EINVAL;
    memset(&e, 0, sizeof(e));
    for (unsigned i = 0; i < n; i++) {
        e.handles[i] = handles[i];
        e.offsets[i] = offsets[i];
        e.sizes[i]   = sizes[i];
        total += sizes[i];
    }
    e.fd = -1;
    e.hClient = hClient;
    e.totalObjects = e.numObjects = n;
    e.index = 0;
    e.totalSize = total;
    e.mappingType = NVRM_DMABUF_MAPPING_DEFAULT;
    e.bAllowMmap = allow_mmap ? 1 : 0;

    rc = nvrm_ioctl(ctl_fd, NV_ESC_EXPORT_TO_DMABUF_FD, &e, sizeof(e));
    if (rc)
        return rc;
    if (e.status)
        return (int)e.status;
    *dmabuf_fd = e.fd;
    return 0;
}

int nvrm_export_dmabuf_one(int ctl_fd, nvrm_handle hClient, nvrm_handle hMemory,
                           uint64_t offset, uint64_t size, int allow_mmap, int *dmabuf_fd)
{
    return nvrm_export_dmabuf(ctl_fd, hClient, 1, &hMemory, &offset, &size, allow_mmap, dmabuf_fd);
}

/* ------------------------------------------------------------------------ */
/* RM wrappers                                                              */
/* ------------------------------------------------------------------------ */

/* Generic NV_ESC_RM_ALLOC (NVOS64). *hNew is in/out: pass the handle you choose. */
int nvrm_alloc(int ctl_fd, nvrm_handle hRoot, nvrm_handle hParent, nvrm_handle *hNew,
               uint32_t hClass, void *params, uint32_t paramsSize)
{
    nvrm_alloc64_t a;
    int rc;
    memset(&a, 0, sizeof(a));
    a.hRoot = hRoot;
    a.hObjectParent = hParent;
    a.hObjectNew = *hNew;
    a.hClass = hClass;
    a.pAllocParms = NVRM_P64(params);
    a.paramsSize = paramsSize;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_ALLOC, &a, sizeof(a));
    if (rc)
        return rc;
    *hNew = a.hObjectNew;
    return (int)a.status;
}

/* Root client (NV01_ROOT, hClass 0) like the library [BIN 0x5afb0]; RM returns the handle. */
int nvrm_alloc_root(int ctl_fd, nvrm_handle *hClient)
{
    nvrm_alloc64_t a;
    int rc;
    memset(&a, 0, sizeof(a));
    a.hClass = NV01_ROOT;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_ALLOC, &a, sizeof(a));
    if (rc)
        return rc;
    *hClient = a.hObjectNew;
    return (int)a.status;
}

int nvrm_alloc_device(int ctl_fd, nvrm_handle hClient, nvrm_handle* hDevice, uint32_t deviceId)
{
    nvrm_nv0080_alloc_t p;
    memset(&p, 0, sizeof(p));
    p.deviceId = deviceId;
    p.hClientShare = 0;              /* 0 = do not share a VA space with another client */
    return nvrm_alloc(ctl_fd, hClient, hClient, hDevice, NV01_DEVICE_0, &p, sizeof(p));
}

int nvrm_alloc_subdevice(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice,
                         nvrm_handle* hSubdevice, uint32_t subDeviceId)
{
    nvrm_nv2080_alloc_t p = { .subDeviceId = subDeviceId };
    return nvrm_alloc(ctl_fd, hClient, hDevice, hSubdevice, NV20_SUBDEVICE_0, &p, sizeof(p));
}

int nvrm_control(int ctl_fd, nvrm_handle hClient, nvrm_handle hObject,
                 uint32_t cmd, void *params, uint32_t paramsSize)
{
    nvrm_control_t c;
    int rc;
    memset(&c, 0, sizeof(c));
    c.hClient = hClient;
    c.hObject = hObject;
    c.cmd = cmd;
    c.params = NVRM_P64(params);
    c.paramsSize = paramsSize;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_CONTROL, &c, sizeof(c));
    return rc ? rc : (int)c.status;
}

int nvrm_free(int ctl_fd, nvrm_handle hRoot, nvrm_handle hParent, nvrm_handle hObject)
{
    nvrm_free_t f = { .hRoot = hRoot, .hObjectParent = hParent, .hObjectOld = hObject };
    int rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_FREE, &f, sizeof(f));
    return rc ? rc : (int)f.status;
}

int nvrm_dup_object(int ctl_fd, nvrm_handle hClient, nvrm_handle hParent, nvrm_handle hObject,
                    nvrm_handle hClientSrc, nvrm_handle hObjectSrc, uint32_t flags)
{
    nvrm_dup_t d = { hClient, hParent, hObject, hClientSrc, hObjectSrc, flags, 0 };
    int rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_DUP_OBJECT, &d, sizeof(d));
    return rc ? rc : (int)d.status;
}

/* Legacy NVOS02 allocation (NV01_MEMORY_*); fd = -1 unless using an OS descriptor. */
int nvrm_alloc_memory_legacy(int ctl_fd, nvrm_alloc_memory_t *p, int fd)
{
    nvrm_alloc_memory_fd_t w;
    int rc;
    w.params = *p;
    w.fd = fd;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_ALLOC_MEMORY, &w, sizeof(w));
    if (rc)
        return rc;
    *p = w.params;
    return (int)p->status;
}

/*
 * Fetch the device's class list. Tries the V2 control the library uses, then
 * the V1 control. On return *n is the number of classes copied into list[]
 * (at most max); *v2_rc / *v1_rc receive each attempt's result (0 = ok,
 * >0 NV_STATUS, <0 -errno, INT_MIN = not attempted) for diagnostics.
 */
int nvrm_get_classlist(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice,
                       uint32_t *list, unsigned max, unsigned *n, int *v2_rc, int *v1_rc)
{
    nvrm_get_classlist_v2_t v2;
    nvrm_get_classlist_v1_t v1;
    unsigned cnt;
    int rc;

    *n = 0;
    *v1_rc = -2147483647 - 1;
    memset(&v2, 0, sizeof(v2));
    rc = nvrm_control(ctl_fd, hClient, hDevice, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &v2, sizeof(v2));
    *v2_rc = rc;
    if (rc == 0 && v2.numClasses > 0 && v2.numClasses <= NVRM_CLASSLIST_V2_MAX) {
        cnt = v2.numClasses < max ? v2.numClasses : max;
        memcpy(list, v2.classList, cnt * sizeof(uint32_t));
        *n = cnt;
        return 0;
    }

    memset(&v1, 0, sizeof(v1));
    rc = nvrm_control(ctl_fd, hClient, hDevice, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &v1, sizeof(v1));
    *v1_rc = rc;
    if (rc == 0 && v1.numClasses > 0) {
        uint32_t *tmp = calloc(v1.numClasses, sizeof(uint32_t));
        if (!tmp)
            return -ENOMEM;
        v1.classList = NVRM_P64(tmp);
        rc = nvrm_control(ctl_fd, hClient, hDevice, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &v1, sizeof(v1));
        *v1_rc = rc;
        if (rc == 0) {
            cnt = v1.numClasses < max ? v1.numClasses : max;
            memcpy(list, tmp, cnt * sizeof(uint32_t));
            *n = cnt;
        }
        free(tmp);
        return rc;
    }
    return *v2_rc ? *v2_rc : rc;
}

/* ---- CPU mapping of RM memory [BIN 0x59637 / 0x58f60] ------------------- */

typedef struct {
    void    *ptr;        /* usable CPU pointer */
    void    *base;       /* page-aligned mmap base (for munmap) */
    size_t   maplen;
    uint64_t cookie;     /* pLinearAddress returned by RM (needed to unmap) */
} nvrm_cpu_map_t;

/*
 * Protocol observed in the library:
 *   1. open a FRESH device fd (/dev/nvidiaN, or /dev/nvidiactl if gpu_minor<0)
 *   2. NV_ESC_RM_MAP_MEMORY on the control fd with that fd in the struct;
 *      RM returns a cookie in pLinearAddress (only its sub-page bits matter)
 *   3. mmap(NULL, pagealign((cookie & pagemask) + length), prot, MAP_SHARED,
 *           fresh_fd, offset 0);  ptr = base | (cookie & pagemask)
 *   4. close(fresh_fd)  (the mapping holds its own reference)
 * prot is taken from flags & 3: 0 -> RW, 1 -> R, 2 -> W.
 */
int nvrm_map_memory_cpu(int ctl_fd, int gpu_minor, nvrm_handle hClient, nvrm_handle hDevice,
                        nvrm_handle hMemory, uint64_t offset, uint64_t length,
                        uint32_t flags, nvrm_cpu_map_t *out)
{
    static const int prot_tab[3] = { PROT_READ | PROT_WRITE, PROT_READ, PROT_WRITE };
    nvrm_map_memory_fd_t m;
    long pg = sysconf(_SC_PAGESIZE);
    size_t maplen;
    void *base;
    int fd, rc;

    if ((flags & 3u) > 2u)
        return -EINVAL;
    fd = gpu_minor < 0 ? open("/dev/nvidiactl", O_RDWR | O_CLOEXEC) : nvrm_open_gpu(gpu_minor);
    if (fd < 0)
        return gpu_minor < 0 ? -errno : fd;

    memset(&m, 0, sizeof(m));
    m.params.hClient = hClient;
    m.params.hDevice = hDevice;
    m.params.hMemory = hMemory;
    m.params.offset = offset;
    m.params.length = length;
    m.params.flags = flags;
    m.fd = fd;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_MAP_MEMORY, &m, sizeof(m));
    if (!rc)
        rc = (int)m.params.status;
    if (rc) {
        close(fd);
        return rc;
    }

    maplen = (size_t)(((m.params.pLinearAddress & (uint64_t)(pg - 1)) + length + pg - 1) & ~(uint64_t)(pg - 1));
    base = mmap(NULL, maplen, prot_tab[flags & 3u], MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        rc = -errno;
        close(fd);
        nvrm_unmap_memory_t u = { hClient, hDevice, hMemory, 0, m.params.pLinearAddress, 0, flags };
        nvrm_ioctl(ctl_fd, NV_ESC_RM_UNMAP_MEMORY, &u, sizeof(u));
        return rc;
    }
    close(fd);
    out->base = base;
    out->maplen = maplen;
    out->cookie = m.params.pLinearAddress;
    out->ptr = (uint8_t *)base + (m.params.pLinearAddress & (uint64_t)(pg - 1));
    return 0;
}

int nvrm_unmap_memory_cpu(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice,
                          nvrm_handle hMemory, nvrm_cpu_map_t *m, uint32_t flags)
{
    nvrm_unmap_memory_t u;
    int rc;
    memset(&u, 0, sizeof(u));
    u.hClient = hClient;
    u.hDevice = hDevice;
    u.hMemory = hMemory;
    u.pLinearAddress = m->cookie;
    u.flags = flags;
    munmap(m->base, m->maplen);
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_UNMAP_MEMORY, &u, sizeof(u));
    memset(m, 0, sizeof(*m));
    return rc ? rc : (int)u.status;
}

/* ---- Memory helpers: protocol observed in a decode trace ------------------ */

/* Control 0xd01 on the client, called before every CPU map: {hObject, 0, kind}.
 * kind 1 -> map through a fresh /dev/nvidiactl fd, kind 2 -> through /dev/nvidiaN.
 * [inferred from the trace; the command's real name is unknown to me] */
#define NVRM_CTRL_MAP_FD_KIND 0x00000d01u
typedef struct { uint32_t hObject; uint32_t pad; uint32_t kind; } nvrm_map_kind_t;
_Static_assert(sizeof(nvrm_map_kind_t) == 12, "map kind params [BIN trace: paramsSize=12]");

int nvrm_map_fd_kind(int ctl_fd, nvrm_handle hClient, nvrm_handle hMemory, uint32_t *kind)
{
    nvrm_map_kind_t p = { hMemory, 0, 0 };
    int rc = nvrm_control(ctl_fd, hClient, hClient, NVRM_CTRL_MAP_FD_KIND, &p, sizeof(p));
    if (!rc)
        *kind = p.kind;
    return rc;
}

/* CPU-map an RM memory object, choosing the fd the way the library does. */
int nvrm_map_cpu(int ctl_fd, int gpu_minor, nvrm_handle hClient, nvrm_handle hDevice,
                 nvrm_handle hMemory, uint64_t length, nvrm_cpu_map_t *out)
{
    uint32_t kind = 0;
    int rc = nvrm_map_fd_kind(ctl_fd, hClient, hMemory, &kind);
    if (rc)
        return rc;
    return nvrm_map_memory_cpu(ctl_fd, kind == 2 ? gpu_minor : -1, hClient, hDevice,
                               hMemory, 0, length, 0, out);
}

/*
 * System memory (class 0x3e) through the legacy NVOS02 call, exactly as traced:
 *   1. open a fresh /dev/nvidiactl fd
 *   2. NV_ESC_RM_ALLOC_MEMORY issued on the registered per-GPU fd, passing the fresh fd
 *   3. mmap(NULL, size, RW, MAP_SHARED, fresh_fd, 0)   -> the CPU mapping
 *   4. close(fresh_fd)
 * flags seen: 0x5010 (error notifier), 0x2010 (push buffer), 0x1010 (semaphores).
 */
int nvrm_sysmem_alloc(int gpu_fd, nvrm_handle hClient, nvrm_handle hDevice, nvrm_handle hMem,
                      uint64_t size, uint32_t flags, nvrm_cpu_map_t *cpu)
{
    nvrm_alloc_memory_t p;
    long pg = sysconf(_SC_PAGESIZE);
    size_t maplen = (size_t)((size + pg - 1) & ~(uint64_t)(pg - 1));
    void *base;
    int fd, rc;

    fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    memset(&p, 0, sizeof(p));
    p.hRoot = hClient;
    p.hObjectParent = hDevice;
    p.hObjectNew = hMem;
    p.hClass = 0x3e;
    p.flags = flags;
    p.limit = size - 1;
    rc = nvrm_alloc_memory_legacy(gpu_fd, &p, fd);
    if (rc) {
        close(fd);
        return rc;
    }
    base = mmap(NULL, maplen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    rc = base == MAP_FAILED ? -errno : 0;
    close(fd);
    if (rc)
        return rc;
    cpu->ptr = cpu->base = base;
    cpu->maplen = maplen;
    cpu->cookie = 0;
    return 0;
}

/*
 * RM_ALLOC of a memory/virtual-memory class (0x40 local user, 0x50a0 virtual) with an
 * NV_MEMORY_ALLOCATION_PARAMS block. Only fields observed in the trace are written;
 * offsets: owner +0x00, type +0x04, flags +0x08, attr +0x18, size +0x40,
 * alignment +0x48; outputs offset +0x50 (GPU VA for virtual classes), size +0x40.
 * paramsSize is passed as 0, as the library does (RM infers it from the class).
 */
static void nvrm_put32(uint8_t *b, size_t off, uint32_t v) { memcpy(b + off, &v, 4); }
static void nvrm_put64(uint8_t *b, size_t off, uint64_t v) { memcpy(b + off, &v, 8); }
static uint32_t nvrm_get32(const uint8_t *b, size_t off) __attribute__((unused));
static uint32_t nvrm_get32(const uint8_t *b, size_t off) { uint32_t v; memcpy(&v, b + off, 4); return v; }
static uint64_t nvrm_get64(const uint8_t *b, size_t off) { uint64_t v; memcpy(&v, b + off, 8); return v; }

int nvrm_alloc_memory_params(int ctl_fd, nvrm_handle hClient, nvrm_handle hParent, nvrm_handle hNew,
                             uint32_t hClass, uint32_t owner, uint32_t type, uint32_t flags,
                             uint32_t attr, uint64_t size, uint64_t alignment,
                             uint64_t *out_offset, uint64_t *out_size)
{
    uint8_t buf[0x100];
    int rc;
    memset(buf, 0, sizeof(buf));
    nvrm_put32(buf, 0x00, owner);
    nvrm_put32(buf, 0x04, type);
    nvrm_put32(buf, 0x08, flags);
    nvrm_put32(buf, 0x18, attr);
    nvrm_put64(buf, 0x40, size);
    nvrm_put64(buf, 0x48, alignment);
    rc = nvrm_alloc(ctl_fd, hClient, hParent, &hNew, hClass, buf, 0);
    if (rc)
        return rc;
    if (out_offset) *out_offset = nvrm_get64(buf, 0x50);
    if (out_size)   *out_size   = nvrm_get64(buf, 0x40);
    return 0;
}

/* Class 0x0002 context-DMA object over a memory object: 32-byte params
 * {hSubDevice, flags, hMemory, pad, offset, limit}; the library passes flags 0x20100000. */
int nvrm_alloc_ctxdma(int ctl_fd, nvrm_handle hClient, nvrm_handle hParent, nvrm_handle hNew,
                      nvrm_handle hMemory, uint32_t flags, uint64_t offset, uint64_t limit)
{
    uint8_t buf[0x40];
    memset(buf, 0, sizeof(buf));
    nvrm_put32(buf, 0x04, flags);
    nvrm_put32(buf, 0x08, hMemory);
    nvrm_put64(buf, 0x10, offset);
    nvrm_put64(buf, 0x18, limit);
    return nvrm_alloc(ctl_fd, hClient, hParent, &hNew, 0x0002, buf, 0);
}

/* ---- GPU virtual address mapping ---------------------------------------- */

/*
 * Map hMemory into the virtual-memory object hDma. The GPU VA is chosen by RM
 * and returned in *gpu_va (input ignored). hDevice is the device handle for most
 * maps; the library uses the subdevice handle for fence memory (flags 0x110).
 */
int nvrm_map_memory_dma(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice, nvrm_handle hDma,
                        nvrm_handle hMemory, uint64_t offset, uint64_t length,
                        uint32_t flags, uint64_t *gpu_va)
{
    nvrm_map_dma_t m;
    int rc;
    memset(&m, 0, sizeof(m));
    m.hClient = hClient;
    m.hDevice = hDevice;
    m.hDma = hDma;
    m.hMemory = hMemory;
    m.offset = offset;
    m.length = length;
    m.flags = flags;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_MAP_MEMORY_DMA, &m, sizeof(m));
    if (rc)
        return rc;
    if (m.status)
        return (int)m.status;
    *gpu_va = m.dmaOffset;
    return 0;
}

int nvrm_unmap_memory_dma(int ctl_fd, nvrm_handle hClient, nvrm_handle hDevice, nvrm_handle hDma,
                          nvrm_handle hMemory, uint32_t flags, uint64_t gpu_va, uint64_t size)
{
    nvrm_unmap_dma_t u;
    int rc;
    memset(&u, 0, sizeof(u));
    u.hClient = hClient;
    u.hDevice = hDevice;
    u.hDma = hDma;
    u.hMemory = hMemory;
    u.flags = flags;
    u.dmaOffset = gpu_va;
    u.size = size;
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_UNMAP_MEMORY_DMA, &u, sizeof(u));
    return rc ? rc : (int)u.status;
}

int nvrm_get_event_data(int ctl_fd, nvrm_unix_event_t *ev, uint32_t *more_events)
{
    nvrm_get_event_t g;
    int rc;
    memset(&g, 0, sizeof(g));
    g.pEvent = NVRM_P64(ev);
    rc = nvrm_ioctl(ctl_fd, NV_ESC_RM_GET_EVENT_DATA, &g, sizeof(g));
    if (rc)
        return rc;
    *more_events = g.MoreEvents;
    return (int)g.status;
}

/* ------------------------------------------------------------------------ */
/* Optional self test: needs an NVIDIA GPU + driver                         */
/* ------------------------------------------------------------------------ */
#ifdef NVRM_SELFTEST
int main(void)
{
    nvrm_card_info_t cards[NVRM_MAX_DEVICES];
    nvrm_handle hClient = 0, hDevice = 0xde000001, hSub = 0xde000002;
    char ver[64];
    int ctl, rc, first = -1;
    uint32_t ids[NVRM_MAX_DEVICES];
    unsigned nids = 0;

    ctl = nvrm_open_ctl();
    if (ctl < 0) { fprintf(stderr, "open ctl: %s\n", strerror(-ctl)); return 1; }

    rc = nvrm_read_driver_version(ver, sizeof(ver));
    if (rc) { fprintf(stderr, "read version: %s\n", strerror(-rc)); return 1; }
    printf("driver %s\n", ver);
    rc = nvrm_check_version(ctl, ver, 0);
    printf("check_version: %d\n", rc);

    rc = nvrm_card_info(ctl, cards);
    printf("card_info: %d\n", rc);
    for (int i = 0; i < NVRM_MAX_DEVICES; i++) {
        if (!cards[i].valid) continue;
        printf("  gpu %d: id=0x%x minor=%u pci=%04x:%02x:%02x.%u dev=%04x\n", i,
               cards[i].gpu_id, cards[i].minor_number, cards[i].pci_info.domain,
               cards[i].pci_info.bus, cards[i].pci_info.slot, cards[i].pci_info.function,
               cards[i].pci_info.device_id);
        ids[nids++] = cards[i].gpu_id;
        if (first < 0) first = (int)cards[i].minor_number;
    }
    if (first < 0) return 1;

    printf("attach_gpus: %d\n", nvrm_attach_gpus_to_fd(ctl, ids, nids));
    rc = nvrm_alloc_root(ctl, &hClient);          printf("alloc_root: %d (h=0x%x)\n", rc, hClient);
    rc = nvrm_alloc_device(ctl, hClient, hDevice, (uint32_t)first);
    printf("alloc_device: %d\n", rc);
    rc = nvrm_alloc_subdevice(ctl, hClient, hDevice, hSub, 0);
    printf("alloc_subdevice: %d\n", rc);

    {
        uint32_t list[NVRM_CLASSLIST_V2_MAX];
        unsigned n = 0, picked = 0;
        int v2rc, v1rc;
        nvrm_get_num_subdevices_t ns = { 0 };

        rc = nvrm_control(ctl, hClient, hDevice, NV0080_CTRL_CMD_GPU_GET_NUM_SUBDEVICES, &ns, sizeof(ns));
        printf("num_subdevices: rc=%d (0x%x) n=%u\n", rc, (unsigned)rc, ns.numSubDevices);

        rc = nvrm_get_classlist(ctl, hClient, hDevice, list, NVRM_CLASSLIST_V2_MAX, &n, &v2rc, &v1rc);
        printf("classlist: rc=%d  v2_rc=%d (0x%x)  v1_rc=%d (0x%x)  classes=%u\n",
               rc, v2rc, (unsigned)v2rc, v1rc, (unsigned)v1rc, n);
        for (unsigned j = 0; j < n; j++)
            printf("%s0x%04x", j ? " " : "  ", list[j]);
        if (n) printf("\n");

        for (size_t k = 0; k < sizeof(nvrm_nvdec_classes) / sizeof(nvrm_nvdec_classes[0]) && !picked; k++)
            for (unsigned j = 0; j < n; j++)
                if (list[j] == nvrm_nvdec_classes[k]) {
                    printf("selected NVDEC class: 0x%04X\n", nvrm_nvdec_classes[k]);
                    picked = 1;
                    break;
                }
        if (!picked)
            printf("no class from the library's NVDEC table (D1B0 CFB0 CDB0 C9B0 B8B0 C7B0 C6B0 C4B0) present\n");
    }

    nvrm_free(ctl, hClient, hClient, hClient);
    close(ctl);
    return 0;
}
#endif