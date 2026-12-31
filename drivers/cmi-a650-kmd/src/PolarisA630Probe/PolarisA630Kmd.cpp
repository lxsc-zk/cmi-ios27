extern "C" void polaris_wled_dump(void) __attribute__((weak_import));
// SPDX-License-Identifier: MIT
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include "PolarisA630Hardware.h"
#include "PolarisDpuScanout.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoSmmuMemory.h"
#include "NativeAdrenoSmmuContext.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KStreams.h"

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
void __GLOBAL__sub_I_NativeAdrenoAccelerator_cpp() __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
IOService *native_adreno_accelerator_allocate(void);
IOReturn native_adreno_publish(NativeAdrenoVm *vm, NativeAdrenoSubmit *submit,
                               NativeAdrenoRing *ring, const NativeAdrenoRingClock *clock,
                               const NativeAdrenoTimer *timer,
                               const NativeAdrenoAbiDeviceInfo *info,
                               uint32_t input_bits, uint32_t output_bits);

volatile uint32_t native_adreno_table_switches[8] = {};
volatile uint32_t native_gpu_dcvs[8] = {};
volatile uint32_t native_pmap_user_mappings[8] = {};
#include <pexpert/pexpert.h>
#include "../GopFramebuffer/NativeGOPWire.h"
extern void proc_name(int pid, void *buf, int size);
extern int proc_selfpid(void);
int (*polaris_gop_gpu_offer_hook)(uint64_t va, uint64_t bytes, uint32_t stride, uint32_t w, uint32_t h, uint32_t sid) = nullptr;
int (*polaris_dpu_scanout_hook)(const IOAddressRange *ranges, uint32_t nr, uint32_t sid, uint32_t bpr, uint32_t w, uint32_t h) = nullptr;
int (*polaris_dpu_has_sid_hook)(uint32_t sid, uint64_t tag) = nullptr;

static IOLock *gHandoffLock = nullptr;
static IOMemoryDescriptor *gScanoutMd = nullptr;
static PE_Video gScanoutVideo = {};
static bool gHandoffReady = false;
static uint32_t gHandoffWaiters = 0;
static uint64_t gHandoffNextSeq = 0;
static uint64_t gHandoffPendingSeq = 0;
static uint64_t gHandoffServedSeq = 0;
static uint64_t gHandoffDoneSeq = 0;
static uint32_t gHandoffDoneStatus = 0;
static NGPSwap gHandoffSwap = {};
static uint32_t gHandoffCalls = 0, gHandoffLastOp = 0xffu, gHandoffLastErr = 0;
static uint32_t gGopOfferTotal = 0, gGopOfferNotReady = 0, gGopOfferNoWaiter = 0, gGopOfferOk = 0, gGopOfferFail = 0;
static char gHandoffLastProc[20] = {};
extern "C" const char *polarisDiagReport2(void);

static bool polarisFbGpuEnabled(void) {
  unsigned en = 1;
  PE_parse_boot_argn("fb-gpu", &en, sizeof(en));
  return en >= 1;
}

IOMemoryDescriptor *native_gop_handoff_memory(void) {
  if (!polarisFbGpuEnabled()) return nullptr;
  if (!gScanoutMd) {
    if (PE_current_console(&gScanoutVideo) != 0 || !gScanoutVideo.v_baseAddr ||
        !gScanoutVideo.v_rowBytes || !gScanoutVideo.v_height) {
      return nullptr;
    }
    uint64_t bytes = (uint64_t)gScanoutVideo.v_rowBytes * (uint64_t)gScanoutVideo.v_height;
    bytes = (bytes + 0xfffull) & ~0xfffull;
    IOAddressRange rng = { (mach_vm_address_t)gScanoutVideo.v_baseAddr, (mach_vm_size_t)bytes };
    IOMemoryDescriptor *md = IOMemoryDescriptor::withOptions(&rng, 1, 0, TASK_NULL,
                                                             kIOMemoryTypePhysical64 | kIODirectionInOut);
    if (!md) return nullptr;
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
      md->release();
      return nullptr;
    }
    gScanoutMd = md;
  }
  gScanoutMd->retain();
  return gScanoutMd;
}

IOReturn native_gop_handoff_call(uint32_t op, task_t, const void *in, size_t inSize, void *out, size_t outSize) {
  gHandoffCalls++; gHandoffLastOp = op; proc_name(proc_selfpid(), gHandoffLastProc, sizeof(gHandoffLastProc));
  if (!polarisFbGpuEnabled()) { gHandoffLastErr = 0x1; return kIOReturnUnsupported; }
  if (!gHandoffLock) gHandoffLock = IOLockAlloc();
  if (!gHandoffLock) return kIOReturnNoMemory;

  if (op == NGP_METHOD_MODE) {
    char pname[32] = {};
    proc_name(proc_selfpid(), pname, sizeof(pname));
    if (strcmp(pname, "backboardd") != 0) return kIOReturnUnsupported;
    if (!out || outSize < sizeof(NGPMode)) return kIOReturnBadArgument;
    if (PE_current_console(&gScanoutVideo) != 0 || !gScanoutVideo.v_baseAddr ||
        !gScanoutVideo.v_width || !gScanoutVideo.v_height || !gScanoutVideo.v_rowBytes) {
      return kIOReturnNotReady;
    }
    NGPMode mode = {};
    mode.version = NGP_VERSION;
    mode.format = NGP_BGRX8888;
    mode.width = gScanoutVideo.v_width;
    mode.height = gScanoutVideo.v_height;
    mode.stride = gScanoutVideo.v_rowBytes;
    mode.bytes = (uint64_t)gScanoutVideo.v_rowBytes * (uint64_t)gScanoutVideo.v_height;
    memcpy(out, &mode, sizeof(mode));
    IOLockLock(gHandoffLock);
    gHandoffReady = true;
    IOLockUnlock(gHandoffLock);
    IOLog("POLARIS_FB_GPU: backboardd connected (%ux%u stride=%u pa=0x%llx)\n",
          (unsigned)mode.width, (unsigned)mode.height, (unsigned)mode.stride,
          (unsigned long long)gScanoutVideo.v_baseAddr);
    return kIOReturnSuccess;
  }

  if (op == NGP_METHOD_WAIT_SWAP) {
    if (!in || inSize < sizeof(NGPWait) || !out || outSize < sizeof(NGPSwap)) return kIOReturnBadArgument;
    NGPWait w = {};
    memcpy(&w, in, sizeof(w));
    uint64_t timeoutNs = (w.timeout_ms ? w.timeout_ms : 500ull) * 1000000ull;
    uint64_t absDelta = 0;
    nanoseconds_to_absolutetime(timeoutNs, &absDelta);
    AbsoluteTime deadline = mach_absolute_time() + absDelta;

    IOLockLock(gHandoffLock);
    gHandoffWaiters++;
    while (gHandoffPendingSeq <= gHandoffServedSeq) {
      int wr = IOLockSleepDeadline(gHandoffLock, &gHandoffPendingSeq, deadline, THREAD_ABORTSAFE);
      if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) break;
    }
    gHandoffWaiters--;
    if (gHandoffPendingSeq <= gHandoffServedSeq) {
      IOLockUnlock(gHandoffLock);
      return kIOReturnTimeout;
    }
    NGPSwap sw = gHandoffSwap;
    gHandoffServedSeq = sw.sequence;
    IOLockUnlock(gHandoffLock);
    memcpy(out, &sw, sizeof(sw));
    return kIOReturnSuccess;
  }

  if (op == NGP_METHOD_COMPLETE_SWAP) {
    if (!in || inSize < sizeof(NGPComplete)) return kIOReturnBadArgument;
    NGPComplete c = {};
    memcpy(&c, in, sizeof(c));
    IOLockLock(gHandoffLock);
    gHandoffDoneSeq = c.sequence;
    gHandoffDoneStatus = c.status;
    IOLockWakeup(gHandoffLock, &gHandoffDoneSeq, false);
    IOLockUnlock(gHandoffLock);
    return kIOReturnSuccess;
  }

  return kIOReturnUnsupported;
}

extern volatile uint32_t native_adreno_import_stage;
extern volatile uint64_t native_adreno_import_fail_pa;

static int polarisGopGpuOffer(uint64_t va, uint64_t bytes, uint32_t stride, uint32_t w, uint32_t h, uint32_t sid) {
  static uint32_t sFbDiag = 0;
  gGopOfferTotal++;
  if (!gHandoffReady || !gHandoffLock) {
    gGopOfferNotReady++;
    if ((sFbDiag++ % 60u) == 0u) {
      IOLog("POLARIS_FB_GPU_DIAG: ready=%d waiters=%u calls=%u op=%u proc=%s impSt=%u hwcg=0x%x osm=a55:%u(%u->%uMHz),a75:%u(%u->%uMHz) rep2=%s\n",
            (int)gHandoffReady, gHandoffWaiters, gHandoffCalls, gHandoffLastOp, gHandoffLastProc,
            native_adreno_import_stage, polaris_a630::gPolarisHwcgClockCntl,
            polaris_a630::gPolarisOsmInfo[0], polaris_a630::gPolarisOsmInfo[5], polaris_a630::gPolarisOsmInfo[1],
            polaris_a630::gPolarisOsmInfo[2], polaris_a630::gPolarisOsmInfo[3], polaris_a630::gPolarisOsmInfo[4],
            polarisDiagReport2());
    }
    return -1;
  }
  uint64_t t0 = mach_absolute_time();
  IOLockLock(gHandoffLock);
  if (gHandoffWaiters == 0) {
    gGopOfferNoWaiter++;
    IOLockUnlock(gHandoffLock);
    if ((sFbDiag++ % 60u) == 0u) {
      IOLog("POLARIS_FB_GPU_DIAG: ready=%d waiters=0 done=%llu st=0x%x impSt=%u impPa=0x%llx hwcg=0x%x osm=a55:%u(%uMHz),a75:%u(%u->%uMHz)\n",
            (int)gHandoffReady, (unsigned long long)gHandoffDoneSeq, gHandoffDoneStatus,
            native_adreno_import_stage, (unsigned long long)native_adreno_import_fail_pa,
            polaris_a630::gPolarisHwcgClockCntl,
            polaris_a630::gPolarisOsmInfo[0], polaris_a630::gPolarisOsmInfo[1],
            polaris_a630::gPolarisOsmInfo[2], polaris_a630::gPolarisOsmInfo[3], polaris_a630::gPolarisOsmInfo[4]);
    }
    return -1;
  }
  uint64_t seq = ++gHandoffNextSeq;
  gHandoffSwap.sequence = seq;
  gHandoffSwap.address = va;
  gHandoffSwap.bytes = bytes;
  gHandoffSwap.stride = stride;
  gHandoffSwap.width = w;
  gHandoffSwap.height = h;
  gHandoffSwap.format = NGP_BGRX8888;
  gHandoffSwap.reserved = sid;
  gHandoffPendingSeq = seq;
  IOLockWakeup(gHandoffLock, &gHandoffPendingSeq, true);

  uint64_t absDelta = 0;
  nanoseconds_to_absolutetime(150000000ull, &absDelta);
  AbsoluteTime deadline = mach_absolute_time() + absDelta;
  while (gHandoffDoneSeq < seq) {
    int wr = IOLockSleepDeadline(gHandoffLock, &gHandoffDoneSeq, deadline, THREAD_UNINT);
    if (wr == THREAD_TIMED_OUT) break;
  }
  bool ok = (gHandoffDoneSeq >= seq && gHandoffDoneStatus == 0u);
  if (ok) gGopOfferOk++; else gGopOfferFail++;
  IOLockUnlock(gHandoffLock);
  if (ok && (seq <= 5 || (seq % 60) == 0)) {
    uint64_t us = ((mach_absolute_time() - t0) * 1000000ull) / 19200000ull;
    IOLog("POLARIS_GPU_PRESENT: seq=%llu sid=%u gpu_us=%llu\n",
          (unsigned long long)seq, sid, (unsigned long long)us);
  }
  return ok ? 0 : -1;
}
void boot_log_export_put(const void *, size_t) {}
kern_return_t iokit_physical_descriptor_close_notify(void *, void (*)(void *), void *) { return kIOReturnUnsupported; }
}

namespace polaris_a630_kmd {

extern "C" void (*polaris_gpu_wait_idle_hook)(void) = nullptr;
static vm_offset_t gGpu = 0;
static void polarisGpuWaitIdle(void);
static vm_offset_t gGmu = 0;
static vm_offset_t gGpucc = 0;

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
  polaris_a630::cleanDcache(const_cast<const uint32_t *>(words), static_cast<uint32_t>(bytes));
  return 0;
}
static int cacheAcquire(void *, volatile uint32_t *words, size_t bytes) {
  polaris_a630::cleanDcache(const_cast<const uint32_t *>(words), static_cast<uint32_t>(bytes));
  return 0;
}
static uint64_t clockNowUs(void *) {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000ull;
}
static int clockIdle(void *) {
  delay(10);
  return 0;
}
static int gmuTimeRd32(void *, uint32_t off, uint32_t *val) {
  *val = polaris_a630::rd32(gGmu, 0x14220u + off);
  return 0;
}

static NativeAdrenoRing gRing;
static NativeAdrenoSubmit gSubmit;
static NativeAdrenoTimer gTimer;
static NativeAdrenoAbiDeviceInfo gInfo{};
static vm_offset_t gSmmu = 0;

extern "C" {
extern struct {
  uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens,
      foreign_type, name_reads, calls, last_selector, last_status, ext_entries,
      ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes,
      sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res,
      chk_type, type_pass_lo, type_pass_hi, attach_status, inflight,
      inflight_since_calls, forced_unmaps;
  char opener[3][17];
  char reader[3][17];
  char name_reader[17];
  char starter[3][17];
  char report[64];
  char report2[64];
  uint32_t grants;
} native_adreno_metal_diag;
extern volatile uint32_t native_adreno_fence_wait[8];
extern int (*native_adreno_dram_read32)(uint64_t, uint32_t *);
extern int (*native_adreno_dram_write32)(uint64_t, uint32_t);
}
static volatile uint32_t *gScratchCpu = nullptr;
static volatile uint32_t *gRingCpu = nullptr;

extern "C" int (*polaris_dpu_flush_pending_hook)(void);
extern "C" void (*polaris_dpu_wait_flush_hook)(void) = nullptr;
extern "C" uint32_t (*polaris_dpu_vsync_rem_us_hook)(void);
extern "C" void (*polaris_dpu_restore_console_hook)(void);
extern "C" int (*polaris_dpu_mode1_has_sid_hook)(unsigned int sid);
static uint32_t polarisDpuVsyncRemUs(void) { return polaris_dpu::vsyncRemUs(); }
static int polarisDpuFlushPending(void) {
  return polaris_dpu::flushPending() ? 1 : 0;
}
static void polarisDpuRestoreConsole(void) {
  polaris_dpu::restoreConsole();
}
static void polarisGpuWaitIdle(void) {
  vm_offset_t gpu = gGpu;
  if (!gpu) return;
  uint32_t want = gRing.lastSubmitted();
  for (int i = 0; i < 250; ++i) {
    uint32_t sc2 = polaris_a630::rd32(gpu, 0x0885u * 4u);
    uint32_t f1 = want;
    if (gScratchCpu) {
      uintptr_t a = reinterpret_cast<uintptr_t>(&gScratchCpu[1]) & ~63UL;
      __asm__ volatile("dc ivac, %0; dsb sy" :: "r"(a) : "memory");
      f1 = gScratchCpu[1];
    }
    if ((int32_t)(sc2 - want) >= 0 && (int32_t)(f1 - want) >= 0) break;
    if (i < 100) delay(20);
    else IOSleep(1);
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" const char *polarisDiagReport2(void) {
  static char buf[128];
  uint32_t mt = native_adreno_metal_diag.marks_total;
  snprintf(buf, sizeof(buf), "r1=[%.32s] r2=[%.24s] m=%x,%x,%x,%x",
           native_adreno_metal_diag.report, native_adreno_metal_diag.report2,
           native_adreno_metal_diag.marks[(mt + 12) & 15],
           native_adreno_metal_diag.marks[(mt + 13) & 15],
           native_adreno_metal_diag.marks[(mt + 14) & 15],
           native_adreno_metal_diag.marks[(mt + 15) & 15]);
  return buf;
}

static int polarisDpuPresentSync(const IOAddressRange *ranges, uint32_t nr, uint32_t sid, uint32_t bpr, uint32_t w, uint32_t h) {
  polarisGpuWaitIdle();
  return polaris_dpu::present(ranges, nr, sid, bpr, w, h);
}

extern "C" volatile uint64_t native_adreno_wait_outer[5];
extern "C" volatile uint32_t polaris_na_m_cnt[24];
extern "C" volatile uint64_t polaris_na_m_us[24];
extern "C" volatile uint64_t polaris_na_m_lock[24];
extern "C" volatile uint64_t native_adreno_maint_kind[8][3];
extern "C" volatile uint32_t native_adreno_io_coherent;

static void cmiProbeSm8250DpuOnce(void) {
  static bool probed = false;
  if (probed) return;
  probed = true;
  vm_offset_t mdss = ml_io_map(0x0AE00000ULL, 0x10000U);
  if (mdss) {
    auto r = [&](uint32_t off) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(mdss + off); };
    IOLog("CMI_DPU_PROBE: rev=0x%x mdp=0x%x ctl0=(top=0x%x fl=0x%x act=0x%x intf=0x%x fetch=0x%x)\n",
          r(0x0000), r(0x1000), r(0x2014), r(0x2018), r(0x20e0), r(0x20f4), r(0x20fc));
    const char *vnames[4] = { "VIG0", "VIG1", "VIG2", "VIG3" };
    const uint32_t voffs[4] = { 0x5000, 0x7000, 0x9000, 0xb000 };
    for (int i = 0; i < 4; i++) {
      uint32_t addr = r(voffs[i] + 0x14);
      uint32_t sz = r(voffs[i] + 0x00);
      if (addr || sz) {
        IOLog("CMI_DPU_PIPE: %s(0x%x) sz=0x%x addr=0x%x cur=0x%x stride=0x%x fmt=0x%x\n",
              vnames[i], voffs[i], sz, addr, r(voffs[i] + 0xa4), r(voffs[i] + 0x24), r(voffs[i] + 0x30));
      }
    }
  }
  vm_offset_t dma = ml_io_map(0x0AE25000ULL, 0x8000U);
  if (dma) {
    auto r = [&](uint32_t off) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(dma + off); };
    const char *dnames[4] = { "DMA0", "DMA1", "DMA2", "DMA3" };
    const uint32_t doffs[4] = { 0x0000, 0x2000, 0x4000, 0x6000 };
    for (int i = 0; i < 4; i++) {
      uint32_t addr = r(doffs[i] + 0x14);
      uint32_t sz = r(doffs[i] + 0x00);
      if (addr || sz) {
        IOLog("CMI_DPU_PIPE: %s(0x%x) sz=0x%x addr=0x%x cur=0x%x stride=0x%x fmt=0x%x\n",
              dnames[i], 0x25000U + doffs[i], sz, addr, r(doffs[i] + 0xa4), r(doffs[i] + 0x24), r(doffs[i] + 0x30));
      }
    }
  }
  vm_offset_t intf = ml_io_map(0x0AE6B000ULL, 0x2000U);
  if (intf) {
    auto r = [&](uint32_t off) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(intf + off); };
    for (uint32_t i = 1; i <= 2; i++) {
      uint32_t ioff = i * 0x800U;
      uint32_t l0 = r(ioff + 0x2b0);
      IODelay(2000);
      uint32_t l1 = r(ioff + 0x2b0);
      IOLog("CMI_DPU_INTF%u: en=0x%x tear_en=0x%x line=0x%x->0x%x autoref=0x%x\n",
            i, r(ioff + 0x00), r(ioff + 0x280), l0, l1, r(ioff + 0x2b4));
    }
  }
  vm_offset_t smmu = ml_io_map(0x15000000ULL, 0x2000U);
  if (smmu) {
    auto r = [&](uint32_t off) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(smmu + off); };
    for (uint32_t i = 0; i < 128; i++) {
      uint32_t smr = r(0x800U + i * 4U);
      if ((smr & 0x80000000U) && ((smr & 0x7fffU) == 0x820U || (smr & 0x7fffU) == 0x821U || ((smr & 0x7f00U) == 0x800U))) {
        uint32_t s2cr = r(0xc00U + i * 4U);
        uint32_t cb = s2cr & 0xffU;
        uint32_t cbar = r(0x1000U + cb * 4U);
        IOLog("CMI_DPU_SMMU: smr[%u]=0x%08x s2cr=0x%08x cb=%u cbar=0x%08x\n", i, smr, s2cr, cb, cbar);
      }
    }
  }
}

extern "C" volatile uint32_t native_adreno_owned_coherent;
extern "C" IOReturn native_adreno_pool_add(uint64_t physical, uint64_t bytes);
extern "C" volatile uint32_t native_adreno_pool_state[12];
extern "C" volatile uint32_t native_adreno_pool_fallbacks[8];
extern "C" volatile uint32_t native_adreno_walk_coherent[3];
extern "C" volatile uint64_t native_adreno_submit_us[8];
extern "C" char native_adreno_metal_rows[48][96];
extern "C" volatile uint32_t native_adreno_metal_rows_seq;
extern "C" {
struct PolarisClientRec { char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal; };
struct PolarisClientText { char name[20]; char text[64]; };
struct PolarisAskerRec { char name[20]; uint32_t reads; };
extern struct PolarisClientRec native_adreno_client_log[8];
extern struct PolarisClientText native_adreno_client_text[8];
extern struct PolarisAskerRec native_adreno_metal_askers[12];
}
static void gpuDiagThread(void *, wait_result_t) {
  uint32_t lastSub = ~0u, lastCalls = ~0u, lastInfl = ~0u;
  for (int k = 0; ; ++k) {
    IOSleep(k < 10 ? 5000 : 4000);
    if (k == 0 && polaris_dpu::enabled() && !polaris_dpu::gReady && !polaris_dpu::gInitErr) {
      polaris_dpu::init();
      if (polaris_dpu::gReady && polaris_dpu::mode() == 3U) { polaris_dpu_scanout_hook = polaris_dpu::presentMode3; polaris_dpu_has_sid_hook = polaris_dpu::hasCachedSid; polaris_dpu_vsync_rem_us_hook = polarisDpuVsyncRemUs; } else if (polaris_dpu::gReady && (polaris_dpu::mode() == 1U || polaris_dpu::mode() == 4U)) { polaris_dpu_scanout_hook = polaris_dpu::present;
          polaris_dpu_restore_console_hook = polarisDpuRestoreConsole; polaris_dpu_vsync_rem_us_hook = polarisDpuVsyncRemUs; }
      else if (polarisFbGpuEnabled()) polaris_gop_gpu_offer_hook = polarisGopGpuOffer;
    }
    uint32_t rptr = polaris_a630::rd32(gGpu, 0x0806u * 4u);
    uint32_t wptr = polaris_a630::rd32(gGpu, 0x0807u * 4u);
    uint32_t rbbm = polaris_a630::rd32(gGpu, 0x0210u * 4u);
    uint32_t hwfault = polaris_a630::rd32(gGpu, 0x0821u * 4u);
    uint32_t sgfsr = polaris_a630::rd32(gSmmu, 0x048u);
    uint32_t fsr = polaris_a630::rd32(gSmmu + polaris_a630::kSmmuCb(0), 0x058u);
    uint32_t far0 = polaris_a630::rd32(gSmmu + polaris_a630::kSmmuCb(0), 0x060u);
    uint32_t far1 = polaris_a630::rd32(gSmmu + polaris_a630::kSmmuCb(0), 0x064u);
    uint32_t ttbr0 = polaris_a630::rd32(gSmmu + polaris_a630::kSmmuCb(0), 0x020u);
    uint32_t curSub = gRing.lastSubmitted();
    uint32_t curCalls = native_adreno_metal_diag.calls;
    uint32_t curInfl = native_adreno_metal_diag.inflight;
    if (curSub == lastSub && curCalls == lastCalls && curInfl == lastInfl && k >= 10) continue;
    lastSub = curSub; lastCalls = curCalls; lastInfl = curInfl;
    IOLog("POLARIS_GPU_DIAG[%d]: rptr=%u wptr=%u sub=%u rbbm=0x%x hwf=0x%x sgfsr=0x%x cb0_fsr=0x%x far=0x%x:%08x ttbr0=0x%x\n",
          k, rptr, wptr, gRing.lastSubmitted(), rbbm, hwfault, sgfsr, fsr, far1, far0, ttbr0);
    uint32_t mt = native_adreno_metal_diag.marks_total;
    uint32_t f1 = gScratchCpu ? gScratchCpu[1] : 0xdeadbeefu;
    uint32_t sc2 = polaris_a630::rd32(gGpu, 0x0885u * 4u);
    uint32_t cpst1 = polaris_a630::rd32(gGpu, 0x0825u * 4u);
    IOLog("POLARIS_FENCE_DIAG[%d]: f1=%u sc2=%u cp_st1=0x%x wait=(%u,%u,%u,%u,%u,%u)\n",
          k, f1, sc2, cpst1,
          native_adreno_fence_wait[0], native_adreno_fence_wait[1],
          native_adreno_fence_wait[2], native_adreno_fence_wait[3],
          native_adreno_fence_wait[4], native_adreno_fence_wait[5]);
    {
      static uint64_t sW0 = 0, sW1 = 0, sLastUs = 0, sLastCyc = 0;
      static uint32_t sSub = 0;
      uint64_t nowUs = clockNowUs(nullptr);
      uint64_t cycLo = polaris_a630::rd32(gGpu, 0x0400u * 4u);
      uint64_t cycHi = polaris_a630::rd32(gGpu, 0x0401u * 4u);
      uint64_t cyc = (cycHi << 32) | cycLo;
      uint64_t dtUs = sLastUs ? (nowUs - sLastUs) : 0ULL;
      uint64_t dCyc = sLastUs ? (cyc - sLastCyc) : 0ULL;
      uint64_t gpuMhz = (dtUs > 1000ULL) ? (dCyc / dtUs) : 0ULL;
      sLastUs = nowUs; sLastCyc = cyc;
      uint64_t w0 = native_adreno_wait_outer[0], w1 = native_adreno_wait_outer[1], wmax = native_adreno_wait_outer[3];
      uint64_t dw0 = w0 - sW0, dw1 = w1 - sW1;
      uint32_t dsub = curSub - sSub;
      sW0 = w0; sW1 = w1; sSub = curSub;
      if (k == 12) {
        const size_t sz = 16u * 1024u * 1024u;
        void *a = IOMalloc(sz);
        void *b = IOMalloc(sz);
        if (a && b) {
          memset(a, 0x5a, sz);
          memset(b, 0xa5, sz);
          uint64_t t0 = clockNowUs(nullptr);
          memcpy(b, a, sz);
          uint64_t t1 = clockNowUs(nullptr);
          uint64_t dt = (t1 > t0) ? (t1 - t0) : 1ULL;
          IOLog("POLARIS_LLCC_LIVE: s12=0x%x->0x%x s11=0x%x attr0=0x%x cx0=0x%x->0x%x cx1=0x%x->0x%x\n",
                polaris_a630::gPolarisLlccInfo[0], polaris_a630::gPolarisLlccInfo[1],
                polaris_a630::gPolarisLlccInfo[2], polaris_a630::gPolarisLlccInfo[3],
                polaris_a630::gPolarisLlccInfo[4], polaris_a630::gPolarisLlccInfo[6],
                polaris_a630::gPolarisLlccInfo[5], polaris_a630::gPolarisLlccInfo[7]);
          IOLog("POLARIS_DRAM_BW: 16MB memcpy=%lluus (%llu MB/s read+write=%llu MB/s)\n",
                (unsigned long long)dt, (unsigned long long)((16ULL * 1000000ULL) / dt),
                (unsigned long long)((32ULL * 1000000ULL) / dt));
        }
        if (a) IOFree(a, sz);
        if (b) IOFree(b, sz);
      }
      IOLog("POLARIS_PERF_DIAG[%d]: dsub=%u dwait=%llu avg_wait=%lluus max_wait=%lluus gpu_mhz=%llu llcc=(0x%x,0x%x)\n",
            k, dsub, (unsigned long long)dw0, (unsigned long long)(dw0 ? dw1 / dw0 : 0ULL),
            (unsigned long long)wmax, (unsigned long long)gpuMhz,
            polaris_a630::gPolarisLlccInfo[1], polaris_a630::gPolarisLlccInfo[3]);
      {
        static uint32_t sMc[24] = {};
        static uint64_t sMu[24] = {}, sMl[24] = {};
        static uint64_t sMk0[8] = {}, sMk1[8] = {};
        static uint32_t sMb = 0;
        uint32_t dc[24]; uint64_t du[24], dl[24];
        uint64_t totUs = 0, totLk = 0;
        for (int i = 0; i < 24; ++i) {
          uint32_t c = polaris_na_m_cnt[i];
          uint64_t u = polaris_na_m_us[i];
          uint64_t l = polaris_na_m_lock[i];
          dc[i] = c - sMc[i]; du[i] = u - sMu[i]; dl[i] = l - sMl[i];
          sMc[i] = c; sMu[i] = u; sMl[i] = l;
          totUs += du[i]; totLk += dl[i];
        }
        uint32_t mb = native_adreno_metal_diag.mb_calls;
        uint32_t dmb = mb - sMb; sMb = mb;
        uint64_t dk0[8], dk1[8];
        for (int i = 0; i < 8; ++i) {
          uint64_t a = native_adreno_maint_kind[i][0];
          uint64_t b = native_adreno_maint_kind[i][1];
          dk0[i] = a - sMk0[i]; dk1[i] = b - sMk1[i];
          sMk0[i] = a; sMk1[i] = b;
        }
        int othM = -1; uint64_t othU = 0; uint32_t othC = 0;
        for (int i = 0; i < 24; ++i) {
          if (i==2||i==3||i==4||i==5||i==6||i==13||i==16) continue;
          if (du[i] > othU) { othU = du[i]; othC = dc[i]; othM = i; }
        }
        IOLog("POLARIS_KMD_PROF[%d]: alloc=%u/%llums map=%u/%llums free=%u/%llums sub=%u/%llums wait=%u/%llums cmap=%u/%llums imp=%u/%llums oth=m%d:%u/%llums tot=%llums lk=%llums mb=%u\n",
              k,
              dc[2], (unsigned long long)(du[2] / 1000ULL),
              dc[3], (unsigned long long)(du[3] / 1000ULL),
              dc[4], (unsigned long long)(du[4] / 1000ULL),
              dc[5], (unsigned long long)(du[5] / 1000ULL),
              dc[6], (unsigned long long)(du[6] / 1000ULL),
              dc[13], (unsigned long long)(du[13] / 1000ULL),
              dc[16], (unsigned long long)(du[16] / 1000ULL),
              othM, othC, (unsigned long long)(othU / 1000ULL),
              (unsigned long long)(totUs / 1000ULL),
              (unsigned long long)(totLk / 1000ULL),
              dmb);
        IOLog("POLARIS_MAINT_PROF[%d]: k0=%llu/%lluKB k1=%llu/%lluKB k2=%llu/%lluKB k3=%llu/%lluKB k4=%llu/%lluKB k5=%llu/%lluKB k6=%llu/%lluKB\n",
              k,
              (unsigned long long)dk0[0], (unsigned long long)dk1[0],
              (unsigned long long)dk0[1], (unsigned long long)dk1[1],
              (unsigned long long)dk0[2], (unsigned long long)dk1[2],
              (unsigned long long)dk0[3], (unsigned long long)dk1[3],
              (unsigned long long)dk0[4], (unsigned long long)dk1[4],
              (unsigned long long)dk0[5], (unsigned long long)dk1[5],
              (unsigned long long)dk0[6], (unsigned long long)dk1[6]);
        IOLog("POLARIS_POOL_DIAG[%d]: rng=%u tot=%uM free=%uM min=%uM live=%u/%uM alloc=%u free_n=%u ret=%u/%uM fb=(%u,%u,%u,%u)\n",
              k, native_adreno_pool_state[0], native_adreno_pool_state[1] / 1024u,
              native_adreno_pool_state[2] / 1024u, native_adreno_pool_state[3] / 1024u,
              native_adreno_pool_state[4], native_adreno_pool_state[5] / 1024u,
              native_adreno_pool_state[6], native_adreno_pool_state[7],
              native_adreno_pool_state[8], native_adreno_pool_state[9] / 1024u,
              native_adreno_pool_fallbacks[0], native_adreno_pool_fallbacks[1],
              native_adreno_pool_fallbacks[2], native_adreno_pool_fallbacks[3]);
        static uint64_t sSl[8] = {};
        static uint32_t sTsw = 0, sRowSeq = 0;
        uint64_t dsl[8];
        for (int i = 0; i < 8; ++i) { uint64_t v = native_adreno_submit_us[i]; dsl[i] = v - sSl[i]; sSl[i] = v; }
        uint32_t tsw = native_adreno_table_switches[1];
        uint32_t dtsw = tsw - sTsw; sTsw = tsw;
        if (dsl[0] > 0) {
          IOLog("POLARIS_SUB_LAP[%d]: n=%llu l1=%llums l2=%llums l3=%llums l4=%llums l5=%llums tot=%llums tsw=%u\n",
                k, (unsigned long long)dsl[0],
                (unsigned long long)(dsl[1]/1000ULL), (unsigned long long)(dsl[2]/1000ULL),
                (unsigned long long)(dsl[3]/1000ULL), (unsigned long long)(dsl[4]/1000ULL),
                (unsigned long long)(dsl[5]/1000ULL), (unsigned long long)(dsl[6]/1000ULL), dtsw);
        }
        uint32_t rseq = native_adreno_metal_rows_seq;
        if (rseq != sRowSeq && (k % 3 == 0)) {
          sRowSeq = rseq;
          for (int r = 0; r < 48; ++r) {
            if (native_adreno_metal_rows[r][0]) {
              IOLog("POLARIS_MROW[%02d]: %s\n", r, native_adreno_metal_rows[r]);
            }
          }
        }
        static bool sMemLogged = false;
        if (!sMemLogged) {
          sMemLogged = true;
          IOLog("POLARIS_MEM: max_mem=%llu MiB (%llu bytes)\n",
                (unsigned long long)(max_mem >> 20), (unsigned long long)max_mem);
        }
        static char sLastCT[8][64] = {};
        for (int ci = 0; ci < 8; ++ci) {
          if (native_adreno_client_text[ci].name[0] && native_adreno_client_text[ci].text[0]) {
            if (strncmp(sLastCT[ci], native_adreno_client_text[ci].text, 63) != 0) {
              strlcpy(sLastCT[ci], native_adreno_client_text[ci].text, sizeof(sLastCT[ci]));
              IOLog("POLARIS_CLIENT_TEXT[%d]: %s -> %s\n", ci,
                    native_adreno_client_text[ci].name, sLastCT[ci]);
            }
          }
        }
        if (k % 3 == 0) {
          for (int ci = 0; ci < 8; ++ci) {
            if (native_adreno_client_log[ci].name[0]) {
              IOLog("POLARIS_CLIENT_LOG[%d]: %s opens=%u ref=%u cls=%u slot=%u peak=%uM last=0x%x\n",
                    ci, native_adreno_client_log[ci].name,
                    native_adreno_client_log[ci].opens, native_adreno_client_log[ci].refused,
                    native_adreno_client_log[ci].closes, native_adreno_client_log[ci].slot,
                    native_adreno_client_log[ci].peak_mib, native_adreno_client_log[ci].last_refusal);
            }
          }
          for (int ai = 0; ai < 12; ++ai) {
            if (native_adreno_metal_askers[ai].name[0]) {
              IOLog("POLARIS_ASKER[%d]: %s reads=%u\n",
                    ai, native_adreno_metal_askers[ai].name, native_adreno_metal_askers[ai].reads);
            }
          }
        }
      }
    }
    if (f1 < curSub && rbbm != 0x1u) {
      uint32_t ib1Lo = polaris_a630::rd32(gGpu, 0x0928u * 4u);
      uint32_t ib1Hi = polaris_a630::rd32(gGpu, 0x0929u * 4u);
      uint32_t ib1Rem = polaris_a630::rd32(gGpu, 0x092au * 4u);
      uint32_t ib2Lo = polaris_a630::rd32(gGpu, 0x092bu * 4u);
      uint32_t ib2Hi = polaris_a630::rd32(gGpu, 0x092cu * 4u);
      uint32_t ib2Rem = polaris_a630::rd32(gGpu, 0x092du * 4u);
      uint32_t rint0 = polaris_a630::rd32(gGpu, 0x0201u * 4u);
      uint32_t cpint = polaris_a630::rd32(gGpu, 0x0823u * 4u);
      uint32_t rst1 = polaris_a630::rd32(gGpu, 0x0211u * 4u);
      uint32_t rst2 = polaris_a630::rd32(gGpu, 0x0212u * 4u);
      uint32_t rst3 = polaris_a630::rd32(gGpu, 0x0213u * 4u);
      uint32_t sqeStat[32] = {};
      for (uint32_t si = 0; si < 32; ++si) {
        polaris_a630::wr32(gGpu, 0x0908u * 4u, si);
        sqeStat[si] = polaris_a630::rd32(gGpu, 0x0909u * 4u);
      }
      uint32_t cpdbg[8] = {};
      for (uint32_t ci = 0; ci < 8; ++ci) cpdbg[ci] = polaris_a630::rd32(gGpu, (0x0824u + ci) * 4u);
      IOLog("CMI_STALL_GMU: fence=0x%x sptp=0x%x gx_gdscr=0x%x pwr=0x%x fw=0x%x\n",
            gGmu ? polaris_a630::rd32(gGmu, 0x24c40u) : 0xdead,
            gGmu ? polaris_a630::rd32(gGmu, 0x14340u) : 0xdead,
            gGpucc ? polaris_a630::rd32(gGpucc, 0x1094u) : 0xdead,
            gGmu ? polaris_a630::rd32(gGmu, polaris_a630::kGmuRpmhPowerState) : 0xdead,
            gGmu ? polaris_a630::rd32(gGmu, polaris_a630::kGmuFwInit) : 0xdead);
      IOLog("POLARIS_IB_STALL: ib1=0x%x:%08x rem=%u ib2=0x%x:%08x rem=%u rint=0x%x cpint=0x%x rst=(0x%x,0x%x,0x%x)\n",
            ib1Hi, ib1Lo, ib1Rem, ib2Hi, ib2Lo, ib2Rem, rint0, cpint, rst1, rst2, rst3);
      IOLog("POLARIS_CP_DBG[824..82b]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            cpdbg[0], cpdbg[1], cpdbg[2], cpdbg[3], cpdbg[4], cpdbg[5], cpdbg[6], cpdbg[7]);
      IOLog("POLARIS_IB_EXTRA[92e..935]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            polaris_a630::rd32(gGpu, 0x092eu*4u), polaris_a630::rd32(gGpu, 0x092fu*4u),
            polaris_a630::rd32(gGpu, 0x0930u*4u), polaris_a630::rd32(gGpu, 0x0931u*4u),
            polaris_a630::rd32(gGpu, 0x0932u*4u), polaris_a630::rd32(gGpu, 0x0933u*4u),
            polaris_a630::rd32(gGpu, 0x0934u*4u), polaris_a630::rd32(gGpu, 0x0935u*4u));
      IOLog("POLARIS_VSD_DBG: 93e=0x%x 947=0x%x 94d=0x%x\n", polaris_a630::rd32(gGpu, 0x093eu*4u), polaris_a630::rd32(gGpu, 0x0947u*4u), polaris_a630::rd32(gGpu, 0x094du*4u));
      IOLog("POLARIS_VSC_PC: 980=0x%x 981=0x%x 98d=0x%x 9e00=0x%x 9e19=0x%x 9e1c=0x%x\n",
            polaris_a630::rd32(gGpu, 0x0980u*4u), polaris_a630::rd32(gGpu, 0x0981u*4u),
            polaris_a630::rd32(gGpu, 0x098du*4u), polaris_a630::rd32(gGpu, 0x9e00u*4u),
            polaris_a630::rd32(gGpu, 0x9e19u*4u), polaris_a630::rd32(gGpu, 0x9e1cu*4u));
      IOLog("POLARIS_CP_CFG: 820=0x%x 840=0x%x 841=0x%x 8c1=0x%x 8c2=0x%x 8c3=0x%x ae=0x%x\n",
            polaris_a630::rd32(gGpu, 0x0820u*4u), polaris_a630::rd32(gGpu, 0x0840u*4u),
            polaris_a630::rd32(gGpu, 0x0841u*4u), polaris_a630::rd32(gGpu, 0x08c1u*4u),
            polaris_a630::rd32(gGpu, 0x08c2u*4u), polaris_a630::rd32(gGpu, 0x08c3u*4u),
            polaris_a630::rd32(gGpu, 0x00aeu*4u));
      IOLog("POLARIS_VSC_SZ: d=%08x,%08x,%08x,%08x,%08x p=%08x,%08x,%08x,%08x,%08x\n",
              polaris_a630::rd32(gGpu, 0x0c78u*4u), polaris_a630::rd32(gGpu, 0x0c79u*4u),
              polaris_a630::rd32(gGpu, 0x0c7au*4u), polaris_a630::rd32(gGpu, 0x0c7bu*4u),
              polaris_a630::rd32(gGpu, 0x0c7cu*4u),
              polaris_a630::rd32(gGpu, 0x0c58u*4u), polaris_a630::rd32(gGpu, 0x0c59u*4u),
              polaris_a630::rd32(gGpu, 0x0c5au*4u), polaris_a630::rd32(gGpu, 0x0c5bu*4u),
              polaris_a630::rd32(gGpu, 0x0c5cu*4u));
        IOLog("POLARIS_PC_VIS: 9e11=%08x pvis=%08x:%08x dvis=%08x:%08x\n",
              polaris_a630::rd32(gGpu, 0x9e11u*4u),
              polaris_a630::rd32(gGpu, 0x9e13u*4u), polaris_a630::rd32(gGpu, 0x9e12u*4u),
              polaris_a630::rd32(gGpu, 0x9e15u*4u), polaris_a630::rd32(gGpu, 0x9e14u*4u));
      IOLog("POLARIS_VSC_0C08: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            polaris_a630::rd32(gGpu, 0x0c08u*4u), polaris_a630::rd32(gGpu, 0x0c09u*4u),
            polaris_a630::rd32(gGpu, 0x0c0au*4u), polaris_a630::rd32(gGpu, 0x0c0bu*4u),
            polaris_a630::rd32(gGpu, 0x0c0cu*4u), polaris_a630::rd32(gGpu, 0x0c0du*4u),
            polaris_a630::rd32(gGpu, 0x0c0eu*4u), polaris_a630::rd32(gGpu, 0x0c0fu*4u));
      {
        uint64_t pvisA = (uint64_t(polaris_a630::rd32(gGpu, 0x9e13u*4u)) << 32) | polaris_a630::rd32(gGpu, 0x9e12u*4u);
        if (pvisA) {
          gSubmit.dumpIova(f1 + 1, pvisA, 8);
          gSubmit.dumpIova(f1 + 1, pvisA + 0x10100u, 8);
        }
      }
      IOLog("POLARIS_SQE_STAT[0..7]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            sqeStat[0], sqeStat[1], sqeStat[2], sqeStat[3], sqeStat[4], sqeStat[5], sqeStat[6], sqeStat[7]);
      IOLog("POLARIS_SQE_STAT[8..15]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            sqeStat[8], sqeStat[9], sqeStat[10], sqeStat[11], sqeStat[12], sqeStat[13], sqeStat[14], sqeStat[15]);
      IOLog("POLARIS_SQE_STAT[16..23]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            sqeStat[16], sqeStat[17], sqeStat[18], sqeStat[19], sqeStat[20], sqeStat[21], sqeStat[22], sqeStat[23]);
      IOLog("POLARIS_SQE_STAT[24..31]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            sqeStat[24], sqeStat[25], sqeStat[26], sqeStat[27], sqeStat[28], sqeStat[29], sqeStat[30], sqeStat[31]);
      static uint32_t prevStallFence = 0;
      static uint32_t lastDumpedFence = 0;
      if (lastDumpedFence != f1 + 1) {
        lastDumpedFence = f1 + 1;
        gSubmit.dumpJobStall(f1 + 1, (uint64_t(ib1Hi) << 32) | ib1Lo, ib1Rem, (uint64_t(ib2Hi) << 32) | ib2Lo, ib2Rem);
        uint64_t vszA = (uint64_t(polaris_a630::rd32(gGpu, 0x0c04u*4u)) << 32) | polaris_a630::rd32(gGpu, 0x0c03u*4u); if (vszA) gSubmit.dumpIova(f1 + 1, vszA, 16);
        uint64_t sdsA = (uint64_t(polaris_a630::rd32(gGpu, 0x092fu*4u)) << 32) | polaris_a630::rd32(gGpu, 0x092eu*4u);
        uint64_t mrbA = (uint64_t(polaris_a630::rd32(gGpu, 0x0932u*4u)) << 32) | polaris_a630::rd32(gGpu, 0x0931u*4u);
        IOLog("POLARIS_VSC_0C00: %08x %08x %08x %08x %08x %08x %08x %08x\n",
              polaris_a630::rd32(gGpu, 0x0c00u*4u), polaris_a630::rd32(gGpu, 0x0c01u*4u),
              polaris_a630::rd32(gGpu, 0x0c02u*4u), polaris_a630::rd32(gGpu, 0x0c03u*4u),
              polaris_a630::rd32(gGpu, 0x0c04u*4u), polaris_a630::rd32(gGpu, 0x0c05u*4u),
              polaris_a630::rd32(gGpu, 0x0c06u*4u), polaris_a630::rd32(gGpu, 0x0c07u*4u));
              }
      prevStallFence = f1 + 1;

    }
    /* disabled periodic WLED SPMI dump */
    if (polaris_dpu::enabled()) IOLog("POLARIS_DPU_DIAG[%d]: rdy=%d err=%u bank=%u flips=%u maps=%u fails=%u fsr=0x%x far=0x%x:%08x addr=0x%x cur=0x%x pa0=0x%llx px0=0x%x orig=0x%x\n", k, (int)polaris_dpu::gReady, polaris_dpu::gInitErr, polaris_dpu::gBank, polaris_dpu::gFlips, polaris_dpu::gMaps, polaris_dpu::gFails, polaris_dpu::gCb ? polaris_dpu::rd32(polaris_dpu::gCb, 0x58U) : 0U, polaris_dpu::gCb ? polaris_dpu::rd32(polaris_dpu::gCb, 0x64U) : 0U, polaris_dpu::gCb ? polaris_dpu::rd32(polaris_dpu::gCb, 0x60U) : 0U, polaris_dpu::gMdss ? polaris_dpu::rd32(polaris_dpu::gMdss, polaris_dpu::kVig0AddrOff) : 0U, polaris_dpu::gMdss ? polaris_dpu::rd32(polaris_dpu::gMdss, 0x50a4U) : 0U, (unsigned long long)polaris_dpu::gLastPa0, polaris_dpu::gLastPx0, polaris_dpu::gOrigFmt);
    IOLog("POLARIS_GOP_DIAG[%d]: tot=%u nr=%u nw=%u ok=%u fail=%u rdy=%d w=%u seq=(%llu,%llu,%llu)\n", k, gGopOfferTotal, gGopOfferNotReady, gGopOfferNoWaiter, gGopOfferOk, gGopOfferFail, (int)gHandoffReady, gHandoffWaiters, (unsigned long long)gHandoffPendingSeq, (unsigned long long)gHandoffServedSeq, (unsigned long long)gHandoffDoneSeq);
    IOLog("POLARIS_METAL_DIAG[%d]: opens=%u calls=%u last=%u/0x%x ext=%u/%u/0x%x infl=%u marks=%u:%x,%x,%x,%x rep=\"%s\" rep2=\"%s\"\n",
          k, native_adreno_metal_diag.opens, native_adreno_metal_diag.calls,
          native_adreno_metal_diag.last_selector, native_adreno_metal_diag.last_status,
          native_adreno_metal_diag.ext_entries, native_adreno_metal_diag.ext_selector,
          native_adreno_metal_diag.ext_status, native_adreno_metal_diag.inflight,
          mt,
          native_adreno_metal_diag.marks[(mt + 12) & 15],
          native_adreno_metal_diag.marks[(mt + 13) & 15],
          native_adreno_metal_diag.marks[(mt + 14) & 15],
          native_adreno_metal_diag.marks[(mt + 15) & 15],
          native_adreno_metal_diag.report, native_adreno_metal_diag.report2);
  }
}

static int dramWrite32(uint64_t pa, uint32_t val) {
  IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa & ~0xfffull, 4096, kIODirectionOut);
  if (!md) return -1;
  IOMemoryMap *m = md->map(kIOMapInhibitCache);
  if (!m) { md->release(); return -1; }
  *reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress() + (pa & 0xfffu)) = val;
  __asm__ volatile("dsb sy" ::: "memory");
  m->release();
  md->release();
  return 0;
}
static int dramRead32(uint64_t pa, uint32_t *out) {
  IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa & ~0xfffull, 4096, kIODirectionIn);
  if (!md) return -1;
  IOMemoryMap *m = md->map(kIOMapInhibitCache);
  if (!m) { md->release(); return -1; }
  *out = *reinterpret_cast<const volatile uint32_t *>(m->getVirtualAddress() + (pa & 0xfffu));
  m->release();
  md->release();
  return 0;
}

static void *mapNcPhys(uint64_t pa, size_t bytes) {
  IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, bytes, kIODirectionInOut);
  if (!md) return nullptr;
  IOMemoryMap *m = md->map(kIOMapInhibitCache);
  return m ? reinterpret_cast<void *>(m->getVirtualAddress()) : nullptr;
}

void start() {
  polaris_a630::runStage1Probe(false);
  auto &st = polaris_a630::state();
  cmi_dump_klog("/private/var/local/a650_klog.txt"); if (!st.ready) {
    IOLog("POLARIS_A630_KMD: hardware not ready, skipping publish\n");
    return;
  }
  gGpu = st.gpu;
  gGmu = st.gmu;
  gGpucc = ml_io_map(POLARIS_A630_GPUCC_BASE, POLARIS_A630_GPUCC_BYTES);
  gSmmu = st.smmu;

  uint32_t id0 = polaris_a630::rd32(st.smmu, 0x20u);
  uint32_t id2 = polaris_a630::rd32(st.smmu, 0x28u);
  unsigned inputBits = NativeAdrenoSmmuInputBits(id2);
  if (!inputBits) inputBits = 36;
  static const unsigned kPaWidths[6] = {32, 36, 40, 42, 44, 48};
  unsigned oasCode = (id2 >> 4) & 0xfu;
  unsigned outputBits = (oasCode < 6) ? kPaWidths[oasCode] : 36;
  IOLog("POLARIS_A630_KMD: smmu id0=0x%x id2=0x%x inputBits=%u outputBits=%u\n",
        id0, id2, inputBits, outputBits);

  uint32_t scr0 = polaris_a630::rd32(st.smmu, 0x00u);
  scr0 = (scr0 & ~0x9u) | 0x406u;
  polaris_a630::wr32(st.smmu, 0x00u, scr0);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuSmr(0), (1u << 31) | (POLARIS_A630_GPU_SID_MASK << 16) | POLARIS_A630_GPU_SID);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuS2cr(0), 0u);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuSmr(3), 0u);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuS2cr(3), 0x20000u);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuSmr(4), 0u);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuS2cr(4), 0x20000u);
  polaris_a630::wr32(st.smmu + polaris_a630::kSmmuCb(0), 0x000u, 0u);
  polaris_a630::wr32(st.smmu, polaris_a630::kSmmuTlbiAllNsnh, 0u);
  for (int i = 0; i < 100 && (polaris_a630::rd32(st.smmu, polaris_a630::kSmmusTlbGstatus) & 1u); ++i) delay(1000);

  NativeAdrenoGmuContextReport ctxRep{};
  IOReturn rc = NativeAdrenoGpuContextBringup(reinterpret_cast<volatile uint8_t *>(st.smmu),
                                              POLARIS_A630_SMMU_BYTES, 0, 1, 0, 0, 0, 0xffffu,
                                              nullptr, &ctxRep);
  if (rc != kIOReturnSuccess) {
    IOLog("POLARIS_A630_KMD: GpuContextBringup failed 0x%x step=%u prog=%u route=%u\n",
          rc, ctxRep.step, ctxRep.program_status, ctxRep.route_status);
    for (uint32_t i = 0; i < 5; ++i) {
      IOLog("POLARIS_A630_KMD: slot%u smr=0x%x s2cr=0x%x\n", i,
            polaris_a630::rd32(st.smmu, polaris_a630::kSmmuSmr(i)),
            polaris_a630::rd32(st.smmu, polaris_a630::kSmmuS2cr(i)));
    }
    return;
  }
  NativeAdrenoGpuBuffer bufs[GpuBufferCount]{};
  if (NativeAdrenoGpuContextBuffers(bufs) != kIOReturnSuccess) {
    IOLog("POLARIS_A630_KMD: GpuContextBuffers failed\n");
    return;
  }
  void *sqeCpu = mapNcPhys(bufs[0].physical, bufs[0].bytes);
  void *ringCpu = mapNcPhys(bufs[1].physical, bufs[1].bytes);
  void *scratchCpu = mapNcPhys(bufs[4].physical, bufs[4].bytes);
  if (!sqeCpu || !ringCpu || !scratchCpu) {
    IOLog("POLARIS_A630_KMD: mapNcPhys failed\n");
    return;
  }
  IOLog("CMI_A650_KMD: GpuContextBringup OK sqe=0x%llx ring=0x%llx scratch=0x%llx\n",
        (unsigned long long)bufs[0].iova, (unsigned long long)bufs[1].iova, (unsigned long long)bufs[4].iova);
  polaris_a630::wr32(gGpu, 0x0808u * 4u, 0u);
  __asm__ volatile("dsb sy" ::: "memory");

  volatile uint32_t *sqeDst = static_cast<volatile uint32_t *>(sqeCpu);
  size_t sqeWords = (sizeof(kPolarisA630SqeFw) - 4) / 4;
  for (size_t i = 0; i < sqeWords; ++i) {
    const uint8_t *p = kPolarisA630SqeFw + 4 + i * 4;
    sqeDst[i] = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
  }
  volatile uint32_t *ringDst = static_cast<volatile uint32_t *>(ringCpu);
  gRingCpu = ringDst;
  for (size_t i = 0; i < bufs[1].bytes / 4; ++i) ringDst[i] = 0u;
  volatile uint32_t *scratchDst = static_cast<volatile uint32_t *>(scratchCpu);
  gScratchCpu = scratchDst;
  for (size_t i = 0; i < bufs[4].bytes / 4; ++i) scratchDst[i] = 0u;
  cachePublish(nullptr, sqeDst, bufs[0].bytes);
  cachePublish(nullptr, ringDst, bufs[1].bytes);
  cachePublish(nullptr, scratchDst, bufs[4].bytes);

  polaris_a630::polarisTuneCpuOsm();
  if (!polaris_a630::cpHwInit(gGpu, bufs[0].iova, bufs[1].iova, bufs[4].iova)) {
    IOLog("POLARIS_A630_KMD: cpHwInit failed\n");
    return;
  }
  polaris_a630::a630SetHwcg(gGpu, st.gmu);
  polaris_a630::wr32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u, polaris_a630::rd32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u));
  __asm__ volatile("dsb sy" ::: "memory");

  ringDst[0] = polaris_a630::pkt7(72u, 8u);
  ringDst[1] = 0x0000002fu;
  ringDst[2] = 0x00000003u;
  ringDst[3] = 0x20000000u;
  for (int i = 4; i <= 8; ++i) ringDst[i] = 0u;
  cachePublish(nullptr, ringDst, 64u);
  __asm__ volatile("dsb sy" ::: "memory");

  polaris_a630::wr32(gGpu, 0x0808u * 4u, 1u);
  polaris_a630::wr32(gGpu, 0x0807u * 4u, 9u);
  __asm__ volatile("dsb sy" ::: "memory");
  for (int i = 0; i < 500; ++i) {
    if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 9u) break;
    delay(1000);
  }
  IOLog("POLARIS_A630_KMD: ME_INIT rptr=%u wptr=%u rbbm=0x%x cb0_fsr=0x%x\n",
        polaris_a630::rd32(gGpu, 0x0806u * 4u), polaris_a630::rd32(gGpu, 0x0807u * 4u),
        polaris_a630::rd32(gGpu, 0x0210u * 4u), polaris_a630::rd32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u));
  uint32_t secBefore = polaris_a630::rd32(gGpu, 0xf400u * 4u);
  bool zapOk = polaris_a630::loadZapA650(st.g + 0x40000u, st.dmaPa64 + 0x40000u);
  /* Exit secure mode after ZAP load so RB/A2D writes to non-secure DRAM succeed. */
  ringDst[9] = polaris_a630::pkt7(0x66u, 1u); /* CP_SET_SECURE_MODE(0) */
  ringDst[10] = 0u;
  ringDst[11] = polaris_a630::pkt7(0x26u, 0u); /* CP_WAIT_FOR_IDLE */
  cachePublish(nullptr, &ringDst[9], 16u);
  __asm__ volatile("dsb sy" ::: "memory");
  polaris_a630::wr32(gGpu, 0x0807u * 4u, 12u);
  for (int i = 0; i < 500; ++i) {
    if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 12u) break;
    delay(1000);
  }
  uint32_t secAfter = polaris_a630::rd32(gGpu, 0xf400u * 4u);
  IOLog("CMI_A650: secvid_trust 0x%x -> 0x%x (zapOk=%d)\n", secBefore, secAfter, zapOk ? 1 : 0);
  /* Stage 1 CP_MEM_WRITE + WFI self-test to scratch[2] */
  uint64_t testIova = bufs[4].iova + 8u;
  ringDst[12] = polaris_a630::pkt7(0x3du, 3u); /* CP_MEM_WRITE */
  ringDst[13] = static_cast<uint32_t>(testIova);
  ringDst[14] = static_cast<uint32_t>(testIova >> 32);
  ringDst[15] = 0x650cafe0u;
  ringDst[16] = polaris_a630::pkt7(0x26u, 0u); /* CP_WAIT_FOR_IDLE */
  cachePublish(nullptr, &ringDst[12], 24u);
  __asm__ volatile("dsb sy" ::: "memory");
  polaris_a630::wr32(gGpu, 0x0807u * 4u, 17u);
  for (int i = 0; i < 500; ++i) {
    if (polaris_a630::rd32(gGpu, 0x0806u * 4u) == 17u) break;
    delay(1000);
  }
  cacheAcquire(nullptr, scratchDst, 32u);
  IOLog("CMI_A650_KMD: CP_MEM_WRITE test rptr=%u wptr=%u scratch2=0x%08x rbbm=0x%x cb0_fsr=0x%x\n",
        polaris_a630::rd32(gGpu, 0x0806u * 4u), polaris_a630::rd32(gGpu, 0x0807u * 4u),
        scratchDst[2], polaris_a630::rd32(gGpu, 0x0210u * 4u),
        polaris_a630::rd32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u));

  NativeAdrenoRingIo rio{nullptr, ringWr32, ringRd32, ringBarrier, nullptr, nullptr};
  NativeAdrenoRingCache rcache{nullptr, cachePublish, cacheAcquire};
  NativeAdrenoRingClock rclk{nullptr, clockNowUs, clockIdle};

  rc = gRing.attach(&rio, &rcache, ringCpu, bufs[1].bytes, bufs[1].iova,
                    scratchCpu, bufs[4].bytes, bufs[4].iova);
  if (rc != kIOReturnSuccess) {
    IOLog("POLARIS_A630_KMD: ring attach failed 0x%x\n", rc);
    return;
  }
  polaris_a630::wr32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u, polaris_a630::rd32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u));
  IOLog("POLARIS_A630_KMD: post-ring rptr=%u wptr=%u rbbm=0x%x cb0_fsr=0x%x\n",
        polaris_a630::rd32(gGpu, 0x0806u * 4u), polaris_a630::rd32(gGpu, 0x0807u * 4u),
        polaris_a630::rd32(gGpu, 0x0210u * 4u), polaris_a630::rd32(st.smmu + polaris_a630::kSmmuCb(0), 0x058u));
  NativeAdrenoVm *gpuVm = NativeAdrenoGpuContextVm();
  rc = gSubmit.attach(gpuVm, &gRing);
  if (rc != kIOReturnSuccess) {
    IOLog("POLARIS_A630_KMD: submit attach failed 0x%x\n", rc);
    return;
  }
  NativeAdrenoTimeIo tio{nullptr, gmuTimeRd32};
  (void)gTimer.attach(&tio, NativeAdrenoTimeGmu);

  gInfo.chip_id = POLARIS_A630_CHIP_ID_REV1; /* 0x06050002 Adreno 650v3 */
  uint32_t gmemBytes = CMI_A650_GMEM_BYTES;  /* 1152 KB (0x120000) */
  (void)PE_parse_boot_argn("cmi-gmem", &gmemBytes, sizeof(gmemBytes));
  gInfo.gmem_bytes = gmemBytes;
  gInfo.gmem_base = 0x0ull;                  /* A650 uche_gmem_base = 0 */
  gInfo.uche_trap_base = 0x0001fffffffff000ull;
  gInfo.va_start = GpuClientVaStart;
  gInfo.va_size = (1ull << inputBits) - GpuClientVaStart;
  gInfo.highest_bank_bit = CMI_A650_HIGHEST_BANK_BIT; /* 16 (LPDDR5) */
  gInfo.ubwc_swizzle = CMI_A650_UBWC_SWIZZLE;         /* 0x6 (LVL2|LVL3) */
  gInfo.macrotile_mode = 1; /* SM8250 LPDDR5 8-channel (cmi_miui.dts qcom,sde-macrotile-mode = <0x01>) */
  gInfo.ubwc_version = CMI_A650_UBWC_VERSION;         /* 4 (UBWC 4.0) */
  gInfo.flags = NativeAdrenoDeviceClientIova;

  OSReturn metaSt = kOSReturnSuccess;
  IOLog("POLARIS_A630_KMD: using built-in IOAcceleratorES/AGXAccelerator (iOS 26.5)\n");

  native_adreno_dram_read32 = dramRead32;
  native_adreno_dram_write32 = dramWrite32;
  {
    uint32_t ioCoh = 1; /* SM8250 A650 has ADRENO_IOCOHERENT (adreno-gpulist.h:1225, kgsl_iommu.c:1816) */
    uint32_t gpuPool = 0; /* CMI SM8250: 8GB XNU RAM, do not use Polaris fixed PA pool */
    PE_parse_boot_argn("polaris-io-coh", &ioCoh, sizeof(ioCoh));
    native_adreno_walk_coherent[0] = ioCoh ? 1u : 0u;
    native_adreno_io_coherent = ioCoh ? 1u : 0u;
    native_adreno_owned_coherent = ioCoh ? 1u : 0u;
    if (gpuPool != 0u) {
      /* Already configured */
    } else {
      /* SM8250 8GB LPDDR5: 0x1FC000000..0x20C000000 (256 MiB) is completely free above XNU 4032 MiB */
      if (native_adreno_pool_add(0xC0000000ULL, 1008ULL << 20) == kIOReturnSuccess) {
        gpuPool = 1008u;
      }
    }
    IOLog("CMI_A650_KMD: chip=0x%08x gmem=0x%x hbb=%u ubwc=%u io_coh=%u gpu_pool=%u\n",
          gInfo.chip_id, gInfo.gmem_bytes, gInfo.highest_bank_bit, gInfo.ubwc_version,
          native_adreno_io_coherent, gpuPool);
  }
  rc = native_adreno_publish(gpuVm, &gSubmit, &gRing, &rclk, &gTimer, &gInfo, inputBits, outputBits);
  IOLog("POLARIS_A630_KMD: native_adreno_publish -> 0x%x (rptr=%u wptr=%u rbbm=0x%x tmode=%u)\n",
        rc, polaris_a630::rd32(gGpu, 0x0806u * 4u), polaris_a630::rd32(gGpu, 0x0807u * 4u),
        polaris_a630::rd32(gGpu, 0x0210u * 4u), gSubmit.tableMode());

  if (metaSt == kOSReturnSuccess && rc == kIOReturnSuccess) {
    IOService *accel = native_adreno_accelerator_allocate();
    if (accel && accel->init()) {
      accel->attach(IOService::getPlatform());
      accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
      accel->setProperty("IOGLESDefaultUseMetal", kOSBooleanTrue);
      accel->setProperty("IOGLESMetalBundleName", "AppleMetalGLRenderer");
      accel->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
      accel->setProperty("IOGLBundleName", "AppleMetalGLRenderer");
      accel->setProperty("IOClass", "AGXAccelerator");
      accel->setProperty("NativeSandboxGrantProcess", "backboardd,SpringBoard,SBRendererService,iconservicesagent,Preferences,Spotlight,PosterBoard,chronod,CollectionsPoste,PhotosPosterPro,KaleidoscopePos,RhizomePoster,Unity2025Poster,WeatherPoster,PridePoster,assetsd,MobileNotes,mediaserverd,mediaplaybackd,WidgetRenderer_D,MobileSlideShow,RecentsAvocado,com.apple.WebKi");
      accel->setProperty("NativeSandboxGrantEntitlement", "com.apple.security.ts.opengl-or-metal,com.apple.posterkit.provider");
      polaris_gpu_wait_idle_hook = polarisGpuWaitIdle;
      if (!polaris_dpu::enabled() && polarisFbGpuEnabled()) polaris_gop_gpu_offer_hook = polarisGopGpuOffer;
      else if (polarisFbGpuEnabled()) polaris_gop_gpu_offer_hook = polarisGopGpuOffer;
      
      accel->registerService();
      IOLog("POLARIS_A630_KMD: AGXAccelerator registered!\n"); cmi_dump_klog("/private/var/local/a650_klog.txt");
      thread_t diagTh = nullptr;
      if (polaris_dpu::enabled() && !polaris_dpu::gReady && !polaris_dpu::gInitErr) {
        polaris_dpu::init();
        if (polaris_dpu::gReady && polaris_dpu::mode() == 3U) {
          polaris_dpu_scanout_hook = polaris_dpu::presentMode3;
          polaris_dpu_has_sid_hook = polaris_dpu::hasCachedSid;
          polaris_dpu_vsync_rem_us_hook = polarisDpuVsyncRemUs;
          polaris_gop_gpu_offer_hook = nullptr;
        } else if (polaris_dpu::gReady && (polaris_dpu::mode() == 1U || polaris_dpu::mode() == 4U)) {
          polaris_dpu_scanout_hook = polaris_dpu::present;
          polaris_dpu_has_sid_hook = nullptr;
          polaris_dpu_mode1_has_sid_hook = polaris_dpu::hasMode1Sid;
          polaris_dpu_restore_console_hook = polarisDpuRestoreConsole;
          polaris_dpu_vsync_rem_us_hook = polarisDpuVsyncRemUs;
          polaris_gop_gpu_offer_hook = nullptr;
        }
      }
      if (kernel_thread_start(gpuDiagThread, nullptr, &diagTh) == KERN_SUCCESS) {
        thread_deallocate(diagTh);
      }
    } else {
      IOLog("POLARIS_A630_KMD: AGXAccelerator alloc/init failed (%p)\n", accel);
    }
  }
}

} // namespace polaris_a630_kmd

extern "C" void polaris_a630_kmd_start(void) {
  polaris_a630_kmd::start();
}
