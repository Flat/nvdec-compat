#include "codec.h"
#include "dmabuf.h"
#include "report.h"
#include "trace/vdpau.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <class/clc661.h>
#include <class/clcfb0.h>

enum { MPEG2_SOFTWARE_MAX_DELTA = 6 };

struct codec_case {
    const char *name, *sample, *software_ref, *vdpau_ref;
    unsigned av1_depth;
};

static int run_codec(const nv_ioctl_card_info_t *card, unsigned branch, const char *dir,
                     const struct codec_case *test, bool vdpau)
{
    struct rm_device rm;
    int rc = rm_open(&rm, card, branch);
    const char *step = rm.step;
    struct channel channel = {0};
    struct decode_result result = {0};
    bool av1 = !test->sample;
    unsigned limit = av1 || vdpau ? 0 : MPEG2_SOFTWARE_MAX_DELTA;
    if (!rc) {
        rc = channel_open(&channel, &rm, NV2080_ENGINE_TYPE_NVDEC0);
        step = channel.step;
    }
    if (!rc) {
        if (av1) {
            rc = av1_test(&channel, dir, test->av1_depth, &result);
        } else {
            rc = mpeg2_test(&channel, dir, test->sample,
                            vdpau ? test->vdpau_ref : test->software_ref, &result);
        }
        step = result.step;
    }
    bool skip = rc == -ENOENT && step && (!strcmp(step, "open fixture") || !strcmp(step, "open AV1 reference") ||
                        !strcmp(step, "read AV1 keyframe replay inputs") || !strcmp(step, "parse transport stream"));
    if (!rc && result.max_delta > limit) {
        rc = -EILSEQ;
        step = "pixel comparison";
    }
    printf("  %-20s %s", test->name, skip ? "SKIP" : rc ? "FAIL" : "PASS");
    if (result.frames) {
        printf(" ref=%s frames=%u diff=%" PRIu64 " max-delta=%u",
               av1 ? "dav1d" : vdpau ? "vdpau" : "ffmpeg", result.frames, result.different, result.max_delta);
        if (!av1)
            printf(" I/P/B=%u/%u/%u limit=%u", result.types[1], result.types[2],
                   result.types[3], limit);
    }
    if (rc)
        printf(" (%s: %s)", step ? step : "setup", rc == -EILSEQ ? "delta exceeded" : rm_error(rc));
    if (rc == -ETIMEDOUT && channel.errnote.ptr) {
        const volatile uint32_t *note = channel.errnote.ptr;
        printf(" notifier=%08x/%08x/%08x/%08x", note[0], note[1], note[2], note[3]);
    }
    putchar('\n');
    channel_close(&channel);
    rm_close(&rm);
    return rc && !skip;
}

static bool supported(const struct gpu_info *gpu, const char *version)
{
    if (strcmp(version, "615.78.08") ||
        gpu->arch.architecture != NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GB200 ||
        gpu->arch.implementation != NV2080_CTRL_MC_ARCH_INFO_IMPLEMENTATION_GB205 ||
        !gpu_has_class(gpu, BLACKWELL_CHANNEL_GPFIFO_B) || !gpu_has_class(gpu, HOPPER_USERMODE_A) ||
        !gpu_has_class(gpu, NVCFB0_VIDEO_DECODER))
        return false;
    for (unsigned i = 0; i < gpu->engines.engineCount; ++i)
        if (gpu->engines.engineList[i] == NV2080_ENGINE_TYPE_NVDEC0)
            return true;
    return false;
}

static void usage(const char *app)
{
    printf("Usage: %s [--info-only] [--samples DIR] [--minor N] [--vdpau-reference] [--trace-vdpau INPUT ARCHIVE.tar.gz]\n", app);
}

struct report_options {
    const char *dir;
    bool info_only, vdpau;
    long minor;
};

static int run_report(void *context)
{
    const struct report_options *options = context;
    const char *dir = options->dir;
    bool info_only = options->info_only, vdpau = options->vdpau;
    long minor = options->minor;
    struct utsname system;
    if (!uname(&system))
        printf("nvdec-compat 1 | %s %s %s\n", system.sysname, system.release, system.machine);
    int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        printf("RM discovery FAIL (%s)\n", rm_error(-errno));
        return 1;
    }
    nv_ioctl_rm_api_version_t version = { .cmd = NV_RM_API_VERSION_CMD_QUERY };
    nv_ioctl_card_info_t cards[NV_MAX_DEVICES] = {0};
    int rc = rm_discover(fd, &version, cards);
    close(fd);
    if (rc) {
        printf("RM discovery FAIL (%s)\n", rm_error(rc));
        return 1;
    }
    version.versionString[sizeof version.versionString - 1] = '\0';
    unsigned branch = 0;
    sscanf(version.versionString, "%u", &branch);
    printf("driver=%s RM-version-reply=%u\n", branch ? version.versionString : "unknown", version.reply);
    unsigned found = 0, failures = 0;
    for (unsigned i = 0; i < NV_MAX_DEVICES; ++i) {
        const nv_ioctl_card_info_t *card = &cards[i];
        if (!card->valid || (minor >= 0 && card->minor_number != (unsigned long)minor))
            continue;
        ++found;
        struct rm_device rm;
        rc = rm_open(&rm, card, branch);
        if (rc) {
            const nv_pci_info_t *pci = &card->pci_info;
            printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x inventory %s (%s: %s)\n",
                   card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
                   pci->vendor_id, pci->device_id, card->gpu_id, rc == -ENOTSUP ? "SKIP" : "FAIL",
                   rm.step, rm_error(rc));
            failures += rc != -ENOTSUP;
        } else {
            struct gpu_info gpu = {0};
            report_gpu(&rm, &gpu);
            if (info_only || !supported(&gpu, version.versionString)) {
                printf("  suite SKIP (%s)\n", info_only ? "info only" : "unverified driver/GPU/classes");
            } else {
                static const struct codec_case cases[] = {
                    { "MPEG-2 I/P", "mpeg2-ip.ts", "mpeg2-ip.nv12", "mpeg2-ip.vdpau.nv12", 0 },
                    { "MPEG-2 I/P/B", "mpeg2-ipb.ts", "mpeg2-ipb.nv12", "mpeg2-ipb.vdpau.nv12", 0 },
                    { .name = "AV1 8-bit key replay", .av1_depth = 8 },
                    { .name = "AV1 10-bit key replay", .av1_depth = 10 },
                };
                for (size_t j = 0; j < sizeof cases / sizeof *cases; ++j)
                    failures += run_codec(card, branch, dir, &cases[j], vdpau);
                for (unsigned depth = 8; depth <= 10; depth += 2) {
                    int plan_rc = av1_check_plan(dir, depth);
                    if (plan_rc)
                        printf("  AV1 %u-bit stream plan %s (%s)\n", depth,
                               plan_rc == -ENOENT ? "SKIP" : "FAIL", rm_error(plan_rc));
                    failures += plan_rc && plan_rc != -ENOENT;
                }
                puts("  AV1 inter            SKIP (native descriptors pending)");
                failures += dmabuf_tests(&rm);
            }
        }
        rm_close(&rm);
    }
    printf("summary GPUs=%u failures=%u\n", found, failures);
    return !found || failures;
}

int main(int argc, char **argv)
{
    struct report_options options = { .dir = "samples/compat", .minor = -1 };
    const char *input = NULL, *archive = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--info-only"))
            options.info_only = true;
        else if (!strcmp(argv[i], "--vdpau-reference"))
            options.vdpau = true;
        else if (!strcmp(argv[i], "--samples") && i + 1 < argc)
            options.dir = argv[++i];
        else if (!strcmp(argv[i], "--minor") && i + 1 < argc) {
            char *end;
            const char *value = argv[++i];
            errno = 0;
            options.minor = strtol(value, &end, 10);
            if (end == value || *end || errno || options.minor < 0 || options.minor > UINT32_MAX) {
                usage(argv[0]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--trace-vdpau") && !input && i + 2 < argc) {
            input = argv[++i];
            archive = argv[++i];
        } else {
            usage(argv[0]);
            return strcmp(argv[i], "--help") ? 2 : 0;
        }
    }

    return input ? trace_vdpau(input, archive, run_report, &options) : run_report(&options);
}
