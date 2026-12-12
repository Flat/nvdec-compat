# Direct MPEG-1 decode and EGL import

The compatibility suite generates a 36-frame, 640×360 MPEG-1 transport stream from `testsrc2`. The fixture has four I pictures, nine P pictures and 23 B pictures. Its MPEG-1 path shares the MPEG-2 transport reader, default quantization matrices, slice table, NVDEC submission and reference scheduling. [Fixture generator](../samples/gencompat.sh) · [Shared decoder](../src/decode/mpeg2.c)

```sh
make nvdec_compat
./samples/gencompat.sh --av1-variants --vdpau
./build/nvdec_compat --vdpau-reference
```

## Descriptor and display

Select the MPEG-1/2 application and the MPEG-1 codec type in `SET_CONTROL_PARAMS`. The captured control is `0x20d0`. MPEG-1 takes the forward and backward motion-vector parameters from the picture header. Copy each signaled three-bit `f_code` into both axes for that direction and pass through its full-pel flag. Unused directions carry `f_code=15` in the capture. Use frame picture structure, eight-bit intra DC precision, frame prediction/DCT and linear quantizer scale. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h) · [Shared picture descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1148)

Bind the current surface at index 0 and the past and future references at indices 1 and 2. Present B pictures as they decode, hold the newest reference until another reference arrives, and drain the final reference at end of stream. The display path shares three VRAM allocations with decode and prediction. It imports NV12 with modifier `0x0300000000606011`, pitch 640 for both planes and UV offset `0x3c000`. The direct path selects layout 0 for reconstruction and references. The VDPAU capture used layout 1 internally. [Shared MPEG-2 submission and ordering](mpeg2-nvdec.md) · [EGL comparison](../src/dmabuf_display.c)

## Reference and results

FFmpeg 8.1.4 failed to initialize MPEG-1 VDPAU on the tested machine. The separate `mpeg1_vdpau_ref` client creates a `VDP_DECODER_PROFILE_MPEG1` decoder directly and reads back the video surfaces with `VdpVideoSurfaceGetBitsYCbCr`. This reference step uses VDPAU and X11. The direct compatibility program submits through the NVIDIA kernel driver and presents through EGL. [VDPAU reference client](../src/trace/mpeg1_vdpau.c)

On the RTX 5070 with driver 615.78.08, all 36 rendered frames matched VDPAU exactly in display order. The independent FFmpeg software reference matched that order with a maximum RGB channel delta of 6 against the suite limit of 8. The fixture covers the progressive 4:2:0 path at one size. It leaves D pictures, full-pel motion with the flag set, and MPEG-1-specific size and syntax boundaries for separate fixtures.
