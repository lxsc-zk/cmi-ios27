// SPDX-License-Identifier: MIT
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "PolarisA630Hardware.h"
#include "PolarisDpuScanout.h"
#include "NativeAdrenoRing.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KProgram.h"
#include "GpuDevice.h"
#include "GpuSpace.h"
#include "GpuUserClient.h"

extern "C" {
IOService *cmi_turnip_accelerator_allocate(void);
void (*polaris_gpu_wait_idle_hook)(void) = nullptr;
int (*polaris_gop_gpu_offer_hook)(uint64_t va, uint64_t bytes, uint32_t stride, uint32_t w, uint32_t h, uint32_t sid) = nullptr;
int (*polaris_dpu_scanout_hook)(const IOAddressRange *ranges, uint32_t nr, uint32_t sid, uint32_t bpr, uint32_t w, uint32_t h) = nullptr;
int (*polaris_dpu_has_sid_hook)(uint32_t sid, uint64_t tag) = nullptr;
extern void (*polaris_dpu_frame_line_hook)(unsigned int *frame, unsigned int *line);
extern int (*polaris_dpu_mode1_has_sid_hook)(uint32_t sid);
extern void (*polaris_dpu_restore_console_hook)(void);
extern uint32_t (*polaris_dpu_vsync_rem_us_hook)(void);
extern int (*polaris_dpu_flush_pending_hook)(void);
}

namespace cmi_turnip_kmd {

static vm_offset_t gGpu = 0;
static vm_offset_t gGmu = 0;
static vm_offset_t gSmmu = 0;
static NativeAdrenoRing gRing;
static GpuSpace gSpace;
static GpuDevice gDevice;

static GpuMemory gSqeMem, gRingMem, gScratchMem;
static GpuRange gSqeRange, gRingRange, gScratchRange;

static uint32_t gSelfTestRptr = 0, gSelfTestScratch2 = 0, gSelfTestFsr = 0;
static uint64_t gCb0Off = 0;
static IOMemoryMap *gRingNcMap = nullptr, *gScratchNcMap = nullptr;



static int ringWr32(void *, uint32_t reg, uint32_t val) {
    polaris_a630::wr32(gGpu, reg * 4u, val);
    return 0;
}
static int ringRd32(void *, uint32_t reg, uint32_t *val) {
    *val = polaris_a630::rd32(gGpu, reg * 4u);
    return 0;
}
static int ringBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static int cachePublish(void *, const volatile uint32_t *words, size_t bytes) {
    uintptr_t p = reinterpret_cast<uintptr_t>(words) & ~63ull;
    uintptr_t e = reinterpret_cast<uintptr_t>(words) + bytes;
    for (; p < e; p += 64u) __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static int cacheAcquire(void *, volatile uint32_t *words, size_t bytes) {
    uintptr_t p = reinterpret_cast<uintptr_t>(words) & ~63ull;
    uintptr_t e = reinterpret_cast<uintptr_t>(words) + bytes;
    for (; p < e; p += 64u) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

static int smmuRd32(void *, size_t off, uint32_t *v) {
    *v = *reinterpret_cast<const volatile uint32_t *>(gSmmu + off);
    return 0;
}
static int smmuRd64(void *, size_t off, uint64_t *v) {
    *v = *reinterpret_cast<const volatile uint64_t *>(gSmmu + off);
    return 0;
}
static int smmuWr32(void *, size_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(gSmmu + off) = v;
    return 0;
}
static int smmuWr64(void *, size_t off, uint64_t v) {
    *reinterpret_cast<volatile uint64_t *>(gSmmu + off) = v;
    return 0;
}
static int smmuBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static const ArmSmmu4KIo kSmmuIo = { nullptr, POLARIS_A630_SMMU_BYTES, smmuRd32, smmuRd64, smmuWr32, smmuWr64, smmuBarrier };

static IOReturn smmuVerify(void *, unsigned, const ArmSmmu4KStream *, size_t) { return kIOReturnSuccess; }
static IOReturn smmuFault(void *, unsigned, const ArmSmmu4KStream *, size_t) { return kIOReturnSuccess; }
static IOReturn smmuDisable(void *, unsigned) { return kIOReturnSuccess; }

static IOReturn svcAcquire(void *) { return kIOReturnSuccess; }
static void svcRelease(void *) {}
static bool svcAwake(void *) { return true; }
static void svcPlaced(void *) {}
static bool svcPolled(void *) { return true; }
static void svcRingFailed(void *) { IOLog("CMI_TURNIP_KMD: ring failed!\n"); }
static void svcLog(const char *line) { IOLog("CMI_TURNIP_KMD: %s\n", line ? line : ""); }



static void polarisDpuRestoreConsole(void) { polaris_dpu::restoreConsole(); }
static uint32_t polarisDpuVsyncRemUs(void) { return polaris_dpu::vsyncRemUs(); }

static volatile uint32_t *gRingCpuPtr = nullptr;

static void polarisGpuWaitIdle(void) {
    gDevice.completed();
    uint32_t target = gRing.lastSubmitted();
    for (int i = 0; i < 70; ++i) {
        gDevice.completed();
        uint32_t done = __atomic_load_n(const_cast<const uint32_t *>(&gRing.memptrs()[1]), __ATOMIC_ACQUIRE);
        if (static_cast<int32_t>(done - target) >= 0) return;
        if (i < 20) IODelay(50);
        else IOSleep(1);
    }
}

static bool cmiGpuSoftResetAndReinit(uint32_t doneFence) {
    auto &st = polaris_a630::state();
    if (!gGpu || !gRingCpuPtr) return false;
    uint32_t cb0Off = polaris_a630::kSmmuCb(0);

    /* 1. Drain GBIF pending transactions */
    polaris_a630::wr32(gGpu, 0x0016u * 4u, 1u); /* RBBM_GBIF_HALT */
    polaris_a630::wr32(gGpu, 0x3c45u * 4u, 3u); /* GBIF_HALT */
    IODelay(5000);
    polaris_a630::wr32(gGpu, 0x3c45u * 4u, 0u);
    polaris_a630::wr32(gGpu, 0x0016u * 4u, 0u);

    /* 2. RBBM software reset */
    polaris_a630::wr32(gGpu, 0x0018u * 4u, 1u); /* RBBM_SW_RESET_CMD */
    IOSleep(10);

    /* 3. Clear SMMU CB0 fault & stall, invalidate TLB */
    uint32_t fsr = 0;
    smmuRd32(nullptr, cb0Off + 0x058u, &fsr);
    if (fsr) {
        smmuWr32(nullptr, cb0Off + 0x058u, fsr);
        if (fsr & (1u << 30)) smmuWr32(nullptr, cb0Off + 0x008u, 1u);
    }
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuTlbiAllNsnh, 0u);
    for (int i = 0; i < 50 && (polaris_a630::rd32(st.smmu, polaris_a630::kSmmusTlbGstatus) & 1u); ++i) IODelay(200);

    /* 4. Re-run CP HW init + HWCG + ME_INIT + exit secure mode */
    if (!polaris_a630::cpHwInit(gGpu, gSqeRange.iova, gRingRange.iova, gScratchRange.iova)) {
        IOLog("CMI_TURNIP_KMD: recovery cpHwInit failed\n");
        return false;
    }
    polaris_a630::a630SetHwcg(gGpu, st.gmu);
    polaris_a630::wr32(gGpu, 0x0500u * 4u, 1u);
    polaris_a630::wr32(gGpu, 0x08d0u * 4u, 0u);
    polaris_a630::wr32(gGpu, 0x0507u * 4u, 6u);
    smmuWr32(nullptr, cb0Off + 0x058u, 0xffffffffu);
    smmuBarrier(nullptr);

    volatile uint32_t *ringDst = gRingCpuPtr;
    ringDst[0] = polaris_a630::pkt7(72u, 8u);
    ringDst[1] = 0x0000002fu; ringDst[2] = 0x00000003u; ringDst[3] = 0x20000000u;
    for (int i = 4; i <= 8; ++i) ringDst[i] = 0u;
    cachePublish(nullptr, ringDst, 64u);
    __asm__ volatile("dsb sy" ::: "memory");
    polaris_a630::wr32(gGpu, 0x0808u * 4u, 1u);
    polaris_a630::wr32(gGpu, 0x0807u * 4u, 9u);
    __asm__ volatile("dsb sy" ::: "memory");
    for (int i = 0; i < 200; ++i) {
        if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 9u) break;
        IODelay(1000);
    }

    ringDst[9] = polaris_a630::pkt7(0x66u, 1u); ringDst[10] = 0u;
    ringDst[11] = polaris_a630::pkt7(0x26u, 0u);
    cachePublish(nullptr, &ringDst[9], 16u);
    __asm__ volatile("dsb sy" ::: "memory");
    polaris_a630::wr32(gGpu, 0x0807u * 4u, 12u);
    for (int i = 0; i < 200; ++i) {
        if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 12u) break;
        IODelay(1000);
    }

    /* 5. Re-attach ring at doneFence */
    IOReturn rc = gRing.restart(doneFence);
    if (rc != kIOReturnSuccess) {
        IOLog("CMI_TURNIP_KMD: gRing.restart(%u) failed 0x%x\n", doneFence, rc);
        return false;
    }
    return true;
}

static void cmiGpuWatchdogThread(void *, wait_result_t) {
    uint32_t prevDone = 0, prevRptr = 0;
    uint32_t stuckTicks = 0;
    uint32_t cb0Off = polaris_a630::kSmmuCb(0);
    for (;;) {
        IOSleep(500);
        if (!gGpu || !gRingCpuPtr) continue;
        gDevice.completed();

        uint32_t fsr = 0;
        uint64_t far = 0;
        smmuRd32(nullptr, cb0Off + 0x058u, &fsr);
        if (fsr) {
            uint32_t farLo = 0, farHi = 0;
            smmuRd32(nullptr, cb0Off + 0x060u, &farLo);
            smmuRd32(nullptr, cb0Off + 0x064u, &farHi);
            far = (static_cast<uint64_t>(farHi) << 32) | farLo;
            gDevice.faulted(far);
            smmuWr32(nullptr, cb0Off + 0x058u, fsr);
            if (fsr & (1u << 30)) smmuWr32(nullptr, cb0Off + 0x008u, 1u);
            smmuBarrier(nullptr);
        }

        uint32_t last = gRing.lastSubmitted();
        uint32_t done = __atomic_load_n(const_cast<const uint32_t *>(&gRing.memptrs()[1]), __ATOMIC_ACQUIRE);
        uint32_t rptr = polaris_a630::rd32(gGpu, 0x0806u * 4u);
        uint32_t wptr = polaris_a630::rd32(gGpu, 0x0807u * 4u);
        if (static_cast<int32_t>(last - done) > 0) {
            if (done == prevDone && rptr == prevRptr) {
                ++stuckTicks;
            } else {
                prevDone = done;
                prevRptr = rptr;
                stuckTicks = 0;
            }
            if (stuckTicks >= 3u) {
                uint32_t rbbm = polaris_a630::rd32(gGpu, 0x0210u * 4u);
                IOLog("CMI_TURNIP_KMD: GPU HANG! done=%u last=%u rptr=%u wptr=%u rbbm=0x%x fsr=0x%x far=0x%llx\n",
                      done, last, rptr, wptr, rbbm, fsr, (unsigned long long)far);
                gDevice.halt(true);
                bool ok = cmiGpuSoftResetAndReinit(done);
                uint32_t replayed = 0;
                uint32_t skipped = gDevice.rewind(true, &replayed);
                gDevice.halt(false);
                gDevice.completed();
                IOLog("CMI_TURNIP_KMD: GPU RECOVERY %s (skipped=%u replayed=%u rptr=%u rbbm=0x%x)\n",
                      ok ? "OK" : "FAIL", skipped, replayed,
                      polaris_a630::rd32(gGpu, 0x0806u * 4u),
                      polaris_a630::rd32(gGpu, 0x0210u * 4u));
                stuckTicks = 0;
                prevDone = __atomic_load_n(const_cast<const uint32_t *>(&gRing.memptrs()[1]), __ATOMIC_ACQUIRE);
                prevRptr = polaris_a630::rd32(gGpu, 0x0806u * 4u);
            }
        } else {
            stuckTicks = 0;
            prevDone = done;
            prevRptr = rptr;
        }
    }
}

static bool allocAndMapKernelBuf(size_t bytes, unsigned outputBits, GpuMemory &mem, GpuRange &rng, uint64_t iovaHint) {
    if (mem.allocate(bytes, outputBits, true) != kIOReturnSuccess) return false;
    if (mem.makeWriteCombined() != kIOReturnSuccess) return false;
    if (gSpace.reserveAt(&rng, iovaHint, bytes) != kIOReturnSuccess) return false;
    GpuAccess acc{ ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KExecute, false };
    if (gSpace.map(&rng, mem, acc) != kIOReturnSuccess) return false;
    return true;
}

void start() {
    polaris_a630::runStage1Probe(false);
    auto &st = polaris_a630::state();
    if (!st.ready) {
        IOLog("CMI_TURNIP_KMD: hardware not ready, aborting\n");
        return;
    }
    gGpu = st.gpu;
    gGmu = st.gmu;
    gSmmu = st.smmu;

    uint32_t id0 = polaris_a630::rd32(st.smmu, 0x20u);
    uint32_t id1 = polaris_a630::rd32(st.smmu, 0x24u);
    uint32_t id2 = polaris_a630::rd32(st.smmu, 0x28u);
    static const unsigned kPaWidths[6] = {32, 36, 40, 42, 44, 48};
    unsigned iasCode = id2 & 0xfu;
    unsigned oasCode = (id2 >> 4) & 0xfu;
    unsigned inputBits = (iasCode < 6) ? kPaWidths[iasCode] : 36;
    unsigned outputBits = (oasCode < 6) ? kPaWidths[oasCode] : 36;
    if (inputBits > 48) inputBits = 48;
    if (outputBits > 48) outputBits = 48;
    const uint64_t pageSize = (id1 & (1u << 31)) ? 65536ULL : 4096ULL;
    const uint64_t numPages = 1ULL << (((id1 >> 28) & 0x7u) + 1u);
    const uint64_t gr1Off = pageSize;
    const uint64_t cb0Off = numPages * pageSize;
    gCb0Off = cb0Off;
    IOLog("CMI_TURNIP_KMD: SMMU id0=0x%x id1=0x%x id2=0x%x in=%u out=%u gr1=0x%llx cb0=0x%llx\n",
          id0, id1, id2, inputBits, outputBits, gr1Off, cb0Off);

    /* Reset SMMU global + CB0 */
    uint32_t scr0 = polaris_a630::rd32(st.smmu, 0x00u);
    scr0 = (scr0 & ~0x9u) | 0x406u;
    polaris_a630::wr32(st.smmu, 0x00u, scr0);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuSmr(0), (1u << 31) | (POLARIS_A630_GPU_SID_MASK << 16) | POLARIS_A630_GPU_SID);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuS2cr(0), 0u);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuSmr(3), 0u);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuS2cr(3), 0x20000u);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuSmr(4), 0u);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuS2cr(4), 0x20000u);
    smmuWr32(nullptr, cb0Off + 0x000u, 0u);
    polaris_a630::wr32(st.smmu, polaris_a630::kSmmuTlbiAllNsnh, 0u);
    for (int i = 0; i < 100 && (polaris_a630::rd32(st.smmu, polaris_a630::kSmmusTlbGstatus) & 1u); ++i) IODelay(1000);

    /* 1. Prepare GpuSpace (ArmSmmu4KPaged 4K page tables) */
    uint64_t rootPhys = 0;
    const uint64_t vaTotal = (inputBits >= 48) ? (1ULL << 40) : (1ULL << inputBits);
    const GpuSpaceConfig spCfg = { inputBits, outputBits, vaTotal, 0x100000000ULL, vaTotal - 0x100200000ULL };
    IOReturn rc = gSpace.prepare(spCfg, &rootPhys);
    if (rc != kIOReturnSuccess) {
        IOLog("CMI_TURNIP_KMD: GpuSpace::prepare failed 0x%x\n", rc);
        return;
    }

    /* 2. Encode & program SM8250 SMMU CB0 with GpuSpace root table */
    ArmSmmu4KConfig lowerCfg{};
    lowerCfg.input_bits = inputBits;
    lowerCfg.output_bits = outputBits;
    lowerCfg.table_physical = rootPhys;
    lowerCfg.leaf_budget = 1;
    ArmSmmu4KResult lowerRes{};
    lowerRes.mair = 0xff44; lowerRes.table_pages = 1;
    lowerRes.root_physical = rootPhys;
    lowerRes.start_level = (inputBits > 39) ? 0 : 1;
    ArmSmmu4KContextConfig ctxCfg{};
    ctxCfg.lower = &lowerCfg;
    ctxCfg.lower_tables = &lowerRes;
    ctxCfg.id0 = id0;
    ctxCfg.id2 = id2;
    ctxCfg.asid = 1;
    ctxCfg.coherent_walk = 1;
    ArmSmmu4KContextImage img{};
    ArmSmmu4KStatus sSt = ArmSmmu4KEncodeContext(&ctxCfg, &img);
    if (sSt != ArmSmmu4KSuccess) {
        IOLog("CMI_TURNIP_KMD: ArmSmmu4KEncodeContext failed %d\n", (int)sSt);
        return;
    }
    smmuWr32(nullptr, cb0Off + 0x000u, 0u);
    smmuBarrier(nullptr);
    smmuWr32(nullptr, gr1Off + 0x800u, img.cba2r);
    smmuWr32(nullptr, gr1Off + 0x000u, img.cbar);
    smmuBarrier(nullptr);
    smmuWr32(nullptr, cb0Off + 0x010u, img.tcr2);
    smmuWr32(nullptr, cb0Off + 0x030u, img.tcr);
    smmuBarrier(nullptr);
    smmuWr64(nullptr, cb0Off + 0x020u, img.ttbr0);
    smmuWr64(nullptr, cb0Off + 0x028u, img.ttbr1);
    smmuWr32(nullptr, cb0Off + 0x038u, img.mair0);
    smmuWr32(nullptr, cb0Off + 0x03cu, img.mair1);
    smmuWr32(nullptr, cb0Off + 0x058u, 0xffffffffu); /* clear FSR */
    smmuBarrier(nullptr);
    (void)ArmSmmu4KSyncContextTlb(&kSmmuIo, cb0Off, 1, 65536);
    smmuWr32(nullptr, cb0Off + 0x000u, img.sctlr);
    smmuBarrier(nullptr);

    /* 3. Attach GpuSpace to CB0 for live TLB maintenance */
    NativeAdrenoSmmuProgrammer prog{};
    prog.io = &kSmmuIo;
    prog.id0 = id0; prog.id1 = id1; prog.id2 = id2;
    prog.verify = smmuVerify; prog.fault = smmuFault; prog.disable = smmuDisable;
    ArmSmmu4KStream stream0{ 0, POLARIS_A630_GPU_SID };
    NativeAdrenoSmmuBinding binding{};
    binding.programmer = &prog;
    binding.context = &ctxCfg;
    binding.bank = 0;
    binding.context_offset = cb0Off;
    binding.streams = &stream0;
    binding.stream_count = 1;
    rc = gSpace.attach(binding);
    if (rc != kIOReturnSuccess) {
        IOLog("CMI_TURNIP_KMD: GpuSpace::attach failed 0x%x\n", rc);
        return;
    }

    /* 4. Allocate & map SQE (64K), Ring (32K), Scratch/Memptrs (4K) below pool_start */
    if (!allocAndMapKernelBuf(65536, outputBits, gSqeMem, gSqeRange, 0x01020000ULL) ||
        !allocAndMapKernelBuf(32768, outputBits, gRingMem, gRingRange, 0x01040000ULL) ||
        !allocAndMapKernelBuf(4096,  outputBits, gScratchMem, gScratchRange, 0x01050000ULL)) {
        IOLog("CMI_TURNIP_KMD: kernel GPU buffers alloc/map failed\n");
        return;
    }

    volatile uint32_t *sqeDst = static_cast<volatile uint32_t *>(gSqeMem.mapping());
    size_t sqeWords = (sizeof(kPolarisA630SqeFw) - 4) / 4;
    for (size_t i = 0; i < sqeWords; ++i) {
        const uint8_t *p = kPolarisA630SqeFw + 4 + i * 4;
        sqeDst[i] = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                    (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }
    auto mapNc = [](uint64_t pa, size_t bytes, IOMemoryMap **outMap) -> void * {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, bytes, kIODirectionInOut);
        if (!md) return nullptr;
        IOMemoryMap *m = md->map(kIOMapInhibitCache);
        if (outMap) *outMap = m;
        return m ? reinterpret_cast<void *>(m->getVirtualAddress()) : nullptr;
    };
    void *ringNc = mapNc(gRingMem.spans()[0].physical, 32768, &gRingNcMap);
    void *scratchNc = mapNc(gScratchMem.spans()[0].physical, 4096, &gScratchNcMap);
    volatile uint32_t *ringDst = ringNc ? static_cast<volatile uint32_t *>(ringNc) : static_cast<volatile uint32_t *>(gRingMem.mapping());
    volatile uint32_t *scratchDst = scratchNc ? static_cast<volatile uint32_t *>(scratchNc) : static_cast<volatile uint32_t *>(gScratchMem.mapping());
    for (size_t i = 0; i < 32768 / 4; ++i) ringDst[i] = 0u;
    for (size_t i = 0; i < 4096 / 4; ++i) scratchDst[i] = 0u;
    cachePublish(nullptr, sqeDst, 65536);
    cachePublish(nullptr, ringDst, 32768);
    cachePublish(nullptr, scratchDst, 4096);

    /* 5. Hardware CP init + HWCG + ZAP + CP_MEM_WRITE self-test */
    polaris_a630::polarisTuneCpuOsm();
    if (!polaris_a630::cpHwInit(gGpu, gSqeRange.iova, gRingRange.iova, gScratchRange.iova)) {
        IOLog("CMI_TURNIP_KMD: cpHwInit failed\n");
        return;
    }
    polaris_a630::a630SetHwcg(gGpu, st.gmu);
    polaris_a630::wr32(gGpu, 0x0500u * 4u, 1u); /* RBBM_PERFCTR_CNTL = enable */
    polaris_a630::wr32(gGpu, 0x08d0u * 4u, 0u); /* CP_PERFCTR_CP_SEL_0 = CP_ALWAYS_COUNT */
    polaris_a630::wr32(gGpu, 0x0507u * 4u, 6u); /* RBBM_PERFCTR_RBBM_SEL_0 = PERF_RBBM_STATUS_MASKED */
    smmuWr32(nullptr, cb0Off + 0x058u, 0xffffffffu);
    smmuBarrier(nullptr);

    /* Step 5a: ME_INIT + start SQE (CP_SQE_CNTL = 1) */
    ringDst[0] = polaris_a630::pkt7(72u, 8u);
    ringDst[1] = 0x0000002fu; ringDst[2] = 0x00000003u; ringDst[3] = 0x20000000u;
    for (int i = 4; i <= 8; ++i) ringDst[i] = 0u;
    cachePublish(nullptr, ringDst, 64u);
    __asm__ volatile("dsb sy" ::: "memory");
    polaris_a630::wr32(gGpu, 0x0808u * 4u, 1u);
    polaris_a630::wr32(gGpu, 0x0807u * 4u, 9u);
    __asm__ volatile("dsb sy" ::: "memory");
    for (int i = 0; i < 500; ++i) {
        if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 9u) break;
        IODelay(1000);
    }

    /* Step 5b: Authenticate a650_zap via SCM PAS + exit secure mode */
    (void)polaris_a630::loadZapA650(st.g + 0x40000u, st.dmaPa64 + 0x40000u);
    ringDst[9] = polaris_a630::pkt7(0x66u, 1u); ringDst[10] = 0u;
    ringDst[11] = polaris_a630::pkt7(0x26u, 0u);
    cachePublish(nullptr, &ringDst[9], 16u);
    __asm__ volatile("dsb sy" ::: "memory");
    polaris_a630::wr32(gGpu, 0x0807u * 4u, 12u);
    for (int i = 0; i < 500; ++i) {
        if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 12u) break;
        IODelay(1000);
    }

    /* Step 5c: CP_MEM_WRITE + WFI self-test to scratch[2] */
    uint64_t testIova = gScratchRange.iova + 8u;
    ringDst[12] = polaris_a630::pkt7(0x3du, 3u);
    ringDst[13] = static_cast<uint32_t>(testIova);
    ringDst[14] = static_cast<uint32_t>(testIova >> 32);
    ringDst[15] = 0x650cafe0u;
    ringDst[16] = polaris_a630::pkt7(0x26u, 0u);
    cachePublish(nullptr, &ringDst[12], 24u);
    __asm__ volatile("dsb sy" ::: "memory");
    polaris_a630::wr32(gGpu, 0x0807u * 4u, 17u);
    for (int i = 0; i < 500; ++i) {
        if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 17u) break;
        IODelay(1000);
    }
    cacheAcquire(nullptr, scratchDst, 32u);
    uint32_t fsr = 0;
    smmuRd32(nullptr, cb0Off + 0x058u, &fsr);
    IOLog("CMI_TURNIP_KMD: self-test rptr=%u scratch2=0x%08x rbbm=0x%x cb0_fsr=0x%x\n",
          polaris_a630::rd32(gGpu, 0x0806u * 4u), scratchDst[2],
          polaris_a630::rd32(gGpu, 0x0210u * 4u), fsr);

    /* 6. Attach gRing & publish TurnipCore GpuDevice */
    NativeAdrenoRingIo rio{ nullptr, ringWr32, ringRd32, ringBarrier, nullptr, nullptr };
    NativeAdrenoRingCache rcache{ nullptr, cachePublish, cacheAcquire };
    gRingCpuPtr = ringDst;
    rc = gRing.attach(&rio, &rcache, const_cast<uint32_t *>(ringDst), 32768, gRingRange.iova,
                      const_cast<uint32_t *>(scratchDst), 4096, gScratchRange.iova);
    if (rc != kIOReturnSuccess) {
        IOLog("CMI_TURNIP_KMD: gRing.attach failed 0x%x\n", rc);
        return;
    }

    GpuDeviceConfig devCfg{};
    devCfg.ring = &gRing;
    devCfg.space = &gSpace;
    devCfg.output_bits = outputBits;
    devCfg.render_reserve = 512ULL << 20;
    devCfg.services.acquire = svcAcquire;
    devCfg.services.release = svcRelease;
    devCfg.services.awake = svcAwake;
    devCfg.services.placed = svcPlaced;
    devCfg.services.polled = svcPolled;
    devCfg.services.ring_failed = svcRingFailed;
    devCfg.services.log = svcLog;

    devCfg.info.chip_id = POLARIS_A630_CHIP_ID_REV1;
    devCfg.info.flags = GpuInfoCached;
    devCfg.info.gmem_base = 0x0ULL;
    devCfg.info.uche_trap_base = 0x0001fffffffff000ULL;
    devCfg.info.gmem_bytes = CMI_A650_GMEM_BYTES;
    devCfg.info.highest_bank_bit = CMI_A650_HIGHEST_BANK_BIT;
    devCfg.info.ubwc_swizzle = CMI_A650_UBWC_SWIZZLE;
    devCfg.info.ubwc_version = CMI_A650_UBWC_VERSION;
    devCfg.info.macrotile_mode = 1;
    devCfg.info.max_bo_bytes = 1ULL << 30;
    devCfg.info.budget_bytes = 3ULL << 30;

    rc = GpuPublish(&gDevice, devCfg);
    if (rc != kIOReturnSuccess) {
        IOLog("CMI_TURNIP_KMD: GpuPublish failed 0x%x\n", rc);
        return;
    }
    {
        uint32_t hi1 = 0, lo = 0, hi2 = 0;
        do {
            hi1 = polaris_a630::rd32(gGpu, 0x0981u * 4u);
            lo  = polaris_a630::rd32(gGpu, 0x0980u * 4u);
            hi2 = polaris_a630::rd32(gGpu, 0x0981u * 4u);
        } while (hi1 != hi2);
        uint64_t gpuAo = (static_cast<uint64_t>(hi1) << 32) | lo;
        uint64_t cpuNow = mach_absolute_time();
        gDevice.setClock(gpuAo, cpuNow);
        IOLog("CMI_TURNIP_KMD: setClock gpuAo=0x%llx cpuNow=0x%llx\n",
              (unsigned long long)gpuAo, (unsigned long long)cpuNow);
    }
    IOLog("CMI_TURNIP_KMD: GpuPublish OK (chip=0x%08x gmem=0x%x hbb=%u ubwc=%u)\n",
          devCfg.info.chip_id, devCfg.info.gmem_bytes, devCfg.info.highest_bank_bit, devCfg.info.ubwc_version);

    /* 7. Register AGXAccelerator pointing to TurnipMetal.bundle */
    IOService *accel = cmi_turnip_accelerator_allocate();
    if (accel && accel->init()) {
        accel->attach(IOService::getPlatform());
        accel->setProperty("MetalPluginName", "TurnipMetal");
        accel->setProperty("MetalPluginClassName", "TurnipMetalDevice");
        accel->setProperty("IOGLESDefaultUseMetal", kOSBooleanTrue);
        accel->setProperty("IOGLESMetalBundleName", "AppleMetalGLRenderer");
        accel->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
        accel->setProperty("IOGLBundleName", "AppleMetalGLRenderer");
        accel->setProperty("IOClass", "AGXAccelerator");
        accel->setProperty("NativeSandboxGrantProcess",
            "backboardd,SpringBoard,SBRendererService,iconservicesagent,Preferences,Spotlight,PosterBoard,chronod,"
            "CollectionsPoste,PhotosPosterPro,KaleidoscopePos,RhizomePoster,Unity2025Poster,WeatherPoster,PridePoster,"
            "assetsd,MobileNotes,mediaserverd,mediaplaybackd,WidgetRenderer_D,MobileSlideShow,RecentsAvocado,com.apple.WebKi,cameracaptured");
        accel->setProperty("NativeSandboxGrantEntitlement", "com.apple.security.ts.opengl-or-metal,com.apple.posterkit.provider");
        polaris_gpu_wait_idle_hook = polarisGpuWaitIdle;
        accel->registerService();
        thread_t wdTh = nullptr;
        if (kernel_thread_start(cmiGpuWatchdogThread, nullptr, &wdTh) == KERN_SUCCESS && wdTh) {
            thread_deallocate(wdTh);
            IOLog("CMI_TURNIP_KMD: GPU hang watchdog armed (500ms period, 1.5s auto-recovery)\n");
        }
        IOLog("CMI_TURNIP_KMD: AGXAccelerator registered for TurnipMetal!\n");

        /* 8. Bring up DPU 90Hz zero-copy scanout */
        if (polaris_dpu::enabled() && !polaris_dpu::gReady && !polaris_dpu::gInitErr) {
            polaris_dpu::init();
            if (polaris_dpu::gReady && polaris_dpu::mode() == 3U) {
                polaris_dpu_scanout_hook = polaris_dpu::presentMode3;
                polaris_dpu_has_sid_hook = polaris_dpu::hasCachedSid;
                polaris_dpu_vsync_rem_us_hook = polarisDpuVsyncRemUs;
            polaris_dpu_frame_line_hook = [](unsigned int *f, unsigned int *l) { polaris_dpu::getFrameLine(f, l); };
                polaris_gop_gpu_offer_hook = nullptr;
            } else if (polaris_dpu::gReady && (polaris_dpu::mode() == 1U || polaris_dpu::mode() == 4U)) {
                polaris_dpu_scanout_hook = polaris_dpu::present;
                polaris_dpu_has_sid_hook = nullptr;
                polaris_dpu_mode1_has_sid_hook = polaris_dpu::hasMode1Sid;
                polaris_dpu_frame_line_hook = [](unsigned int *f, unsigned int *l) { polaris_dpu::getFrameLine(f, l); };
                polaris_dpu_restore_console_hook = polarisDpuRestoreConsole;
                polaris_dpu_vsync_rem_us_hook = polarisDpuVsyncRemUs;
                polaris_dpu_flush_pending_hook = []() -> int { return polaris_dpu::flushPending() ? 1 : 0; };
                polaris_gop_gpu_offer_hook = nullptr;
            }
        }
    }
}

} // namespace cmi_turnip_kmd

extern "C" void polaris_a630_kmd_start(void) {
    cmi_turnip_kmd::start();
}
