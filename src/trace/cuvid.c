/* Only preload this interposer in NVDEC clients. FFmpeg looks up the
 * CUVID entry points on a private libnvcuvid handle at runtime. */
#define _GNU_SOURCE
#include "submission.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <string.h>

typedef int (*decode_picture_fn)(void *, void *);
static _Atomic(decode_picture_fn) decode_picture;

static int traced_decode_picture(void *decoder, void *picture)
{
    int result = decode_picture(decoder, picture);
    int saved = errno;
    submission_snapshot(result);
    errno = saved;
    return result;
}

void *dlsym(void *handle, const char *name)
{
    /* Original x86-64 glibc symbol, including on glibc >= 2.34. */
    void *(*lookup)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    void *fn = lookup(handle, name);
    if (fn && !strcmp(name, "cuvidDecodePicture")) {
        decode_picture = fn;
        return traced_decode_picture;
    }
    return fn;
}
