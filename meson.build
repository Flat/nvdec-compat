project('nvdec-compat', 'c',
  meson_version: '>=1.3',
  default_options: ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'],
)

cc = meson.get_compiler('c')
fs = import('fs')
root = meson.project_source_root()
gpu_doc = fs.relative_to(get_option('open_gpu_doc'), root)
kernel = fs.relative_to(get_option('open_gpu_kernel_modules'), root)
nv_headers = include_directories(
  gpu_doc,
  kernel / 'src/common/sdk/nvidia/inc',
  kernel / 'kernel-open/common/inc',
  kernel / 'src/nvidia/arch/nvalloc/unix/include',
  kernel / 'src/common/unix/common/inc',
  kernel / 'src/nvidia-modeset/kapi/interface',
  kernel / 'src/nvidia-modeset/interface',
  kernel / 'kernel-open/nvidia-drm',
)
headers = include_directories('src', 'src/decode')

compat = executable('nvdec_compat',
  'src/main.c',
  'src/report.c',
  'src/rm.c',
  'src/rm_profile.c',
  'src/channel.c',
  'src/dmabuf.c',
  'src/dmabuf_display.c',
  'src/decode/codec.c',
  'src/decode/mpeg2.c',
  'src/decode/mpeg2_ts.c',
  'src/decode/mpeg4.c',
  'src/decode/h264.c',
  'src/decode/hevc.c',
  'src/decode/vc1.c',
  'src/decode/vp8.c',
  'src/decode/av1.c',
  'src/decode/av1_grain.c',
  'src/decode/av1_stream.c',
  'src/decode/vp9.c',
  'src/decode/vp9_probs.c',
  include_directories: [headers, nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('egl'),
    dependency('glesv2'),
    dependency('libdrm'),
    dependency('sdl2'),
    dependency('gstreamer-codecparsers-1.0'),
  ],
)

vdpau = dependency('vdpau')
x11 = dependency('x11')
tracer = shared_module('rmtrace',
  'src/trace/rmtrace.c', 'src/trace/submission.c',
  name_prefix: '',
  include_directories: nv_headers,
  # Interpose both open and open64 (and their mmap/openat counterparts).
  c_args: ['-U_FILE_OFFSET_BITS'],
  override_options: ['c_std=gnu23'],
  dependencies: [
    cc.find_library('dl'),
    vdpau.partial_dependency(compile_args: true, includes: true),
    x11.partial_dependency(compile_args: true, includes: true),
  ],
)

# The launcher locates both binaries beside its own executable.
custom_target('trace-vdpau',
  input: 'src/trace/trace-vdpau.py',
  output: 'trace-vdpau',
  command: [find_program('install'), '-m', '755', '@INPUT@', '@OUTPUT@'],
  depends: [compat, tracer],
  build_by_default: true,
)

executable('mpeg1_vdpau_ref',
  'src/trace/mpeg1_vdpau.c', 'src/decode/mpeg2_ts.c',
  include_directories: [headers, nv_headers],
  dependencies: [vdpau, x11],
  build_by_default: false,
)

sh = find_program('sh')
run_target('compat-samples', command: [sh, files('samples/gencompat.sh'), '--av1-variants'])

profile_check = executable('check-rm-profile',
  'tests/rm_profile.c', 'src/rm_profile.c',
  include_directories: [headers, nv_headers],
  c_args: ['-UNDEBUG'],
  build_by_default: false,
)
abi = executable('rm-abi', 'tests/rm_abi.c',
  include_directories: [headers, nv_headers],
  build_by_default: false,
)
test('check-rm-profile', profile_check)
test('rm-abi', abi)
test('trace-vdpau', find_program('python3'), args: files('tests/test_trace_vdpau.py'))
