nvrm_test: nvrm.c
	gcc -std=gnu23 -Wall -Wextra -DNVRM_SELFTEST nvrm.c -o nvrm_test

rmtrace: rmtrace.c
	gcc -std=gnu23 -shared -fPIC -O1 -Wall -Wextra -o rmtrace.so rmtrace.c -ldl

clean:
	rm -rf nvrm_test rmtrace

all: nvrm_test rmtrace