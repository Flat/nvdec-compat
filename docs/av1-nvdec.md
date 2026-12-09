# AV1 through NVIDIA RM and NVDEC

A kernel-only replay decoded the first AV1 keyframe from [the SMPTE fixture](../samples/smptebars_av1.mp4) on a GeForce RTX 5070 with NVIDIA driver 615.78.08. The RM submission used the same GPFIFO setup as [MPEG-2](mpeg2-nvdec.md), with AV1-specific methods and buffers. After CPU detiling for verification, all 345,600 NV12 bytes matched both NVIDIA CUVID and dav1d. The replay consumed captured firmware parameters and probability-table data. Generating those inputs from an arbitrary AV1 stream remains open.

## Capture and reference

Remux a single packet to IVF and generate the two independent reference files. IVF carries the OBU stream with a short file and packet header, so the replay does not require an MP4 demuxer.

```sh
ffmpeg -v error -i samples/smptebars_av1.mp4 -map 0:v:0 -frames:v 1 -c:v copy -f ivf key.ivf
ffmpeg -v error -c:v av1_cuvid -i key.ivf -frames:v 1 -pix_fmt nv12 -f rawvideo cuvid.nv12
ffmpeg -v error -c:v libdav1d -i key.ivf -frames:v 1 -pix_fmt nv12 -f rawvideo dav1d.nv12
cmp cuvid.nv12 dav1d.nv12
```

Use [rmtrace](../rmtrace.c) on the CUVID run to collect the RM memory handles and GPU mappings. A GDB breakpoint at the entry to `cuvidMapVideoFrame64` stops after the AV1 decode submission and before CUVID prepares the pitch-linear output. Dump the readable `/dev/nvidiactl` mappings at that point. Join each explicit `RM_MAP_MEMORY` call to the following `mmap` and to `RM_MAP_MEMORY_DMA` by client and memory handle. Find the video pushbuffer by scanning for the application and control packet pair below. Compare the captured input stream against the IVF packet and the descriptor against the firmware header before replaying. The trace was used to discover the command stream. No CUDA or CUVID calls were used during replay.

## Firmware inputs for the first keyframe

| Input | Captured value |
| --- | --- |
| `nvdec_av1_pic_s` | 572 bytes on the checked-in ABI. Frame type 0, shown, coded frame 640×360, 8-bit 4:2:0, 64×64 superblocks, one tile, base Q index 96, film grain disabled. `current_frame.stride[]` is `{40,40}` in 16-byte units. |
| AV1 stream buffer | 905 bytes. The 928-byte IVF payload begins with temporal delimiter and sequence/frame header data. The stream passed to NVDEC starts 23 bytes into that packet and contains the tile bytes through packet end. |
| Tile record | At descriptor allocation `+0x300`, first bytes `0a 06 00 00 00 00 89 03 00 00 00 00 00 00 00 00`. This record combines the superblock dimensions (10×6) with stream bounds 0 and 905. The in-tree header defines multiple tile record versions. Preserve the captured layout for this replay. |
| Other descriptor-relative buffers | Global motion `+0x1300`, film grain `+0x1400`, status `+0x4700`. |
| Probability tables | Two separate `0x3000`-byte mappings are used by the read and write methods. The read data is an input to entropy decoding. It still needs to be reproduced from public AV1 defaults or traced to its initialization path. |
| Filter scratch | Relative offsets from `SET_FILTER_BUFFER_OFFSET` in units of 256 bytes, in descriptor order, were `0, 0x5a, 0x8a, 0x3d2, 0xc2, 0x40e`. Preserve the footprint of the captured mapping while validating any changes. |

[NVIDIA picture descriptor, reference, tile and scratch definitions](../open-gpu-doc/classes/video/nvdec_drv.h#L1452)

## Commands in capture order

Create the `0xcfb0` decoder as a child of the Blackwell `0xca6f` channel and bind it with `SET_OBJECT`. The captured CUVID channel used subchannel 4 for NVDEC. The standalone replay used subchannel 2, where the prototype had already selected the decoder. CUVID programmed watchdog `0x186a00` and used host acquires on its own synchronization buffers. The replay used the prototype's serial submission and its own completion semaphore.

For each address row, CUVID used a non-incrementing packet with two dwords. For the observed subchannel 4 the header is `0x60028000 | (method >> 2)`. The first payload is the low dword of the byte VA shifted right by 8 and the second was zero at the captured addresses. During replay the pairs were regenerated from the new aligned VAs. The traces all use addresses below 1 TiB, so the handling of higher VA bits remains unverified. The application, control, picture index and execute rows use the ordinary incrementing packet with a single payload.

| Method(s) | Captured value or byte VA | Purpose |
| --- | --- | --- |
| `SET_APPLICATION_ID` (`0x200`) | `0x12` | Observed application ID. The in-tree C9B0 application-ID enums do not name this value. |
| `SET_CONTROL_PARAMS` (`0x400`) | `0x5205a` | AV1, GPU timer, error concealment, MB timer, event logging, and production run environment per the C9B0 fields. |
| `SET_DRV_PIC_SETUP_OFFSET`, `SET_IN_BUF_BASE_OFFSET` | `0x120049000`, `0x120180000` | Firmware descriptor and tile payload. |
| `SET_PICTURE_LUMA_OFFSETn`, `SET_PICTURE_CHROMA_OFFSETn`, alternating for `n=0..6` | `0x120400000`, `0x12063c000` for each pair | Picture plane bindings. The capture repeats the same pair on this keyframe. It does not establish inter-picture slot assignments. |
| `SET_COLOC_DATA_OFFSET`, `SET_NVDEC_STATUS_OFFSET`, `SET_PICTURE_INDEX` | `0x1200e0000`, `0x12004d700`, `0` | Collocated data, hardware status area and first picture index. |
| `SET_TILE_SIZE_BUF_OFFSET`, `AV1_SET_GLOBAL_MODEL_BUF_OFFSET`, `AV1_SET_FILM_GRAIN_BUF_OFFSET` | `0x120049300`, `0x12004a300`, `0x12004a400` | Tile geometry/stream record, global motion and film-grain storage. |
| `AV1_SET_SEGMENT_READ_BUF_OFFSET`, `AV1_SET_SEGMENT_WRITE_BUF_OFFSET` | `0x1200e0000`, `0x1200e4000` | Segmentation state input and output. |
| `AV1_SET_COL_MV{0,1,2}_READ_BUF_OFFSET`, `AV1_SET_COL_MVWRITE_BUF_OFFSET` | `0x1200e0000` for all four | Temporal motion-vector input and output. The keyframe does not exercise inter-frame reads. |
| `SET_FILTER_BUFFER_OFFSET`, `SET_INTRA_TOP_BUF_OFFSET` | `0x120120000`, `0x120163800` | Filtering and intra top scratch. |
| `AV1_SET_PROB_TAB_READ_BUF_OFFSET`, `AV1_SET_PROB_TAB_WRITE_BUF_OFFSET` | `0x12002e000`, `0x12002b000` | Entropy probability table input and output. |
| Method `0x4dc` | `0x120161a00` | Points inside the captured filter allocation. Exact purpose remains unconfirmed. |
| `SET_PICTURE_LUMA_OFFSET8`, `SET_PICTURE_CHROMA_OFFSET8` | `0x120400000`, `0x12063c000` | Same planes again. The role of slot 8 relative to slots 0–6 needs an inter-frame trace. |
| `EXECUTE` | `0` | Launch decode. Follow with an NVDEC semaphore release at a valid fence VA and wait for completion. |

[NVIDIA NVDEC methods and fields](../open-gpu-doc/classes/video/clc9b0.h) · [NVIDIA pushbuffer packet definitions](../open-gpu-doc/classes/host/clc46f.h)

## Replay and compare

The standalone probe remapped the captured setup, stream and probability-table data into a 2 MiB system-memory scratch mapping. Offsets within that mapping were derived by subtracting `0x120000000` from the old scratch address. Scratch areas outside the captured input blocks were initially zero, and the captured status prefix was cleared before launch. The two old plane addresses were relocated to one fresh `NV01_MEMORY_LOCAL_USER` allocation of `0x5a000` bytes with Y at offset 0 and UV at `0x3c000`. The prototype initialized the GPU page tables and signaled a new fence. This confirms that the two AV1 plane methods can address planes within a single allocation for this keyframe.

The capture had `tileformat=1` and `gob_height=0`. The relocated output matched the MPEG-2 progressive byte layout, with pitch 640, two GOBs stacked per block, 8-byte luma tile rows and 16-byte UV tile rows. The comparison used the same detiler as the MPEG-2 diagnostic dump. The first four status dwords after replay were `0, 0, 0x1f8, 0`. The generic status header labels those fields, but the pixel comparison is the correctness check. The NV12 SHA-256 was `5110073c1f25b80b1277c2282f10c66f7a14a972d32b758d42178e0518253735`.

The matching byte layout makes the MPEG-2 DRM modifier a candidate for AV1 8-bit 4:2:0. This experiment verified reconstructed pixels through CPU readback. AV1 DMA-BUF import, reference reads and 10-bit output still need hardware tests.

## Remaining AV1 work

The next independent replay should generate the descriptor, tile bounds and initial probability table from public input data. For inter pictures, trace a moving stream that refreshes multiple reference slots. Track the eight AV1 reference-map entries separately from the seven active references. A reference may carry a reconstructed surface, entropy state, a segmentation map and temporal motion-vector data. Use the primary-reference mapping to identify which state is inherited and verify that `show_existing_frame` can present a retained reconstruction without a new decode. Then test multi-tile frames, 10-bit surfaces, film grain and DMA-BUF import. [Firmware reference and scratch definitions](../open-gpu-doc/classes/video/nvdec_drv.h#L1414) · [VA-API reference-slot mapping in the local backend](../nvidia-vaapi-driver/src/av1.c#L432)
