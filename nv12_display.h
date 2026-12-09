#ifndef NV12_DISPLAY_H
#define NV12_DISPLAY_H

#include <stdint.h>

struct nv12_display;

struct nv12_dmabuf {
    int fd;
    int pitch;
    int chroma_offset;
    uint64_t modifier;
};

struct nv12_display *nv12_display_open(const struct nv12_dmabuf *surfaces, unsigned count,
                                       const struct nv12_dmabuf *reference, int width, int height);
/* Negative surface selects the verification reference and skips presentation. */
int nv12_display_draw(struct nv12_display *display, int surface, uint8_t *rgba);
/* Wait only before NVDEC overwrites a surface that GL previously sampled. */
int nv12_display_wait_surface(struct nv12_display *display, unsigned surface, int timeout_ms);
void nv12_display_close(struct nv12_display *display);

#endif
