# NVIDIA VDPAU Decoder API Documentation

## Overview

This document describes the NVIDIA VDPAU decoder API at the kernel driver level, bypassing the standard `libvdpau` library. All information has been reverse-engineered from `libvdpau_nvidia.so` version 615.78.08 running on NVIDIA GeForce RTX 5070.

The kernel-only MPEG-2 prototype directly imports its VRAM-backed decode/reference DMA-BUFs into EGL for display. The bundled SMPTE and moving samples match VDPAU. See [MPEG-2 through NVIDIA RM and NVDEC](docs/mpeg2-nvdec.md) for the implementation and verification commands.

## Hardware compatibility report

Run `make nvdec_compat compat-samples` and `./build/nvdec_compat` to collect GPU and driver inventory and run the available decode and DMA-BUF checks. See the [compatibility app guide](docs/nvdec-compat.md) for options, prerequisites and report details.

## Implementation guides

1. [RM kernel API](docs/rm-kernel-api.md) covers Linux ioctl requests, parameter blocks and return values.
2. [GPU initialization and object classes](docs/gpu-initialization.md) covers GPU selection, fd association, the RM object tree and channel setup.
3. [MPEG-2 decoding and display](docs/mpeg2-nvdec.md) covers firmware inputs, command submission, references, display order and DMA-BUF export.

The [codec feature coverage matrix](docs/nvdec-codec-coverage.md) tracks NVIDIA support, direct decoder implementation, and fixture coverage for each codec.

See the [NVDEC surface matrix](docs/nvdec-surfaces.md) for codec and bit-depth coverage. The [AV1 keyframe replay](docs/av1-nvdec.md) records the first kernel-only AV1 decode and its captured buffer inputs.

## Files in This Project

```
vaapi-nvidia-driver/
├── libvdpau_nvidia.so        # NVIDIA's VDPAU implementation
├── libvdpau_nvidia.so.asm    # objdump disassembly of library
├── nvidia-vaapi-driver/      # Reference: An open source VA-API implementation that uses NVDEC to decode video. Includes some direct driver system.
├── vdpau-va-driver-vp9/      # Reference: An open source VA-API implementation that uses VDPAU to decode video. This project is no longer usable on modern systems due to the lack of DMA-BUF support.
├── open-gpu-kernel-modules/  # Reference: The NVIDIA open source driver source code.
├── samples/                  # Reference: A set of video files in various codecs.
├── src/rm.c                  # Core RM API wrapper
├── src/report.c              # GPU inventory and VDPAU capability predictions
├── src/decode/              # Codec-specific compat tests
├── src/trace/               # Batch capture script and RM ioctl tracer
├── Makefile                  # Build config
└── README.md                 # This documentation

```
Run `make` to build the compatibility app and preload tracer in `build/`. Run `./build/nvdec_compat --info-only` to see the predicted VDPAU profile limits without submitting decode tests.

Capture a set of VDPAU runs with the [batch tracer](docs/nvdec-compat.md#capture-a-vdpau-trace).
The first command uses FFmpeg on the generated videos. The second uses mpv on two files.

```sh
./build/trace-vdpau -o vdpau-traces.tar.gz
./build/trace-vdpau --client mpv -o mpv-traces.tar.gz samples/compat/{mpeg2-ipb.ts,h264-ip.h264}
```

To preload the tracer in another client directly:

```sh
RMTRACE_OUT=trace.log LD_PRELOAD="$PWD/build/rmtrace.so" vdpauinfo
```

---

## Early VDPAU reverse-engineering notes

The historical notes below preserve the initial disassembly and capability findings. Follow the implementation guides above for the verified allocation and decode sequence.

## 1. Initialization Sequence

The following sequence must be completed before any decoder operations:

### 1.1 Open Control Interface

```c
int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
```

### 1.2 Version Handshake

```c
struct nvrm_api_version_t {
    uint32_t cmd;                    // NVRM_VERSION_CMD_STRICT (0)
    uint32_t reply;                  // NVRM_VERSION_REPLY_RECOGNIZED (1)
    char     versionString[64];      // "615.78.08"
};
ioctl(fd, NV_ESC_CHECK_VERSION_STR, &ver, sizeof(ver));
```

### 1.3 System Parameters

```c
struct nvrm_sys_params_t {
    uint64_t memblock_size;  // 8 bytes for initial call
};
ioctl(fd, NV_ESC_SYS_PARAMS, &params, sizeof(params));
```

### 1.4 Enumerate GPUs

```c
struct nvrm_card_info_t cards[32];
ioctl(fd, NV_ESC_CARD_INFO, cards, sizeof(cards));
```

### 1.5 Register Per-GPU Device File

```c
int gpu_fd = open("/dev/nvidia0", O_RDWR | O_CLOEXEC);
struct nvrm_register_fd_t reg = {.ctl_fd = fd};
ioctl(gpu_fd, NV_ESC_REGISTER_FD, &reg, sizeof(reg));
```

### 1.6 Root Client Allocation

```c
struct nvrm_alloc64_t alloc = {0};
alloc.hClass = NV01_ROOT;           // 0x0000
ioctl(fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
uint32_t hClient = alloc.hObjectNew;
```

### 1.7 Device Allocation

```c
struct nvrm_nv0080_alloc_t params = {0};
params.deviceId = (uint32_t)minor;  // GPU minor number
ioctl(fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
uint32_t hDevice = alloc.hObjectNew;
```

### 1.8 Subdevice Allocation

```c
struct nvrm_nv2080_alloc_t params = {0};
params.subDeviceId = 0;             // First subdevice
ioctl(fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
uint32_t hSubdevice = alloc.hObjectNew;
```

### 1.9 Class List Query

```c
struct nvrm_get_classlist_v2_t {
    uint32_t numClasses;
    uint32_t classList[200];         // 0x324 bytes total
};
ioctl(fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2;   // 0x00800292
cmd.paramsSize = 804;
cmd.flags = 0;
ioctl(fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
```

### 1.10 GPU Info Queries

```c
// Get GPU name
struct gpu_name_t {
    uint32_t flags;
    char name[64];
};
cmd.cmd = NV2080_CTRL_CMD_GPU_NAME_STRING;  // 0x20800110

// Get architecture
struct arch_info_t {
    uint32_t arch, impl, rev, subrev;
};
cmd.cmd = NV2080_CTRL_CMD_MC_ARCH_INFO;     // 0x20801701

// Get engine list
struct engine_list_t {
    uint32_t n;
    uint32_t types[84];
};
cmd.cmd = NV2080_CTRL_CMD_GPU_ENGINE_LIST;  // 0x20800170
```

### 1.11 BSP Caps Query

```c
struct bsp_caps_t {
    uint8_t caps[8];
    uint32_t instance;
};
cmd.cmd = NV0080_CTRL_CMD_BSP_GET_CAPS_V2;  // 0x00801c02
```

---

## 2. Decoder Allocation (PARTIAL)

### 2.1 Get Number of Subdevices

```c
struct nvrm_get_num_subdevices_t {
    uint32_t numSubDevices;
};
ioctl(fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_GET_NUM_SUBDEVICES;  // 0x00800280
cmd.paramsSize = 4;
ioctl(fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
```

### 2.2 GPFIFO Channel Setup (from trace)

The library allocates GPFIFO channels before decoder creation:

```c
// Allocate virtual memory
struct nvrm_alloc64_t alloc = {0};
alloc.hClass = NV01_MEMORY_VIRTUAL;  // 0x0070
ioctl(fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));

// Allocate local memory
alloc.hClass = NV01_MEMORY_LOCAL_USER;  // 0x0040
ioctl(fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));

// Map DMA
struct nvrm_map_dma_fd_t map = {0};
map.params.hClient = hClient;
map.params.hDevice = hDevice;
map.params.hDma = hDma;
map.params.hMemory = hMemory;
map.params.offset = 0;
map.params.length = size;
map.params.flags = 0x80000100;
map.params.dmaOffset = 0;
map.fd = -1;
ioctl(fd, NV_ESC_RM_MAP_MEMORY_DMA, &map, sizeof(map));
```

### 2.3 Decoder Allocation Command (UNKNOWN)

**MISSING:** The actual decoder allocation command has not been identified yet. The trace shows:

```
CONTROL hClient=0xc1d00d4d hObject=0x3 cmd=0x2080200a  flags=0x0 paramsSize=8
    params in (8 bytes)
      0000: 02 00 00 00 02 00 00 00
```

Possible commands to investigate:
- `0x2080200a` - subdevice command (purpose unknown)
- `0x0080180c` - device command (possibly decoder-related)
- Other commands in the `0x2080*` range

### 2.4 Decoder Surface Setup

**MISSING:** Video surface creation commands (`VdpVideoSurfaceCreate`) are not yet identified.

---

## 3. Decoder Capability Queries (IMPLEMENTED)

### 3.1 BSP Caps to Capability Mask

```c
uint32_t decoder_mask(uint32_t arch, const uint8_t caps[8])
{
    uint32_t edx = 0xffdu - (caps[2] & 1u);
    uint32_t m;
    if (caps[1] & 1u)
        m = edx;
    else
        m = 0x2000u | edx | 0x5000u;  // HEVC family bits
    if ((caps[0] & 1u) && (caps[4] & 0x10u))
        m |= 0x8000u;  // 10-bit capable
    if (arch > 0x170u)
        m |= 0x10000u; // AV1
    return m;
}
```

### 3.2 Capability Table Structure

```c
struct cap_row {
    uint32_t profile;  // Codec profile ID
    uint32_t bit;      // Capability bit flag
    uint32_t level;    // Decoder level
};

static const struct cap_row cap_table[] = {
    {  1, 0x00008,   3 },  // MPEG1
    {  2, 0x00008,   3 },  // MPEG2_SIMPLE
    {  6, 0x00001,  51 },  // H264_BASELINE
    {  7, 0x00001,  51 },  // H264_MAIN
    {  8, 0x00001,  51 },  // H264_HIGH
    { 22, 0x00001,  51 },  // H264_CONSTRAINED_BASELINE
    { 23, 0x00001,  51 },  // H264_EXTENDED
    { 24, 0x00001,  51 },  // H264_PROGRESSIVE_HIGH
    { 25, 0x00001,  51 },  // H264_CONSTRAINED_HIGH
    { 26, 0x00001,  51 },  // H264_HIGH_444_PREDICTIVE
    { 27, 0x00800,   1 },  // VP9_PROFILE_0
    { 100, 0x01000, 153 }, // HEVC_MAIN
    { 101, 0x01000, 153 }, // HEVC_MAIN_10
    { 103, 0x04000, 153 }, // HEVC_MAIN_12
    { 105, 0x02000, 153 }, // HEVC_MAIN_444
    { 106, 0x02000, 153 }, // HEVC_MAIN_444_10
    { 107, 0x10000, 16 },  // AV1_MAIN
    { 108, 0x10000, 16 },  // AV1_HIGH (not present in RTX 5070)
};
```

### 3.3 Per-Capability Limits

```c
struct lim {
    unsigned width, height, macroblocks;
};

static const struct lim limits[] = {
    { 2048, 2048, 0x2000 },  // MPEG-4 / DivX
    { 2048, 2048, 0x1ffe },  // VC-1
    { 4096, 4096, 0x10000 }, // H.264, MPEG-2
    { 8192, 8192, 0x40000 }, // VP9, HEVC, AV1
};
```

---

## 4. Memory Management

### 4.1 Memory Classes

| Class ID | Name | Purpose |
|----------|------|---------|
| `0x0000` | NV01_ROOT | Root client handle |
| `0x0040` | NV01_MEMORY_LOCAL_USER | CPU-accessible local memory |
| `0x0070` | NV01_MEMORY_VIRTUAL | Virtual memory (GPFIFO) |
| `0x0079` | NV01_EVENT_OS_EVENT | OS event objects |
| `0x2080` | NV20_SUBDEVICE_0 | Decoder subdevice |

### 4.2 Memory Allocation

```c
struct nvrm_alloc64_t alloc = {0};
alloc.hClass = NV01_MEMORY_LOCAL_USER;  // or other class
alloc.pAllocParms = NULL;
alloc.paramsSize = 0;
ioctl(fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
```

### 4.3 DMA Mapping

```c
struct nvrm_map_dma_fd_t map = {0};
map.params.hClient = hClient;
map.params.hDevice = hDevice;
map.params.hDma = hDma;           // Virtual memory object
map.params.hMemory = hMemory;     // Physical memory
map.params.offset = 0;
map.params.length = size;
map.params.flags = 0x80000100;
map.params.dmaOffset = *gpu_va;   // Input/output GPU VA
map.fd = -1;
ioctl(fd, NV_ESC_RM_MAP_MEMORY_DMA, &map, sizeof(map));
```

### 4.4 Memory Unmapping

```c
struct nvrm_unmap_dma_t unmap = {0};
unmap.hClient = hClient;
unmap.hDevice = hDevice;
unmap.hDma = hDma;
unmap.hMemory = hMemory;
unmap.flags = flags;
unmap.dmaOffset = gpu_va;
unmap.size = size;
ioctl(fd, NV_ESC_RM_UNMAP_MEMORY_DMA, &unmap, sizeof(unmap));
```

---

## 5. Key IOCTL Numbers Reference

| Function | Magic | Req | Cmd | Description |
|----------|-------|-----|-----|-------------|
| CHECK_VERSION_STR | 'F' | 0xd2 | - | Version handshake |
| CARD_INFO | 'F' | 0xc8 | - | Enumerate GPUs |
| REGISTER_FD | 'F' | 0xc9 | - | Register per-GPU fd |
| RM_ALLOC | 'F' | 0x2b | - | Allocate object |
| RM_CONTROL | 'F' | 0x2a | varies | Generic control |
| RM_FREE | 'F' | 0x29 | - | Free object |
| RM_MAP_MEMORY | 'F' | 0x4e | - | Map physical memory |
| RM_MAP_MEMORY_DMA | 'F' | 0x57 | - | DMA mapping |
| RM_UNMAP_MEMORY | 'F' | 0x4f | - | Unmap memory |
| RM_UNMAP_MEMORY_DMA | 'F' | 0x58 | - | Unmap DMA |
| RM_GET_EVENT_DATA | 'F' | 0x52 | - | Get event data |

---

## 6. Class IDs Reference

| Class ID | Name | Purpose |
|----------|------|---------|
| `0x0000` | NV01_ROOT | Root handle |
| `0x0080` | NV01_DEVICE_0 | Device object |
| `0x2080` | NV20_SUBDEVICE_0 | Decoder subdevice |
| `0x0070` | NV01_MEMORY_VIRTUAL | Virtual memory |
| `0x0079` | NV01_EVENT_OS_EVENT | Event objects |
| `0x0040` | NV01_MEMORY_LOCAL_USER | Local memory |
| `0xc661` | USERMODE_* | User mode memory |
| `0xc46f` | CHANNEL_GPFIFO_C46F | GPFIFO channel |
| `0xc96f` | CHANNEL_GPFIFO_C96F | GPFIFO channel |

---

## 7. Decoder Commands (Partially Identified)

### 7.1 GPU Control Commands

```c
// Subdevice allocation
0x2080200a  // Purpose unknown, used in trace

// Device command
0x0080180c  // Purpose unknown

// Class list queries
0x00800292  // GPU_GET_CLASSLIST_V2
0x00800201  // GPU_GET_CLASSLIST (legacy)

// Number of subdevices
0x00800280  // GPU_GET_NUM_SUBDEVICES

// Architecture info
0x20801701  // MC_ARCH_INFO

// GPU name
0x20800110  // GPU_NAME_STRING

// Engine list
0x20800170  // GPU_ENGINE_LIST

// BSP caps
0x00801c02  // BSP_GET_CAPS_V2
```

### 7.2 GPFIFO Channel Commands

```c
0x906f0101  // GPFIFO bind
0xa06f0103  // GPFIFO schedule
0xa06f0104  // GPFIFO bind
```

---

## 8. Decoder Profiles Reference

### 8.1 H.264

| Profile ID | Name | Capability Bit | Max Level | Max Width | Max Height |
|------------|------|----------------|-----------|-----------|------------|
| 6 | H264_BASELINE | 0x1 | 51 | 65536 | 65536 |
| 7 | H264_MAIN | 0x1 | 51 | 65536 | 65536 |
| 8 | H264_HIGH | 0x1 | 51 | 65536 | 65536 |
| 22 | H264_CONSTRAINED_BASELINE | 0x1 | 51 | 65536 | 65536 |
| 23 | H264_EXTENDED | 0x1 | 51 | 65536 | 65536 |
| 24 | H264_PROGRESSIVE_HIGH | 0x1 | 51 | 65536 | 65536 |
| 25 | H264_CONSTRAINED_HIGH | 0x1 | 51 | 65536 | 65536 |
| 26 | H264_HIGH_444_PREDICTIVE | 0x1 | 51 | 65536 | 65536 |

### 8.2 HEVC

| Profile ID | Name | Capability Bit | Max Level | Max Width | Max Height |
|------------|------|----------------|-----------|-----------|------------|
| 100 | HEVC_MAIN | 0x1000 | 153 | 262144 | 262144 |
| 101 | HEVC_MAIN_10 | 0x1000 | 153 | 262144 | 262144 |
| 103 | HEVC_MAIN_12 | 0x4000 | 153 | 262144 | 262144 |
| 105 | HEVC_MAIN_444 | 0x2000 | 153 | 262144 | 262144 |
| 106 | HEVC_MAIN_444_10 | 0x2000 | 153 | 262144 | 262144 |

### 8.3 VP9

| Profile ID | Name | Capability Bit | Max Level | Max Width | Max Height |
|------------|------|----------------|-----------|-----------|------------|
| 27 | VP9_PROFILE_0 | 0x800 | 1 | 262144 | 262144 |

### 8.4 AV1

| Profile ID | Name | Capability Bit | Max Level | Max Width | Max Height |
|------------|------|----------------|-----------|-----------|------------|
| 107 | AV1_MAIN | 0x10000 | 16 | 262144 | 262144 |

### 8.5 VC-1

| Profile ID | Name | Capability Bit | Max Level | Max Width | Max Height |
|------------|------|----------------|-----------|-----------|------------|
| 9 | VC1_SIMPLE | 0x10 | 1 | 8190 | 2048 |
| 10 | VC1_MAIN | 0x20 | 2 | 8190 | 2048 |
| 11 | VC1_ADVANCED | 0x40 | 4 | 8190 | 2048 |

---

## 9. Known Limitations

### 9.1 Not Reproduced

1. **Second per-GPU mask at `gpu_object+0x1c`** - Not found in kernel space, only `+0x60` is modeled
2. **Video surface creation** - `VdpVideoSurfaceCreate` command not identified
3. **Output surface** - Command structure unknown
4. **Bitmap table** - Unknown
5. **Video mixer table** - Unknown
6. **Decoder start command** - Not identified
7. **Frame submit commands** - Not identified
8. **Synchronization events** - Partially implemented

### 9.2 RTX 5070 Specific

From the trace log, the RTX 5070 has:
- **Architecture**: `0x1b0` (impl 5, rev 0xa1, subrev 1)
- **NVDEC class**: `0xCFB0` (1 instance)
- **BSP caps**: `01 00 00 00 16 00 00 00`
- **Engines**: `0x1, 0x9, 0xd, 0x10, 0x13, 0x1b, 0x22, 0x26, 0x2b, 0x33` (10 total)

Supported codecs:
- H.264 (all profiles up to level 5.1)
- HEVC (main, main 10/12/444 profiles)
- VP9 (profile 0 and 2)
- AV1 (main profile)
- VC-1 (all profiles)
- MPEG-2 (level 3)

Not supported:
- MPEG-1
- HEVC main still profile
- VP9 profile 1 and 3
- AV1 high and professional profiles

---

## 10. Next Steps for Complete Implementation

### 10.1 Immediate Priorities

1. **Identify decoder allocation command**
   - Analyze `0x2080200a` in trace
   - Check for similar commands in `0x2080*` range

2. **Video surface creation**
   - Search trace for surface-related commands
   - Look for patterns in memory allocation sequences

3. **Capability query commands**
   - Find `VdpDecoderQueryCapabilities` equivalent
   - Map profile bits to decoder objects

4. **Stream submission**
   - Identify frame submit command
   - Implement synchronization

### 10.2 Analysis Tools

```bash
# Analyze the trace for decoder-specific patterns
grep -E "(decoder|Decoder|DECODER)" vdpauinfo-trace.log

# Find all subdevice commands
grep "hObject=0x3" vdpauinfo-trace.log

# Look for memory patterns
grep -E "(ALLOC|MAP)" vdpauinfo-trace.log | grep -i decoder
```

---

## 11. Example Usage Pattern

```c
#include "nvrm.c"

int main(void)
{
    int ctl_fd;
    nvrm_handle hClient = 0;
    nvrm_handle hDevice = 0;
    nvrm_handle hSubdevice = 0;
    
    // 1. Open and initialize
    ctl_fd = nvrm_open_ctl();
    nvrm_check_version(ctl_fd, "615.78.08", 0);
    nvrm_card_info(ctl_fd, cards);
    
    // 2. Register GPU
    int gpu_fd = nvrm_open_gpu(0);
    nvrm_register_fd(gpu_fd, ctl_fd);
    
    // 3. Allocate handles
    nvrm_alloc_root(ctl_fd, &hClient);
    nvrm_alloc_device(ctl_fd, hClient, &hDevice, 0);
    nvrm_alloc_subdevice(ctl_fd, hClient, hDevice, &hSubdevice, 0);
    
    // 4. Get class list
    uint32_t classes[200];
    unsigned n;
    nvrm_get_classlist(ctl_fd, hClient, hDevice, classes, 200, &n, NULL, NULL);
    
    // 5. Query capabilities
    bsp_caps_t caps = {0};
    nvrm_control(ctl_fd, hClient, hDevice, 
                  NV0080_CTRL_CMD_BSP_GET_CAPS_V2, &caps, sizeof(caps));
    
    // 6. Allocate memory for frames
    nvrm_handle hMem;
    nvrm_alloc(ctl_fd, hClient, hDevice, &hMem, 
               NV01_MEMORY_LOCAL_USER, NULL, 0);
    
    // ... decoder operations ...
    
    // Cleanup
    nvrm_free(ctl_fd, hClient, hClient, hClient);
    close(gpu_fd);
    close(ctl_fd);
    
    return 0;
}
```

---

## 12. References

- **src/rm.c** - Core RM API wrapper
- **src/report.c** - Decoder capability queries
- **vdpauinfo-trace.log** - Captured ioctl sequences from libvdpau
- **decode.log** - Decoder operation logs
- **Makefile** - Build configuration

---

## 13. Contact / Issues

For questions about specific commands or if you discover new patterns, please analyze the trace logs and compare with the kernel module headers from `linux-source.tar.gz` or your vendor's package.
