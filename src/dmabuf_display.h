#ifndef COMPAT_DMABUF_DISPLAY_H
#define COMPAT_DMABUF_DISPLAY_H

#include "channel.h"
#include <stdio.h>

struct dmabuf_display;
struct decode_result;

/* The renderer imports the original RM surface. Only the independent
 * validation reference is CPU mapped and populated from the fixture. */
int dmabuf_display_open(struct dmabuf_display **out, struct channel *channel,
                        unsigned width, unsigned height, unsigned uv_offset,
                        unsigned depth, unsigned surfaces, size_t surface_bytes,
                        uint64_t *native_modifier, bool native, bool show_mismatch);
int dmabuf_display_compare(struct dmabuf_display *display, unsigned index, NvHandle handle,
                           FILE *reference, struct decode_result *result);
void dmabuf_display_close(struct dmabuf_display *display);

#endif
