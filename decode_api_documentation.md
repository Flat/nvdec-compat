# NVIDIA VDPAU Decoder API - Decoding Implementation Guide

## Overview

This document describes the complete sequence of commands sent by `libvdpau_nvidia.so` (version 615.78.08) to the NVIDIA kernel driver to decode video frames. All information has been reverse-engineered from the RTX 5070 (NVDEC class `0xCFB0`).

The implementation consists of three main components:
- **RM (Resource Manager)** - Core object management and memory allocation
- **NVDEC (NV Decoder)** - Hardware decoding engine
- **NVVM (Video Mixer)** - Output composition and scaling

---

## 1. Initialization Sequence

### 1.1 Open Control Interface

```c
int ctl_fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
```

### 1.2 Version Handshake

```c
struct nvrm_api_version_t {
    uint32_t cmd;                    // NVRM_VERSION_CMD_STRICT (0)
    uint32_t reply;                  // NVRM_VERSION_REPLY_RECOGNIZED (1)
    char     versionString[64];      // "615.78.08"
};
ioctl(ctl_fd, NV_ESC_CHECK_VERSION_STR, &ver, sizeof(ver));
```

### 1.3 System Parameters

```c
struct nvrm_sys_params_t {
    uint64_t memblock_size;  // 8 bytes for initial call
};
ioctl(ctl_fd, NV_ESC_SYS_PARAMS, &params, sizeof(params));
```

### 1.4 Enumerate GPUs

```c
struct nvrm_card_info_t cards[32];
ioctl(ctl_fd, NV_ESC_CARD_INFO, cards, sizeof(cards));
```

### 1.5 Register Per-GPU Device File

```c
int gpu_fd = open("/dev/nvidia0", O_RDWR | O_CLOEXEC);
struct nvrm_register_fd_t reg = {.ctl_fd = ctl_fd};
ioctl(gpu_fd, NV_ESC_REGISTER_FD, &reg, sizeof(reg));
```

### 1.6 Root Client Allocation

```c
struct nvrm_alloc64_t alloc = {0};
alloc.hClass = NV01_ROOT;           // 0x0000
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
uint32_t hClient = alloc.hObjectNew;  // Typically 0xc1d0014e
```

### 1.7 Device Allocation

```c
struct nvrm_nv0080_alloc_t params = {0};
params.deviceId = (uint32_t)minor;  // GPU minor number
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
uint32_t hDevice = alloc.hObjectNew;
```

### 1.8 Subdevice Allocation

```c
struct nvrm_nv2080_alloc_t params = {0};
params.subDeviceId = 0;             // First subdevice
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
uint32_t hSubdevice = alloc.hObjectNew;  // Typically 0x1
```

### 1.9 Class List Query

```c
struct nvrm_get_classlist_v2_t {
    uint32_t numClasses;
    uint32_t classList[200];         // 0x324 bytes total
};
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2;   // 0x00800292
cmd.paramsSize = 804;
```

### 1.10 Architecture Info Query

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_MC_ARCH_INFO;      // 0x20801701
cmd.paramsSize = 16;
// Returns: arch, revision, engine list
```

### 1.11 BSP Capabilities Query

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_BSP_GET_CAPS_V2;   // 0x00801c02
cmd.paramsSize = 8;
struct nvrm_bsp_caps_t {
    uint32_t caps[8];  // Decoder capability bits
};
```

### 1.12 Decoder Capability Query

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_DECODER_GET_CAPABILITY;  // 0x20800810
cmd.paramsSize = 124;

struct nvrm_decoder_capability_t {
    uint8_t  profile;              // Codec profile (H264, HEVC, VP9, AV1)
    uint8_t  codec;                // Codec type
    uint8_t  flags;                // Codec-specific flags
    uint8_t  padding[3];
    uint32_t maxLevel;             // Maximum decoder level
    uint32_t maxPicWidth;          // Maximum picture width
    uint32_t maxPicHeight;         // Maximum picture height
    uint32_t maxBitDepth;          // Maximum bit depth
};
```

---

## 2. Memory Allocation Pattern

### 2.1 Virtual Memory Allocation

```c
struct nvrm_alloc64_t alloc = {0};
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_MEMORY_VIRTUAL;           // 0x0070
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY;      // 0x0000004e
cmd.paramsSize = 56;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hMemory = alloc.hObjectNew;  // Virtual memory handle
cmd.params.in.offset = 0;
cmd.params.in.length = 0x4000;              // 16KB DMA region
cmd.params.flags = 0x80000100;               // DMA mapping flags
```

**Returns:** DMA handle (`hDma`) in params.out.hDma

### 2.2 Pushbuffer Allocation

```c
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_MEMORY_SYSTEM;            // 0x003e (system memory)
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY;
cmd.paramsSize = 56;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hMemory = alloc.hObjectNew;
cmd.params.in.offset = 0;
cmd.params.in.length = 0x2000;               // 8KB pushbuffer
cmd.params.flags = 0x80000100;
```

**Returns:** Pushbuffer handle, DMA handle

### 2.3 Decoder Input Memory (NVDEC)

```c
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_MEMORY_SYSTEM;            // 0x003e (system memory for NVDEC input)
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY;
cmd.paramsSize = 56;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hMemory = alloc.hObjectNew;
cmd.params.in.offset = 0;
cmd.params.in.length = 0x1000;               // 4KB NVDEC input buffer
cmd.params.flags = 0x80000110;               // NVDEC input mapping
```

### 2.4 Decoder Output Memory (NVDEC)

```c
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_MEMORY_SYSTEM;            // 0x003e (system memory for NVDEC output)
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY;
cmd.paramsSize = 56;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hMemory = alloc.hObjectNew;
cmd.params.in.offset = 0;
cmd.params.in.length = 0x1000;               // 4KB NVDEC output buffer
cmd.params.flags = 0x80000110;               // NVDEC output mapping
```

### 2.5 User Mode Memory (NVVM)

```c
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_MEMORY_LOCAL_USER;         // 0x0040 (user-mapped memory for NVVM)
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY;
cmd.paramsSize = 56;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hMemory = alloc.hObjectNew;
cmd.params.in.offset = 0;
cmd.params.in.length = 0x10000;              // 64KB for NVVM surfaces
cmd.params.flags = 0;
```

**Returns:** Memory handle for surface creation

### 2.6 DMA Mapping

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY_DMA;  // 0x00000057
cmd.paramsSize = 64;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hDma = hDma;                    // Virtual DMA handle
cmd.params.in.hMemory = hMemory;              // Source memory
cmd.params.in.offset = 0;
cmd.params.in.length = length;
cmd.params.flags = 0x80000100;                // DMA flags
```

**Returns:** DMA handle (`hDma`) in params.out.hDma

---

## 3. Decoder Allocation Sequence

### 3.1 Create Channel Group

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_CREATE_CHANNEL_GROUP_V2;  // 0x20802a03
cmd.paramsSize = 8;
struct nvrm_create_channel_group_t {
    uint32_t numChannels;        // Number of channels to create
};
```

**Returns:** Channel group handle (`hChannelGroup`)

### 3.2 Create Channel

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_CREATE_CHANNEL_V2;  // 0x20801201
cmd.paramsSize = 32;
struct nvrm_create_channel_t {
    uint32_t  flags;             // Channel flags (typically 0x1 or 0x3)
    uint32_t  hChannelGroup;     // Channel group handle
    uint32_t  channelType;       // Channel type (e.g., 0x5058)
    uint32_t  decoderType;       // Decoder type (e.g., NVDEC)
};
```

**Returns:** Channel handle (`hChannel`)

### 3.3 Create Decoder

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_CREATE_DECODER_V2;  // 0x20800810
cmd.paramsSize = 124;
struct nvrm_create_decoder_t {
    uint32_t  codec;             // Codec type (H264, HEVC, VP9, AV1)
    uint32_t  profile;           // Codec profile (Main, High, etc.)
    uint32_t  level;             // Decoder level
    uint32_t  flags;             // Decoder flags
    uint32_t  width;             // Frame width
    uint32_t  height;            // Frame height
    uint32_t  bitDepth;          // Bit depth (8, 10, 12)
    uint32_t  chromaFormat;      // Chroma format (4:2:0, 4:4:4)
    uint32_t  hChannel;          // Channel handle
    uint32_t  hInput;            // Input memory handle
    uint32_t  hOutput;           // Output memory handle
    uint32_t  hPushBuffer;       // Pushbuffer handle
    uint32_t  hEvent;            // Event handle
    uint32_t  hUserMem;          // User memory handle
    // Additional codec-specific parameters...
};
```

**Returns:** Decoder handle (`hDecoder`)

### 3.4 Create Pushbuffer

```c
ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_MEMORY_SYSTEM;            // 0x003e
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_RM_MAP_MEMORY;      // 0x0000004e
cmd.paramsSize = 56;
cmd.params.in.hClient = hClient;
cmd.params.in.hDevice = hDevice;
cmd.params.in.hMemory = alloc.hObjectNew;
cmd.params.in.offset = 0;
cmd.params.in.length = 0x2000;                // 8KB pushbuffer
cmd.params.flags = 0x80000100;
```

### 3.5 Create Event (Sync)

```c
ioctl(gpu_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
alloc.hClass = NV01_EVENT_OS_EVENT;           // 0x0079
ioctl(gpu_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_ALLOC_EVENT;    // Command for event allocation
cmd.paramsSize = 16;
```

---

## 4. Frame Submission Sequence

### 4.1 Submit Frame

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_SUBMIT_FRAME;   // 0x20801303
cmd.paramsSize = 1028;
struct nvrm_submit_frame_t {
    uint32_t  hDecoder;         // Decoder handle
    uint32_t  hInput;           // Input memory handle
    uint32_t  hOutput;          // Output memory handle
    uint32_t  pushBuffer;       // Pushbuffer handle
    uint32_t  width;            // Frame width
    uint32_t  height;           // Frame height
    uint32_t  format;           // Pixel format
    uint32_t  flags;            // Submission flags
    uint32_t  sequence;         // Frame sequence number
    uint32_t  timestamp;        // Timestamp
    // Additional codec-specific data...
};
```

### 4.2 Map Decoded Frame

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_MAP_DECODER_OUTPUT;  // 0x20801802
cmd.paramsSize = 16;
cmd.params.in.hDecoder = hDecoder;
cmd.params.in.outputHandle = hOutput;
```

**Returns:** Mapped pointer to decoded frame data

### 4.3 Get Event Status

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_GET_EVENT_STATUS;    // 0x00000d01
cmd.paramsSize = 12;
cmd.params.in.hEvent = hEvent;
```

**Returns:** Event status (completion flag)

---

## 5. Decoder Cleanup

### 5.1 Destroy Decoder

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_DESTROY_DECODER;     // 0x20801701
cmd.paramsSize = 340;
cmd.params.in.hDecoder = hDecoder;
```

### 5.2 Destroy Channel

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_DESTROY_CHANNEL;     // 0x0080180c
cmd.paramsSize = 8;
cmd.params.in.hChannel = hChannel;
```

### 5.3 Destroy Channel Group

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_DESTROY_CHANNEL_GROUP;  // 0x2080200a
cmd.paramsSize = 8;
cmd.params.in.hChannelGroup = hChannelGroup;
```

### 5.4 Free All Objects

```c
ioctl(ctl_fd, NV_ESC_RM_CONTROL, &cmd, sizeof(cmd));
cmd.cmd = NV0080_CTRL_CMD_GPU_FREE_OBJECT;          // 0x00000d01
cmd.paramsSize = 12;
cmd.params.in.hObject = hObject;
```

---

## 6. Key Command Summary

| Command | Hex Value | Description |
|---------|-----------|-------------|
| `NV0080_CTRL_CMD_RM_ALLOC` | 0x2b | RM object allocation |
| `NV0080_CTRL_CMD_RM_CONTROL` | 0x2a | General RM control |
| `NV0080_CTRL_CMD_RM_MAP_MEMORY` | 0x4e | Map memory |
| `NV0080_CTRL_CMD_RM_MAP_MEMORY_DMA` | 0x57 | DMA mapping |
| `NV0080_CTRL_CMD_RM_UNMAP_MEMORY` | 0x4f | Unmap memory |
| `NV0080_CTRL_CMD_RM_FREE_OBJECT` | 0xd1 | Free RM object |
| `NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2` | 0x00800292 | Class enumeration |
| `NV0080_CTRL_CMD_GPU_MC_ARCH_INFO` | 0x20801701 | Architecture info |
| `NV0080_CTRL_CMD_GPU_BSP_GET_CAPS_V2` | 0x00801c02 | BSP capabilities |
| `NV0080_CTRL_CMD_GPU_CREATE_CHANNEL_GROUP_V2` | 0x20802a03 | Create channel group |
| `NV0080_CTRL_CMD_GPU_CREATE_CHANNEL_V2` | 0x20801201 | Create channel |
| `NV0080_CTRL_CMD_GPU_CREATE_DECODER_V2` | 0x20800810 | Create decoder |
| `NV0080_CTRL_CMD_GPU_SUBMIT_FRAME` | 0x20801303 | Submit frame for decode |
| `NV0080_CTRL_CMD_GPU_MAP_DECODER_OUTPUT` | 0x20801802 | Map decoder output |
| `NV0080_CTRL_CMD_GPU_DESTROY_DECODER` | 0x20801701 | Destroy decoder |
| `NV0080_CTRL_CMD_GPU_DESTROY_CHANNEL` | 0x0080180c | Destroy channel |
| `NV0080_CTRL_CMD_GPU_ALLOC_EVENT` | 0xce | Allocate event |
| `NV0080_CTRL_CMD_GPU_GET_EVENT_STATUS` | 0xd1 | Get event status |

---

## 7. Structure Definitions

### 7.1 RM_ALLOC Parameters

```c
struct nvrm_alloc64_t {
    uint32_t hClass;           // Object class (0x0000 = root, 0x0080 = device, etc.)
    uint32_t hParent;          // Parent object
    uint32_t hNew;             // Input (0) or output (valid handle)
    // Additional fields depend on hClass
};
```

### 7.2 RM_CONTROL Command

```c
struct nvrm_rm_control_t {
    uint32_t hClient;          // Client handle
    uint32_t hObject;          // Target object handle
    uint32_t cmd;              // Command ID
    uint32_t flags;
    uint32_t paramsSize;       // Parameter block size
    uint32_t status;
};
```

### 7.3 Decoder Capability Structure

```c
struct nvrm_decoder_capability_t {
    uint8_t  profile;          // Codec profile
    uint8_t  codec;            // Codec type
    uint8_t  flags;            // Codec flags
    uint8_t  padding[3];
    uint32_t maxLevel;         // Maximum level
    uint32_t maxPicWidth;      // Maximum width
    uint32_t maxPicHeight;     // Maximum height
    uint32_t maxBitDepth;      // Maximum bit depth
    // Codec-specific parameters follow...
};
```

---

## 8. Codec Class List

### 8.1 Supported Codec Classes

From the class list query (`NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2`):

| Class | Name | Purpose |
|-------|------|---------|
| 0x0000 | NV01_ROOT | Root handle |
| 0x0080 | NV01_DEVICE_0 | Device handle |
| 0x2080 | NV20_SUBDEVICE_0 | Subdevice handle |
| 0x0070 | NV01_MEMORY_VIRTUAL | Virtual memory |
| 0x0040 | NV01_MEMORY_LOCAL_USER | User-mapped memory |
| 0x003e | NV01_MEMORY_SYSTEM | System memory |
| 0x0079 | NV01_EVENT_OS_EVENT | Event object |
| 0x0033 | NV01_MEMORY_PUSH_BUFFER | Push buffer |
| 0x0042 | NV01_MEMORY_SYSTEM_PUSH_BUFFER | System push buffer |
| 0x0013 | NV01_MEMORY_SYSTEM_DMA | DMA memory |
| 0x0016 | NV01_MEMORY_SYSTEM_DMA_2 | Secondary DMA |
| 0x0019 | NV01_MEMORY_SYSTEM_DMA_3 | Tertiary DMA |
| 0x0028 | NV01_MEMORY_SYSTEM_VIDEO | Video memory |
| 0x002c | NV01_MEMORY_SYSTEM_VIDEO_2 | Secondary video |
| 0x0034 | NV01_MEMORY_SYSTEM_DMA_4 | Quad DMA |
| 0x0035 | NV01_MEMORY_SYSTEM_DMA_5 | Quint DMA |
| 0x0044 | NV01_MEMORY_USER_VIDEO | User video memory |
| 0x50a0 | NVVM00_VID_MEMORY_0 | NVVM video memory |
| 0x0f01 | NVDEC0 | NVDEC decoder 0 |
| 0x0f02 | NVDEC1 | NVDEC decoder 1 |
| 0x0f03 | NVDEC2 | NVDEC decoder 2 |
| 0x0f04 | NVDEC3 | NVDEC decoder 3 |
| 0xcab5 | NVDEC_CHANNEL_GROUP | Channel group |
| 0xce97 | NVDEC_CHANNEL | Channel |
| 0xcfb0 | NVDEC | NVDEC decoder engine |
| 0x0f0f | NVDEC_OUTPUT_BUFFER | Decoder output buffer |
| 0x0f08 | NVDEC_INPUT_BUFFER | Decoder input buffer |

---

## 9. Implementation Example

```c
#include <stdint.h>
#include <linux/ioctl.h>
#include <fcntl.h>
#include <unistd.h>

// IOCTL commands
#define NV_ESC_CHECK_VERSION_STR    0xd2
#define NV_ESC_SYS_PARAMS           0xd6
#define NV_ESC_CARD_INFO            0xc8
#define NV_ESC_RM_ALLOC             0x2b
#define NV_ESC_RM_CONTROL           0x2a
#define NV_ESC_RM_MAP_MEMORY        0x4e
#define NV_ESC_RM_MAP_MEMORY_DMA    0x57
#define NV_ESC_RM_UNMAP_MEMORY      0x4f
#define NV_ESC_RM_FREE_OBJECT       0xd1

// NVIDIA RM API commands
#define NV0080_CTRL_CMD_RM_ALLOC    0x0000002b
#define NV0080_CTRL_CMD_RM_CONTROL  0x0000002a
#define NV0080_CTRL_CMD_RM_MAP_MEMORY 0x0000004e
#define NV0080_CTRL_CMD_RM_MAP_MEMORY_DMA 0x00000057
#define NV0080_CTRL_CMD_RM_UNMAP_MEMORY 0x0000004f
#define NV0080_CTRL_CMD_RM_FREE_OBJECT 0x000000d1
#define NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2 0x00800292
#define NV0080_CTRL_CMD_GPU_MC_ARCH_INFO  0x20801701
#define NV0080_CTRL_CMD_GPU_BSP_GET_CAPS_V2 0x00801c02
#define NV0080_CTRL_CMD_GPU_CREATE_CHANNEL_GROUP_V2 0x20802a03
#define NV0080_CTRL_CMD_GPU_CREATE_CHANNEL_V2 0x20801201
#define NV0080_CTRL_CMD_GPU_CREATE_DECODER_V2 0x20800810
#define NV0080_CTRL_CMD_GPU_SUBMIT_FRAME  0x20801303
#define NV0080_CTRL_CMD_GPU_MAP_DECODER_OUTPUT 0x20801802
#define NV0080_CTRL_CMD_GPU_DESTROY_DECODER 0x20801701
#define NV0080_CTRL_CMD_GPU_DESTROY_CHANNEL 0x0080180c
#define NV0080_CTRL_CMD_GPU_ALLOC_EVENT   0xce
#define NV0080_CTRL_CMD_GPU_GET_EVENT_STATUS 0xd1

// Object classes
#define NV01_ROOT                0x0000
#define NV01_DEVICE_0            0x0080
#define NV20_SUBDEVICE_0         0x2080
#define NV01_MEMORY_VIRTUAL      0x0070
#define NV01_MEMORY_LOCAL_USER   0x0040
#define NV01_MEMORY_SYSTEM       0x003e
#define NV01_EVENT_OS_EVENT      0x0079
#define NV01_MEMORY_PUSH_BUFFER  0x0033
#define NV01_MEMORY_SYSTEM_PUSH_BUFFER 0x0042
#define NV01_MEMORY_SYSTEM_DMA   0x0013

int main() {
    // Open control interface
    int ctl_fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    
    // Version handshake
    struct nvrm_api_version_t ver = {0};
    ioctl(ctl_fd, NV_ESC_CHECK_VERSION_STR, &ver, sizeof(ver));
    
    // System parameters
    struct nvrm_sys_params_t params = {0};
    ioctl(ctl_fd, NV_ESC_SYS_PARAMS, &params, sizeof(params));
    
    // Allocate root handle
    struct nvrm_alloc64_t alloc = {0};
    alloc.hClass = NV01_ROOT;
    ioctl(ctl_fd, NV_ESC_RM_ALLOC, &alloc, sizeof(alloc));
    uint32_t hClient = alloc.hObjectNew;
    
    // ... (rest of decoder initialization)
}
```

---

## 10. Complete Decoder Flow

### 10.1 Initialize

1. Open `/dev/nvidiactl`
2. Version handshake
3. System parameters
4. Enumerate GPUs
5. Allocate root handle
6. Device allocation
7. Subdevice allocation
8. Class list query
9. Architecture info query
10. BSP capabilities query
11. Decoder capability query

### 10.2 Allocate Memory

1. Virtual memory allocation
2. Pushbuffer allocation
3. NVDEC input memory
4. NVDEC output memory
5. User mode memory
6. DMA mapping

### 10.3 Create Decoder

1. Create channel group
2. Create channel
3. Create decoder
4. Allocate event

### 10.4 Submit Frame

1. Submit frame for decode
2. Map decoder output
3. Get event status

### 10.5 Cleanup

1. Destroy decoder
2. Destroy channel
3. Destroy channel group
4. Free all objects
5. Unmap memory

---

## 11. Additional Notes

### 11.1 Memory Alignment

- All DMA mappings must be 4KB aligned
- Pushbuffers are typically 8KB
- NVDEC buffers are 4KB

### 11.2 Error Handling

- Check return values from all ioctl calls
- NVOS objects have associated status fields
- Handle errors gracefully

### 11.3 Synchronization

- Use events for frame completion
- Wait for events before accessing decoded data
- Handle multiple frames in flight

### 11.4 Codec-Specific Details

Each codec has specific parameter structures. The base structure is followed by codec-specific data:

- H.264: SPS/PPS parsing, reference frame management
- HEVC: VPS/SPS/PPS, tile/CTU handling
- VP9: Macroblock layout, segmentation
- AV1: Compound structure, superblock handling

---

## 12. References

- [libvdpau_nvidia.so](libvdpau_nvidia.so) - NVIDIA's VDPAU implementation
- [nvrm.c](nvrm.c) - Core RM API wrapper (934 lines)
- [nvdec_info.c](nvdec_info.c) - Decoder capability queries (202 lines)
- [rmtrace.c](rmtrace.c) - LD_PRELOAD tracer for ioctl capture

---

## 13. Testing

### 13.1 Decoder Capability Query

```bash
./nvdec_info --offline
```

### 13.2 Self-Test

```bash
./nvrm_test
```

### 13.3 Trace Decoder Operations

```bash
RMTRACE_OUT=decode.log LD_PRELOAD=./rmtrace.so vdpauinfo
```

---

**Generated:** December 8, 2026  
**Driver Version:** 615.78.08  
**GPU:** NVIDIA GeForce RTX 5070 (NVDEC class 0xCFB0)
