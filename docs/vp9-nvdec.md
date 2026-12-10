# Direct VP9 decode

The compatibility suite decodes generated 640×360 VP9 Profile 0 fixtures into NV12 and moving 10-bit and 12-bit Profile 2 fixtures into P010 and P012 through the NVIDIA kernel driver. It builds the descriptor, probability table and tile record from the IVF input. It requires no saved pushbuffer, VDPAU library or probability capture at runtime. The independent reference is libvpx. The verified target is GeForce RTX 5070, driver 615.78.08 and NVDEC class CFB0.

```sh
make nvdec_compat compat-samples
./build/nvdec_compat
```

## Build the picture inputs

1. Read the VP90 IVF packet and parse the uncompressed header with GStreamer. This path accepts 8-bit Profile 0 and 10/12-bit Profile 2 4:2:0 keyframes and inter pictures at 640×360. The 2×2 grid is verified at 8 bits.
2. Start from the selected saved frame context, or reset to the default probabilities on a keyframe. Decode the boolean-coded compressed header and apply forward probability updates to a working copy. Pack the result into `nvdec_vp9EntropyProbs_t`. The NVIDIA layout splits off the ninth intra-mode probability and pads coefficient records to four bytes. [VP9 bitstream specification](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [Probability packing](../src/decode/vp9_probs.c)
3. Begin the bitstream DMA buffer at the first tile byte after both headers. The descriptor's `stream_len` contains the full packet size as observed in the trace. Leave the rest of the input allocation zeroed. Write the firmware tile geometry as little-endian 16-bit widths and heights in 64×64 superblocks. The single-tile fixtures use one pair with width 10 and height 6.
4. Fill `nvdec_vp9_pic_s` with frame dimensions, strides in samples, quantizer and filter parameters, bit depth and the decoded transform mode. The fixed filter subregion offsets and the byte at descriptor offset `0x108` come from the 640×360 CFB0 capture. The purpose of that extra byte is unknown. [NVIDIA VP9 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

## Submit and verify

| Methods | Bindings and purpose |
| --- | --- |
| `SET_APPLICATION_ID`, `SET_CONTROL_PARAMS` | Select VP9 application 9 and VP9 codec controls. The capture uses the application that takes a host-prepared descriptor and probability table |
| `SET_DRV_PIC_SETUP_OFFSET`, `SET_IN_BUF_BASE_OFFSET`, `VP9_SET_TILE_SIZE_BUF_OFFSET` | Bind the picture descriptor, tile payload and tile geometry |
| `VP9_SET_PROB_TAB_BUF_OFFSET`, `VP9_SET_CTX_COUNTER_BUF_OFFSET` | Bind the working probability table and the GPU-written symbol counters |
| `VP9_SET_SEGMENT_*_BUF_OFFSET`, `VP9_SET_COL_MV*_BUF_OFFSET` | Bind the saved segmentation map and its update destination. Alternate between previous-picture motion vectors and the current picture’s motion-vector destination |
| `VP9_SET_FILTER_BUFFER_OFFSET`, `SET_INTRA_TOP_BUF_OFFSET`, `SET_NVDEC_STATUS_OFFSET`, method `0x4dc` | Bind filtering, intra-top and status buffers. The public header does not name `0x4dc`. The inter path requires a valid writable address there |
| `SET_PICTURE_LUMA_OFFSETn`, `SET_PICTURE_CHROMA_OFFSETn` | Slots 0–2 read LAST, GOLDEN and ALTREF, and slot 3 writes the current frame. The UV plane starts at `0x3c000` for NV12 and `0x78000` for P010 and P012 in a shared KBL allocation. The plane pitches are 640 and 1,280 bytes respectively |
| `EXECUTE`, semaphore methods | Launch and wait. Check firmware status before detiling and comparing both planes |

The tested VP9 KBL Y and UV planes both place 16-byte tiles in four-row groups inside each GOB. The MPEG-2 and 8-bit AV1 comparators use different intra-GOB layout rules. The resulting VP9 NV12 frame matched libvpx byte for byte. A second generated keyframe with a different chroma pattern and quantizer also matched libvpx exactly. The temporary VDPAU comparison matched libvpx for the suite fixture. [NVIDIA class methods](../open-gpu-doc/classes/video/clc9b0.h) · [VP9 submission and comparison](../src/decode/vp9.c)

## Inter pictures and frame contexts

Resolve LAST, GOLDEN and ALTREF through the eight VP9 refresh slots before submission. Keep the reconstructed surfaces alive and update the slots only after a successful decode. Carry forward the loop-filter reference and mode deltas when a picture does not replace them. The command sequence was recovered from a moving VDPAU trace. Binding method `0x4dc` resolved a null-address write on inter pictures. The exact purpose of that scratch region is unknown.

After the NVDEC fence, use the coefficient, mode and motion-vector counts for backward adaptation on pictures that refresh their frame context with frame-parallel decoding disabled. Adapt from the pre-header probabilities. For keyframes, retain the compressed-header changes to non-coefficient tables alongside the adapted coefficients. A frame-parallel refresh saves the working probabilities without backward adaptation. The 20 probability tables captured from the moving fixture matched the generated inputs byte for byte. [VP9 specification, section 8.4](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf)

All 24 displayed frames in `vp9-inter.ivf` match libvpx byte for byte in display order. The stream contains two keyframes and 22 inter pictures. The suite checks that an inter picture loads a context changed by GPU counts. This fixture displays each coded picture directly. The separate `vp9-display-order.ivf` fixture uses two-pass libvpx encoding with hierarchical ALTREF. It contains four multi-picture superframes and eight hidden pictures. Eight `show_existing_frame` events each display a retained hidden reconstruction without a new decode submission. The other 16 displays come directly from coded pictures. All 24 displayed NV12 frames matched libvpx byte for byte on the tested RTX 5070 and driver 615.78.08. The suite requires a superframe, a hidden picture and a redisplay of a hidden reconstruction. Additional tile layouts, intra-only pictures, other frame context indices, and DMA-BUF import remain open. [Codec coverage matrix](nvdec-codec-coverage.md#vp9)


## Segmentation

The direct decoder retains the eight sets of segment feature data and the absolute/delta mode until a coded picture updates them. It fills the descriptor's feature table and packs segment ID tree and temporal prediction probabilities into the probability buffer. These probabilities follow the segmentation header state separately from the frame entropy contexts.

The map belongs to the decoding sequence. NVDEC reads the saved map and can write a replacement into a second buffer. The decoder swaps the map bindings after a successful map update. Reuse pictures leave the saved map bound, even when the picture refreshes reference slots. Temporal updates read the saved map and write a new one. A keyframe or error-resilient reset clears both buffers before decode. [VP9 bitstream specification](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [NVDEC VP9 descriptor and probabilities](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

The generated `vp9-segmentation.ivf` uses libvpx variance AQ and signed segment quantizer deltas. It writes four maps, including two temporal updates, and reuses a saved map on 20 pictures. All 24 displayed NV12 frames matched libvpx byte for byte in display order on the RTX 5070 with driver 615.78.08. The suite requires map writes, map reuse and temporal updates. Absolute quantizer mode, segment filter deltas, forced references and segment skip need dedicated fixtures.

## Multiple tile rows and columns

The direct path copies the parsed row and column log2 values into the picture descriptor. It validates each non-final tile’s 32-bit big-endian length, then passes the original payload and its length prefixes through to NVDEC. The final tile occupies the remainder. Tile geometry comes from the VP9 boundaries in 64×64 superblock units. On the captured CFB0 interface, a multi-tile grid uses a row-major table with the first column repeated on the right and the first row repeated at the bottom. A 2×2 stream therefore sends nine geometry pairs. [VP9 tile syntax, section 6.4](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [NVDEC VP9 tile-buffer method](../open-gpu-doc/classes/video/clc9b0.h#L298)

The moving `vp9-tiles.ivf` fixture uses a 2×2 grid throughout. The generator uses one libvpx encoder thread because libvpx suppresses tile rows when multiple threads and tile columns are enabled. All 24 displayed NV12 frames matched libvpx byte for byte on the RTX 5070 with driver 615.78.08, and the suite checks both tile axes on every display. [libvpx tile-row configuration](https://github.com/webmproject/libvpx/blob/v1.15.2/vp9/vp9_cx_iface.c#L617-L630)

An exploratory 2×4 stream at the same resolution had alternating one- and two-superblock row heights. The direct path reported a firmware error, and the VDPAU output differed from libvpx. Other grid shapes and uneven geometries need separate verification.

## Profile 2

The Profile 2 descriptor sets `v1.bit_depth` to 10 for P010 or 12 for P012. In the CFB0 traces, `reserved1[2]` is 3 for P010 and 6 for P012. Current and reference stride fields remain 640 samples per plane. The 16-bit storage doubles the byte pitch, UV offset and allocation size. Reference surfaces use the same bit depth and layout as the current reconstruction. Both P010 and P012 use the four-row GOB detiler on each plane. [NVDEC VP9 picture descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

Each generated Profile 2 fixture contains two keyframes and 22 inter pictures that reuse adapted contexts. All 24 P010 frames from `vp9-inter-10bit.ivf` and all 24 P012 frames from `vp9-inter-12bit.ivf` matched libvpx byte for byte in display order on the RTX 5070 with driver 615.78.08. The 12-bit reference is P012LE with 12 significant bits in the high bits of each 16-bit word. Both fixtures verify 4:2:0 decode and reference reads with a single tile. The next section records GPU rendering from both formats.

## Zero-copy DMA-BUF rendering

```sh
make nvdec_compat compat-samples
./build/nvdec_compat --vp9-display
```

This option runs the 8-, 10- and 12-bit moving VP9 cases with headless EGL rendering. Each reconstruction is allocated once in exportable, uncompressed block-linear VRAM. The same RM handle supplies the NVDEC destination, the reference slots and the DRM PRIME export. The renderer waits for the NVDEC fence and keeps one EGL import per displayed reconstruction. The test retains the reconstruction pool until rendering finishes.

The matching DRM device reports `0x0300000000606011` for the generic uncompressed, two-GOB-high block-linear layout. NVIDIA EGL advertises and imports NV12, P010 and P012 with that modifier. Direct external-texture rendering with those native FourCC/modifier pairs produced pixel differences from the linear libvpx references at all three depths on this GPU. An accepted EGL image establishes import compatibility. Pixel comparison establishes whether the format and modifier describe the decoded bytes correctly. [EGL DMA-BUF modifier import](https://registry.khronos.org/EGL/extensions/EXT/EGL_EXT_image_dma_buf_import_modifiers.txt)

The verified renderer wraps the existing RM allocation as a pitched byte view and imports it as `DRM_FORMAT_R8` with `DRM_FORMAT_MOD_LINEAR` (0) at a view pitch of 1,024 bytes. The linear modifier describes that byte view. NVDEC continues to write and read its KBL reconstruction. The GLES shader addresses the four-row GOB layout directly, using a decoded plane pitch of 640 bytes and a UV offset of `0x3c000` for NV12, or 1,280 bytes and `0x78000` for P010/P012. It reconstructs full-depth YUV samples, compares them with a separately imported linear libvpx reference, and renders RGB to the same offscreen target. The CPU reads the rendered comparison mask. The decoded allocations stay GPU-only, with no intermediate detiled image or transfer of decoded pixels. [GLES display and comparison](../src/dmabuf_display.c)

| Decoder layout | EGL byte view | Displayed frames | Pixels with differing YUV samples |
| --- | --- | ---: | ---: |
| VP9 8-bit NV12 | R8, linear | 24 | 0 |
| VP9 10-bit P010 | R8, linear | 24 | 0 |
| VP9 12-bit P012 | R8, linear | 24 | 0 |

Verified on the RTX 5070 with driver 615.78.08. This is a shader-based display path. Direct scanout and native YUV sampling with a matching block-linear modifier still need verification.
