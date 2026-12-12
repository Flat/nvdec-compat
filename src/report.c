#include "report.h"
#include <stdio.h>
#include <ctrl/ctrl0080/ctrl0080nvdec.h>
#include <ctrl/ctrl2080/ctrl2080gsp.h>

static void print_list(const char *label, const NvU32 *values, unsigned count, int rc)
{
    printf("  %s", label);
    if (rc) {
        printf(" unavailable (%s)\n", rm_error(rc));
        return;
    }
    printf("[%u]", count);
    for (unsigned i = 0; i < count; ++i) {
        if (i && i % 20 == 0)
            printf("\n    ");
        printf(" %04x", values[i]);
    }
    putchar('\n');
}

/* R580 ctrl2080gpu.h includes a Unicode alternative in the name union.
 * The ASCII request and result occupy the same prefix in both layouts. */
struct gpu_name_before_595 {
    NvU32 flags;
    union {
        NvU8 ascii[NV2080_GPU_MAX_NAME_STRING_LENGTH];
        NvU16 unicode[NV2080_GPU_MAX_NAME_STRING_LENGTH];
    } text;
};
_Static_assert(sizeof(struct gpu_name_before_595) == 0x84, "R580 name ABI");
_Static_assert(sizeof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS) == 0x44 &&
               offsetof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS, gpuNameString.ascii) ==
               offsetof(struct gpu_name_before_595, text.ascii), "R595+ ASCII name prefix");

void report_gpu(const struct rm_device *rm, struct gpu_info *info)
{
    const nv_ioctl_card_info_t *card = &rm->card;
    const nv_pci_info_t *pci = &card->pci_info;
    struct gpu_name_before_595 name = {0};
    NvU32 bytes = rm->branch < 595 ? sizeof name : sizeof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS);
    int rc = rm_control(rm->ctl, rm->client, rm->subdevice,
                        NV2080_CTRL_CMD_GPU_GET_NAME_STRING, &name, bytes);
    name.text.ascii[sizeof name.text.ascii - 1] = 0;
    printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x %s\n",
           card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
           pci->vendor_id, pci->device_id, card->gpu_id,
           rc ? "name unavailable" : (const char *)name.text.ascii);
    rc = rm_control(rm->ctl, rm->client, rm->subdevice, NV2080_CTRL_CMD_MC_GET_ARCH_INFO,
                    &info->arch, sizeof info->arch);
    if (rc) {
        printf("  architecture unavailable (%s)\n", rm_error(rc));
        info->arch = (NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS){0};
    } else {
        printf("  arch=%#x impl=%#x rev=%#x subrev=%#x\n", info->arch.architecture,
               info->arch.implementation, info->arch.revision, info->arch.subRevision);
    }
    NV2080_CTRL_GSP_GET_FEATURES_PARAMS gsp = {0};
    rc = rm_control(rm->ctl, rm->client, rm->subdevice, NV2080_CTRL_CMD_GSP_GET_FEATURES, &gsp, sizeof gsp);
    if (!rc && gsp.bValid)
        printf("  gsp=%.*s features=%#x\n", (int)sizeof gsp.firmwareVersion,
               (const char *)gsp.firmwareVersion, gsp.gspFeatures);
    rc = rm_control(rm->ctl, rm->client, rm->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2,
                    &info->classes, sizeof info->classes);
    if (rc) {
        /* The legacy query uses an output pointer in its parameter block. */
        NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS legacy = {
            .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
            .classList = (NvP64)info->classes.classList,
        };
        rc = rm_control(rm->ctl, rm->client, rm->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST,
                        &legacy, sizeof legacy);
        info->classes.numClasses = legacy.numClasses;
    }
    if (rc || info->classes.numClasses > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE)
        info->classes.numClasses = 0;
    print_list("classes", info->classes.classList, info->classes.numClasses, rc);
    rc = rm_control(rm->ctl, rm->client, rm->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2,
                    &info->engines, sizeof info->engines);
    if (rc) {
        NV2080_CTRL_GPU_GET_ENGINES_PARAMS legacy = {
            .engineCount = NV2080_GPU_MAX_ENGINES_LIST_SIZE,
            .engineList = (NvP64)info->engines.engineList,
        };
        rc = rm_control(rm->ctl, rm->client, rm->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES,
                        &legacy, sizeof legacy);
        info->engines.engineCount = legacy.engineCount;
    }
    if (rc || info->engines.engineCount > NV2080_GPU_MAX_ENGINES_LIST_SIZE)
        info->engines.engineCount = 0;
    print_list("engines", info->engines.engineList, info->engines.engineCount, rc);
    for (unsigned i = 0; i < info->engines.engineCount; ++i) {
        NvU32 type = info->engines.engineList[i];
        if (!NV2080_ENGINE_TYPE_IS_NVDEC(type))
            continue;
        NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2 caps = { .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(type) };
        rc = rm_control(rm->ctl, rm->client, rm->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2, &caps, sizeof caps);
        if (rc) {
            NV0080_CTRL_NVDEC_GET_CAPS_PARAMS legacy = {
                .instanceId = caps.instanceId, .capsTbl = (NvP64)caps.capsTbl,
                .capsTblSize = sizeof caps.capsTbl,
            };
            rc = rm_control(rm->ctl, rm->client, rm->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS,
                            &legacy, sizeof legacy);
        }
        printf("  NVDEC%u engine=%#x capBits=", caps.instanceId, type);
        if (rc)
            printf("unavailable (%s)", rm_error(rc));
        else
            for (unsigned j = 0; j < sizeof caps.capsTbl; ++j)
                printf("%02x", caps.capsTbl[j]);
        putchar('\n');
    }
}
