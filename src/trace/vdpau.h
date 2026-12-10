#ifndef COMPAT_TRACE_VDPAU_H
#define COMPAT_TRACE_VDPAU_H

int trace_vdpau(const char *input, const char *archive, int (*report)(void *), void *context);

#endif
