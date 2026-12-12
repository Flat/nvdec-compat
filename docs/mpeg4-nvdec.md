# Direct MPEG-4 Part 2 decode and EGL import

The compatibility suite decodes two generated 640×360 progressive 8-bit 4:2:0 elementary streams. The Simple Profile fixture has one I-VOP and 11 P-VOPs. The Advanced Simple Profile fixture has two I-VOPs, four P-VOPs and ten B-VOPs. The suite compares the native EGL rendering of every decoded picture in display order. [Fixture generator](../samples/gencompat.sh) · [MPEG-4 Part 2 implementation](../src/decode/mpeg4.c)

```sh
make nvdec_compat compat-samples
./build/nvdec_compat

# With VDPAU available on the local X display
./samples/gencompat.sh --av1-variants --vdpau
./build/nvdec_compat --vdpau-reference
```

## Submission and references

1. Open a CFB0 decode channel and select MPEG-4 application 4 and codec type 4. Set the macroblock timer and error concealment bits seen in the VDPAU capture. GStreamer parses VOL and VOP headers for dimensions, time increments, rounding and motion-vector range. NVDEC reads the original start-coded packet, including any headers preceding the VOP. Use one slice and append the 16 zero bytes included in the captured stream length. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h) · [MPEG-4 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1213)
2. Bind the descriptor and bitstream along with picture scratch, history, colocated motion-vector storage and firmware status. The 640×360 capture used `0x400` bytes of picture scratch and `0x7800` bytes of history. The implementation reserves `0x2d400` bytes after the colocated binding, the interval to the first surface in the trace.
3. Bind destinations to surface index 0. For a P-VOP, bind the most recent reference at index 1. For a B-VOP, bind the past reference at index 1 and future reference at index 2. Compute `trd` from the reference timestamps and `trb` from the past reference to the B timestamp. Use both entries of each array for these progressive B-VOPs, as in the capture.
4. Retain two references and reuse the third slot for B-VOPs. Present those B-VOPs immediately after decode. A new reference makes the previous pending reference ready for display. Present the final pending reference at end of stream. The decoder waits for the NVDEC fence before each status check. It accepts CFB0 status 8 for B-VOPs only when the expected 920 macroblocks decoded, the error macroblock count is zero, and the slice-header status is zero. The accepted B-VOPs matched the VDPAU reference.

## NV12 layout and results

The direct path selects KBL and two GOBs per block, with current and reference layout fields set to zero. Bind luma and chroma methods to the same surface base and set the chroma offset in the descriptor. Export each displayed allocation through DRM PRIME and import as NV12 with modifier `0x0300000000606011`, a 640-byte pitch per plane and UV at `0x3c000`. The exact same VRAM serves as the reconstruction, reference and EGL image. [DRM export](../src/dmabuf.c) · [EGL comparison](../src/dmabuf_display.c)

On the RTX 5070 with driver 615.78.08, both fixtures matched VDPAU with zero differing rendered pixels across all 28 frames. A `DX50`-tagged AVI remux of the Advanced Simple stream produced the same VDPAU reference bytes. The FFmpeg software reference uses its Xvid IDCT. Both fixtures had a maximum rendered RGB channel delta of 6 against software with a limit of 8. A separate Advanced Simple encode at quantizer 4 matched VDPAU exactly but showed isolated larger differences against software on B-VOPs. The software tolerance is specific to the generated regression streams.

The implemented subset covers coded rectangular I/P/B VOPs with H.263 quantization. DivX 4/5 streams can use this elementary path when they meet those constraints. Packed bitstreams, uncoded VOPs, short headers, quarter-pel, interlacing, custom matrices and legacy DivX 3/MS MPEG-4 require separate coverage.
