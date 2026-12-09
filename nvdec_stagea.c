/*
 * nvdec_stagea.c - stage A of a direct NVDEC driver:
 *     create an NVDEC channel with raw RM calls, submit a push buffer through the
 *     GPFIFO + usermode doorbell, and prove it ran by watching semaphore writes.
 *     No frame is decoded here; this proves the submission path on real hardware.
 *
 *   gcc -std=gnu11 -Wall -Wextra nvdec_stagea.c -o nvdec_stagea     (needs nvrm.c alongside)
 *   ./nvdec_stagea                  run both tests
 *   ./nvdec_stagea --host-only      host-class semaphore only (no NVDEC object involved)
 *   ./nvdec_stagea -v               print every object, VA and push-buffer word
 *   ./nvdec_stagea --no-wait        submit but do not poll (for debugging / mock runs)
 *   options: --minor N  --driver-version V  --timeout-ms N
 *
 * EVERYTHING BELOW IS COPIED FROM A TRACE of libvdpau_nvidia.so 615.78.08 decoding VP9
 * on an RTX 5070 (Blackwell): object classes, handles, parameter blocks, flag values,
 * and the submit sequence. Nothing here was tested on hardware by the author.
 *
 * Object graph created (library handle numbers in brackets):
 *   NV01_ROOT -> NV01_DEVICE_0 [1] -> NV20_SUBDEVICE_0 [3]
 *   device:    NV01_MEMORY_VIRTUAL [2]              the VA space used by every mapping
 *   subdevice: USERMODE class 0xC661 [8]            doorbell page, CPU mapped (64 KiB)
 *   device:    error notifier  sysmem [0x3f]  + class 0x0002 ctx-dma [0x40]
 *   device:    NV50 virtual    class 0x50a0 [0x42] + push buffer sysmem 64 KiB [0x41]
 *   device:    USERD           local-user 0x200 [0x43], CPU mapped
 *   device:    CHANNEL_GPFIFO 0xCA6F [0x44]   engineType 0x13 = NVDEC0
 *                bind {0x13}, schedule {1,0,0}, token notif index 3, work-submit token
 *   channel:   NVDEC class 0xCFB0 [0x63]   params {0xC, 0, engineInstance}
 *   device:    fence memory sysmem 4 KiB [0x45] mapped via the subdevice, flags 0x110
 *
 * SUBMIT (from libvdpau_nvidia.so 0x33920 / 0x33690):
 *   GPFIFO entry:  lo = va & ~3;  hi = (va >> 32 & 0xff) | (dwords << 10)
 *   then  USERD[0x8c] = new GPPut;  sfence;  usermode[0x90] = work-submit token.
 *
 * Push-buffer methods (INC header = 0x20000000 | count<<16 | subch<<13 | method>>2):
 *   host class, subchannel 0:  SEM_ADDR_LO/HI, SEM_PAYLOAD_LO/HI, SEM_EXECUTE  (0x5c..0x6c)
 *   NVDEC, subchannel 2:       SET_OBJECT(0x0) = classEngineID from control 0x906f0101,
 *                              SEMAPHORE_A/B/C (0x240..0x248) = addr hi, addr lo, payload,
 *                              SEMAPHORE_D (0x304) = 1 (release)
 */
#include "nvrm.c"

#include <time.h>

/* ---- handles (mirroring the trace) ---- */
#define H_DEV       0x01u
#define H_VA        0x02u
#define H_SUB       0x03u
#define H_USERMODE  0x08u
#define H_ERRMEM    0x3fu
#define H_ERRCTX    0x40u
#define H_PBMEM     0x41u
#define H_PBVIRT    0x42u
#define H_USERD     0x43u
#define H_CHAN      0x44u
#define H_FENCEMEM  0x45u
#define H_NVDEC     0x63u

/* ---- classes / commands ---- */
#define CLS_USERMODE        0xc661u
#define CLS_GPFIFO          0xca6fu
#define CLS_VIRTUAL_NV50    0x50a0u
#define CLS_LOCAL_USER      0x0040u
#define CTRL_GET_CLASS_ENGINEID  0x906f0101u   /* {hObject, classEngineID, classID, engineID} */
#define CTRL_WST_NOTIF_INDEX     0xc36f010au   /* {index}  seen: 3 */
#define CTRL_GET_WORK_SUBMIT_TOKEN 0xc36f0108u /* {token}  */
#define CTRL_ENGINE_LIST         0x20800170u   /* subdevice, 340 bytes */

/* ---- layout inside the 64 KiB push-buffer allocation (from the trace) ---- */
#define PB_RING_OFF   0x1000u     /* GPFIFO ring: gpFifoOffset = va + 0x1000 */
#define PB_CMD_OFF    0x2000u     /* where we place command words */
#define RING_ENTRIES  0x40u

/* ---- push-buffer encoding ---- */
#define PB_INC(subch, method, count) \
    (0x20000000u | ((uint32_t)(count) << 16) | ((uint32_t)(subch) << 13) | ((uint32_t)(method) >> 2))

#define SUBCH_HOST   0u
#define SUBCH_NVDEC  2u

typedef struct { uint32_t n; uint32_t types[84]; } engine_list_t_stage;   /* control 0x20800170 */
_Static_assert(sizeof(engine_list_t_stage) == 340, "engine list size [BIN trace]");

static int verbose;

#define VLOG(...) do { if (verbose) printf(__VA_ARGS__); } while (0)

#define CHECK(call, what) do { int _rc = (call); if (_rc) { \
    fprintf(stderr, "FAILED: %s -> rc=%d (0x%x)\n", what, _rc, (unsigned)_rc); goto fail; } \
    else VLOG("ok   %s\n", what); } while (0)

struct chan {
    int ctl, gpu_fd, minor;
    nvrm_handle hClient;
    nvrm_cpu_map_t usermode, userd, pb, fence, errnote;
    uint64_t pb_va, fence_va, err_va, ring_va;
    uint32_t token, put, cid, classEngineID;
    uint32_t engine_type, engine_instance;
    unsigned cmd_cursor;                 /* bytes used in the command area */
};

static inline void wmb(void) { __asm__ volatile("sfence" ::: "memory"); }

static void put_words(struct chan *c, const uint32_t *w, unsigned n, uint64_t *va_out)
{
    uint8_t *dst = (uint8_t *)c->pb.ptr + PB_CMD_OFF + c->cmd_cursor;
    memcpy(dst, w, n * 4u);
    *va_out = c->pb_va + PB_CMD_OFF + c->cmd_cursor;
    c->cmd_cursor += n * 4u;
    if (verbose)
        for (unsigned i = 0; i < n; i++)
            printf("     pb[%04x] 0x%08x\n", PB_CMD_OFF + c->cmd_cursor - n * 4u + i * 4u, w[i]);
}

/* Submit one command segment: GPFIFO entry, GPPut in USERD, doorbell. */
static void submit(struct chan *c, const uint32_t *w, unsigned n)
{
    uint64_t va;
    uint32_t *ring = (uint32_t *)((uint8_t *)c->pb.ptr + PB_RING_OFF);
    volatile uint32_t *userd = (volatile uint32_t *)c->userd.ptr;
    volatile uint32_t *door  = (volatile uint32_t *)c->usermode.ptr;

    put_words(c, w, n, &va);
    ring[c->put * 2 + 0] = (uint32_t)va & ~3u;
    ring[c->put * 2 + 1] = (uint32_t)((va >> 32) & 0xffu) | (n << 10);
    VLOG("     gpfifo[%u] = %08x %08x  (va 0x%llx, %u dwords)\n", c->put,
         ring[c->put * 2], ring[c->put * 2 + 1], (unsigned long long)va, n);
    c->put = (c->put + 1u) % RING_ENTRIES;
    wmb();
    userd[0x8c / 4] = c->put;          /* GP_PUT */
    wmb();
    door[0x90 / 4] = c->token;         /* NOTIFY_CHANNEL_PENDING */
}

static int wait_fence(volatile uint32_t *p, uint32_t want, int timeout_ms)
{
    struct timespec ts = { 0, 1000000 };
    for (int i = 0; i < timeout_ms; i++) {
        if (*p == want)
            return 0;
        nanosleep(&ts, NULL);
    }
    return -ETIMEDOUT;
}

int main(int argc, char **argv)
{
    struct chan c;
    nvrm_card_info_t cards[NVRM_MAX_DEVICES];
    nvrm_handle hClient = 0, hDev = H_DEV, hSub = H_SUB, hVA = H_VA, h;
    char ver[64];
    const char *ver_override = NULL;
    int minor = 0, host_only = 0, no_wait = 0, timeout_ms = 2000, rc, found = 0;
    uint64_t off, sz;
    uint8_t buf[0x100];

    memset(&c, 0, sizeof(c));
    c.ctl = c.gpu_fd = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--host-only")) host_only = 1;
        else if (!strcmp(argv[i], "--no-wait")) no_wait = 1;
        else if (!strcmp(argv[i], "--minor") && i + 1 < argc) minor = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--driver-version") && i + 1 < argc) ver_override = argv[++i];
        else if (!strcmp(argv[i], "--timeout-ms") && i + 1 < argc) timeout_ms = atoi(argv[++i]);
        else { fprintf(stderr, "see the header of nvdec_stagea.c for usage\n"); return 2; }
    }
    c.minor = minor;

    /* ---- 1. client, device, subdevice (same order as the library) ---- */
    c.ctl = nvrm_open_ctl();
    if (c.ctl < 0) { fprintf(stderr, "open /dev/nvidiactl: %s\n", strerror(-c.ctl)); return 1; }
    if (ver_override) snprintf(ver, sizeof ver, "%s", ver_override);
    else if (nvrm_read_driver_version(ver, sizeof ver)) { fprintf(stderr, "use --driver-version\n"); return 1; }
    CHECK(nvrm_check_version(c.ctl, ver, 0), "check_version");
    CHECK(nvrm_card_info(c.ctl, cards), "card_info");
    for (int i = 0; i < NVRM_MAX_DEVICES; i++)
        if (cards[i].valid && (int)cards[i].minor_number == minor) found = 1;
    if (!found) { fprintf(stderr, "no GPU with minor %d\n", minor); goto fail; }

    c.gpu_fd = nvrm_open_gpu(minor);                       /* kept open: grants access */
    if (c.gpu_fd < 0) { fprintf(stderr, "open gpu: %s\n", strerror(-c.gpu_fd)); goto fail; }
    CHECK(nvrm_register_fd(c.gpu_fd, c.ctl), "register_fd");
    CHECK(nvrm_alloc_root(c.ctl, &hClient), "alloc root");
    c.hClient = hClient;

    CHECK(nvrm_alloc_device(c.ctl, hClient, &hDev, minor), "alloc device");
    {   nvrm_nv2080_alloc_t sp = { 0 };
        CHECK(nvrm_alloc(c.ctl, hClient, hDev, &hSub, NV20_SUBDEVICE_0, &sp, sizeof(sp)), "alloc subdevice"); }

    /* ---- engine instance for NVDEC0 (engine type 0x13 + n) ---- */
    {   engine_list_t_stage el;
        memset(&el, 0, sizeof el);
        CHECK(nvrm_control(c.ctl, hClient, hSub, CTRL_ENGINE_LIST, &el, sizeof el), "engine list");
        c.engine_type = 0;
        for (uint32_t i = 0; i < el.n && i < 84; i++)
            if (el.types[i] >= 0x13 && el.types[i] < 0x1b) { c.engine_type = el.types[i]; break; }
        if (!c.engine_type) { fprintf(stderr, "no NVDEC engine in the engine list\n"); goto fail; }
        c.engine_instance = c.engine_type - 0x13;
        VLOG("     NVDEC engine type 0x%x (instance %u)\n", c.engine_type, c.engine_instance);
    }

    /* ---- 2. VA space and usermode (doorbell) ---- */
    {   uint8_t z[0x40]; memset(z, 0, sizeof z);
        CHECK(nvrm_alloc(c.ctl, hClient, hDev, &hVA, 0x0070, z, 0), "alloc NV01_MEMORY_VIRTUAL"); }
    {   uint8_t um[0x10]; memset(um, 0, sizeof um); um[0] = 1;       /* bBar1Mapping=1, bPriv=0 */
        h = H_USERMODE;
        CHECK(nvrm_alloc(c.ctl, hClient, hSub, &h, CLS_USERMODE, um, 0), "alloc usermode"); }
    CHECK(nvrm_map_cpu(c.ctl, minor, hClient, hSub, H_USERMODE, 0x10000, &c.usermode), "map usermode");

    /* ---- 3. error notifier: sysmem + VA map + ctx-dma ---- */
    CHECK(nvrm_sysmem_alloc(c.gpu_fd, hClient, hDev, H_ERRMEM, 0xb0, 0x5010, &c.errnote), "alloc error notifier");
    CHECK(nvrm_map_memory_dma(c.ctl, hClient, hDev, hVA, H_ERRMEM, 0, 0xb0, 0x10, &c.err_va), "map error notifier");
    CHECK(nvrm_alloc_ctxdma(c.ctl, hClient, hDev, H_ERRCTX, H_ERRMEM, 0x20100000u, 0, 0xaf), "alloc ctx-dma");

    /* ---- 4. push buffer: NV50 virtual range + 64 KiB sysmem mapped into it ---- */
    CHECK(nvrm_alloc_memory_params(c.ctl, hClient, hDev, H_PBVIRT, CLS_VIRTUAL_NV50,
                                   0x70757368u /* 'push' */, 6, 0x84100, 0, 0x1500, 0x2000, &off, &sz),
          "alloc push-buffer virtual range");
    VLOG("     virtual range at 0x%llx size 0x%llx\n", (unsigned long long)off, (unsigned long long)sz);
    CHECK(nvrm_sysmem_alloc(c.gpu_fd, hClient, hDev, H_PBMEM, 0x10000, 0x2010, &c.pb), "alloc push-buffer sysmem");
    CHECK(nvrm_map_memory_dma(c.ctl, hClient, hDev, H_PBVIRT, H_PBMEM, 0, 0x10000, 0, &c.pb_va), "map push buffer");
    c.ring_va = c.pb_va + PB_RING_OFF;
    memset(c.pb.ptr, 0, 0x10000);

    /* ---- 5. USERD ---- */
    CHECK(nvrm_alloc_memory_params(c.ctl, hClient, hDev, H_USERD, CLS_LOCAL_USER,
                                   hClient, 6, 0x10100, 0x800000, 0x200, 0x200, NULL, NULL), "alloc USERD");
    CHECK(nvrm_map_cpu(c.ctl, minor, hClient, hSub, H_USERD, 0x200, &c.userd), "map USERD");

    /* ---- 6. the channel ---- */
    memset(buf, 0, sizeof buf);
    nvrm_put32(buf, 0x00, H_ERRCTX);          /* hObjectError */
    nvrm_put32(buf, 0x04, hVA);               /* hObjectBuffer = VA space */
    nvrm_put64(buf, 0x08, c.ring_va);         /* gpFifoOffset */
    nvrm_put32(buf, 0x10, RING_ENTRIES);      /* gpFifoEntries */
    nvrm_put32(buf, 0x24, H_USERD);           /* hUserdMemory[0] */
    nvrm_put32(buf, 0x88, c.engine_type);     /* engineType */
    h = H_CHAN;
    CHECK(nvrm_alloc(c.ctl, hClient, hDev, &h, CLS_GPFIFO, buf, 0), "alloc channel");
    c.cid = nvrm_get32(buf, 0x8c);
    VLOG("     channel id 0x%x, GPFIFO ring va 0x%llx\n", c.cid, (unsigned long long)c.ring_va);
    {   uint32_t bind = c.engine_type;
        CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NVA06F_CTRL_CMD_BIND, &bind, 4), "channel bind"); }
    {   uint8_t sched[3] = { 1, 0, 0 };
        CHECK(nvrm_control(c.ctl, hClient, H_CHAN, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, sched, 3), "channel schedule"); }
    {   uint32_t idx = 3;
        CHECK(nvrm_control(c.ctl, hClient, H_CHAN, CTRL_WST_NOTIF_INDEX, &idx, 4), "set token notif index"); }
    {   uint32_t tok = 0;
        CHECK(nvrm_control(c.ctl, hClient, H_CHAN, CTRL_GET_WORK_SUBMIT_TOKEN, &tok, 4), "get work-submit token");
        c.token = tok;
        VLOG("     work-submit token 0x%x\n", c.token); }

    /* ---- 7. NVDEC object on the channel ---- */
    memset(buf, 0, sizeof buf);
    nvrm_put32(buf, 0, 0xc);                  /* params size */
    nvrm_put32(buf, 8, c.engine_instance);    /* engineInstance */
    h = H_NVDEC;
    CHECK(nvrm_alloc(c.ctl, hClient, H_CHAN, &h, 0xcfb0, buf, 0), "alloc NVDEC object (0xCFB0)");
    {   uint32_t ce[4] = { H_NVDEC, 0, 0, 0 };
        CHECK(nvrm_control(c.ctl, hClient, H_CHAN, CTRL_GET_CLASS_ENGINEID, ce, sizeof ce), "get class engine id");
        c.classEngineID = ce[1];
        VLOG("     classEngineID 0x%x classID 0x%x engineID 0x%x\n", ce[1], ce[2], ce[3]); }

    /* ---- 8. fence memory ---- */
    CHECK(nvrm_sysmem_alloc(c.gpu_fd, hClient, hDev, H_FENCEMEM, 0x1000, 0x1010, &c.fence), "alloc fence memory");
    CHECK(nvrm_map_memory_dma(c.ctl, hClient, hSub, hVA, H_FENCEMEM, 0, 0x1000, 0x110, &c.fence_va), "map fence memory");
    memset(c.fence.ptr, 0, 0x1000);
    VLOG("     fence va 0x%llx\n", (unsigned long long)c.fence_va);

    /* ---- TEST 1: host-class semaphore release (no engine object involved) ---- */
    {
        volatile uint32_t *f = (volatile uint32_t *)c.fence.ptr;
        const uint32_t payload = 0x600d0001u;
        uint32_t w[6] = {
            PB_INC(SUBCH_HOST, 0x5c, 5),
            (uint32_t)c.fence_va, (uint32_t)(c.fence_va >> 32),   /* SEM_ADDR_LO/HI */
            payload, 0,                                           /* SEM_PAYLOAD_LO/HI */
            0x00000001u,                                          /* SEM_EXECUTE: release */
        };
        printf("test 1: host semaphore release ... ");
        fflush(stdout);
        submit(&c, w, 6);
        if (no_wait) printf("submitted (not waiting)\n");
        else if (wait_fence(f, payload, timeout_ms)) { printf("TIMEOUT (fence=0x%x)\n", *f); goto fail; }
        else printf("OK (fence=0x%x)\n", *f);
    }

    /* ---- TEST 2: NVDEC SET_OBJECT + engine semaphore release ---- */
    if (!host_only) {
        volatile uint32_t *f = (volatile uint32_t *)((uint8_t *)c.fence.ptr + 8);
        const uint32_t payload = 0x600d0002u;
        uint64_t fva = c.fence_va + 8;
        uint32_t w[8] = {
            PB_INC(SUBCH_NVDEC, 0x000, 1), c.classEngineID,       /* SET_OBJECT */
            PB_INC(SUBCH_NVDEC, 0x240, 3),                        /* SEMAPHORE_A/B/C */
            (uint32_t)(fva >> 32), (uint32_t)fva, payload,
            PB_INC(SUBCH_NVDEC, 0x304, 1), 0x1,                   /* SEMAPHORE_D: release */
        };
        printf("test 2: NVDEC engine semaphore  ... ");
        fflush(stdout);
        submit(&c, w, 8);
        if (no_wait) printf("submitted (not waiting)\n");
        else if (wait_fence(f, payload, timeout_ms)) { printf("TIMEOUT (fence=0x%x)\n", *f); goto fail; }
        else printf("OK (fence=0x%x)\n", *f);
    }
    printf("GP_GET=%u GP_PUT=%u\n", ((volatile uint32_t *)c.userd.ptr)[0x88 / 4], c.put);
    rc = 0;
    goto done;
fail:
    rc = 1;
done:
    if (c.ctl >= 0 && hClient) nvrm_free(c.ctl, hClient, hClient, hClient);
    if (c.gpu_fd >= 0) close(c.gpu_fd);
    if (c.ctl >= 0) close(c.ctl);
    return rc;
}