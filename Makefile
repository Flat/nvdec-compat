nvrm_test: nvrm.c
	gcc -std=gnu23 -Wall -Wextra -DNVRM_SELFTEST nvrm.c -o nvrm_test

rmtrace: rmtrace.c
	gcc -std=gnu23 -shared -fPIC -O1 -Wall -Wextra -o rmtrace.so rmtrace.c -ldl

nvdec_info: nvdec_info.c nvrm.c
	gcc -std=gnu11 -Wall -Wextra nvdec_info.c -o nvdec_info

clean:
	rm -rf nvrm_test rmtrace nvdec_info

all: nvrm_test rmtrace nvdec_info