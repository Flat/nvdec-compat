# NVDEC compatibility report

From the repository root on Linux x86-64, build with a C compiler, `pkg-config`, EGL, libdrm, VDPAU and GStreamer codecparser development headers, and the NVIDIA source/header checkouts. FFmpeg with the MPEG-2 encoder and dav1d decoder generates the default references.

```sh
make nvdec_compat
make compat-samples
./build/nvdec_compat
```

`OPEN_GPU_DOC` and `OPEN_GPU_KERNEL_MODULES` are Make variables that set the compiler's NVIDIA header search paths. For example, use `make nvdec_compat OPEN_GPU_DOC=/path/to/open-gpu-doc OPEN_GPU_KERNEL_MODULES=/path/to/open-gpu-kernel-modules`. The NVIDIA DRM ioctl definitions are taken from the local `nvidia-vaapi-driver/nvidia-include` checkout.

Copy the report from stdout into the issue. Use `--info-only` to collect inventory without submitting GPU tests, `--minor N` to choose one NVIDIA card, or `--samples DIR` to use another fixture directory. The report prints the kernel release, loaded NVIDIA driver and available GSP firmware version, GPU name and PCI IDs, architecture and revision, RM classes and engine IDs, and the raw NVDEC capability bytes per instance.

## Capture a VDPAU trace

On an NVIDIA X11 display, select a local video file and a new archive path. This mode works independently of the kernel-only test allowlist.

```sh
./build/nvdec_compat --info-only --trace-vdpau samples/compat/mpeg2-ipb.ts mpeg2-vdpau.tar.gz
tar -tzf mpeg2-vdpau.tar.gz
```

The launcher uses FFmpeg as the VDPAU client, selects the NVIDIA backend, and requests up to 16 output frames in the VDPAU hardware pixel format. The selected X display determines the VDPAU GPU. `--minor` filters only the inventory. FFmpeg must have VDPAU support, and `tar` must be available for packaging. Omit `--info-only` to include the full compatibility suite when it is enabled.

The archive includes `report.txt`, `rmtrace.log`, `vdpau.log`, `nvdec.log`, and `capture.txt`. The last file records the client exit status and the number of captured pushbuffers and picture setups. Failed or empty captures retain the archive and return nonzero. Review the logs before sharing. They can include local filenames, process addresses and raw buffers, including bytes adjacent to a firmware descriptor.

`nvdec.log` contains GPFIFO entries' command words in hexadecimal and picture setup bytes resolved from `SET_DRV_PIC_SETUP_OFFSET`. Each entry identifies the render call, RM client, channel, decoder, ring slot, and GPU address. Capture follows RM mappings and snapshots the NVDEC ring after the VDPAU decoder render callback. It uses the known MPEG-2 struct length, or a bounded read ending at the slice-table address or mapping limit for other formats. The log identifies the sizing rule. Setup bytes captured with a mapping window can include adjacent data.

This is a render-time snapshot. GPU-only mappings, unfamiliar channel or packet layouts, overwritten ring entries, and stores after the last callback can limit coverage. The tracer follows USERD PUT when readable and otherwise records changed GPFIFO entries. The fallback can miss identical entries reused after ring wrap. Capture is capped at 256 submissions per process. The archive records inaccessible setup addresses when they can be identified. Direct doorbell stores are outside the snapshot. To enable the same capture when preloading another VDPAU client, set `RMTRACE_NVDEC` to the output log path alongside `RMTRACE_OUT`.

## What the suite exercises

| Case | Verification |
| --- | --- |
| MPEG-2 I/P and I/P/B | Two 36-frame moving 640×360 transport streams. Each case opens a clean channel, verifies host and NVDEC semaphores, decodes via RM, and compares every NV12 byte in display order. The FFmpeg software reference allows a maximum per-sample delta of 6 for these fixtures, to accommodate differences in MPEG-2 reconstruction and rounding. The report also gives the exact differing-byte count and the observed maximum. |
| AV1 keyframe replay | One 8-bit NV12 and one 10-bit P010 640×360 frame decoded via RM. Both use captured firmware inputs and require an exact match to dav1d. The fixtures are specific to the [captured Blackwell path](av1-nvdec.md). |
| DMA-BUF | Allocate synthetic block-linear VRAM for each listed format and export it through NVIDIA DRM PRIME. Query the same GPU's headless EGL device and attempt import with the per-plane pitches, offsets and modifier. PRIME results, advertised format/modifier support and actual import results are printed separately. These checks do not establish decoder writes, reference reads or rendered pixel correctness for those formats. |

Decode and DMA-BUF tests run only for the validated GB205 configuration with driver `615.78.08`, `CA6F` GPFIFO, `C661` USERMODE, `CFB0` decoder and NVDEC0. Other driver/GPU combinations can report inventory. The legacy inventory envelope handling follows the local direct backend and has yet to be verified on a second driver branch. Missing fixtures or an unavailable DRM node are shown as skips. The process exits nonzero for a failed test, a failed inventory operation, or no matching GPU. An EGL rejection of a pair the driver did not advertise is reported as a compatibility result.

For exact MPEG-2 comparisons on a machine with a working VDPAU X display, generate hardware references and select them explicitly:

```sh
./samples/gencompat.sh --vdpau
./build/nvdec_compat --vdpau-reference
```

`./samples/gencompat.sh --av1-variants` also generates moving 8-bit and 10-bit AV1 IVF samples and software references using FFmpeg with libaom. The app reports the native inter-picture paths as skipped until their picture descriptors and reference state are implemented.

The AV1 replay inputs in `samples/compat` include the SMPTE bars 8-bit keyframe, a moving-test 10-bit keyframe, their captured descriptor/tile/global-model blocks, and an initial probability table used by both cases. They are a matched set. The generator derives only the keyframe's reference output. It does not regenerate the captured firmware data when encoding new AV1 streams. [AV1 capture notes](av1-nvdec.md)

## Source layout

The inventory and report are in [report.c](../src/report.c), the typed ioctl layer in [rm.c](../src/rm.c), and channel submission in [channel.c](../src/channel.c). The codec cases live in [mpeg2.c](../src/decode/mpeg2.c) and [av1.c](../src/decode/av1.c), with shared NV12 comparison in [codec.c](../src/decode/codec.c). [dmabuf.c](../src/dmabuf.c) handles DRM export and EGL import.

The [trace launcher](../src/trace/vdpau.c) and [preload tracer](../src/trace/rmtrace.c) live in `src/trace`. Use `BUILD_DIR` to override the default build directory.
