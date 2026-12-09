# NVDEC decode, reference and DMA-BUF surfaces

The table covers the NVDEC video codecs advertised by NVIDIA, with the GeForce RTX 5070 as the reference board. A lossless surface preserves the decoded samples at their original chroma sampling and bit depth. A 16-bit container can hold 10- or 12-bit samples without reducing precision. Profiles, dimensions and coding tools still depend on the GPU. [NVIDIA GPU support matrix, NVDEC section](https://developer.nvidia.com/video-encode-decode-support-matrix) · [SDK 13.1 codec capabilities](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html#video-decoder-capabilities)

NVIDIA documents six direct block-linear CUDA array formats and sizes the registered pool for the decoded picture buffer (DPB). That is public evidence for a shared decode/reference pool. The table maps supported streams to the corresponding precision-preserving format in that list. NVIDIA publishes the codec capabilities and opaque format list separately, so the mapping does not establish that every tuple works with opaque output on every board. Ordinary CUVID mapped output formats describe the consumer surface. Its output-format mask cannot establish the native reference layout or the DRM modifier. [SDK 13.1 direct block-linear output](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html#nvdec-direct-output-to-block-linear-cuda-arrays)

| Codec | Chroma | Bits per component | Lossless surface for export | Documented NVDEC block-linear decode/DPB format family |
| --- | --- | --- | --- | --- |
| MPEG-1 | 4:2:0 | 8 | NV12 | `NV12_Opaque` |
| MPEG-2 | 4:2:0 | 8 | NV12 | `NV12_Opaque`. Kernel-only NV12 decode, references and DMA-BUF import verified |
| MPEG-4 Part 2 | 4:2:0 | 8 | NV12 | `NV12_Opaque` |
| VC-1 | 4:2:0 | 8 | NV12 | `NV12_Opaque` |
| VP8 | 4:2:0 | 8 | NV12 | `NV12_Opaque` |
| H.264 AVC Baseline/Main/High | 4:2:0 | 8 | NV12 | `NV12_Opaque` |
| H.264 AVC High 10 | 4:2:0 | 10 | P010 or P016 | `P016_Opaque` |
| H.264 AVC High 4:2:2 | 4:2:2 | 8 / 10 | NV16 / P210 | `NV16_Opaque` / `P216_Opaque` |
| HEVC Main/Main 10/Main 12 | 4:2:0 | 8 / 10 / 12 | NV12 / P010 / P012, or P016 for 10/12 | `NV12_Opaque` / `P016_Opaque` / `P016_Opaque` |
| HEVC 4:2:2 profiles | 4:2:2 | 8 / 10 / 12 | NV16 / P210 / 16-bit Y + UV planes | `NV16_Opaque` / `P216_Opaque` / `P216_Opaque` |
| HEVC 4:4:4 profiles | 4:4:4 | 8 / 10 / 12 | YUV444 / S410 / S412, or S416 for 10/12 | `YUV444_Opaque` / `YUV444_16Bit_Opaque` / `YUV444_16Bit_Opaque` |
| VP9 profiles 0 and 2 | 4:2:0 | 8 / 10 / 12 | NV12 / P010 / P012, or P016 for 10/12 | `NV12_Opaque` / `P016_Opaque` / `P016_Opaque` |
| AV1 Main (profile 0) | 4:2:0 | 8 / 10 | NV12 / P010 or P016 | `NV12_Opaque` / `P016_Opaque` |

The opaque names omit the SDK's `cudaVideoSurfaceFormat_` prefix. The export formats are candidate descriptions of the actual bytes. P010/P012/P210/S410/S412 require the specified MSB alignment. P016/S416 describe full 16-bit words with the corresponding plane geometry. The importer must interpret those words consistently with the producer. [Linux DRM FourCC definitions](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h)

## Profile and presentation limits

- NVIDIA lists H.264 10-bit and 4:2:2 and HEVC 4:2:2 on Blackwell. For H.264 High 10 and High 4:2:2 the programming guide excludes MBAFF. HEVC 4:4:4 and high-bit-depth 4:2:0 also exist on some earlier GPUs. The published matrix lists VP9 4:2:0 and AV1 Main 8/10-bit. It does not establish VP9 profiles 1/3, AV1 High/Professional or 12-bit AV1 support, H.264 4:4:4, or MPEG-2 4:2:2. [NVIDIA GPU support matrix](https://developer.nvidia.com/video-encode-decode-support-matrix) · [SDK 13.1 codec capabilities](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html#video-decoder-capabilities)
- Monochrome needs only an 8-bit or 16-bit luma plane to carry its decoded samples. A chroma-bearing surface with neutral chroma can also preserve those samples. NVIDIA excludes HEVC YUV400 in its advertised profiles. AV1 Main permits monochrome in the bitstream, but a native luma-only decode/reference allocation is unverified here. Test monochrome separately before advertising it. The SDK also lists hybrid JPEG, which is outside this kernel-only NVDEC video table. [SDK 13.1 programming guide](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html)
- AV1 film grain makes the grain-free reconstruction used for prediction distinct from the grain-applied picture sent to the display. The firmware class exposes a film-grain buffer method. A consumer that applies grain while sampling the exported reconstruction can keep a single persistent DPB pool. The kernel-only grain path still needs verification. Interlaced streams also need separate layout and field-order tests, especially where presentation requests deinterlacing. [NVDEC class methods](../open-gpu-doc/classes/video/clc9b0.h) · [MPEG-2 field-layout experiments](mpeg2-nvdec.md)

## Kernel-only evidence and DMA-BUF constraints

The checked-in firmware headers show a common picture-level `tileFormat`/`tileformat` and `gob_height` pattern for MPEG-2, MPEG-4, VC-1, H.264, HEVC, VP8 and VP9, with TBL, KBL and Tile16x16 selector comments. AV1 lists TBL and KBL. These fields are useful for tracing a shared reconstruction layout. The headers provide no per-codec modifier matrix, and the older HEVC descriptor even comments its chroma field as 4:2:0. Blackwell 4:2:2 and 4:4:4 need the actual firmware parameter blocks and plane addressing used by the driver. [Firmware picture structs](../open-gpu-doc/classes/video/nvdec_drv.h)

The kernel-only prototype verifies progressive MPEG-2 on the RTX 5070 with KBL, `gob_height=0`, and the uncompressed modifier `DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1)`. The same VRAM surfaces serve as decode targets, prediction references and EGL-imported DMA-BUFs. The exact modifier has only been verified for the tested layout. Native decode and reference reads through RM and direct import remain unverified for the other rows. [MPEG-2 implementation and results](mpeg2-nvdec.md)

A DMA-BUF descriptor needs offsets, pitches and a modifier that describe the allocation exactly. The consumer must support that FourCC/modifier pair. In particular:

- **4:2:2 high bit depth.** DRM defines P210 for 10-bit semiplanar bytes. Upstream DRM has no P216 FourCC for 16-bit semiplanar 4:2:2. S212 and S216 are three-plane formats and cannot describe an interleaved UV plane. Importing the Y and UV layers separately as `R16` and `RG1616` is a candidate for a GPU renderer that accepts those layer modifiers and reconstructs the color in a shader. A client requiring a single composed image needs a compatible representation, possibly via GPU repacking. [Linux DRM FourCC definitions](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h)
- **4:4:4 high bit depth.** S410, S412 and S416 describe three planar components in upstream DRM. Check whether the installed consumer supports those formats and their modifiers. Separate `R16` layers are a candidate where the actual hardware plane layout permits them. [Linux DRM FourCC definitions](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h)
- **Verification.** For each codec, depth and sampling, decode a stream with nontrivial chroma and inter prediction into the exportable allocation. Reuse exported pictures as references, then compare the reconstructed planes at full bit depth and verify the GPU import. Test coded sizes that change pitch or GOB height and keep each allocation alive until both reference use and consumer access are complete.
