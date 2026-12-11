# Direct HEVC decode and EGL import

The compatibility suite decodes a generated 640×360 progressive 8-bit 4:2:0 Main Annex B stream. It contains an IDR followed by eleven single-slice P pictures with one active past reference and no display reordering. GStreamer parses the parameter sets and slice headers. The Linux NVIDIA kernel driver submits the compressed pictures to NVDEC without CUVID or VDPAU. The suite independently decodes the same fixture with FFmpeg and compares the native EGL output for every frame.

```sh
make nvdec_compat compat-samples
./build/nvdec_compat
```

## Submission and references

1. Open a CFB0 decode object and select HEVC application 7. Allocate mapped scratch for the NVIDIA picture descriptor, bitstream, scaling and tile tables, filter and SAO data, intra-top data, co-located motion data and status. The HEVC trace also binds method `0x4dc` to writable scratch. The public class headers do not identify its purpose. [GPU initialization](gpu-initialization.md) [NVDEC method definitions](../open-gpu-doc/classes/video/clc9b0.h)
2. Populate `nvdec_hevc_pic_s` from the active SPS, PPS and slice. The bitstream holds a start code followed by the slice NAL. The single-tile geometry table contains the width and height in CTUs. The scratch stride and filter, SAO and bitstream-control offsets come from the CFB0 capture for this geometry. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L353) [HEVC implementation](../src/decode/hevc.c)
3. Resolve the negative short-term references by picture order count and retain the slots listed in the reference picture set. Populate the initial list and POC differences in the firmware descriptor. Bind luma and chroma VAs independently and use the same slot for the corresponding motion data. Wait for the NVDEC fence and check the decoded macroblock count and firmware error fields.
4. Use KBL, two GOBs per block, and the observed value `9` in `reserved6` at byte `0x71` of the picture descriptor. Export the existing decode/reference VRAM as a PRIME DMA-BUF and import it as NV12 with modifier `0x0300000000606011`. Both planes have a 640-byte pitch, with Y at zero and UV at `0x3c000`. EGL completes its readback before the slot can be reused. [DRM export](../src/dmabuf.c) [EGL comparison](../src/dmabuf_display.c)

## Verification

On the RTX 5070 with driver 615.78.08, all 12 rendered frames matched the EGL rendering of FFmpeg's reference with zero RGB pixel differences. The fixture used three of the four allocated VRAM slots. The display path used the same allocations as decode and prediction.

With `reserved6=0` and the same geometry, native YUV EGL sampling showed mismatches. The raw-byte test with the four-row GOB address map matched FFmpeg at every visible sample. Restoring `9` made native EGL sampling match again. A byte dump of the first frame with `9` matched the entire visible FFmpeg reference when read with the progressive MPEG-2 map, with eight rows per group, 8-byte luma groups and 16-byte UV groups. This establishes that the undocumented byte affects the reconstruction's address layout for this configuration. The meaning of its individual bits remains unknown.

Reading the `reserved6=9` dump with the VP9 KBL viewer applies the inverse of the address permutation observed when EGL reads a four-row KBL surface. Composing the measured NV12 EGL luma and chroma permutations with the four-row KBL address map gave the progressive MPEG-2 address for every visible byte. The UV permutation is its own inverse, so the two wrong interpretations read identical chroma bytes on the paired HEVC captures. The Y permutation is not its own inverse, and the two interpretations differ at 48,432 visible luma bytes for that frame. [Measured EGL plane addressing](vp9-nvdec.md#separate-nv12-egl-plane-imports)

The implemented subset uses Annex B, single-slice IDR/P pictures, one active short-term past reference and no reordering. Main 10, B pictures, tiles, WPP, multiple slices and other dimensions need separate work.
