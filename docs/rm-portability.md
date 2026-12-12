# RM portability from GB205 / 615.78.08 to GTX 1060 / 580.196.11

The important split is between the **driver ABI** (how to send RM a request)
and the **channel class** (how to submit work). A Blackwell card on R580
also needs the R580 channel structure. A Pascal card needs its own submission
path even when the RM ioctl number and size match.

The [580.196.11 product list](https://download.nvidia.com/XFree86/Linux-x86_64/580.196.11/README/supportedchips.html)
includes multiple GTX 1060 PCI IDs, including 1C02, 1C03 and 1B83.
Select by reported classes and engines. A product name alone is ambiguous.
Pascal uses the proprietary kernel module. NVIDIA's
[R580 open module source](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/580.196.11)
targets Turing and later. Its headers are evidence about the user ABI,
not proof that a Pascal device accepts a given allocation. No GTX 1060 was
available for this investigation.

## Driver ABI on x86-64

The [ABI probe](../tests/rm_abi.c) was compiled independently against
the 580.196.11 and 615.78.08 tags. The working tree headers were 620.85.02.
The following sizes and offsets are bytes.

| Item | R580 | R615 | Consequence |
|---|---:|---:|---|
| NVOS64 allocation envelope / status offset | 48 / 40 | 48 / 40 | Same allocation ioctl envelope |
| NVOS54 control / NVOS46 DMA map | 32 / 64 | 32 / 64 | Same outer sizes |
| Device / subdevice allocation | 56 / 4 | 56 / 4 | Reuse initial discovery |
| GPU name control 0x20800110 | 132 | 68 | R580 has a Unicode union member, ASCII starts at byte 4 in both |
| Class list V2 / engines V2 | 804 / 340 | 804 / 340 | Query, retain existing legacy fallbacks |
| NVDEC caps V2 / decoder allocation | 12 / 12 | 12 / 12 | R580 calls these BSP, caps V2 command remains 0x801c02 |
| NV_MEMORY_ALLOCATION_PARAMS | 128 | 128 | Size and alignment fields at 0x40 and 0x48 in both |
| NV_CHANNEL_ALLOC_PARAMS | 0x170 | 0x178 | Separate channel encoders required |
| gpFifoOffset / gpFifoEntries | 0x08 / 0x10 | 0x08 / 0x10 | Ring discovery unchanged |
| hUserdMemory[0] | 0x20 | 0x24 | Handle moves four bytes |
| userdOffset[0] | 0x40 | 0x48 | Aligned 64-bit field moves eight bytes |
| engineType | 0x80 | 0x88 | Wrong layout can select the wrong engine |
| DRM GET_DEV_INFO / NVKMS private import | 36 / 28 | 36 / 28 | Still query actual page kind, generation, sector layout and allocation support |

The [R580 channel definition](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/580.196.11/src/common/sdk/nvidia/inc/alloc/alloc_channel.h#L296)
and [R615 definition](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/615.78.08/src/common/sdk/nvidia/inc/alloc/alloc_channel.h)
differ by an inserted hHandleVASpace and subsequent padding. The insertion
appears in tag 610.43.02. Truncating a current struct or passing paramsSize
zero leaves fields at incorrect offsets. The
[GPU name change](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/580.196.11/src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080gpu.h#L332)
appears separately in tag 595.45.04. Avoid one global old/new ABI switch.

## Hardware evidence from R580 VDPAU

I inspected libvdpau_nvidia.so.580.196.11 extracted from NVIDIA's
[Linux x86-64 no-compat32 package](https://download.nvidia.com/XFree86/Linux-x86_64/580.196.11/).
The package SHA-256 matched the published value
`cb77267538bfc7823ff14fb1a7834a91e541d8568c93b2ab7ead63f8f7ddea5d`.
Addresses below are ELF disassembly addresses before relocation.

* At 0x422e1 the library supplies the decoder preference table at 0x6ebe0
  to 0x2b780. The latter returns the first entry present in the supplied
  class list. [The table](../src/nvdec_classes.h) includes C3B0, C2B0,
  C1B0, B6B0, B0B0 and A0B0 after C4B0. The local 615.78.08 table at
  0x6d6c0 ends at C4B0. Numeric sorting would also misplace B8B0.
  The actual GTX 1060 decoder class needs an inventory and allocation trace.
* The FIFO list includes **PASCAL_CHANNEL_GPFIFO_A (C06F)** at 0x373e2.
  At 0x3583e, C06F selects the callbacks at 0x358b0. Its submit routine
  at 0x34900 writes USERD GPPut at +0x8c for each mapping and returns.
  The newer path at 0x34940 also stores a token at USERMODE +0x90.
  The C06F dispatch clears the low flag bits. The USERMODE and token
  paths check a flag at 0x37510 and 0x36dff respectively. Do not require
  C661 or issue the C36F token controls on the C06F path.
* The C06F fence callback at 0x35310 emits the following host sequence.
  [NVIDIA's Pascal host class](../open-gpu-doc/classes/host/clc06f.h#L75)
  defines these methods. The current CA6F host release starts at 0x5c
  with the low address first.

| R580 C06F words | Meaning |
|---|---|
| `0x20040004` | Incrementing packet, host subchannel 0, four words starting at SEMAPHOREA 0x10 |
| `address >> 32`, `address & 0xffffffff`, `value` | Upper address, lower address and payload |
| `0x01000002` | SEMAPHORED RELEASE with 4-byte release size |
| `0x20010008`, `0` | NON_STALL_INTERRUPT at 0x20, handle zero. Whether required for polling is unknown |

Both have an 8-byte GPFIFO entry and GPPut at 0x8c. Preserve ordering of
command writes, ring writes and GPPut. The USERD allocation and mapping,
context DMA, error notifier, VA policy, bind/schedule sequence and NVDEC
methods still require validation on the target. A matching FIFO class says
nothing about the decoder's firmware descriptor layout.

## Design and verification

1. **Driver transport.** Keep version and per-request layouts on the RM
   device. [rm.c](../src/rm.c) now retains the branch for every allocation.
   [report.c](../src/report.c) handles both GPU name layouts. Next, encode
   the channel inputs using the appropriate wire struct, with static size
   and field assertions for each ABI. Test R580 on a newer GPU as a control
   to isolate driver changes.
2. **Device inventory and submission.** [rm_profile.c](../src/rm_profile.c)
   selects classes from the reported inventory and keeps execution permission
   separate. [channel.c](../src/channel.c) takes the selected FIFO,
   USERMODE, engine and decoder. Only the previously verified GB205
   615.78.08 tuple can submit. C06F discovery reports the R580 candidate.
   Add a C06F backend for USERD setup, ring notification and host fences
   once the allocation sequence is confirmed. Keep class-specific methods
   out of the driver version checks.
3. **Memory and display.** Test system memory mapping, then VRAM,
   then DRM export/import independently. Query DRM capabilities even when
   a class matches. Do not copy a Blackwell modifier, page kind or BAR1
   assumption onto Pascal. Keep DMA-BUF interoperability results distinct
   from host and NVDEC fence results.
4. **Decoder.** Bind the class actually advertised for the selected engine.
   Validate a decoder semaphore before submitting pictures. Keep codec
   capability, descriptor and layout selection outside RM. Do not reuse the
   Blackwell codec suite merely because a channel is working.

Run the CPU checks with `make check-rm-profile`. Compare the header snapshots
without changing the active NVIDIA checkout as follows.

```sh
mkdir -p build/abi
for tag in 580.196.11 615.78.08; do
    dir=build/abi/$tag
    mkdir -p "$dir"
    git -C open-gpu-kernel-modules archive "$tag" src/common/sdk/nvidia/inc \
        kernel-open/common/inc src/nvidia/arch/nvalloc/unix/include \
        src/common/unix/common/inc src/nvidia-modeset/kapi/interface \
        kernel-open/nvidia-drm | tar -x -C "$dir"
    make -s rm-abi OPEN_GPU_KERNEL_MODULES="$dir" BUILD_DIR="$dir" > "$dir.txt"
done
diff -u build/abi/580.196.11.txt build/abi/615.78.08.txt
```

Build the app with the normal modern headers. The older checkout above is
only for the ABI probe. On a GTX 1060 the following command captures the vendor path.

```sh
make nvdec_compat
./build/trace-vdpau -o gtx1060-r580.tar.gz samples/compat/mpeg2-ipb.ts samples/compat/h264-ip.h264
```

The [tracer](../src/trace/submission.c) now recognizes the older decoder
classes and selects R580 USERD offsets from the declared channel parameter
size or, for unsized requests, the loaded R580 module version. Compare
the reported candidate with the actual RM allocation under the channel.
Inspect CPU mappings if USERD is missing. A class-list match remains a
prediction until the allocation succeeds.
