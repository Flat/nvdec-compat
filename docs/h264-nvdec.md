# Direct H.264 decode and EGL import

The compatibility suite decodes a 640×360 progressive 8-bit 4:2:0 Constrained Baseline Annex B stream with one slice per picture, picture order count type 2 and one short-term reference. The stream has one IDR followed by eleven P pictures, so it displays in decode order. GStreamer parses the SPS, PPS and slice headers. The application submits the compressed slices to NVDEC through RM. FFmpeg supplies an independent NV12 reference.

```sh
make nvdec_compat compat-samples
./build/nvdec_compat
```

## Submission and references

1. Allocate a CFB0 NVDEC object on the existing channel and select H.264 application 3. Allocate a mapped scratch buffer for the NVIDIA picture descriptor, slice offsets, bitstream, history, macroblock history, co-located motion data and status. [Channel setup](gpu-initialization.md) [H.264 application and methods](../open-gpu-doc/classes/video/clc9b0.h)
2. Populate `nvdec_h264_pic_s` from the active SPS, PPS and slice header. Bind the bitstream and the offset of its single Annex B slice. The CFB0 trace included 16 bytes past the slice. The direct path zero-fills this padding. The observed history sizes and watchdog value come from the trace for this geometry. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L873) [Implementation](../src/decode/h264.c)
3. Alternate between two picture slots and give the current picture its own co-located index. For each P picture, install the preceding picture as a short-term frame in the DPB and retain its surface and co-located data. The luma and chroma methods take the same allocation base for each slot. The descriptor supplies the chroma offset. Wait for the NVDEC fence and check the completed macroblock count and error status before sampling.
4. Use KBL, `gob_height=0`, `output_memory_layout=0` and 640-byte pitches. Export each original VRAM allocation as a PRIME DMA-BUF and import it once into EGL as NV12 with modifier `0x0300000000606011`, Y at offset zero and UV at `0x3c000`. The synchronous EGL comparison completes before a slot is reused. Decode, reference reads and EGL sampling share the two allocations. [DMA-BUF export](../src/dmabuf.c) [EGL comparison](../src/dmabuf_display.c)

All 12 displayed frames matched the native EGL RGB rendering of the FFmpeg reference on RTX 5070 with driver 615.78.08. This verifies the visible result through standard EGL sampling. Main and High profiles, B pictures, multiple slices and larger reference pools are outside the current implementation.
