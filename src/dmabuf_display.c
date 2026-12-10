#include "dmabuf_display.h"
#include "dmabuf.h"
#include "codec.h"

#include <drm_fourcc.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <nv-ioctl-numbers.h>

struct display_image {
    EGLImageKHR image;
    GLuint texture;
    int export_fd, prime_fd;
};

struct dmabuf_display {
    struct channel *channel;
    EGLDisplay egl;
    EGLContext context;
    EGLSurface pbuffer;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image;
    GLuint program;
    int drm;
    unsigned pitch, uv_offset, depth, count;
    size_t surface_bytes;
    struct display_image reference;
    rm_mapping reference_memory;
    uint8_t *rgba;
    struct display_image pictures[];
};

enum { RAW_PITCH = 1024, RGBA_BYTES = TEST_WIDTH * TEST_HEIGHT * 4, H_DISPLAY_REFERENCE = 0xd0 };

static GLuint shader(GLenum type, const char *source)
{
    GLuint id = glCreateShader(type);
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint success = GL_FALSE;
    glGetShaderiv(id, GL_COMPILE_STATUS, &success);
    if (success)
        return id;
    char log[512];
    glGetShaderInfoLog(id, sizeof log, NULL, log);
    fprintf(stderr, "DMA-BUF display shader: %s\n", log);
    glDeleteShader(id);
    return 0;
}

static GLuint display_program(void)
{
    static const char vertex[] =
        "#version 300 es\n"
        "void main() {\n"
        "  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
        "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    static const char fragment[] =
        "#version 300 es\n"
        "#extension GL_OES_EGL_image_external_essl3 : require\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "uniform highp samplerExternalOES videoBytes, referenceBytes;\n"
        "uniform int pitch, uvOffset, depth, rawPitch, videoHeight, referenceHeight;\n"
        "out vec4 color;\n"
        /* VP9 uses the four-row GOB layout for both planes, at all tested depths. */
        "int offset(ivec2 p, bool tiled) {\n"
        "  if (!tiled) return p.y * pitch + p.x;\n"
        "  return (p.y / 16) * 16 * pitch + (p.x / 64) * 1024\n"
        "       + ((p.y % 16) / 8) * 512 + ((p.x % 64) / 32) * 256\n"
        "       + ((p.y % 8) / 4) * 128 + ((p.x % 32) / 16) * 64\n"
        "       + (p.y % 4) * 16 + p.x % 16;\n"
        "}\n"
        "int byteAt(highp samplerExternalOES tex, int addr, int height) {\n"
        "  vec2 coord = (vec2(addr % rawPitch, addr / rawPitch) + 0.5) / vec2(rawPitch, height);\n"
        "  return int(round(texture(tex, coord).r * 255.0));\n"
        "}\n"
        "int wordAt(highp samplerExternalOES tex, int addr, int height) {\n"
        "  int lo = byteAt(tex, addr, height);\n"
        "  return depth == 8 ? lo : (lo + 256 * byteAt(tex, addr + 1, height)) >> (16 - depth);\n"
        "}\n"
        "ivec3 sampleYuv(highp samplerExternalOES tex, ivec2 p, bool tiled) {\n"
        "  int stepBytes = depth == 8 ? 1 : 2;\n"
        "  int y = offset(ivec2(p.x * stepBytes, p.y), tiled);\n"
        "  int uv = uvOffset + offset(ivec2((p.x / 2) * 2 * stepBytes, p.y / 2), tiled);\n"
        "  int height = tiled ? videoHeight : referenceHeight;\n"
        "  return ivec3(wordAt(tex, y, height), wordAt(tex, uv, height), wordAt(tex, uv + stepBytes, height));\n"
        "}\n"
        "void main() {\n"
        "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
        "  ivec3 actual = sampleYuv(videoBytes, p, true);\n"
        "  ivec3 expected = sampleYuv(referenceBytes, p, false);\n"
        "  vec3 yuv = vec3(actual) / float(1 << (depth - 8));\n"
        "  float y = (yuv.x - 16.0) / 219.0;\n"
        "  vec2 uv = (yuv.yz - 128.0) / 224.0;\n"
        "  vec3 rgb = y + vec3(1.402 * uv.y, -0.344136 * uv.x - 0.714136 * uv.y, 1.772 * uv.x);\n"
        "  color = vec4(rgb, all(equal(actual, expected)) ? 1.0 : 0.0);\n"
        "}\n";
    GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
    GLuint program = 0;
    if (vs && fs) {
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint success;
        glGetProgramiv(program, GL_LINK_STATUS, &success);
        if (!success) {
            char log[512];
            glGetProgramInfoLog(program, sizeof log, NULL, log);
            fprintf(stderr, "DMA-BUF display program: %s\n", log);
            glDeleteProgram(program);
            program = 0;
        }
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return program;
}

static int import_image(struct dmabuf_display *d, struct display_image *image, size_t size)
{
    const EGLint attrs[] = {
        EGL_WIDTH, RAW_PITCH, EGL_HEIGHT, size / RAW_PITCH,
        EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_R8,
        EGL_DMA_BUF_PLANE0_FD_EXT, image->prime_fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, RAW_PITCH,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, DRM_FORMAT_MOD_LINEAR,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
        EGL_NONE,
    };
    image->image = d->create_image(d->egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (image->image == EGL_NO_IMAGE_KHR) {
        fprintf(stderr, "DMA-BUF EGL image import failed (0x%x)\n", eglGetError());
        return -EIO;
    }
    glGenTextures(1, &image->texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, image->texture);
    d->bind_image(GL_TEXTURE_EXTERNAL_OES, image->image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return glGetError() == GL_NO_ERROR ? 0 : -EIO;
}

static void close_image(struct dmabuf_display *d, struct display_image *image)
{
    if (image->texture)
        glDeleteTextures(1, &image->texture);
    if (image->image != EGL_NO_IMAGE_KHR)
        d->destroy_image(d->egl, image->image);
    if (image->prime_fd >= 0)
        close(image->prime_fd);
    if (image->export_fd >= 0)
        close(image->export_fd);
}

void dmabuf_display_close(struct dmabuf_display *d)
{
    if (!d)
        return;
    for (unsigned i = 0; i < d->count; ++i)
        close_image(d, &d->pictures[i]);
    close_image(d, &d->reference);
    if (d->reference_memory.base)
        munmap(d->reference_memory.base, d->reference_memory.maplen);
    if (d->egl != EGL_NO_DISPLAY) {
        if (d->program)
            glDeleteProgram(d->program);
        eglMakeCurrent(d->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (d->pbuffer != EGL_NO_SURFACE)
            eglDestroySurface(d->egl, d->pbuffer);
        if (d->context != EGL_NO_CONTEXT)
            eglDestroyContext(d->egl, d->context);
        eglTerminate(d->egl);
    }
    if (d->drm >= 0)
        close(d->drm);
    free(d->rgba);
    free(d);
}

static int open_reference(struct dmabuf_display *d)
{
    const struct rm_device *rm = d->channel->rm;
    size_t bytes = (d->uv_offset + d->pitch * (TEST_HEIGHT / 2) + 4095u) & ~4095u;
    int rc = channel_sysmem(d->channel, H_DISPLAY_REFERENCE, bytes, &d->reference_memory);
    if (rc)
        return rc;
    nv_ioctl_export_to_dma_buf_fd_t export = {
        .fd = -1, .hClient = rm->client, .totalObjects = 1, .numObjects = 1,
        .totalSize = bytes, .mappingType = NV_DMABUF_EXPORT_MAPPING_TYPE_DEFAULT,
        .handles = {H_DISPLAY_REFERENCE}, .sizes = {bytes},
    };
    rc = rm_ioctl(rm->gpu_fd, NV_ESC_EXPORT_TO_DMABUF_FD, &export, sizeof export);
    if (rc || export.status)
        return rc ? rc : (int)export.status;
    d->reference.prime_fd = export.fd;
    glUniform1i(glGetUniformLocation(d->program, "referenceHeight"), bytes / RAW_PITCH);
    return import_image(d, &d->reference, bytes);
}

static int open_renderer(struct dmabuf_display *d)
{
    d->egl = dmabuf_open_egl(d->drm);
    if (d->egl == EGL_NO_DISPLAY)
        return -ENODEV;
    d->create_image = (void *)eglGetProcAddress("eglCreateImageKHR");
    d->destroy_image = (void *)eglGetProcAddress("eglDestroyImageKHR");
    d->bind_image = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query = (void *)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    if (!d->create_image || !d->destroy_image || !d->bind_image || !query)
        return -ENOTSUP;
    EGLuint64KHR modifiers[256];
    EGLint count = 0;
    bool supported = false;
    if (query(d->egl, DRM_FORMAT_R8, 256, modifiers, NULL, &count))
        for (EGLint i = 0; i < count; ++i)
            supported |= modifiers[i] == DRM_FORMAT_MOD_LINEAR;
    if (!supported)
        return -ENOTSUP;

    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
    };
    const EGLint context_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLint pbuffer_attrs[] = {EGL_WIDTH, TEST_WIDTH, EGL_HEIGHT, TEST_HEIGHT, EGL_NONE};
    EGLConfig config;
    if (!eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(d->egl, config_attrs, &config, 1, &count) || !count)
        return -EIO;
    d->context = eglCreateContext(d->egl, config, EGL_NO_CONTEXT, context_attrs);
    d->pbuffer = eglCreatePbufferSurface(d->egl, config, pbuffer_attrs);
    if (d->context == EGL_NO_CONTEXT || d->pbuffer == EGL_NO_SURFACE ||
        !eglMakeCurrent(d->egl, d->pbuffer, d->pbuffer, d->context))
        return -EIO;
    d->program = display_program();
    if (!d->program)
        return -EIO;
    glUseProgram(d->program);
    glUniform1i(glGetUniformLocation(d->program, "videoBytes"), 0);
    glUniform1i(glGetUniformLocation(d->program, "referenceBytes"), 1);
    glUniform1i(glGetUniformLocation(d->program, "pitch"), d->pitch);
    glUniform1i(glGetUniformLocation(d->program, "uvOffset"), d->uv_offset);
    glUniform1i(glGetUniformLocation(d->program, "depth"), d->depth);
    glUniform1i(glGetUniformLocation(d->program, "rawPitch"), RAW_PITCH);
    glUniform1i(glGetUniformLocation(d->program, "videoHeight"), d->surface_bytes / RAW_PITCH);
    glDisable(GL_DITHER);
    glViewport(0, 0, TEST_WIDTH, TEST_HEIGHT);
    return open_reference(d);
}

int dmabuf_display_open(struct dmabuf_display **out, struct channel *channel,
                        unsigned depth, unsigned surfaces, size_t surface_bytes,
                        uint64_t *native_modifier)
{
    if (!surface_bytes || surface_bytes % RAW_PITCH)
        return -EINVAL;
    struct dmabuf_display *d = calloc(1, sizeof *d + surfaces * sizeof *d->pictures);
    if (!d)
        return -ENOMEM;
    d->drm = -1;
    d->channel = channel;
    d->count = surfaces;
    d->reference.export_fd = d->reference.prime_fd = -1;
    for (unsigned i = 0; i < surfaces; ++i)
        d->pictures[i].export_fd = d->pictures[i].prime_fd = -1;
    d->depth = depth;
    d->surface_bytes = surface_bytes;
    unsigned sample_bytes = depth == 8 ? 1 : 2;
    d->pitch = TEST_WIDTH * sample_bytes;
    d->uv_offset = TEST_UV_OFFSET * sample_bytes;
    d->rgba = malloc(RGBA_BYTES);
    int rc = !d->rgba ? -ENOMEM : 0;
    if (!rc) {
        d->drm = dmabuf_open_device(channel->rm, native_modifier);
        rc = d->drm < 0 ? d->drm : open_renderer(d);
    }
    if (rc) {
        dmabuf_display_close(d);
        return rc;
    }
    *out = d;
    return 0;
}

int dmabuf_display_compare(struct dmabuf_display *d, unsigned index, NvHandle handle,
                           FILE *reference, struct decode_result *result)
{
    if (index >= d->count)
        return -EINVAL;
    struct display_image *image = &d->pictures[index];
    int rc = 0;
    if (image->image == EGL_NO_IMAGE_KHR) {
        result->step = "export VP9 reconstruction and import in EGL";
        /* A pitched R8 view exposes the tiled allocation's bytes directly. */
        rc = dmabuf_export_vram(d->channel->rm, d->drm, handle, d->surface_bytes, RAW_PITCH, false,
                                &image->export_fd, &image->prime_fd);
        if (!rc)
            rc = import_image(d, image, d->surface_bytes);
        if (rc)
            return rc;
        ++result->display_imports;
    }
    result->step = "compare VP9 DMA-BUF rendering";
    uint8_t *linear = d->reference_memory.ptr;
    size_t y = d->pitch * TEST_HEIGHT;
    if (fread(linear, 1, y, reference) != y ||
        fread(linear + d->uv_offset, 1, y / 2, reference) != y / 2)
        return -EIO;
    __asm__ volatile("sfence" ::: "memory");
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, d->reference.texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, image->texture);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    /* Read back the render's comparison mask. The NVDEC allocation stays on the GPU. */
    glReadPixels(0, 0, TEST_WIDTH, TEST_HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, d->rgba);
    if (glGetError() != GL_NO_ERROR)
        return -EIO;
    for (size_t i = 3; i < RGBA_BYTES; i += 4)
        result->different += d->rgba[i] != 255;
    ++result->frames;
    return 0;
}
