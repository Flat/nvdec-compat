# Direct VC-1 decode and EGL import

The compatibility suite decodes the first 12 displayed pictures of the FFmpeg FATE `SA00050.vc1` sample. It is a 320×240 progressive 8-bit 4:2:0 Advanced Profile elementary stream. The fixture has one I picture, six coded P pictures and five skipped pictures. The suite compares each native EGL render against FFmpeg's software-decoded NV12 reference. [FFmpeg FATE VC-1 samples](https://fate-suite.ffmpeg.org/vc1/)

```sh
make nvdec_compat compat-vc1-sample
./build/nvdec_compat
```

The sample target checks the downloaded source by SHA-256, extracts 12 pictures with stream copy and generates the independent pixel reference. Set `VC1_FATE_SAMPLE` to a local copy of `SA00050.vc1` for offline generation. Generated media live in `samples/compat` and are ignored by Git.

## Submission and surfaces

1. Read Advanced Profile sequence and entry-point start codes. GStreamer parses the unescaped headers for the descriptor and classifies each picture. NVDEC receives the original start-coded picture and parses the compressed syntax itself. The fixture uses a single offset-table entry at zero, and the submission includes the 16-byte zero padding observed in the CFB0 trace. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1013) [Direct VC-1 implementation](../src/decode/vc1.c)
2. Select VC-1 application 2. Bind the picture setup, compressed stream, slice offsets, picture scratch, history, co-located data and status. For each P or skipped picture, bind the preceding reconstruction as the forward reference. The current picture and reference occupy separate slots. The decode fence and firmware status gate presentation. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h)
3. Use KBL with two GOBs per block and `output_memory_layout=0` for progressive NV12. The luma and chroma methods receive the same slot base, and the descriptor provides the UV offset. Export both VRAM slots through NVIDIA DRM PRIME and import them as NV12 with modifier `0x0300000000606011`, a 320-byte pitch on both planes, and UV at `0x14000`. The synchronous EGL comparison finishes before a slot is reused. [DMA-BUF export](../src/dmabuf.c) [EGL comparison](../src/dmabuf_display.c)

On the RTX 5070 with driver 615.78.08, all 12 displayed frames matched with zero RGB pixel differences. The two original VRAM allocations serve as decode targets, references and EGL images. The implemented subset covers progressive Advanced Profile I/P and skipped pictures. WMV3 framing, B/BI pictures, interlacing, range remapping, multiple slices and other dimensions need separate work.
