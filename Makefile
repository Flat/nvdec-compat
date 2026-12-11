.DEFAULT_GOAL := all

BUILD_DIR ?= build
OPEN_GPU_DOC ?= open-gpu-doc
OPEN_GPU_KERNEL_MODULES ?= open-gpu-kernel-modules
PKG_CONFIG ?= pkg-config

NV_CPPFLAGS = -I "$(OPEN_GPU_DOC)" \
	-I "$(OPEN_GPU_KERNEL_MODULES)/src/common/sdk/nvidia/inc" \
	-I "$(OPEN_GPU_KERNEL_MODULES)/kernel-open/common/inc" \
	-I "$(OPEN_GPU_KERNEL_MODULES)/src/nvidia/arch/nvalloc/unix/include" \
	-I "$(OPEN_GPU_KERNEL_MODULES)/src/common/unix/common/inc" \
	-I "$(OPEN_GPU_KERNEL_MODULES)/src/nvidia-modeset/kapi/interface" \
	-I nvidia-vaapi-driver/nvidia-include
EGL_DRM_CFLAGS = $(shell $(PKG_CONFIG) --cflags egl glesv2 libdrm sdl2 gstreamer-codecparsers-1.0)
EGL_DRM_LIBS = $(shell $(PKG_CONFIG) --libs egl glesv2 libdrm sdl2 gstreamer-codecparsers-1.0)
WARNINGS = -std=gnu11 -Wall -Wextra
CFLAGS ?= -O2

COMPAT_SOURCES = main.c report.c rm.c channel.c dmabuf.c dmabuf_display.c \
	decode/codec.c decode/mpeg2.c decode/mpeg2_ts.c decode/h264.c decode/hevc.c decode/vc1.c decode/vp8.c decode/av1.c decode/av1_grain.c decode/av1_stream.c decode/vp9.c decode/vp9_probs.c trace/vdpau.c
OBJECTS = $(addprefix $(BUILD_DIR)/,$(COMPAT_SOURCES:.c=.o))
TRACE_OBJECTS = $(addprefix $(BUILD_DIR)/trace/,rmtrace.o submission.o)

.PHONY: all nvdec_compat compat-samples compat-vc1-sample clean
all: nvdec_compat
nvdec_compat: $(BUILD_DIR)/nvdec_compat $(BUILD_DIR)/rmtrace.so

$(BUILD_DIR)/nvdec_compat: $(OBJECTS) | $(BUILD_DIR)/rmtrace.so
	$(CC) $(LDFLAGS) $^ $(EGL_DRM_LIBS) -o $@

$(BUILD_DIR)/rmtrace.so: $(TRACE_OBJECTS)
	$(CC) $(LDFLAGS) -shared $^ -ldl -o $@

$(TRACE_OBJECTS): $(BUILD_DIR)/trace/%.o: src/trace/%.c
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(NV_CPPFLAGS) $(CFLAGS) -std=gnu23 -Wall -Wextra -fPIC -MMD -MP -c $< -o $@

$(BUILD_DIR)/%.o: src/%.c
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) -D_GNU_SOURCE -Isrc -Isrc/decode $(NV_CPPFLAGS) $(CFLAGS) $(EGL_DRM_CFLAGS) $(WARNINGS) -MMD -MP -c $< -o $@

compat-samples:
	./samples/gencompat.sh --av1-variants

compat-vc1-sample:
	sh ./samples/genvc1.sh

clean:
	rm -f -- "$(BUILD_DIR)/nvdec_compat" "$(BUILD_DIR)/rmtrace.so" \
		$(OBJECTS) $(OBJECTS:.o=.d) $(TRACE_OBJECTS) $(TRACE_OBJECTS:.o=.d)

-include $(OBJECTS:.o=.d) $(TRACE_OBJECTS:.o=.d)
