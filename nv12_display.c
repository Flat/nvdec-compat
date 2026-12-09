#include "nv12_display.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct nv12_texture {
    EGLImageKHR image;
    GLuint texture;
    GLsync sampled;
};

struct nv12_display {
    Display *x11;
    Window window;
    Colormap colormap;
    Atom wm_delete;
    EGLDisplay egl;
    EGLContext context;
    EGLSurface surface;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    GLuint program;
    struct nv12_texture *surfaces, reference;
    unsigned count;
    int width, height;
};

static int has_extension(const char *extensions, const char *name)
{
    if (!extensions)
        return 0;
    size_t len = strlen(name);
    for (const char *p = extensions; (p = strstr(p, name)); p += len)
        if ((p == extensions || p[-1] == ' ') && (p[len] == ' ' || !p[len]))
            return 1;
    return 0;
}

static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok)
        return shader;
    char log[1024];
    glGetShaderInfoLog(shader, sizeof log, NULL, log);
    fprintf(stderr, "Preview shader: %s\n", log);
    glDeleteShader(shader);
    return 0;
}

static GLuint make_program(void)
{
    static const char vertex[] =
        "#version 300 es\n"
        "out vec2 uv;\n"
        "void main() {\n"
        "  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
        "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "  uv = vec2(p.x, 1.0 - p.y);\n"
        "}\n";
    static const char fragment[] =
        "#version 300 es\n"
        "#extension GL_OES_EGL_image_external_essl3 : require\n"
        "precision highp float;\n"
        "uniform samplerExternalOES frame;\n"
        "in vec2 uv;\n"
        "out vec4 color;\n"
        "void main() { color = texture(frame, uv); }\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment);
    GLuint program = 0;
    if (vs && fs) {
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetProgramInfoLog(program, sizeof log, NULL, log);
            fprintf(stderr, "Preview program: %s\n", log);
            glDeleteProgram(program);
            program = 0;
        }
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return program;
}

static int supports_nv12_modifier(EGLDisplay egl, uint64_t modifier)
{
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    EGLint count = 0;
    if (!query || !query(egl, DRM_FORMAT_NV12, 0, NULL, NULL, &count) || count <= 0)
        return 0;
    EGLuint64KHR *modifiers = calloc(count, sizeof *modifiers);
    if (!modifiers)
        return 0;
    int supported = 0;
    if (query(egl, DRM_FORMAT_NV12, count, modifiers, NULL, &count))
        for (EGLint i = 0; i < count; ++i)
            if (modifiers[i] == modifier)
                supported = 1;
    free(modifiers);
    return supported;
}

static int make_window(struct nv12_display *d, EGLConfig config)
{
    EGLint visual_id;
    if (!eglGetConfigAttrib(d->egl, config, EGL_NATIVE_VISUAL_ID, &visual_id))
        return -1;
    XVisualInfo query = { .visualid = visual_id };
    int count;
    XVisualInfo *visual = XGetVisualInfo(d->x11, VisualIDMask, &query, &count);
    if (!visual)
        return -1;
    Window root = RootWindow(d->x11, visual->screen);
    d->colormap = XCreateColormap(d->x11, root, visual->visual, AllocNone);
    XSetWindowAttributes attrs = { .colormap = d->colormap, .event_mask = KeyPressMask };
    d->window = XCreateWindow(d->x11, root, 0, 0, d->width, d->height, 0,
                              visual->depth, InputOutput, visual->visual,
                              CWColormap | CWEventMask, &attrs);
    XFree(visual);
    if (!d->window)
        return -1;
    XSizeHints size = {
        .flags = PMinSize | PMaxSize,
        .min_width = d->width, .max_width = d->width,
        .min_height = d->height, .max_height = d->height,
    };
    XSetWMNormalHints(d->x11, d->window, &size);
    XStoreName(d->x11, d->window, "NVIDIA RM MPEG-2 DMA-BUF");
    d->wm_delete = XInternAtom(d->x11, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d->x11, d->window, &d->wm_delete, 1);
    XMapWindow(d->x11, d->window);
    XSync(d->x11, False);
    return 0;
}

static int import_image(struct nv12_display *d, struct nv12_texture *image,
                        const struct nv12_dmabuf *buffer)
{
    int width = d->width, height = d->height;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    PFNEGLCREATEIMAGEKHRPROC create_image =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    d->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    if (!bind_image || !create_image || !d->destroy_image)
        return -1;
    const EGLint image_attrs[] = {
        EGL_WIDTH, width, EGL_HEIGHT, height, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_NV12,
        EGL_DMA_BUF_PLANE0_FD_EXT, buffer->fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, buffer->pitch,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)buffer->modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(buffer->modifier >> 32),
        EGL_DMA_BUF_PLANE1_FD_EXT, buffer->fd, EGL_DMA_BUF_PLANE1_OFFSET_EXT, buffer->chroma_offset,
        EGL_DMA_BUF_PLANE1_PITCH_EXT, buffer->pitch,
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, (EGLint)buffer->modifier,
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, (EGLint)(buffer->modifier >> 32),
        EGL_YUV_COLOR_SPACE_HINT_EXT, EGL_ITU_REC601_EXT,
        EGL_SAMPLE_RANGE_HINT_EXT, EGL_YUV_NARROW_RANGE_EXT,
        EGL_NONE
    };
    image->image = create_image(d->egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, image_attrs);
    if (image->image == EGL_NO_IMAGE_KHR)
        return -1;
    glGenTextures(1, &image->texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, image->texture);
    bind_image(GL_TEXTURE_EXTERNAL_OES, image->image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return 0;
}

struct nv12_display *nv12_display_open(const struct nv12_dmabuf *surfaces, unsigned count,
                                       const struct nv12_dmabuf *reference, int width, int height)
{
    struct nv12_display *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    d->surfaces = calloc(count, sizeof *d->surfaces);
    if (!d->surfaces)
        goto fail;
    d->count = count;
    d->width = width;
    d->height = height;
    d->x11 = XOpenDisplay(NULL);
    if (!d->x11) {
        fprintf(stderr, "Preview requires an accessible X11 display\n");
        goto fail;
    }
    d->egl = eglGetDisplay((EGLNativeDisplayType)d->x11);
    if (d->egl == EGL_NO_DISPLAY || !eglInitialize(d->egl, NULL, NULL))
        goto egl_fail;

    const char *extensions = eglQueryString(d->egl, EGL_EXTENSIONS);
    if (!has_extension(extensions, "EGL_EXT_image_dma_buf_import") ||
        !has_extension(extensions, "EGL_EXT_image_dma_buf_import_modifiers")) {
        fprintf(stderr, "EGL does not support explicit DMA-BUF modifiers\n");
        goto fail;
    }
    if (!supports_nv12_modifier(d->egl, surfaces[0].modifier) ||
        (reference && !supports_nv12_modifier(d->egl, reference->modifier))) {
        fprintf(stderr, "EGL does not advertise the required NV12 modifier\n");
        goto fail;
    }
    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_SAMPLE_BUFFERS, 0, EGL_NONE
    };
    EGLConfig config;
    EGLint configs = 0;
    if (!eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(d->egl, config_attrs, &config, 1, &configs) || configs != 1 ||
        make_window(d, config))
        goto egl_fail;
    const EGLint context_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    d->context = eglCreateContext(d->egl, config, EGL_NO_CONTEXT, context_attrs);
    d->surface = eglCreateWindowSurface(d->egl, config, (EGLNativeWindowType)d->window, NULL);
    if (d->context == EGL_NO_CONTEXT || d->surface == EGL_NO_SURFACE ||
        !eglMakeCurrent(d->egl, d->surface, d->surface, d->context))
        goto egl_fail;

    for (unsigned i = 0; i < count; ++i)
        if (import_image(d, &d->surfaces[i], &surfaces[i]))
            goto egl_fail;
    if (reference && import_image(d, &d->reference, reference))
        goto egl_fail;
    d->program = make_program();
    if (!d->program || glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "OpenGL ES could not bind the NV12 DMA-BUF\n");
        goto fail;
    }
    glUseProgram(d->program);
    glUniform1i(glGetUniformLocation(d->program, "frame"), 0);
    glDisable(GL_DITHER);
    glViewport(0, 0, width, height);
    printf("EGL %s directly imported %u NV12 decode surfaces: modifier=0x%016llx, "
           "Y offset=0, UV offset=%d, pitch=%d\n",
           eglQueryString(d->egl, EGL_VENDOR), count, (unsigned long long)surfaces[0].modifier,
           surfaces[0].chroma_offset, surfaces[0].pitch);
    return d;

egl_fail:
    fprintf(stderr, "EGL DMA-BUF preview setup failed (EGL error %#x)\n", eglGetError());
fail:
    nv12_display_close(d);
    return NULL;
}

int nv12_display_draw(struct nv12_display *d, int surface, uint8_t *rgba)
{
    int present = surface >= 0;
    struct nv12_texture *image = present ? &d->surfaces[surface] : &d->reference;
    while (XPending(d->x11)) {
        XEvent event;
        XNextEvent(d->x11, &event);
        if ((event.type == ClientMessage && (Atom)event.xclient.data.l[0] == d->wm_delete) ||
            (event.type == KeyPress && XLookupKeysym(&event.xkey, 0) == XK_Escape))
            return 1;
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, image->texture);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (rgba)
        glReadPixels(0, 0, d->width, d->height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (present) {
        image->sampled = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!image->sampled)
            return -EIO;
    }
    if (glGetError() != GL_NO_ERROR || (present && !eglSwapBuffers(d->egl, d->surface)))
        return -EIO;
    return 0;
}

int nv12_display_wait_surface(struct nv12_display *d, unsigned surface, int timeout_ms)
{
    struct nv12_texture *image = &d->surfaces[surface];
    if (!image->sampled)
        return 0;
    GLenum rc = glClientWaitSync(image->sampled, GL_SYNC_FLUSH_COMMANDS_BIT,
                                 (GLuint64)timeout_ms * 1000000);
    if (rc == GL_TIMEOUT_EXPIRED)
        return -ETIMEDOUT;
    if (rc == GL_WAIT_FAILED)
        return -EIO;
    glDeleteSync(image->sampled);
    image->sampled = NULL;
    return 0;
}

static void release_image(struct nv12_display *d, struct nv12_texture *image)
{
    if (image->sampled)
        glDeleteSync(image->sampled);
    if (image->texture)
        glDeleteTextures(1, &image->texture);
    if (image->image != EGL_NO_IMAGE_KHR)
        d->destroy_image(d->egl, image->image);
}

void nv12_display_close(struct nv12_display *d)
{
    if (!d)
        return;
    if (d->egl != EGL_NO_DISPLAY) {
        if (d->context != EGL_NO_CONTEXT && eglGetCurrentContext() == d->context) {
            glFinish();
            if (d->program)
                glDeleteProgram(d->program);
            for (unsigned i = 0; i < d->count; ++i)
                release_image(d, &d->surfaces[i]);
            release_image(d, &d->reference);
        }
        eglMakeCurrent(d->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (d->surface != EGL_NO_SURFACE)
            eglDestroySurface(d->egl, d->surface);
        if (d->context != EGL_NO_CONTEXT)
            eglDestroyContext(d->egl, d->context);
        eglTerminate(d->egl);
    }
    if (d->window)
        XDestroyWindow(d->x11, d->window);
    if (d->colormap)
        XFreeColormap(d->x11, d->colormap);
    if (d->x11)
        XCloseDisplay(d->x11);
    free(d->surfaces);
    free(d);
}
