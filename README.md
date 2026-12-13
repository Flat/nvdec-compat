# NVIDIA NVDEC compatibility tester

Use `nvdec_compat` to check whether this project's video decoder works with your NVIDIA GPU, driver and Linux kernel. The results help us build a VA-API driver that submits video directly to NVDEC through NVIDIA's kernel driver.

The tester reports your hardware and driver versions. When the driver branch and GPU classes match a [supported profile](src/rm_profile.c), it also decodes test videos, compares the frames with reference images and checks DMA-BUF export and EGL import. If your combination is unverified, an NVDEC trace helps us add support.

## GPU support

**The table records hardware we’ve tested.** Other GPUs can run direct decoding when they expose the same required classes and NVDEC engine on driver branches **R580, R590, R595, R610, R615 or R620**. Patch versions can vary. See [how profiles are selected](docs/rm-portability.md#profile-selection). If the suite skips your GPU, [send a trace](#capture-a-trace-and-report-a-problem).

| Architecture | Example GPUs | Direct decode status | Verified chip and Linux driver |
| --- | --- | --- | --- |
| Rubin | Rubin GPU in Vera Rubin NVL72 | ❓ Untested | — |
| Blackwell | **GeForce RTX 5070** | ✅ Verified | GB205 · `615.78.08`, `620.85.02` |
| Blackwell | GeForce RTX 5080, RTX 5090, B200 | ❓ Untested | — |
| Ada Lovelace | GeForce RTX 4060, RTX 4070, RTX 4090 | ❓ Untested | — |
| Hopper | H100, H200 | ❓ Untested | — |
| Ampere | GeForce RTX 3060, RTX 3080, RTX 3090, A100 | ❓ Untested | — |
| Turing | GeForce GTX 1660, RTX 2060, RTX 2080 | ❓ Untested | — |
| Volta | TITAN V, Tesla V100 | ❓ Untested | — |
| Pascal | **GeForce GTX 1060** | ✅ Verified | GP106 · `580.196.11` |
| Pascal | GeForce GTX 1070, GTX 1080 | ❓ Untested | — |
| Maxwell | GeForce GTX 750 Ti, GTX 960, GTX 980 | ❓ Untested | — |
| Kepler | GeForce GTX 680, GTX 760, GTX 780 | ❓ Untested | — |
| Fermi | GeForce GTX 480, GTX 580 | ❓ Untested | — |
| Tesla | GeForce GTX 280, GTX 285 | ❓ Untested | — |

The table covers CUDA-era discrete GPUs. Verification applies to the [tested codec features](docs/nvdec-codec-coverage.md). See the [driver profiles](src/rm_profile.c) for the class checks and NVIDIA's [video support matrix](https://developer.nvidia.com/video-encode-decode-support-matrix), [current GPU list](https://developer.nvidia.com/cuda/gpus), [legacy GPU list](https://developer.nvidia.com/cuda/gpus/legacy) and [Rubin specifications](https://www.nvidia.com/en-us/data-center/vera-rubin-nvl72/) for hardware details.

## Build

Run these commands from the repository root on x86-64 Linux with glibc. You'll need Git, Meson 1.3 or later, Ninja, Python 3, a GNU C23-capable compiler and `pkg-config`. Install the Linux userspace headers and development packages for EGL, OpenGL ES, libdrm, SDL2 and GStreamer codec parsers.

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
./build/nvdec_compat
```

Generate the samples once. The command uses `curl` to download the VC-1 sample from FFmpeg FATE and `sha256sum` to verify it. For offline generation, set `VC1_FATE_SAMPLE` to the absolute path of a local copy of `SA00050.vc1`.

On a multi-GPU system, add `--minor 1` to test only `/dev/nvidia1`, for example. Use `./build/nvdec_compat --info-only` to collect inventory without generating samples or submitting decode jobs.

The report records the Git revisions used to build the tester and both NVIDIA header repositories. Add `--verbose` for full class and engine lists, pixel comparison statistics and surface modifiers. Each decoder test runs in a separate process with a 30-second timeout. Increase it with `--timeout 60` on slower machines.

### Reading the summary

```text
  GPU 0 summary  PASS
    Decode       26 passed, 0 failed, 0 skipped, 484 frames
    Validation   2 passed, 0 failed, 0 skipped
    DMA-BUF      PASS  8/8 exported, 5 imported, 3 unadvertised rejections, 0 skipped

Overall PASS  GPUs=1 failures=0
```

| Result | Meaning |
| --- | --- |
| `PASS` | All requested checks ran successfully. Reports from working systems are welcome. |
| `PARTIAL` | Some decoding passed and other checks or GPUs were skipped. Check the sample files, GPU profile and render node access. |
| `UNTESTED` | No decode test ran successfully and there were no failures. This is expected with `--info-only`. For an unknown driver branch or GPU profile, capture a trace below. |
| `FAIL` | A check failed, crashed or timed out, or GPU discovery failed. Capture a trace and include the error in your issue. |

The frame count covers passing decode tests. EGL can reject formats it did not advertise without failing the DMA-BUF test.

## Capture a trace and report a problem

**Tracing works on Wayland and headless systems without X11 or XWayland.** After generating samples, run the command below to collect the compatibility report and per-video NVDEC traces in one archive. You can do this even on an unverified GPU.

Tracing needs FFmpeg with CUDA/NVDEC acceleration and the NVIDIA driver's `libcuda` and `libnvcuvid`. The direct tests run independently of these libraries.

```sh
./build/trace-nvdec -o nvdec-traces.tar.gz
tar -xOzf nvdec-traces.tar.gz report.txt capture.txt
```

On multi-GPU systems the tracer runs each video once per reported NVIDIA GPU. To test and trace only `/dev/nvidia1`, use the following command.

```sh
./build/trace-nvdec --minor 1 -o gpu1-traces.tar.gz
```

The tracer matches CUDA devices by PCI address and checks the GPU behind the captured decoder commands. It respects `CUDA_VISIBLE_DEVICES`. A hidden, ambiguous or mismatched GPU makes the batch `INCOMPLETE`. Check `capture.txt` and `cuda-devices.txt` in the archive.

Use a new filename for each run. If the tracer reports `INCOMPLETE`, it still keeps the archive. Check `report.txt` for compatibility failures and `capture.txt` for the list of usable traces. A capture marked `PASS` means the commands were recorded successfully.

**Review the archive before sharing it.** Logs can contain local paths, memory addresses and fragments of video data. Use the generated test videos to avoid sharing private recordings.

[Open a compatibility report](https://github.com/elFarto/nvdec-compat/issues/new?template=compatibility.yml), attach the reviewed `nvdec-traces.tar.gz`, and mention your Linux distribution, the command you ran and any errors. If no archive was created, paste the terminal output instead.

## Further reading

- [Compatibility options, reference frames and tracing with mpv](docs/nvdec-compat.md)
- [Codec and feature coverage](docs/nvdec-codec-coverage.md)
- [GPU and driver compatibility](docs/rm-portability.md)
