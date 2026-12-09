nvrm_test: nvrm.c
	gcc -std=gnu23 -Wall -Wextra -DNVRM_SELFTEST nvrm.c -o nvrm_test

rmtrace: rmtrace.c
	gcc -std=gnu23 -shared -fPIC -O1 -Wall -Wextra -o rmtrace.so rmtrace.c -ldl

nvdec_info: nvdec_info.c nvrm.c
	gcc -std=gnu11 -Wall -Wextra nvdec_info.c -o nvdec_info

clean:
	rm -rf nvrm_test rmtrace nvdec_info nvdec_stagea nvdec_preview

all: nvrm_test rmtrace nvdec_info

NVDEC_HEADERS = open-gpu-doc/classes/video/nvdec_drv.h \
	open-gpu-doc/classes/video/clc9b0.h \
	open-gpu-doc/classes/host/clc46f.h \
	open-gpu-kernel-modules/src/common/sdk/nvidia/inc/nvmisc.h \
	open-gpu-kernel-modules/src/common/sdk/nvidia/inc/class/clca6f.h
NVIDIA_SDK_CFLAGS = -I open-gpu-kernel-modules/src/common/sdk/nvidia/inc \
	-I open-gpu-kernel-modules/kernel-open/common/inc
NVIDIA_ABI_CFLAGS = $(NVIDIA_SDK_CFLAGS) \
	-I nvidia-vaapi-driver/nvidia-include \
	-I open-gpu-kernel-modules/src/common/unix/common/inc

nvdec_stagea: nvdec_stagea.c nvrm.c mpeg2_ts.c mpeg2_ts.h $(NVDEC_HEADERS)
	gcc -std=gnu11 -Wall -Wextra -O2 $(NVIDIA_SDK_CFLAGS) nvdec_stagea.c mpeg2_ts.c -o nvdec_stagea

nvdec_preview: nvdec_stagea.c nvrm.c mpeg2_ts.c mpeg2_ts.h nv12_display.c nv12_display.h $(NVDEC_HEADERS)
	gcc -std=gnu11 -Wall -Wextra -O2 -DNVDEC_PREVIEW $(NVIDIA_ABI_CFLAGS) $(shell pkg-config --cflags egl glesv2 x11 libdrm) nvdec_stagea.c mpeg2_ts.c nv12_display.c -o nvdec_preview $(shell pkg-config --libs egl glesv2 x11 libdrm)
