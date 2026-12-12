#ifndef COMPAT_RM_PROFILE_H
#define COMPAT_RM_PROFILE_H

#include "rm.h"

struct gpu_info;

/* A class tuple is useful for discovery even without a submission implementation. */
enum rm_submission { RM_DISCOVERY_ONLY, RM_CA6F_TOKEN };
struct rm_profile {
    NvU32 fifo, usermode, decoder, engine;
    enum rm_submission submission;
};

struct rm_profile rm_select_profile(const struct gpu_info *gpu, const char *version);
#endif
