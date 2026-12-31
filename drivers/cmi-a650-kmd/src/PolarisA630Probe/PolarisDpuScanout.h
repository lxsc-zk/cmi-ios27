#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern "C" vm_offset_t phystokv(addr64_t pa);
extern "C" void clock_get_uptime(uint64_t *);
extern "C" void absolutetime_to_nanoseconds(uint64_t, uint64_t *);

namespace polaris_dpu {

static constexpr uint64_t kAppsSmmuPhys = 0x15000000ULL;
static constexpr uint32_t kAppsSmmuSize = 0x2000U;
static constexpr uint64_t kMdssPhys     = 0x0AE00000ULL;
static constexpr uint32_t kMdssSize     = 0x10000U;

// Verified from MIUI real-device dump (qcom,mdss_mdp@ae00000 & plane54/src_blk):
static constexpr uint32_t kCtl0FlushOff = 0x2018U;
static constexpr uint32_t kCtl0StartOff = 0x201CU;
static constexpr uint32_t kVig0AddrOff  = 0x5014U;
static constexpr uint32_t kVig0StrdOff  = 0x5024U;
static constexpr uint32_t kVig0FmtOff   = 0x5030U;
static constexpr uint32_t kSplashBase   = 0x9c000000U;
static constexpr uint32_t kSplashPages  = (24U * 1024U * 1024U) / 4096U; // 24 MiB

// 4 slots x 16 MiB starting at 0x80000000 (MIUI mdp_ns domain base)
static constexpr uint32_t kNumSlots     = 4U;
static constexpr uint32_t kSlotIovaBase = 0x80000000U;
static constexpr uint32_t kSlotBytes    = 12U * 1024U * 1024U; // 12 MiB for 1080x2340x4
static constexpr uint32_t kL3SlotsCount = 24U;                 // 4 slots x 12 MiB = 24 L3 tables
static constexpr uint32_t kL3SplashCnt  = 6U;                  // 12 MiB splash = 6 L3 tables
static constexpr uint32_t kTotalPtPages = 1U + 1U + kL3SlotsCount + kL3SplashCnt; // 46 pages

struct Slot {
  uint32_t sid;
  uint32_t iova;
  uint64_t used;
};

static bool gReady = false;
static vm_offset_t gSmmu = 0;
static vm_offset_t gCb = 0;
static vm_offset_t gMdss = 0;
static vm_offset_t gIntf1 = 0;
static uint32_t gBank = 0;
static IOBufferMemoryDescriptor *gPtMd = nullptr;
static uint64_t gPtPa = 0;
static uint64_t *gPtVa = nullptr; // [0]=L1, [1]=L2, [2..33]=slots L3, [34..45]=splash L3
static Slot gSlots[kNumSlots] = {};
static int gShownSlot = -1, gPrevSlot = -1;
static uint64_t gClock = 0;
static uint32_t gFlips = 0, gMaps = 0, gFails = 0, gInitErr = 0, gOrigFmt = 0;
static uint32_t gStagedIova = 0;
static uint64_t gLastPa0 = 0; static uint32_t gLastPx0 = 0;
static constexpr uint32_t kSplashBuf0 = 0x9c000000U;
static constexpr uint32_t kSplashBuf1 = 0x9cc00000U; // +12 MiB inside 35 MiB SM8250 cont_splash_region
static IOMemoryDescriptor *gSplashMd[2] = {nullptr, nullptr};
static IOMemoryMap *gSplashMap[2] = {nullptr, nullptr};
static uint8_t *gSplashVa[2] = {nullptr, nullptr};
static uint32_t gSplashNext = 0;

static inline uint32_t rd32(vm_offset_t base, uint32_t off) {
  return *reinterpret_cast<volatile uint32_t *>(base + off);
}
static inline void wr32(vm_offset_t base, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t *>(base + off) = v;
}
static inline void tlbFlushAll() {
  if (!gCb) return;
  __asm__ volatile("dsb sy" ::: "memory");
  wr32(gCb, 0x618U, 0U);
  wr32(gCb, 0x7f0U, 0xFFFFFFFFU);
  __asm__ volatile("dsb sy" ::: "memory");
  for (int i = 0; i < 10000; ++i) {
    if ((rd32(gCb, 0x7f4U) & 1U) == 0U) break;
  }
}

static unsigned mode() {
  unsigned en = 1; /* SM8250 Mode 1 True Zero-Copy via APPS SMMU (fallback: dpu-scanout=3) */
  PE_parse_boot_argn("dpu-scanout", &en, sizeof(en));
  return en;
}
static bool enabled() { return mode() >= 1U; }

static void init() {
  if (!enabled() || gReady) return;
  gMdss = ml_io_map(kMdssPhys, kMdssSize);
  if (!gMdss) { gInitErr = 1; return; }
  gIntf1 = ml_io_map(0x0AE6B000ULL, 0x1000U);
  if (gIntf1) wr32(gIntf1, 0xA88U, 0x0018005BU); /* 90Hz TEAR_SYNC_CFG */
  uint32_t curAddr = rd32(gMdss, kVig0AddrOff);
  uint32_t curStrd = rd32(gMdss, kVig0StrdOff);
  uint32_t curFmt  = rd32(gMdss, kVig0FmtOff);
  IOLog("POLARIS_DPU_PROBE: vig0 addr=0x%x stride=0x%x fmt=0x%x\n", curAddr, curStrd, curFmt);
  if (curAddr != kSplashBase) { gInitErr = 2; return; }

  if (mode() == 3U) {
    const uint32_t pas[2] = {kSplashBuf0, kSplashBuf1};
    for (int i = 0; i < 2; ++i) {
      gSplashMd[i] = IOMemoryDescriptor::withPhysicalAddress(pas[i], kSlotBytes, kIODirectionInOut);
      if (!gSplashMd[i]) { gInitErr = 10 + i; return; }
      gSplashMap[i] = gSplashMd[i]->map(kIOMapWriteCombineCache);
      if (!gSplashMap[i]) { gInitErr = 12 + i; return; }
      gSplashVa[i] = reinterpret_cast<uint8_t *>(gSplashMap[i]->getVirtualAddress());
    }
    gSplashNext = 1; // buf0 is currently on-screen (0x9d400000), first copy goes to buf1
    gStagedIova = kSplashBuf0;
    gReady = true;
    IOLog("POLARIS_DPU_INIT: mode=3 zero-SMMU double-buffered splash (0x%x / 0x%x) OK\n", kSplashBuf0, kSplashBuf1);
    return;
  }

  gSmmu = ml_io_map(kAppsSmmuPhys, kAppsSmmuSize);
  if (!gSmmu) { gInitErr = 3; return; }

  uint32_t idr0 = rd32(gSmmu, 0x20U);
  uint32_t idr1 = rd32(gSmmu, 0x24U);
  uint32_t nsmr = idr0 & 0xffU;
  if (nsmr > 128U) nsmr = 128U;
  uint32_t banks = idr1 & 0xffU;
  uint32_t pages = 1U << (((idr1 >> 28) & 7U) + 1U);
  uint32_t pgShift = (idr1 & (1U << 31)) ? 16U : 12U;

  int freeBank = -1;
  for (int b = static_cast<int>(banks) - 2; b >= 0; --b) {
    bool used = false;
    for (uint32_t i = 0; i < nsmr; ++i) {
      uint32_t smr = rd32(gSmmu, 0x800U + 4U * i);
      if (!(smr & 0x80000000U)) continue;
      uint32_t s2cr = rd32(gSmmu, 0xc00U + 4U * i);
      if (((s2cr >> 16) & 3U) == 0U && (s2cr & 0xffU) == static_cast<uint32_t>(b)) {
        used = true;
        break;
      }
    }
    if (used) continue;
    vm_offset_t cbTest = ml_io_map(kAppsSmmuPhys + (static_cast<uint64_t>(pages + static_cast<uint32_t>(b)) << pgShift), 0x1000U);
    if (cbTest && (rd32(cbTest, 0x00U) & 1U) == 0U) { freeBank = b; gCb = cbTest; break; }
  }
  if (freeBank < 0 || !gCb) { gInitErr = 4; return; }
  gBank = static_cast<uint32_t>(freeBank);

  // Find or reuse SM8250 MDP SMR slot for SID 0x820 (mask 0x402, live-probed smr[4]=0x84020820)
  int smrIdx[2] = {-1, -1};
  const uint32_t sids[1] = {0x820U};
  for (uint32_t i = 0; i < nsmr; ++i) {
    uint32_t smr = rd32(gSmmu, 0x800U + 4U * i);
    if ((smr & 0x80000000U) && (((smr ^ sids[0]) & 0x7fffU & ~((smr >> 16) & 0x7fffU)) == 0U)) {
      smrIdx[0] = static_cast<int>(i);
      break;
    }
  }
  if (smrIdx[0] < 0) {
    for (uint32_t i = 0; i < nsmr; ++i) {
      if ((rd32(gSmmu, 0x800U + 4U * i) & 0x80000000U) == 0U) { smrIdx[0] = static_cast<int>(i); break; }
    }
  }
  if (smrIdx[0] < 0) { gInitErr = 5; return; }
  if (mode() == 2U) {
    IOLog("POLARIS_DPU_PROBE2: idr0=0x%x idr1=0x%x scr0=0x%x freeBank=%d smr=(%d,%d)\n",
          idr0, idr1, rd32(gSmmu, 0x00U), freeBank, smrIdx[0], smrIdx[1]);
    for (uint32_t i = 0; i < nsmr; ++i) {
      uint32_t smr = rd32(gSmmu, 0x800U + 4U * i);
      if (smr & 0x80000000U) {
        IOLog("POLARIS_DPU_SMR[%u]: smr=0x%x s2cr=0x%x\n", i, smr, rd32(gSmmu, 0xc00U + 4U * i));
      }
    }
    return;
  }

  gPtMd = IOBufferMemoryDescriptor::withOptions(
      kIODirectionInOut, kTotalPtPages * 4096ULL, 4096ULL);
  if (!gPtMd || gPtMd->prepare(kIODirectionInOut) != kIOReturnSuccess) { gInitErr = 6; return; }
  auto pagePa = [](uint32_t idx) -> uint64_t {
    IOByteCount segLen = 0;
    return gPtMd->getPhysicalSegment(static_cast<IOByteCount>(idx) * 4096ULL, &segLen, kIOMemoryMapperNone);
  };
  gPtPa = pagePa(0);
  gPtVa = reinterpret_cast<uint64_t *>(gPtMd->getBytesNoCopy());
  if (!gPtPa || !gPtVa) { gInitErr = 7; return; }
  memset(gPtVa, 0, kTotalPtPages * 4096ULL);

  // L1[2] covers 0x80000000..0xBFFFFFFF -> L2 page (page 1)
  uint64_t l2Pa = pagePa(1);
  if (!l2Pa) { gInitErr = 8; return; }
  gPtVa[2] = (l2Pa & ~0xFFFULL) | 0x3ULL;
  uint64_t *l2 = gPtVa + 512;

  // Link 32 L3 pages for 0x80000000..0x83ffffff (slots 0..3)
  for (uint32_t i = 0; i < kL3SlotsCount; ++i) {
    uint64_t l3Pa = pagePa(2U + i);
    if (!l3Pa) { gInitErr = 8; return; }
    l2[i] = (l3Pa & ~0xFFFULL) | 0x3ULL;
  }

  // Link 12 L3 pages for 0x9d400000..0x9ebfffff (L2 indices 234..245) and identity-map splash
  for (uint32_t i = 0; i < kL3SplashCnt; ++i) {
    uint64_t l3Pa = pagePa(2U + kL3SlotsCount + i);
    if (!l3Pa) { gInitErr = 8; return; }
    l2[224U + i] = (l3Pa & ~0xFFFULL) | 0x3ULL; /* SM8250 0x9c000000 = (0x9c000000-0x80000000)>>21 = 224 */
    uint64_t *l3 = gPtVa + (2U + kL3SlotsCount + i) * 512U;
    for (uint32_t p = 0; p < 512U; ++p) {
      uint64_t pa = static_cast<uint64_t>(kSplashBase) + (i * 512ULL + p) * 4096ULL;
      l3[p] = (pa & ~0xFFFULL) | 0x747ULL;
    }
  }
  for (uintptr_t a = reinterpret_cast<uintptr_t>(gPtVa), e = a + kTotalPtPages * 4096U; a < e; a += 64U) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory"); __asm__ volatile("dsb sy" ::: "memory");

  // Program Context Bank (matching PolarisUsbXdci on apps_smmu)
  wr32(gCb, 0x00U, 0U);
  wr32(gCb, 0x58U, 0xFFFFFFFFU);
  wr32(gSmmu, 0x1800U + 4U * gBank, 1U);
  wr32(gSmmu, 0x1000U + 4U * gBank, (1U << 16) | (0xfU << 12) | (3U << 8));
  wr32(gCb, 0x10U, 2U | (7U << 15));
  wr32(gCb, 0x30U, 25U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23));
  wr32(gCb, 0x20U, static_cast<uint32_t>(gPtPa & 0xFFFFFFFFULL));
  wr32(gCb, 0x24U, static_cast<uint32_t>(gPtPa >> 32));
  wr32(gCb, 0x28U, 0U);
  wr32(gCb, 0x2cU, 0U);
  wr32(gCb, 0x38U, 0x0000ff44U);
  wr32(gCb, 0x3cU, 0U);
  tlbFlushAll();
  // Enable Stage 1 MMU (M|TRE|AFE|ASIDPNE, no CFCFG stall)
  wr32(gCb, 0x00U, 1U | (1U << 1) | (1U << 2) | (1U << 12));
  __asm__ volatile("dsb sy" ::: "memory");

  // Attach SM8250 MDP stream 0x820 (mask 0x402)
  wr32(gSmmu, 0xc00U + 4U * static_cast<uint32_t>(smrIdx[0]), gBank & 0xFFU);
  __asm__ volatile("dsb sy" ::: "memory");
  wr32(gSmmu, 0x800U + 4U * static_cast<uint32_t>(smrIdx[0]), 0x80000000U | (0x402U << 16) | sids[0]);
  __asm__ volatile("dsb sy" ::: "memory");

  for (uint32_t i = 0; i < kNumSlots; ++i) {
    gSlots[i] = {0U, kSlotIovaBase + i * kSlotBytes, 0ULL};
  }
  __asm__ volatile("dmb ishst" ::: "memory");
  gReady = true;
  IOLog("POLARIS_DPU_INIT: bank=%u smr=(%d,%d) fsr=0x%x sctlr=0x%x\n",
        gBank, smrIdx[0], smrIdx[1], rd32(gCb, 0x58U), rd32(gCb, 0x00U));
}

static inline void fastStreamCopy64(uint8_t *dst, const uint8_t *src, size_t len) {
  size_t n64 = len & ~63ULL;
  const uint8_t *end = src + n64;
  while (src < end) {
    uint64_t a, b, c, d, e, f, g, h;
    __asm__ volatile(
      "prfm pldl1strm, [%[s], #256]\n"
      "ldp %[a], %[b], [%[s], #0]\n"
      "ldp %[c], %[d], [%[s], #16]\n"
      "ldp %[e], %[f], [%[s], #32]\n"
      "ldp %[g], %[h], [%[s], #48]\n"
      "stnp %[a], %[b], [%[d0], #0]\n"
      "stnp %[c], %[d], [%[d0], #16]\n"
      "stnp %[e], %[f], [%[d0], #32]\n"
      "stnp %[g], %[h], [%[d0], #48]\n"
      : [a]"=&r"(a), [b]"=&r"(b), [c]"=&r"(c), [d]"=&r"(d),
        [e]"=&r"(e), [f]"=&r"(f), [g]"=&r"(g), [h]"=&r"(h)
      : [s]"r"(src), [d0]"r"(dst)
      : "memory");
    src += 64;
    dst += 64;
  }
  if (len > n64) memcpy(dst, src, len - n64);
}

// Tiny zero-overhead 5x7 bitmap FPS HUD drawn directly into off-screen splash buffer (<5us)
static inline void drawFpsHud(uint8_t *dst, uint32_t bpr, uint32_t fps, uint32_t copyUs) {
  static int sHudEn = -1;
  if (sHudEn < 0) {
    unsigned v = 0;
    PE_parse_boot_argn("polaris-fps", &v, sizeof(v));
    sHudEn = v ? 1 : 0;
  }
  if (!sHudEn) return;
  // Compact 5x7 glyphs for: 0..9, space, F, P, S, ., m
  static const uint8_t kFont[16][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 0
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // 1
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, // 2
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, // 3
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 4
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // 5
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, // 6
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // 7
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // 8
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // 9
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // 10: space
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // 11: F
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // 12: P
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // 13: S
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}, // 14: .
    {0x00,0x00,0x1A,0x15,0x15,0x15,0x15}, // 15: m
  };
  if (fps > 99U) fps = 99U;
  uint32_t c10 = copyUs / 100U; // tenths of ms
  if (c10 > 99U) c10 = 99U;
  uint8_t msg[11] = {
    static_cast<uint8_t>(fps >= 10U ? (fps / 10U) : 10U),
    static_cast<uint8_t>(fps % 10U),
    10U, 11U, 12U, 13U, 10U,
    static_cast<uint8_t>(c10 / 10U),
    14U,
    static_cast<uint8_t>(c10 % 10U),
    15U
  };
  // Centered in top status bar (between clock and Wi-Fi/battery)
  const uint32_t ox = 432U, oy = 18U, sc = 3U;
  const uint32_t padX = 10U, padY = 6U;
  const uint32_t boxW = 11U * 6U * sc + padX * 2U;
  const uint32_t boxH = 7U * sc + padY * 2U;
  // Color in BGRA8888 (AARRGGBB in little-endian uint32): green >=50, yellow 30..49, red <30
  const uint32_t fg = (fps >= 50U) ? 0xFF34E058U : ((fps >= 30U) ? 0xFFFFD60AU : 0xFFFF453AU);
  const uint32_t bg = 0xFF141418U;
  for (uint32_t y = 0; y < boxH; ++y) {
    uint32_t *row = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(oy + y) * bpr) + ox;
    for (uint32_t x = 0; x < boxW; ++x) row[x] = bg;
  }
  for (uint32_t ci = 0; ci < 11U; ++ci) {
    const uint8_t *g = kFont[msg[ci]];
    uint32_t gx = ox + padX + ci * 6U * sc;
    for (uint32_t r = 0; r < 7U; ++r) {
      uint8_t bits = g[r];
      if (!bits) continue;
      for (uint32_t c = 0; c < 5U; ++c) {
        if (!(bits & (0x10U >> c))) continue;
        for (uint32_t sy = 0; sy < sc; ++sy) {
          uint32_t *row = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(oy + padY + r * sc + sy) * bpr) + gx + c * sc;
          for (uint32_t sx = 0; sx < sc; ++sx) row[sx] = fg;
        }
      }
    }
  }
}

// Cache physical ranges for up to 4 swapchain surfaces so steady-state flips do 0 getPhysicalSegment() calls
struct SplashRangeCache {
  uint32_t sid;
  uint32_t nr;
  uint64_t tag;
  IOAddressRange ranges[3072];
};
static SplashRangeCache gRangeCache[4] = {};
static uint32_t gRangeCacheNext = 0;

static int hasCachedSid(uint32_t sid, uint64_t tag) {
  if (!gReady || mode() != 3U || !sid || !tag) return 0;
  for (uint32_t i = 0; i < 4U; ++i) {
    if (gRangeCache[i].sid == sid && gRangeCache[i].tag == tag && gRangeCache[i].nr > 0U) return 1;
  }
  return 0;
}

static int presentMode3(const IOAddressRange *ranges, uint32_t nr, uint32_t sid, uint32_t bpr, uint32_t w, uint32_t h) {
  if (!gReady || w != 1080U || h < 1920U || bpr < w * 4U || mode() != 3U) return -1;
  SplashRangeCache *rc = nullptr;
  if (!ranges || !nr) {
    for (uint32_t i = 0; i < 4U; ++i) {
      if (gRangeCache[i].sid == sid && sid != 0U && gRangeCache[i].nr > 0U) {
        rc = &gRangeCache[i];
        break;
      }
    }
  } else {
    for (uint32_t i = 0; i < 4U; ++i) {
      if (gRangeCache[i].sid == sid && sid != 0U) {
        rc = &gRangeCache[i];
        rc->nr = nr;
        rc->tag = ranges[0].address;
        memcpy(rc->ranges, ranges, nr * sizeof(IOAddressRange));
        break;
      }
    }
  }
  if (!rc) {
    if (!ranges || !nr || nr > 3072U) return -1;
    rc = &gRangeCache[gRangeCacheNext & 3U];
    gRangeCacheNext++;
    rc->sid = sid;
    rc->nr = nr;
    rc->tag = ranges[0].address;
    memcpy(rc->ranges, ranges, nr * sizeof(IOAddressRange));
  }
  const uint32_t bufIdx = gSplashNext & 1U;
  const uint32_t bufPa = bufIdx ? kSplashBuf1 : kSplashBuf0;
  uint8_t *dst = gSplashVa[bufIdx];
  if (!dst) return -1;
  uint64_t t0 = 0, t1 = 0, t2 = 0, ns0 = 0, ns1 = 0, ns2 = 0;
  clock_get_uptime(&t0);
  uint32_t fw = 0;
  for (; fw < 25U; ++fw) {
    bool fl = (rd32(gMdss, kCtl0FlushOff) & 0x1U) != 0U;
    uint32_t active = rd32(gMdss, 0x50a4U);
    if (!fl && active != bufPa) break;
    IOSleep(1);
  }
  clock_get_uptime(&t1);
  // Read from Normal Write-Back Cached phystokv(pa) (~15+ GB/s) -> Write-Combine splash buffer via 64B stnp
  const size_t totalBytes = static_cast<size_t>(bpr) * h;
  size_t copied = 0;
  for (uint32_t r = 0; r < rc->nr && copied < totalBytes; ++r) {
    uint64_t pa = rc->ranges[r].address;
    size_t len = static_cast<size_t>(rc->ranges[r].length);
    if (copied + len > totalBytes) len = totalBytes - copied;
    vm_offset_t kv = (pa >= 0x80000000ULL && pa < 0x300000000ULL) ? phystokv(pa) : 0;
    if (!kv) return -1;
    fastStreamCopy64(dst + copied, reinterpret_cast<const uint8_t *>(kv), len);
    copied += len;
  }
  {
    uint64_t tCopyEnd = 0, nsCopyEnd = 0, nsCopyStart = 0;
    clock_get_uptime(&tCopyEnd);
    absolutetime_to_nanoseconds(t1, &nsCopyStart);
    absolutetime_to_nanoseconds(tCopyEnd, &nsCopyEnd);
    uint32_t curCopyUs = static_cast<uint32_t>((nsCopyEnd - nsCopyStart) / 1000ULL);
    static uint64_t sPrevFlipNs = 0;
    static uint32_t sDtRing[4] = {11111U, 11111U, 11111U, 11111U};
    static uint32_t sDtIdx = 0, sDtCnt = 0, sDispFps = 90U, sDispCopyUs = 0;
    if (sPrevFlipNs && nsCopyEnd > sPrevFlipNs) {
      uint64_t dtUs = (nsCopyEnd - sPrevFlipNs) / 1000ULL;
      if (dtUs >= 250000ULL) {
        sDtCnt = 0; sDtIdx = 0;
      } else if (dtUs >= 4000ULL) {
        sDtRing[sDtIdx & 3U] = static_cast<uint32_t>(dtUs);
        ++sDtIdx;
        if (sDtCnt < 4U) ++sDtCnt;
        uint64_t sum = 0;
        for (uint32_t i = 0; i < sDtCnt; ++i) sum += sDtRing[i];
        uint32_t f = static_cast<uint32_t>((1000000ULL * sDtCnt + sum / 2ULL) / sum);
        if (f > 90U) f = 90U;
        if (f < 1U) f = 1U;
        sDispFps = f;
      }
    }
    sPrevFlipNs = nsCopyEnd;
    sDispCopyUs = sDispCopyUs ? ((sDispCopyUs * 3U + curCopyUs) / 4U) : curCopyUs;
    drawFpsHud(dst, bpr, sDispFps, sDispCopyUs);
  }
  __asm__ volatile("dsb sy" ::: "memory");
  gStagedIova = bufPa;
  wr32(gMdss, kVig0AddrOff, bufPa);
  wr32(gMdss, kVig0StrdOff, bpr);
  if (gFlips == 0) { gOrigFmt = rd32(gMdss, kVig0FmtOff); wr32(gMdss, kVig0FmtOff, 0x000237ffU); }
  __asm__ volatile("dsb sy" ::: "memory");
  wr32(gMdss, kCtl0FlushOff, 0x1U);
  __asm__ volatile("dsb sy" ::: "memory");
  clock_get_uptime(&t2);
  gSplashNext ^= 1U;
  ++gFlips;
  absolutetime_to_nanoseconds(t0, &ns0);
  absolutetime_to_nanoseconds(t1, &ns1);
  absolutetime_to_nanoseconds(t2, &ns2);
  static uint64_t sSumCopyUs = 0, sSumFwUs = 0, sLastNs = 0, sSumDtUs = 0;
  static uint32_t sCnt = 0;
  sSumFwUs += (ns1 - ns0) / 1000ULL;
  sSumCopyUs += (ns2 - ns1) / 1000ULL;
  if (sLastNs && ns2 > sLastNs && (ns2 - sLastNs) < 500000000ULL) sSumDtUs += (ns2 - sLastNs) / 1000ULL;
  sLastNs = ns2;
  ++sCnt;
  if (sCnt >= 120U) {
    IOLog("POLARIS_DPU3_STAT: flips=%u avg_copy_us=%llu avg_fw_us=%llu avg_dt_us=%llu sid=0x%x\n",
          gFlips, (unsigned long long)(sSumCopyUs / sCnt), (unsigned long long)(sSumFwUs / sCnt),
          (unsigned long long)(sSumDtUs / sCnt), sid);
    sSumCopyUs = 0; sSumFwUs = 0; sSumDtUs = 0; sCnt = 0;
  }
  return 0;
}

static int hasMode1Sid(uint32_t sid) {
  if (!gReady || !sid) return 0;
  for (uint32_t i = 0; i < kNumSlots; ++i) {
    if (gSlots[i].sid == sid) return 1;
  }
  return 0;
}

static int present(const IOAddressRange *ranges, uint32_t nr, uint32_t sid, uint32_t bpr, uint32_t w, uint32_t h) {
  if (!gReady || w != 1080U || h < 1920U || bpr < w * 4U) return -1;
  if (mode() == 3U) {
    const uint32_t bufIdx = gSplashNext & 1U;
    const uint32_t bufPa = bufIdx ? kSplashBuf1 : kSplashBuf0;
    uint8_t *dst = gSplashVa[bufIdx];
    if (!dst) return -1;
    // Wait only if previous flip to the OTHER buffer has not latched yet (so bufIdx is 100% off-screen)
    uint32_t fw = 0;
    for (; fw < 25U; ++fw) {
      bool fl = (rd32(gMdss, kCtl0FlushOff) & 0x1U) != 0U;
      uint32_t active = rd32(gMdss, 0x50a4U);
      if (!fl && active != bufPa) break;
      IOSleep(1);
    }
    // Fast streaming copy from cached DRAM ranges -> Write-Combine off-screen splash buffer
    const uint64_t totalBytes = static_cast<uint64_t>(bpr) * h;
    uint64_t copied = 0;
    for (uint32_t r = 0; r < nr && copied < totalBytes; ++r) {
      uint64_t pa = ranges[r].address;
      uint64_t len = ranges[r].length;
      if (copied + len > totalBytes) len = totalBytes - copied;
      vm_offset_t kv = (pa >= 0x80000000ULL && pa < 0x300000000ULL) ? phystokv(pa) : 0;
      if (!kv) return -1;
      memcpy(dst + copied, reinterpret_cast<const void *>(kv), static_cast<size_t>(len));
      copied += len;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    gStagedIova = bufPa;
    wr32(gMdss, kVig0AddrOff, bufPa);
    wr32(gMdss, kVig0StrdOff, bpr);
    if (gFlips == 0) { gOrigFmt = rd32(gMdss, kVig0FmtOff); wr32(gMdss, kVig0FmtOff, 0x000237ffU); }
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gMdss, kCtl0FlushOff, 0x1U);
    __asm__ volatile("dsb sy" ::: "memory");
    gSplashNext ^= 1U;
    ++gFlips;
    return 0;
  }
  ++gClock;
  int slotIdx = -1;
  for (uint32_t i = 0; i < kNumSlots; ++i) {
    if (gSlots[i].sid == sid && sid != 0U) {
      gSlots[i].used = gClock;
      slotIdx = static_cast<int>(i);
      break;
    }
  }
  if (slotIdx < 0) {
    if (!ranges || !nr) { ++gFails; return -1; }
    for (uint32_t i = 0; i < kNumSlots; ++i) {
      if (static_cast<int>(i) == gShownSlot || static_cast<int>(i) == gPrevSlot) continue;
      if (slotIdx < 0 || gSlots[i].used < gSlots[slotIdx].used) slotIdx = static_cast<int>(i);
    }
    if (slotIdx < 0) { ++gFails; return -1; }
    uint64_t *l3Base = gPtVa + (2U + static_cast<uint32_t>(slotIdx) * 6U) * 512U;
    uint32_t pageCount = 0;
    const uint32_t maxPages = 6U * 512U;
    for (uint32_t r = 0; r < nr; ++r) {
      uint64_t pa = ranges[r].address;
      uint64_t len = ranges[r].length;
      if ((pa & 0xFFFULL) || !len) { ++gFails; return -1; }
      for (uint64_t off = 0; off < len; off += 4096ULL) {
        if (pageCount >= maxPages) { ++gFails; return -1; }
        l3Base[pageCount++] = ((pa + off) & ~0xFFFULL) | 0x747ULL;
      }
    }
    for (uintptr_t a = reinterpret_cast<uintptr_t>(l3Base), e = a + 6U * 4096U; a < e; a += 64U) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory"); __asm__ volatile("dsb sy" ::: "memory");
    tlbFlushAll();
    gSlots[slotIdx].sid = sid;
    gSlots[slotIdx].used = gClock;
    gLastPa0 = ranges[0].address;
    vm_offset_t kv = (gLastPa0 >= 0x80000000ULL && gLastPa0 < 0x300000000ULL) ? phystokv(gLastPa0) : 0;
    gLastPx0 = kv ? *reinterpret_cast<volatile uint32_t *>(kv) : 0xdeadbeefU;
    ++gMaps;
  }

  uint32_t iova = gSlots[slotIdx].iova;
  if (mode() == 4U) { ++gFlips; return -1; }
  uint32_t fw = 0;
  for (; fw < 40U && (rd32(gMdss, kCtl0FlushOff) & 0x1U) != 0U; ++fw) {
    uint32_t fl = gIntf1 ? (rd32(gIntf1, 0xAB0U) & 0xFFFFU) : 0U;
    if (fl >= 2100U || fl < 80U) delay(100);
    else IOSleep(1);
  }
  /* SM8250 DSI Command Mode safe-window guard: l==2340 (VBLANK) and 40<=l<2150 are 0-wait safe;
   * only guard the ~0.8ms TE fetch-start boundary (l<40 or 2150<=l<2340) so DPU never hangs! */
  if (gIntf1) {
    for (uint32_t sw = 0; sw < 20U; ++sw) {
      uint32_t cl = rd32(gIntf1, 0xAB0U) & 0xFFFFU;
      if (cl >= 2340U || (cl >= 80U && cl < 2050U)) break;
      delay(100);
    }
  }
  gStagedIova = iova;
  wr32(gMdss, kVig0AddrOff, iova);
  wr32(gMdss, kVig0StrdOff, bpr);
  if (gFlips == 0) { gOrigFmt = rd32(gMdss, kVig0FmtOff); wr32(gMdss, kVig0FmtOff, 0x000237ffU); }
  __asm__ volatile("dsb sy" ::: "memory");
  wr32(gMdss, kCtl0FlushOff, 0x1U);
  __asm__ volatile("dsb sy" ::: "memory");
  uint32_t lw = 0;
  static int sSyncPresent = -1;
  if (sSyncPresent < 0) {
    unsigned sp = 0;
    PE_parse_boot_argn("dpu-sync-present", &sp, sizeof(sp));
    sSyncPresent = sp ? 1 : 0;
  }
  if (sSyncPresent) {
    for (; lw < 200U; ++lw) {
      bool fl = (rd32(gMdss, kCtl0FlushOff) & 0x1U) != 0U;
      uint32_t active = rd32(gMdss, 0x50a4U);
      uint32_t curL = gIntf1 ? (rd32(gIntf1, 0xAB0U) & 0xFFFFU) : 20U;
      if (!fl && active == iova && curL >= 20U && curL < 2340U) break;
      if (curL > 2200U || curL < 30U) delay(100);
      else IOSleep(1);
    }
  }

  auto readPx = [&](uint32_t py, uint32_t px) -> uint32_t {
    if (!nr) return 0xdeadbeefU;
    uint64_t targetOff = (static_cast<uint64_t>(py) * bpr) + (px * 4U);
    uint64_t curOff = 0;
    for (uint32_t r = 0; r < nr; ++r) {
      if (targetOff < curOff + ranges[r].length) {
        uint64_t _pa = ranges[r].address + (targetOff - curOff);
        vm_offset_t kv = (_pa >= 0x80000000ULL && _pa < 0x300000000ULL) ? phystokv(_pa) : 0;
        return kv ? *reinterpret_cast<volatile uint32_t *>(kv) : 0xdeadbeefU;
      }
      curOff += ranges[r].length;
    }
    return 0xdeadbeefU;
  };

  gPrevSlot = gShownSlot;
  gShownSlot = slotIdx;
  ++gFlips;
  static uint64_t sLastNs = 0;
  static uint32_t sBurst = 0;
  uint64_t nowAbs = 0, nowNs = 0;
  clock_get_uptime(&nowAbs);
  absolutetime_to_nanoseconds(nowAbs, &nowNs);
  uint64_t dtMs = sLastNs ? (nowNs - sLastNs) / 1000000ULL : 0ULL;
  sLastNs = nowNs;
  if (dtMs > 250ULL) sBurst = 20U;
  uint32_t px1 = readPx(h / 4U, w / 2U);
  uint32_t px2 = readPx(h / 2U, w / 2U);
  uint32_t px3 = readPx((h * 3U) / 4U, w / 2U);
  static uint32_t sBlackFrames = 0;
  bool isBlack = ((px1 & 0x00FFFFFFU) == 0U && (px2 & 0x00FFFFFFU) == 0U && (px3 & 0x00FFFFFFU) == 0U);
  if (isBlack) {
    ++sBlackFrames;
    if (sBlackFrames <= 32U || (sBlackFrames % 30U) == 0U) {
      IOLog("POLARIS_BLACK_FRAME: cnt=%u flips=%u dt_ms=%llu sid=0x%x cur=0x%x px=(%08x,%08x,%08x)\n",
            sBlackFrames, gFlips, (unsigned long long)dtMs, sid, rd32(gMdss, 0x50a4U), px1, px2, px3);
    }
  }
  if (sBurst > 0U || (gFlips % 120U) == 0U) {
    if (sBurst > 0U) --sBurst;
    uint32_t iFrame = gIntf1 ? rd32(gIntf1, 0x8ACU) : 0U;
    uint32_t iLine  = gIntf1 ? (rd32(gIntf1, 0xAB0U) & 0xFFFFU) : 0U;
    uint32_t iUf    = gIntf1 ? rd32(gIntf1, 0x86CU) : 0U;
    IOLog("POLARIS_DPU_FLIP: flips=%u dt_ms=%llu sid=0x%x slot=%d cur=0x%x fw=%u lw=%u blk=%u intf=(f=%u,l=%u,uf=%u) px=(%08x,%08x,%08x)\n",
          gFlips, (unsigned long long)dtMs, sid, slotIdx, rd32(gMdss, 0x50a4U), fw, lw, sBlackFrames, iFrame, iLine, iUf, px1, px2, px3);
  }
  return 0;
}

static uint32_t vsyncRemUs() {
  if (!gIntf1) return 11111U;
  uint32_t line = rd32(gIntf1, 0xAB0U) & 0xFFFFU; /* SM8250 INTF_1 + 0x2B0 TEAR_LINE_COUNT */
  static uint32_t gTotalLines = 2340U;
  if (line > gTotalLines && line < 2800U) gTotalLines = line;
  uint32_t rem = (line < gTotalLines)
      ? static_cast<uint32_t>(((uint64_t)(gTotalLines - line) * 11111ULL) / gTotalLines)
      : 0U;
  uint32_t next = rem + 300U;
  if (next < 1500U) next += 11111U;
  return next;
}

inline void getFrameLine(uint32_t *outFrame, uint32_t *outLine) {
  if (outFrame) *outFrame = gIntf1 ? rd32(gIntf1, 0x8ACU) : 0U;
  if (outLine) *outLine = gIntf1 ? (rd32(gIntf1, 0xAB0U) & 0xFFFFU) : 0U;
}

inline bool flushPending() {
  if (!gReady || !gMdss) return false;
  if ((rd32(gMdss, kCtl0FlushOff) & 0x1U) != 0U) return true;
  if (gStagedIova && rd32(gMdss, 0x50a4U) != gStagedIova) return true;
  return false;
}

static void waitFlushClear() {
  if (!gReady || !gMdss || mode() == 3U) return;
  uint32_t lw = 0;
  for (; lw < 200U; ++lw) {
    bool fl = (rd32(gMdss, kCtl0FlushOff) & 0x1U) != 0U;
    uint32_t active = rd32(gMdss, 0x50a4U);
    uint32_t curL = gIntf1 ? (rd32(gIntf1, 0xAB0U) & 0xFFFFU) : 20U;
    if (!fl && (!gStagedIova || (active == gStagedIova && curL >= 20U && curL < 2340U))) break;
    if (curL > 2200U || curL < 30U) delay(100);
    else IOSleep(1);
  }
  if (lw > 0U) delay(200);
}

inline void restoreConsole() {
  if (!gReady || !gMdss) return;
  gStagedIova = 0x9c000000U;
  wr32(gMdss, kVig0AddrOff, 0x9c000000U);
  wr32(gMdss, kVig0StrdOff, 1080U * 4U);
  if (gOrigFmt) wr32(gMdss, kVig0FmtOff, gOrigFmt);
  __asm__ volatile("dsb sy" ::: "memory");
  wr32(gMdss, kCtl0FlushOff, 0x1U);
  __asm__ volatile("dsb sy" ::: "memory");
}

} // namespace polaris_dpu
