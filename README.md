# NVIDIA NVDEC compatibility tester

Use `nvdec_compat` to check whether this project's video decoder works with your NVIDIA GPU, driver and Linux kernel. The results help us build a VA-API driver that submits video directly to NVDEC through NVIDIA's kernel driver.

The tester reports your hardware and driver versions. On [verified GPU and driver combinations](src/rm_profile.c), it also decodes test videos, compares the frames with reference images and checks DMA-BUF export and EGL import. If your combination is unverified, a trace of NVIDIA's VDPAU decoder helps us add support.

## Build

Run these commands from the repository root on x86-64 Linux. You'll need Git, Meson 1.3 or later, Ninja, Python 3, a GNU C23-capable compiler and `pkg-config`. Install the Linux userspace headers and development packages for EGL, OpenGL ES, libdrm, SDL2, GStreamer codec parsers, VDPAU and X11.

```sh
./fetch-nvidia.sh
meson setup build
meson compile -C build
```

The script shallow-clones NVIDIA's two header repositories and leaves existing checkouts alone. Run `meson setup` once per build directory.

## Run the compatibility tests

Use your normal user account with access to the NVIDIA devices and DRM render node. The display checks need NVIDIA DRM modesetting enabled. To generate the test videos and reference frames, use an FFmpeg build with libx264, libx265, libvpx, libaom, SVT-AV1 and dav1d.

```sh
meson compile -C build compat-samples
./build/nvdec_compat 2>&1 | tee report.txt
```

Generate the samples once. The command uses `curl` to download the VC-1 sample from FFmpeg FATE and `sha256sum` to verify it. For offline generation, set `VC1_FATE_SAMPLE` to the absolute path of a local copy of `SA00050.vc1`.

On a multi-GPU system, add `--minor 1` to test only `/dev/nvidia1`, for example. Use `./build/nvdec_compat --info-only` to collect inventory without generating samples or submitting decode jobs.

| Result | What to do |
| --- | --- |
| `PASS` | The named check passed. Reports from working systems are welcome. |
| `suite SKIP (unverified driver/GPU/classes)` | Direct decoding was skipped. Capture a VDPAU trace below. |
| Individual `SKIP` | Check the reason. A sample or render node may be missing, or the profile may lack support for that test. |
| `FAIL` | Keep the full report and capture a trace if VDPAU works on this GPU. |

**Check which tests ran.** The summary can show `failures=0` even when the entire decode suite was skipped.

## Capture a trace and report a problem

The tracer runs FFmpeg through NVIDIA's VDPAU implementation and records the kernel calls, NVDEC commands and picture setup buffers. It works independently of the direct decoder's list of verified GPUs.

Use an NVIDIA X11 display with working VDPAU and the generated samples above. On multi-GPU systems, `DISPLAY` selects the VDPAU device. The tracer's `--minor` option only filters its inventory report.

```sh
./build/trace-vdpau -o vdpau-traces.tar.gz
tar -xOzf vdpau-traces.tar.gz capture.txt
```

Use a new filename for each run. If the tracer reports `INCOMPLETE`, it still keeps the archive. Check `capture.txt` to see which videos produced usable traces. A capture marked `PASS` means the commands were recorded successfully.

**Review the archive before sharing it.** Logs can contain local paths, memory addresses and fragments of video data. Use the generated test videos to avoid sharing private recordings.

Open an issue with the following information.

- Paste the complete `report.txt` from the compatibility run. The archive's own report contains only inventory by default.
- Include your Linux distribution, the command you ran and any errors.
- Attach the reviewed `vdpau-traces.tar.gz`. If capture failed, include the tracer output instead.

## Further reading

- [Compatibility options, reference frames and tracing with mpv](docs/nvdec-compat.md)
- [Codec and feature coverage](docs/nvdec-codec-coverage.md)
- [GPU and driver compatibility](docs/rm-portability.md)
- [RM kernel API](docs/rm-kernel-api.md), [GPU initialization](docs/gpu-initialization.md) and [MPEG-2 decoding](docs/mpeg2-nvdec.md)
