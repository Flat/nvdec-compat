/*
 * nvdec_info.c - what libvdpau_nvidia works out about NVDEC at startup,
 *                reproduced with direct RM calls (no libvdpau, no CUDA).
 *
 *   gcc -std=gnu11 -Wall -Wextra nvdec_info.c -o nvdec_info      (needs nvrm.c alongside)
 *   ./nvdec_info                  query GPU 0 through /dev/nvidiactl
 *   ./nvdec_info --minor 1        query /dev/nvidia1
 *   ./nvdec_info --driver-version 615.78.08   when /proc/driver/nvidia is unreadable
 *   ./nvdec_info --offline        no GPU: use the values captured in the 5070 trace
 *
 * WHAT IS REPRODUCED (all derived from libvdpau_nvidia.so 615.78.08):
 *   - the init sequence seen in the vdpauinfo trace: open /dev/nvidiactl, version
 *     check, open + REGISTER_FD on /dev/nvidiaN, NV01_ROOT, NV01_DEVICE_0 (no params),
 *     NV20_SUBDEVICE_0;
 *   - the queries: class list (0x800292), GPU name (0x20800110), architecture
 *     (0x20801701), engine list (0x20800170), NVDEC caps table (0x801c02);
 *   - VdpDecoderQueryCapabilities: profile -> capability bit -> {level, width, height,
 *     macroblocks}, with the capability mask computed as the library does it.
 *
 * WHAT IS NOT REPRODUCED / NOT VERIFIED:
 *   - The library also tests a second per-GPU mask at gpu_object+0x1c before the one
 *     used here (+0x60). I could not find where +0x1c is populated, so this program
 *     models only +0x60. If a profile prints as supported here but not in the real
 *     vdpauinfo, that second mask is the cause.
 *   - Only the "Decoder capabilities" section of vdpauinfo. Video surface, output
 *     surface, bitmap and video mixer tables are other library functions I did not read.
 *   - Masks for arch <= 0x15f (a different code path in the library).
 *   - The tables below are predictions until compared with a real `vdpauinfo`.
 */
#include "nvrm.c"

/* ---- control commands and param sizes seen in the vdpauinfo trace ---------------- */

#define NV0080_CTRL_CMD_BSP_GET_CAPS_V2   0x00801c02u   /* device:    {u8 caps[8]; u32 instance}   12 B */
#define NV2080_CTRL_CMD_GPU_NAME_STRING   0x20800110u   /* subdevice: {u32 flags; char name[64]}   68 B */
#define NV2080_CTRL_CMD_GPU_ENGINE_LIST   0x20800170u   /* subdevice: {u32 n; u32 types[84]}      340 B */
#define NV2080_CTRL_CMD_MC_ARCH_INFO      0x20801701u   /* subdevice: {arch, impl, rev, subrev}    16 B */

typedef struct { uint8_t caps[8]; uint32_t instance; } bsp_caps_t;
typedef struct { uint32_t flags; char name[64]; } gpu_name_t;
typedef struct { uint32_t n; uint32_t types[84]; } engine_list_t;
typedef struct { uint32_t arch, impl, rev, subrev; } arch_info_t;

_Static_assert(sizeof(bsp_caps_t) == 12, "bsp caps");
_Static_assert(sizeof(gpu_name_t) == 68, "gpu name");
_Static_assert(sizeof(engine_list_t) == 340, "engine list");
_Static_assert(sizeof(arch_info_t) == 16, "arch info");

#define NV2080_ENGINE_TYPE_NVDEC0 0x13u    /* library: instance = type - 0x13, up to 8 */

/* ---- capability table: libvdpau_nvidia.so .rodata 0x6774c, {profile, bit, level} ---- */

struct cap_row { uint32_t profile, bit, level; };
static const struct cap_row cap_table[] = {
    {  1, 0x00008,   3 }, {  2, 0x00008,   3 },
    {  6, 0x00001,  51 }, {  7, 0x00001,  51 }, {  8, 0x00001,  51 },
    { 22, 0x00001,  51 }, { 23, 0x00001,  51 }, { 24, 0x00001,  51 },
    { 25, 0x00001,  51 }, { 26, 0x00001,  51 },
    {  9, 0x00010,   1 }, { 10, 0x00020,   2 }, { 11, 0x00040,   4 },
    { 12, 0x00080,   3 }, { 13, 0x00080,   5 },
    { 14, 0x00100,   0 }, { 15, 0x00100,   0 }, { 16, 0x00100,   0 }, { 17, 0x00100,   0 },
    { 18, 0x00200,   0 }, { 19, 0x00200,   0 }, { 20, 0x00200,   0 }, { 21, 0x00200,   0 },
    { 100, 0x01000, 153 }, { 104, 0x02000, 153 },
    { 27, 0x00800,   1 },
    { 101, 0x01000, 153 }, { 103, 0x04000, 153 }, { 105, 0x02000, 153 }, { 106, 0x02000, 153 },
    { 29, 0x08000,   1 },
    { 107, 0x10000, 16 },
    {  0, 0x00000,   0 },
};

/* profile ids as in vdpau.h (ids 3-5 and 31-99 are unused; the library rejects them) */
static const char *profile_name(uint32_t p)
{
    static const char *n[] = {
        [0]="MPEG1", [1]="MPEG2_SIMPLE", [2]="MPEG2_MAIN",
        [6]="H264_BASELINE", [7]="H264_MAIN", [8]="H264_HIGH",
        [9]="VC1_SIMPLE", [10]="VC1_MAIN", [11]="VC1_ADVANCED",
        [12]="MPEG4_PART2_SP", [13]="MPEG4_PART2_ASP",
        [14]="DIVX4_QMOBILE", [15]="DIVX4_MOBILE", [16]="DIVX4_HOME_THEATER", [17]="DIVX4_HD_1080P",
        [18]="DIVX5_QMOBILE", [19]="DIVX5_MOBILE", [20]="DIVX5_HOME_THEATER", [21]="DIVX5_HD_1080P",
        [22]="H264_CONSTRAINED_BASELINE", [23]="H264_EXTENDED", [24]="H264_PROGRESSIVE_HIGH",
        [25]="H264_CONSTRAINED_HIGH", [26]="H264_HIGH_444_PREDICTIVE",
        [27]="VP9_PROFILE_0", [28]="VP9_PROFILE_1", [29]="VP9_PROFILE_2", [30]="VP9_PROFILE_3",
    };
    static const char *h[] = {
        [0]="HEVC_MAIN", [1]="HEVC_MAIN_10", [2]="HEVC_MAIN_STILL", [3]="HEVC_MAIN_12",
        [4]="HEVC_MAIN_444", [5]="HEVC_MAIN_444_10", [6]="HEVC_MAIN_444_12",
        [7]="AV1_MAIN", [8]="AV1_HIGH", [9]="AV1_PROFESSIONAL",
    };
    if (p < sizeof(n) / sizeof(n[0]) && n[p]) return n[p];
    if (p >= 100 && p < 110) return h[p - 100];
    return NULL;
}

/* ---- device-wide decoder mask, as built in the library's GPU init (0x2c3xx-0x2c5xx) ---- */
static uint32_t decoder_mask(uint32_t arch, const uint8_t caps[8])
{
    uint32_t edx = 0xffdu - (caps[2] & 1u);
    uint32_t m;
    if (caps[1] & 1u)
        m = edx;
    else
        m = 0x2000u | edx | 0x5000u;                  /* HEVC family bits */
    if ((caps[0] & 1u) && (caps[4] & 0x10u))
        m |= 0x8000u;                                  /* 10-bit capable */
    if (arch > 0x170u)
        m |= 0x10000u;                                 /* AV1 */
    return m;
}

/* ---- per-capability-bit limits: libvdpau_nvidia.so 0x1ebd0 ---- */
struct lim { unsigned w, h, mb; };
static int bit_limits(uint32_t bit, uint32_t mask, struct lim *o)
{
    static const struct lim A = { 2048, 2048, 0x2000 };
    static const struct lim B = { 2048, 2048, 0x1ffe };
    static const struct lim C = { 8192, 8192, 0x40000 };
    static const struct lim D = { 4096, 4096, 0x10000 };
    if (!(bit & mask)) return 0;
    switch (bit) {
    case 0x1: case 0x4: case 0x8:             *o = D; return 1;   /* H.264, MPEG-2 */
    case 0x10: case 0x20: case 0x40:          *o = B; return 1;   /* VC-1 */
    case 0x80: case 0x100: case 0x200:        *o = A; return 1;   /* MPEG-4 / DivX */
    case 0x800: case 0x1000: case 0x2000:
    case 0x4000: case 0x8000: case 0x10000:   *o = C; return 1;   /* VP9, HEVC, AV1 */
    default:                                  return 0;           /* bit 0x2 and others */
    }
}

/* ---- gathered GPU facts ---- */
struct gpu {
    char name[65];
    arch_info_t arch;
    bsp_caps_t caps;
    engine_list_t eng;
    uint32_t classes[NVRM_CLASSLIST_V2_MAX];
    unsigned nclasses;
    int have_caps, have_arch;
};

static int step(const char *what, int rc)
{
    if (rc)
        fprintf(stderr, "  %-28s FAILED rc=%d (0x%x)\n", what, rc, (unsigned)rc);
    return rc;
}

static int query_live(struct gpu *g, int minor, const char *ver_override)
{
    nvrm_card_info_t cards[NVRM_MAX_DEVICES];
    nvrm_handle hClient = 0, hDev = 1, hSub = 3;
    char ver[64];
    int ctl, gpu_fd, rc, v2, v1;

    ctl = nvrm_open_ctl();
    if (ctl < 0) { fprintf(stderr, "open /dev/nvidiactl: %s\n", strerror(-ctl)); return -1; }

    if (ver_override) snprintf(ver, sizeof ver, "%s", ver_override);
    else if ((rc = nvrm_read_driver_version(ver, sizeof ver)) != 0) {
        fprintf(stderr, "cannot read driver version (%s); use --driver-version\n", strerror(-rc));
        return -1;
    }
    if (step("check_version", nvrm_check_version(ctl, ver, 0))) return -1;
    if (step("card_info", nvrm_card_info(ctl, cards))) return -1;

    int found = 0;
    for (int i = 0; i < NVRM_MAX_DEVICES; i++)
        if (cards[i].valid && (int)cards[i].minor_number == minor) { found = 1; break; }
    if (!found) { fprintf(stderr, "no GPU with minor %d\n", minor); return -1; }

    /* the kernel ties device access to an open per-GPU fd (what you found), and the
     * library also registers it with the control fd */
    gpu_fd = nvrm_open_gpu(minor);
    if (gpu_fd < 0) { fprintf(stderr, "open /dev/nvidia%d: %s\n", minor, strerror(-gpu_fd)); return -1; }
    if (step("register_fd", nvrm_register_fd(gpu_fd, ctl))) return -1;

    if (step("alloc_root", nvrm_alloc_root(ctl, &hClient))) return -1;
    /* the library allocates NV01_DEVICE_0 with paramsSize=0 and no explicit params */
    rc = nvrm_alloc(ctl, hClient, hClient, &hDev, NV01_DEVICE_0, NULL, 0);
    if (rc) {
        fprintf(stderr, "  device alloc without params failed (%d); retrying with params\n", rc);
        rc = nvrm_alloc_device(ctl, hClient, &hDev, (uint32_t)minor);
    }
    if (step("alloc_device", rc)) return -1;
    if (step("alloc_subdevice", nvrm_alloc_subdevice(ctl, hClient, hDev, &hSub, 0))) return -1;

    unsigned n = 0;
    nvrm_get_classlist(ctl, hClient, hDev, g->classes, NVRM_CLASSLIST_V2_MAX, &n, &v2, &v1);
    g->nclasses = n;
    if (!n) fprintf(stderr, "  class list empty (v2=%d v1=%d)\n", v2, v1);

    gpu_name_t nm; memset(&nm, 0, sizeof nm);
    if (!step("gpu name", nvrm_control(ctl, hClient, hSub, NV2080_CTRL_CMD_GPU_NAME_STRING, &nm, sizeof nm))) {
        nm.name[63] = 0;
        snprintf(g->name, sizeof g->name, "%s", nm.name);
    }
    memset(&g->arch, 0, sizeof g->arch);
    g->have_arch = !step("arch info", nvrm_control(ctl, hClient, hSub, NV2080_CTRL_CMD_MC_ARCH_INFO,
                                                   &g->arch, sizeof g->arch));
    memset(&g->eng, 0, sizeof g->eng);
    step("engine list", nvrm_control(ctl, hClient, hSub, NV2080_CTRL_CMD_GPU_ENGINE_LIST, &g->eng, sizeof g->eng));
    memset(&g->caps, 0, sizeof g->caps);
    g->have_caps = !step("bsp caps", nvrm_control(ctl, hClient, hDev, NV0080_CTRL_CMD_BSP_GET_CAPS_V2,
                                                  &g->caps, sizeof g->caps));
    nvrm_free(ctl, hClient, hClient, hClient);
    close(gpu_fd);
    close(ctl);
    return 0;
}

/* values captured from the RTX 5070 trace (vdpauinfo-trace.log), for --offline */
static void query_offline(struct gpu *g)
{
    static const uint32_t cls[] = { 0x2080, 0xc96f, 0xca6f, 0xcfb0 };
    static const uint32_t eng[] = { 1, 9, 0xd, 0x10, 0x13, 0x1b, 0x22, 0x26, 0x2b, 0x33 };
    memset(g, 0, sizeof *g);
    snprintf(g->name, sizeof g->name, "NVIDIA GeForce RTX 5070 (from trace)");
    g->arch = (arch_info_t){ 0x1b0, 5, 0xa1, 1 };
    g->have_arch = g->have_caps = 1;
    memcpy(g->caps.caps, (uint8_t[]){ 0x01, 0, 0, 0, 0x16, 0, 0, 0 }, 8);
    g->eng.n = sizeof eng / sizeof eng[0];
    memcpy(g->eng.types, eng, sizeof eng);
    memcpy(g->classes, cls, sizeof cls);
    g->nclasses = sizeof cls / sizeof cls[0];
}

static void report(const struct gpu *g)
{
    unsigned nvdec_inst = 0;
    uint32_t sel = 0;

    printf("GPU:            %s\n", g->name[0] ? g->name : "(unknown)");
    if (g->have_arch)
        printf("Architecture:   0x%x  (impl %u, rev 0x%x, subrev %u)\n",
               g->arch.arch, g->arch.impl, g->arch.rev, g->arch.subrev);

    for (unsigned i = 0; i < g->eng.n && i < 84; i++)
        if (g->eng.types[i] >= NV2080_ENGINE_TYPE_NVDEC0 && g->eng.types[i] < NV2080_ENGINE_TYPE_NVDEC0 + 8)
            nvdec_inst++;
    for (size_t k = 0; k < sizeof nvrm_nvdec_classes / sizeof nvrm_nvdec_classes[0] && !sel; k++)
        for (unsigned j = 0; j < g->nclasses; j++)
            if (g->classes[j] == nvrm_nvdec_classes[k]) { sel = nvrm_nvdec_classes[k]; break; }
    if (sel) printf("NVDEC class:    0x%04X   instances: %u\n", sel, nvdec_inst);
    else     printf("NVDEC class:    none of the library's table present\n");

    printf("BSP caps table: ");
    for (int i = 0; i < 8; i++) printf("%02x ", g->caps.caps[i]);
    printf("%s\n", g->have_caps ? "" : "(unavailable)");

    if (!sel || !g->have_caps || !g->have_arch) {
        printf("\nCannot compute decoder capabilities (missing class, caps or arch).\n");
        return;
    }
    if (g->arch.arch <= 0x15f) {
        printf("\nArchitecture <= 0x15f takes a different path in the library; not modeled.\n");
        return;
    }
    uint32_t mask = decoder_mask(g->arch.arch, g->caps.caps);
    printf("Decoder mask:   0x%05x   (library field gpu+0x60; gpu+0x1c not modeled)\n", mask);

    printf("\nDecoder capabilities:\n\n");
    printf("name                        level macbs width height\n");
    printf("----------------------------------------------------\n");
    static const unsigned ids[] = { 0,1,2, 6,7,8, 9,10,11, 12,13, 14,15,16,17, 18,19,20,21,
                                    22,23,24,25,26, 100,101,102,103,104,105,106,
                                    27,28,29,30, 107,108,109 };
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        const struct cap_row *row = NULL;
        struct lim L;
        for (size_t r = 0; r < sizeof cap_table / sizeof cap_table[0]; r++) {
            if (cap_table[r].profile == ids[i] && cap_table[r].bit) {
                row = &cap_table[r];
                break;
            }
        }
        if (row && bit_limits(row->bit, mask, &L)) {
            printf("%-27s %3u %5u %5u %5u\n", profile_name(ids[i]), row->level, L.mb, L.w, L.h);
        } else {
            printf("%-27s --- not supported\n", profile_name(ids[i]));
        }
    }
    printf("\n(Predicted from the library's own tables and logic; compare with real vdpauinfo.)\n");
}

int main(int argc, char **argv)
{
    int minor = 0, offline = 0;
    const char *ver = NULL;
    struct gpu g;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--offline")) offline = 1;
        else if (!strcmp(argv[i], "--minor") && i + 1 < argc) minor = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--driver-version") && i + 1 < argc) ver = argv[++i];
        else { fprintf(stderr, "usage: %s [--offline] [--minor N] [--driver-version V]\n", argv[0]); return 2; }
    }
    memset(&g, 0, sizeof g);
    if (offline) query_offline(&g);
    else if (query_live(&g, minor, ver)) return 1;
    report(&g);
    return 0;
}