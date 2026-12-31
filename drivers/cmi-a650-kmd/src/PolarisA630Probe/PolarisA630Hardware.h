extern "C" void cmi_dump_klog(const char *path);
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Mi 10 Pro (cmi / SM8250 Kona) Adreno 650v3 (0x06050002) Hardware Bring-Up.
// Written cleanly from MIUI device dumps & Lineage SM8250 KGSL/GPUCC/LLCC sources.
#ifndef POLARIS_A630_HARDWARE_H
#define POLARIS_A630_HARDWARE_H

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include "PolarisA630Board.h"
#include "PolarisA630FirmwareData.h"
#include "CmiA650ZapFirmware.h"

extern "C" {
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);
}

namespace polaris_a630 {

static constexpr uint32_t kCbcrOff = (1u << 31);
static constexpr uint32_t kGdscPowerOn = (1u << 31);
static constexpr uint32_t kGdscHwCtrl = (1u << 1);
static constexpr uint32_t kGdscSwCollapse = (1u << 0);

// SM8250 GCC (0x00100000) & GPUCC (0x03D90000)
static constexpr uint32_t kGccPllVote = 0x52000u;
static constexpr uint32_t kGccPllVoteGpuDiv = (1u << 16);
static constexpr uint32_t kGpuccGmuRcgr = 0x1120u;
static constexpr uint32_t kRcgUpdate = (1u << 0);
static constexpr uint32_t kRcgSourceMask = 0x371fu;
static constexpr uint32_t kRcgGpll0Div(uint32_t twice) { return (6u << 8) | (twice - 1u); }

// SM8250 GMU v2 register offsets relative to kgsl_gmu_reg (0x03D6A000 = GPU + 0x6A000)
static constexpr uint32_t kGmuItcm = 0x3000u;           // 0x1B400
static constexpr uint32_t kGmuDtcm = 0x7000u;           // 0x1C400 (maps GMU VA 0x10004000)
static constexpr uint32_t kGmuVersions = kGmuDtcm + 0xff8u * 4u;
static constexpr uint32_t kGmuIcacheConfig = 0x13000u;
static constexpr uint32_t kGmuDcacheConfig = 0x13004u;
static constexpr uint32_t kGmuSysBusConfig = 0x1303cu;
static constexpr uint32_t kGmuSysreset = 0x14000u;      // 0x1F800
static constexpr uint32_t kGmuBootConfig = 0x14004u;    // 0x1F801
static constexpr uint32_t kGmuFwInit = 0x14070u;        // 0x1F81C
static constexpr uint32_t kGmuCm3Cfg = 0x140b4u;
static constexpr uint32_t kGmuAoCounterL = 0x14220u;
static constexpr uint32_t kGmuPwrColInterFrame = 0x14300u;
static constexpr uint32_t kGmuRpmhCtrl = 0x143a0u;      // 0x1F8E8
static constexpr uint32_t kGmuRpmhPowerState = 0x143b0u;
static constexpr uint32_t kGmuPwrColCpMsg = 0x14400u;
static constexpr uint32_t kGmuPwrColCpResp = 0x14404u;
static constexpr uint32_t kGmuHfiStatus = 0x14600u;
static constexpr uint32_t kGmuHfiSfr = 0x14608u;
static constexpr uint32_t kGmuHfiQtblInfo = 0x14610u;
static constexpr uint32_t kGmuHfiQtblAddr = 0x14614u;
static constexpr uint32_t kGmuHfiCtrlInit = 0x14618u;
static constexpr uint32_t kGmu2HostClr = 0x14644u;      // 0x1F991
static constexpr uint32_t kGmu2HostInfo = 0x14648u;     // 0x1F992
static constexpr uint32_t kHost2GmuSet = 0x14650u;      // 0x1F994
static constexpr uint32_t kGmuRsccReq = 0x24c1cu;       // 0x23B07
static constexpr uint32_t kGmuRsccAck = 0x24c20u;       // 0x23B08
static constexpr uint32_t kGmuAhbFenceRange = 0x24c44u; // 0x23B11

// A650v3 compressed chipid for GMU SFR: (0x06050000) | (0<<12) | (2<<8) = 0x06050200
static constexpr uint32_t kGmuChipId = 0x06050200u;
static constexpr uint32_t kOobBootSlumber = 6u;

// SM8250 cmd-db & PDC (pdc_in_aop = true) & independent RSCC (0x03DE0000)
static constexpr uint32_t kCmdDbPa = 0x80860000u;
static constexpr uint32_t kCmdDbBytes = 0x20000u;
static constexpr uint32_t kCmdDbMagic = 0x0c0330dbu;
static constexpr uint32_t kCmdDbHeader = 144u;
static constexpr uint32_t kCmdDbEntry = 24u;
static constexpr uint32_t kCmdDbSlaveArc = 3u;
static constexpr uint32_t kCmdDbSlaveBcm = 5u;
static constexpr uint32_t kPdcCfgPa = 0x0b290000u;
static constexpr uint32_t kPdcBytes = 0x10000u;
static constexpr uint32_t kPdcr(uint32_t off) { return 4u * off; }

// QSMMU-v500 (0x03DA0000, 4K page size)
static constexpr uint32_t kSmmuSgfsr = 0x048u;
static constexpr uint32_t kSmmuTlbiAllNsnh = 0x068u;
static constexpr uint32_t kSmmusTlbGstatus = 0x074u;
static constexpr uint32_t kSmmuSmr(uint32_t i) { return 0x800u + 4u * i; }
static constexpr uint32_t kSmmuS2cr(uint32_t i) { return 0xc00u + 4u * i; }
static constexpr uint32_t kSmmuGr1 = 0x1000u;
static constexpr uint32_t kSmmuCbar(uint32_t n) { return 4u * n; }
static constexpr uint32_t kSmmuCba2r(uint32_t n) { return 0x800u + 4u * n; }
static constexpr uint32_t kSmmuCb(uint32_t n) { return 0x8000u + 0x1000u * n; }

// GMU v2 + CP DMA layout (0x44000 bytes contiguous):
//   0x00000..0x00fff: L1 page table
//   0x01000..0x01fff: L2_0 (covers VA 0x0000_0000..0x3FFF_FFFF)
//   0x02000..0x02fff: L3a  (covers VA 0x0000_0000..0x001F_FFFF: dummy 0x40000, HFI 0x41000..0x45fff, GMU DDR 0x144000..0x15ffff)
//   0x03000..0x03fff: L3b  (covers VA 0x0040_0000..0x005F_FFFF: dump 0x400000..0x403fff, log 0x404000)
//   0x04000..0x04fff: dummy page (VA 0x00040000)
//   0x05000..0x09fff: HFI queue table + queues (20 KB, VA 0x00041000)
//   0x0a000..0x0dfff: GMU dump buffer (16 KB, VA 0x00400000)
//   0x0e000..0x0efff: GMU log buffer (4 KB, VA 0x00404000)
//   0x0f000..0x0ffff: L2_1 (covers VA 0x4000_0000..0x7FFF_FFFF)
//   0x10000..0x10fff: L3_cp (covers VA 0x4000_0000..0x401F_FFFF: CP ring/sqe/scratch)
//   0x11000..0x18fff: CP ring (32 KB, VA 0x40000000)
//   0x19000..0x20fff: CP SQE fw (32 KB, VA 0x40010000)
//   0x21000..0x21fff: CP scratch (4 KB, VA 0x40020000)
//   0x22000..0x22fff: L3_persist (covers VA 0x6000_0000..0x601F_FFFF)
//   0x23000..0x23fff: GMU persistent DDR (4 KB, VA 0x60000000, blk[8])
//   0x24000..0x3ffff: GMU DDR prealloc (112 KB, VA 0x00144000..0x0015ffff, blk[6]+blk[7]+blk[13])
static constexpr uint32_t kGmemL1 = 0x00000u;
static constexpr uint32_t kGmemL2 = 0x01000u;
static constexpr uint32_t kGmemL3a = 0x02000u;
static constexpr uint32_t kGmemL3b = 0x03000u;
static constexpr uint32_t kGmemDummy = 0x04000u;
static constexpr uint32_t kGmemHfi = 0x05000u;
static constexpr uint32_t kGmemHfiBytes = 0x05000u;
static constexpr uint32_t kGmemDump = 0x0a000u;
static constexpr uint32_t kGmemDumpBytes = 0x04000u;
static constexpr uint32_t kGmemLog = 0x0e000u;
static constexpr uint32_t kGmemL2Hi = 0x0f000u;
static constexpr uint32_t kCpL3 = 0x10000u;
static constexpr uint32_t kCpRing = 0x11000u;
static constexpr uint32_t kCpRingBytes = 0x08000u;
static constexpr uint32_t kCpSqe = 0x19000u;
static constexpr uint32_t kCpSqeBytes = 0x08000u;
static constexpr uint32_t kCpScratch = 0x21000u;
static constexpr uint32_t kGmemL3Persist = 0x22000u;
static constexpr uint32_t kGmemPersist = 0x23000u;
static constexpr uint32_t kGmemDdr = 0x24000u;
static constexpr uint32_t kGmemDdrBytes = 0x1c000u; // 112 KB (0x00144000..0x0015ffff)
static constexpr uint32_t kGmemCache = 0x40000u;
static constexpr uint32_t kGmemCacheBytes = 0x8000u; // 32 KB (0x00004000..0x0000bfff)
static constexpr uint32_t kTotalDmaBytes = 0x48000u;

static constexpr uint32_t kVaGmuDdr = 0x00144000u;     // GMU_CACHE code (0x00144000..0x0015ffff)
static constexpr uint32_t kVaCpRing = 0x40000000u;
static constexpr uint32_t kVaCpSqe = 0x40010000u;
static constexpr uint32_t kVaCpScratch = 0x40020000u;
static constexpr uint32_t kVaGmuPersist = 0x60000000u; // GMU_NONCACHED_KERNEL (0x60000000+)
static constexpr uint32_t kVaHfi = 0x60001000u;        // 20 KB (table + 4x 4KB queues)
static constexpr uint32_t kVaDump = 0x60006000u;       // 16 KB
static constexpr uint32_t kVaLog = 0x6000a000u;        // 4 KB
static constexpr uint32_t kVaDummy = 0x6000b000u;      // 4 KB

static constexpr uint64_t kPteTable = 3ull;
static constexpr uint64_t kPtePage = (1ull << 10) | (3ull << 8) | (1ull << 2) | 3ull; // AP=00 (Priv RWX, no implicit PXN)

static constexpr uint32_t kCoreRbbmStatus = 0x0210u * 4u;
static constexpr uint32_t kCoreCpStatus1 = 0x0826u * 4u;

static uint32_t gPolarisHwcgClockCntl = 0;
static uint32_t gPolarisOsmInfo[6] = {0};
static uint32_t gPolarisLlccInfo[8] = {0};

static inline uint32_t rd32(vm_offset_t base, uint32_t off) {
  uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
  __asm__ volatile("dmb oshld" ::: "memory");
  return v;
}

static inline void wr32(vm_offset_t base, uint32_t off, uint32_t val) {
  __asm__ volatile("dmb oshst" ::: "memory");
  *reinterpret_cast<volatile uint32_t *>(base + off) = val;
  __asm__ volatile("dsb osh" ::: "memory");
}

static inline void cleanDcache(const void *addr, uint32_t len) {
  uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~63ull;
  uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
  while (p < end) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    p += 64;
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void enableBranch(vm_offset_t base, uint32_t off, const char *name) {
  uint32_t v = rd32(base, off);
  if (v & kCbcrOff) {
    wr32(base, off, v | 1u);
    for (int i = 0; i < 200; ++i) {
      v = rd32(base, off);
      if (!(v & kCbcrOff)) break;
      delay(100);
    }
  }
  if (v & kCbcrOff) {
    IOLog("CMI_A650: branch %s (0x%x) stuck off (0x%x)\n", name, off, v);
  }
}

static inline uint16_t db16(vm_offset_t db, uint32_t off) {
  uint32_t w = rd32(db, off & ~3u);
  return static_cast<uint16_t>((off & 2u) ? (w >> 16) : (w & 0xffffu));
}

static int cmddbLookup(vm_offset_t db, const char *name, uint32_t *outAddr,
                       uint16_t *outAux, unsigned maxAux) {
  if (rd32(db, 4u) != kCmdDbMagic) return -1;
  uint32_t k0 = 0, k1 = 0;
  for (unsigned i = 0; i < 8 && name[i]; ++i) {
    if (i < 4) k0 |= static_cast<uint32_t>(static_cast<uint8_t>(name[i])) << (8u * i);
    else k1 |= static_cast<uint32_t>(static_cast<uint8_t>(name[i])) << (8u * (i - 4));
  }
  for (unsigned s = 0; s < 8; ++s) {
    uint32_t sh = 8u + s * 16u;
    uint16_t slave = db16(db, sh);
    if (!slave) break;
    uint32_t entries = kCmdDbHeader + db16(db, sh + 2u);
    uint32_t auxBase = kCmdDbHeader + db16(db, sh + 4u);
    uint16_t cnt = db16(db, sh + 6u);
    for (unsigned e = 0; e < cnt; ++e) {
      uint32_t eo = entries + e * kCmdDbEntry;
      if (rd32(db, eo) == k0 && rd32(db, eo + 4u) == k1) {
        if (outAddr) *outAddr = rd32(db, eo + 16u);
        uint16_t len = db16(db, eo + 20u);
        uint16_t aoff = db16(db, eo + 22u);
        if (outAux && maxAux) {
          unsigned n = len / 2u;
          if (n > maxAux) n = maxAux;
          for (unsigned j = 0; j < maxAux; ++j) outAux[j] = 0;
          for (unsigned j = 0; j < n; ++j) {
            outAux[j] = db16(db, auxBase + aoff + j * 2u);
          }
        }
        return static_cast<int>(slave);
      }
    }
  }
  return -1;
}

static bool initRpmhA650(vm_offset_t gmu, vm_offset_t rscc) {
  // A650 RSCC (independent base 0x03DE0000) uCode from Lineage adreno_a6xx_gmu.c
  static const uint32_t a650RscSeq[5] = {
      0xEAAAE5A0u, 0xE1A1EBABu, 0xA2E0A581u, 0xECAC82E2u, 0x0020EDADu};
  vm_offset_t pdcCfg = ml_io_map(kPdcCfgPa, kPdcBytes);
  if (!pdcCfg) {
    IOLog("CMI_A650: PDC cfg map failed\n");
    return false;
  }

  wr32(rscc, 0x0004u * 4u, 1u << 24); // A6XX_GPU_RSCC_RSC_STATUS0_DRV0
  wr32(rscc, 0x000bu * 4u, 1u);       // A6XX_RSCC_PDC_SLAVE_ID_DRV0
  for (uint32_t i = 0; i < 3; ++i) {
    wr32(rscc, (0x000eu + i * 2u) * 4u, (i == 2) ? 0x80000000u : 0u);
    wr32(rscc, (0x000du + i * 2u) * 4u, 0u);
  }
  wr32(rscc, 0x0100u * 4u, 0u);       // A6XX_RSCC_OVERRIDE_START_ADDR
  wr32(rscc, 0x0008u * 4u, 0x4520u);  // A6XX_RSCC_PDC_SEQ_START_ADDR
  wr32(rscc, 0x0009u * 4u, 0x4510u);  // A6XX_RSCC_PDC_MATCH_VALUE_LO
  wr32(rscc, 0x000au * 4u, 0x4514u);  // A6XX_RSCC_PDC_MATCH_VALUE_HI
  for (uint32_t i = 0; i < 5; ++i) wr32(rscc, (0x0180u + i) * 4u, a650RscSeq[i]);

  // SM8250 pdc_in_aop = true: AOP already programmed PDC seq & TCS, only enable PDC
  wr32(pdcCfg, kPdcr(0x1148u), 0u);          // PDC_GPU_SEQ_START_ADDR
  wr32(pdcCfg, kPdcr(0x1140u), 0x80000001u); // PDC_GPU_ENABLE_PDC

  wr32(gmu, kGmuRsccReq, 1u << 1);
  bool ack = false, idle = false;
  for (int i = 0; i < 100; ++i) {
    if (rd32(gmu, kGmuRsccAck) & (1u << 1)) { ack = true; break; }
    delay(1000);
  }
  for (int i = 0; i < 100; ++i) {
    if (rd32(rscc, 0x0101u * 4u) == 0) { idle = true; break; }
    delay(1000);
  }
  wr32(gmu, kGmuRsccReq, 0u);
  IOLog("CMI_A650: rsc wake ack=%d idle=%d (ack=0x%x busy=0x%x)\n",
        ack, idle, rd32(gmu, kGmuRsccAck), rd32(rscc, 0x0101u * 4u));
  return true;
}

static inline uint32_t cpRd(vm_offset_t core, uint32_t dw) { return rd32(core, 4u * dw); }
static inline void cpWr(vm_offset_t core, uint32_t dw, uint32_t v) { wr32(core, 4u * dw, v); }
static inline void cpWr64(vm_offset_t core, uint32_t dw, uint64_t v) {
  cpWr(core, dw, static_cast<uint32_t>(v));
  cpWr(core, dw + 1u, static_cast<uint32_t>(v >> 32));
}

static inline uint32_t pm4Parity(uint32_t v) {
  return (1u - static_cast<uint32_t>(__builtin_parity(v))) & 1u;
}
static inline uint32_t pkt7(uint32_t op, uint32_t cnt) {
  return (7u << 28) | ((op & 0x7fu) << 16) | (pm4Parity(op) << 23) |
         (cnt & 0x7fffu) | (pm4Parity(cnt) << 15);
}

// A650 HWCG register table from Lineage adreno-gpulist.h (a650_hwcg_regs)
static inline void a630SetHwcg(vm_offset_t core, vm_offset_t gmu) {
  (void)gmu;
  // Exact 49 a650_hwcg_regs from Lineage SM8250 adreno-gpulist.h + a6xx_reg.h
  static const struct { uint32_t reg; uint32_t val; } kA650Hwcg[] = {
      {0x00b0u, 0x02222222u}, {0x00b4u, 0x02222220u}, {0x00b8u, 0x00000080u}, {0x00bcu, 0x0000F3CFu},
      {0x00c0u, 0x02222222u}, {0x00c4u, 0x22222222u}, {0x00c8u, 0x22222222u}, {0x00ccu, 0x00022222u},
      {0x00d0u, 0x11111111u}, {0x00d4u, 0x11111111u}, {0x00d8u, 0x11111111u}, {0x00dcu, 0x00011111u},
      {0x00e0u, 0x77777777u}, {0x00e4u, 0x77777777u}, {0x00e8u, 0x77777777u}, {0x00ecu, 0x00077777u},
      {0x00f0u, 0x22222222u}, {0x00f4u, 0x01002222u}, {0x00f8u, 0x00002220u}, {0x0100u, 0x00040F00u},
      {0x0104u, 0x25222022u}, {0x0105u, 0x00005555u}, {0x0106u, 0x00000011u}, {0x0107u, 0x00445044u},
      {0x0108u, 0x04222222u}, {0x0111u, 0x00002222u}, {0x0114u, 0x00222222u}, {0x0117u, 0x00000002u},
      {0x011bu, 0x00002222u}, {0x0109u, 0x00004000u}, {0x0112u, 0x00002222u}, {0x0115u, 0x00000200u},
      {0x011cu, 0x00000000u}, {0x010au, 0x00000000u}, {0x0113u, 0x00000000u}, {0x0116u, 0x04104004u},
      {0x011du, 0x00000000u}, {0x0120u, 0x00000222u}, {0x0121u, 0x00000111u}, {0x0122u, 0x00000777u},
      {0x010bu, 0x22222222u}, {0x0110u, 0x00000004u}, {0x010fu, 0x00000002u}, {0x0533u, 0x00000182u},
      {0x0044u, 0x00000000u}, {0x0042u, 0x00000000u}, {0x0118u, 0x00000222u}, {0x0119u, 0x00000111u},
      {0x011au, 0x00000555u},
  };
  for (const auto &e : kA650Hwcg) cpWr(core, e.reg, e.val);
  cpWr(core, 0x00aeu, 0x8AA8AA82u); // A6XX_RBBM_CLOCK_CNTL (A650)
  gPolarisHwcgClockCntl = cpRd(core, 0x00aeu);
}

// No-op on SM8250 (do NOT touch SDM845 CPU OSM 0x17d40000!)
static inline void polarisTuneCpuOsm() {}

// Activate SM8250 LLCC v2 GPU slices (11=GPUHTW 1024KB, 12=GPU 2048KB) + GBIF SCACHE CNTL0/CNTL1
static inline void activateLlccA650(vm_offset_t core) {
  vm_offset_t llcc_bcast = ml_io_map(0x09600000ULL, 0x50000U); // SM8250 llcc_broadcast_base (cmi_miui.dts:2780)
  vm_offset_t llcc_bank0 = ml_io_map(0x09200000ULL, 0x30000U); // SM8250 llcc_base bank0 for status readback
  if (llcc_bcast) {
    // SM8250 llcc-qcom.c: LLCC_TRP_ACT_CTRLn(n) = n * 0x1000, LLCC_TRP_STATUSn(n) = 4 + n * 0x1000
    // ACT_CTRL_OPCODE_ACTIVATE (1<<1) | ACT_CTRL_ACT_TRIG (1<<0) = 3
    const uint32_t slices[2] = {11u, 12u};
    for (uint32_t i = 0; i < 2; ++i) {
      uint32_t sid = slices[i];
      uint32_t actOff = 0x1000u * sid;
      uint32_t stOff = 0x1000u * sid + 4u;
      wr32(llcc_bcast, actOff, 3u);
      vm_offset_t stBase = llcc_bank0 ? llcc_bank0 : llcc_bcast;
      for (int t = 0; t < 100; ++t) {
        if ((rd32(stBase, stOff) & 3u) == 1u) break;
        delay(100);
      }
      gPolarisLlccInfo[i * 2] = sid;
      gPolarisLlccInfo[i * 2 + 1] = rd32(stBase, stOff);
    }
  }
  // Program A6XX_GBIF_SCACHE_CNTL1 (0x3c02): 5-bit SCID=12 across all 6 slots
  uint32_t scid = 12u;
  uint32_t cntl1 = 0u;
  for (int i = 0; i < 6; ++i) cntl1 = (cntl1 << 5) | scid;
  cpWr(core, 0x3c02u, cntl1);
  // Program A6XX_GBIF_SCACHE_CNTL0 (0x3c01): enable SCACHE (BIT(8)) + SCID=12 slots
  uint32_t cntl0_old = cpRd(core, 0x3c01u);
  uint32_t cntl0_new = (cntl0_old & 0xffu) | (1u << 8) | (scid << 10) | (scid << 16) | (scid << 22);
  cpWr(core, 0x3c01u, cntl0_new);
  gPolarisLlccInfo[4] = cpRd(core, 0x3c02u);
  gPolarisLlccInfo[5] = cntl0_old;
  gPolarisLlccInfo[6] = cpRd(core, 0x3c01u);
  IOLog("CMI_A650: llcc s11=0x%x s12=0x%x gbif_scache0=0x%x->0x%x gbif_scache1=0x%x\n",
        gPolarisLlccInfo[1], gPolarisLlccInfo[3], gPolarisLlccInfo[5], gPolarisLlccInfo[6], gPolarisLlccInfo[4]);
}

// A650 GPU core register init (GBIF, UBWC 4.0, HBB=16, MAL=32, ROQ, CP_PROTECT)

// SM8250 (cmi_miui.dts): pil_gpu_region@8681a000 (0x2000 bytes), qcom,kgsl-hyp pas-id = 0x0d (13)
static constexpr uint64_t kZapRegionPa = 0x8681a000ULL;
static constexpr uint32_t kZapRegionSize = 0x2000u;
static constexpr uint32_t kScmPasGpu = 13u;
static constexpr uint32_t kScm64 = 0x40000000u;
static constexpr uint32_t kScmSip = 0x02000000u;

struct ScmRegs { uint64_t a[7]; };

static inline void scmSmccc(ScmRegs *r) {
  register uint64_t x0 __asm__("x0") = r->a[0];
  register uint64_t x1 __asm__("x1") = r->a[1];
  register uint64_t x2 __asm__("x2") = r->a[2];
  register uint64_t x3 __asm__("x3") = r->a[3];
  register uint64_t x4 __asm__("x4") = r->a[4];
  register uint64_t x5 __asm__("x5") = r->a[5];
  register uint64_t x6 __asm__("x6") = r->a[6];
  __asm__ volatile("smc #0"
                   : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
                   :
                   : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
                     "x17", "cc", "memory");
  *r = ScmRegs{{x0, x1, x2, x3, x4, x5, x6}};
}

static bool scmPas(const char *name, uint32_t cmd, uint32_t arginfo, uint64_t arg1, uint64_t arg2) {
  ScmRegs init{{kScm64 | kScmSip | 0x0200u | cmd, arginfo, kScmPasGpu, arg1, arg2, 0, 0}};
  ScmRegs out{};
  for (unsigned busy = 0; busy <= 3; ++busy) {
    out = init;
    for (unsigned res = 0; res < 64; ++res) {
      scmSmccc(&out);
      if (static_cast<int32_t>(out.a[0]) != 1) break;
    }
    if (static_cast<int32_t>(out.a[0]) != -12) break;
    delay(30000);
  }
  IOLog("CMI_A650: scm pas %s -> st=%d res=%d\n", name,
        static_cast<int32_t>(out.a[0]), static_cast<int32_t>(out.a[1]));
  return static_cast<int32_t>(out.a[0]) == 0 && static_cast<int32_t>(out.a[1]) == 0;
}

static bool loadZapA650(uint8_t *mdtVa, uint64_t mdtPa) {
  auto u32le = [](const uint8_t *p) -> uint32_t {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
  };
  auto u16le = [](const uint8_t *p) -> uint16_t {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8));
  };
  const uint8_t *e = kCmiA650ZapMdt;
  uint32_t phoff = u32le(e + 28);
  unsigned phnum = u16le(e + 44);
  if (u32le(e) != 0x464c457fu || phnum == 0 || phnum > 16 || phoff + 32u * phnum > sizeof(kCmiA650ZapMdt)) {
    IOLog("CMI_A650: zap mdt invalid\n");
    return false;
  }
  uint64_t minAddr = ~0ull, maxAddr = 0;
  bool reloc = false;
  for (unsigned i = 0; i < phnum; ++i) {
    const uint8_t *p = e + phoff + 32 * i;
    uint32_t type = u32le(p), paddr = u32le(p + 12), memsz = u32le(p + 20), flags = u32le(p + 24);
    if (type != 1 || (flags & (7u << 24)) == (2u << 24) || memsz == 0) continue;
    reloc = reloc || !!(flags & (1u << 27));
    if (paddr < minAddr) minAddr = paddr;
    uint64_t end = (static_cast<uint64_t>(paddr) + memsz + 0xfffull) & ~0xfffull;
    if (end > maxAddr) maxAddr = end;
  }
  if (minAddr == ~0ull || maxAddr <= minAddr || maxAddr - minAddr > kZapRegionSize) {
    IOLog("CMI_A650: zap extent invalid min=0x%llx max=0x%llx\n", minAddr, maxAddr);
    return false;
  }
  uint32_t memSize = static_cast<uint32_t>(maxAddr - minAddr);
  memcpy(mdtVa, kCmiA650ZapMdt, sizeof(kCmiA650ZapMdt));
  cleanDcache(mdtVa, sizeof(kCmiA650ZapMdt));
  if (!scmPas("INIT_IMAGE", 1, 0x82, mdtPa, 0)) return false;
  if (!scmPas("MEM_SETUP", 2, 3, kZapRegionPa, memSize)) {
    (void)scmPas("SHUTDOWN", 6, 1, 0, 0);
    return false;
  }
  vm_offset_t region = ml_io_map(static_cast<vm_offset_t>(kZapRegionPa), kZapRegionSize);
  if (!region) {
    (void)scmPas("SHUTDOWN", 6, 1, 0, 0);
    return false;
  }
  for (uint32_t o = 0; o < memSize; o += 4) *reinterpret_cast<volatile uint32_t *>(region + o) = 0;
  for (unsigned i = 0; i < phnum; ++i) {
    const uint8_t *p = e + phoff + 32 * i;
    uint32_t type = u32le(p), paddr = u32le(p + 12), filesz = u32le(p + 16), memsz = u32le(p + 20), flags = u32le(p + 24);
    if (type != 1 || (flags & (7u << 24)) == (2u << 24) || memsz == 0 || filesz == 0) continue;
    uint64_t off = reloc ? (static_cast<uint64_t>(paddr) - minAddr) : (static_cast<uint64_t>(paddr) - kZapRegionPa);
    if (off + filesz > memSize || filesz > sizeof(kCmiA650ZapB02)) continue;
    for (uint32_t o = 0; o < filesz; o += 4) {
      uint32_t w = 0;
      for (uint32_t b = 0; b < 4 && o + b < filesz; ++b)
        w |= static_cast<uint32_t>(kCmiA650ZapB02[o + b]) << (8u * b);
      *reinterpret_cast<volatile uint32_t *>(region + off + o) = w;
    }
  }
  __asm__ volatile("dsb sy" ::: "memory");
  if (!scmPas("AUTH_AND_RESET", 5, 1, 0, 0)) return false;
  IOLog("CMI_A650: a650_zap authenticated (PAS_GPU=13, pa=0x%llx, sz=0x%x)\n", kZapRegionPa, memSize);
  return true;
}

static bool cpHwInit(vm_offset_t core, uint64_t sqeVa = kVaCpSqe,
                     uint64_t ringVa = kVaCpRing, uint64_t rptrVa = kVaCpScratch) {
  // GBIF (a650_gbif_regs)
  cpWr(core, 0x3c03u, 0x00071620u); // A6XX_GBIF_QSB_SIDE0
  cpWr(core, 0x3c04u, 0x00071620u); // A6XX_GBIF_QSB_SIDE1
  cpWr(core, 0x3c05u, 0x00071620u); // A6XX_GBIF_QSB_SIDE2
  cpWr(core, 0x3c06u, 0x00071620u); // A6XX_GBIF_QSB_SIDE3
  cpWr(core, 0x0011u, 0x00000003u); // A6XX_RBBM_GBIF_CLIENT_QOS_CNTL
  cpWr(core, 0x0e3au, 0x010200f9u); // A6XX_UCHE_GBIF_GX_CONFIG

  cpWr(core, 0x050bu, 0xffffffffu); // A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED

  // UCHE write range / trap base (A650 does NOT program UCHE_GMEM_RANGE_MIN/MAX)
  cpWr(core, 0x0e05u, 0xffffffc0u); // UCHE_WRITE_RANGE_MAX_LO
  cpWr(core, 0x0e06u, 0x0001ffffu); // UCHE_WRITE_RANGE_MAX_HI
  cpWr(core, 0x0e09u, 0xfffff000u); // UCHE_TRAP_BASE_LO
  cpWr(core, 0x0e0au, 0x0001ffffu); // UCHE_TRAP_BASE_HI
  cpWr(core, 0x0e07u, 0xfffff000u); // UCHE_WRITE_THRU_BASE_LO
  cpWr(core, 0x0e08u, 0x0001ffffu); // UCHE_WRITE_THRU_BASE_HI
  cpWr(core, 0x0e18u, 0x00000804u); // UCHE_FILTER_CNTL
  cpWr(core, 0x0e17u, 0x00000004u); // UCHE_CACHE_WAYS

  // A650 ROQ & mem pool & primFifo
  cpWr(core, 0x08c2u, 0x02000140u); // CP_ROQ_THRESHOLDS_2 (A650!)
  cpWr(core, 0x08c1u, 0x8040362cu); // CP_ROQ_THRESHOLDS_1
  cpWr(core, 0x08c3u, 128u);        // CP_MEM_POOL_SIZE
  cpWr(core, 0x9e00u, 0x00300200u); // PC_DBG_ECO_CNTL (A650 prim_fifo + disable_tseskip)
  cpWr(core, 0x098du, 0x00000001u); // A6XX_CP_AHB_CNTL
  cpWr(core, 0x0500u, 0x00000001u); // RBBM_PERFCTR_CNTL

  // UBWC 4.0 + highest_bank_bit=16 (bit=3, lower=3, upper=0) + mal=32 (0) + rgb565_pred=1 + amsbc=1 + uavflagprd_inv=2
  cpWr(core, 0x8e08u, 0x00000816u); // A6XX_RB_NC_MODE_CNTL
  cpWr(core, 0xb604u, 0x00000006u); // A6XX_TPL1_NC_MODE_CNTL
  cpWr(core, 0xae02u, 0x00000026u); // A6XX_SP_NC_MODE_CNTL
  cpWr(core, 0x0e01u, 0x00600000u); // A6XX_UCHE_MODE_CNTL

  cpWr(core, 0x001fu, (1u << 30) | 0x3ffffu); // RBBM_INTERFACE_HANG_INT_CNTL (A650v2)
  cpWr(core, 0x0202u, 0u);          // RBBM_INT_0_MASK
  cpWr(core, 0x0822u, 0u);          // CP_INTERRUPT_STATUS clear

  // Enable 64-bit / 48-bit GPU addressing across all 12 A650 blocks (adreno_a6xx.c: a6xx_enable_64bit)
  cpWr(core, 0x0842u, 1u); // A6XX_CP_ADDR_MODE_CNTL
  cpWr(core, 0x0c01u, 1u); // A6XX_VSC_ADDR_MODE_CNTL
  cpWr(core, 0x8601u, 1u); // A6XX_GRAS_ADDR_MODE_CNTL
  cpWr(core, 0x8e05u, 1u); // A6XX_RB_ADDR_MODE_CNTL
  cpWr(core, 0x9e01u, 1u); // A6XX_PC_ADDR_MODE_CNTL
  cpWr(core, 0xbe05u, 1u); // A6XX_HLSQ_ADDR_MODE_CNTL
  cpWr(core, 0xa601u, 1u); // A6XX_VFD_ADDR_MODE_CNTL
  cpWr(core, 0x9601u, 1u); // A6XX_VPC_ADDR_MODE_CNTL
  cpWr(core, 0x0e00u, 1u); // A6XX_UCHE_ADDR_MODE_CNTL
  cpWr(core, 0xae01u, 1u); // A6XX_SP_ADDR_MODE_CNTL
  cpWr(core, 0xb601u, 1u); // A6XX_TPL1_ADDR_MODE_CNTL
  cpWr(core, 0xf810u, 1u); // A6XX_RBBM_SECVID_TSB_ADDR_MODE_CNTL
  cpWr(core, 0x0e19u, 1u); // A6XX_UCHE_CLIENT_PF
  // A650 TPL1 bicubic filter weights
  cpWr(core, 0xb608u, 0x00000000u);
  cpWr(core, 0xb609u, 0x3FE05FF4u);
  cpWr(core, 0xb60au, 0x3FA0EBEEu);
  cpWr(core, 0xb60bu, 0x3F5193EDu);
  cpWr(core, 0xb60cu, 0x3F0243F0u);

  // Activate LLCC GPU slices + GBIF SCACHE
  activateLlccA650(core);

  // Program ring buffer & SQE firmware VA (exact SM8250 a6xx_reg.h offsets)
  cpWr(core, 0x0808u, 0u);          // A6XX_CP_SQE_CNTL = halt while programming
  cpWr64(core, 0x0800u, ringVa);    // A6XX_CP_RB_BASE_LO/HI
  cpWr(core, 0x0802u, 0x0800020cu); // A6XX_CP_RB_CNTL (8192 dwords = 32 KB, RPTR_WR_DISABLE=0)
  cpWr64(core, 0x0804u, rptrVa);    // A6XX_CP_RB_RPTR_ADDR_LO/HI
  cpWr(core, 0x0806u, 0u);          // A6XX_CP_RB_RPTR
  cpWr(core, 0x0807u, 0u);          // A6XX_CP_RB_WPTR
  cpWr(core, 0x0844u, 0x0000006eu); // A6XX_CP_APRIV_CNTL (A650 ADRENO_APRIV)
  cpWr64(core, 0x0830u, sqeVa);     // A6XX_CP_SQE_INSTR_BASE_LO/HI

  uint32_t rbbm = cpRd(core, 0x0210u);
  IOLog("CMI_A650: cpHwInit done rbbm=0x%x rb_nc=0x%x tpl1_nc=0x%x sp_nc=0x%x uche=0x%x\n",
        rbbm, cpRd(core, 0x8e08u), cpRd(core, 0xb604u), cpRd(core, 0xae02u), cpRd(core, 0x0e01u));
  return true;
}

static bool cpWaitIdle(vm_offset_t core, uint32_t wptr, const char *tag) {
  for (int i = 0; i < 200; ++i) {
    uint32_t rptr = cpRd(core, 0x0806u);
    uint32_t rbbm = cpRd(core, 0x0210u);
    if (rptr == wptr && !(rbbm & 0x80000000u)) return true;
    delay(1000);
  }
  IOLog("CMI_A650: cpWaitIdle(%s) TIMEOUT wptr=%u rptr=%u rbbm=0x%x\n",
        tag, wptr, cpRd(core, 0x0806u), cpRd(core, 0x0210u));
  return false;
}

static bool cpStart(vm_offset_t core, uint8_t *g, uint32_t &wptr) {
  volatile uint32_t *rb = reinterpret_cast<volatile uint32_t *>(g + kCpRing);
  auto emit = [&](uint32_t w) { rb[wptr++ & 0x1fffu] = w; };
  emit(pkt7(0x70u, 1u)); emit(0x00000001u); // CP_ME_INIT minimal
  cleanDcache(g + kCpRing, kCpRingBytes);
  cpWr(core, 0x0808u, wptr);
  return cpWaitIdle(core, wptr, "cpStart");
}

static bool cpNopTest(vm_offset_t core, uint8_t *g, uint32_t &wptr) {
  volatile uint32_t *rb = reinterpret_cast<volatile uint32_t *>(g + kCpRing);
  volatile uint32_t *scr = reinterpret_cast<volatile uint32_t *>(g + kCpScratch);
  scr[4] = 0x11223344u;
  cleanDcache(g + kCpScratch, 64u);
  auto emit = [&](uint32_t w) { rb[wptr++ & 0x1fffu] = w; };
  emit(pkt7(0x10u, 1u)); emit(0u); // CP_NOP
  emit(pkt7(0x3du, 3u));           // CP_MEM_WRITE
  emit(kVaCpScratch + 16u);
  emit(0u);
  emit(0x650cafe0u);
  cleanDcache(g + kCpRing, kCpRingBytes);
  cpWr(core, 0x0808u, wptr);
  bool ok = cpWaitIdle(core, wptr, "cpNopTest");
  cleanDcache(g + kCpScratch, 64u);
  uint32_t got = scr[4];
  IOLog("CMI_A650: cpNopTest ok=%d scratch=0x%x (expect 0x650cafe0)\n", ok, got);
  return ok && got == 0x650cafe0u;
}

struct BringupState {
  vm_offset_t gpu = 0;
  vm_offset_t smmu = 0;
  vm_offset_t gmu = 0;
  uint8_t *g = nullptr;
  uint64_t dmaPa64 = 0;
  uint32_t cpWptr = 0;
  bool ready = false;
};

static BringupState &state() {
  static BringupState s;
  return s;
}

static inline void runStage1Probe(bool startCp = true) {
  unsigned en = 1;
  (void)PE_parse_boot_argn("cmi-a650", &en, sizeof(en));
  if (en == 0 || state().ready) return;

  vm_offset_t gcc = ml_io_map(POLARIS_A630_GCC_BASE, 0x80000);
  vm_offset_t gpucc = ml_io_map(POLARIS_A630_GPUCC_BASE, POLARIS_A630_GPUCC_BYTES);
  vm_offset_t smmu = ml_io_map(POLARIS_A630_SMMU_BASE, POLARIS_A630_SMMU_BYTES);
  vm_offset_t gmu = ml_io_map(POLARIS_A630_GMU_BASE, POLARIS_A630_GMU_BYTES);
  vm_offset_t gpu = ml_io_map(POLARIS_A630_GPU_BASE, POLARIS_A630_GPU_BYTES);
  vm_offset_t rscc = ml_io_map(POLARIS_A630_RSCC_BASE, POLARIS_A630_RSCC_BYTES);
  vm_offset_t cmddb = ml_io_map(kCmdDbPa, kCmdDbBytes);
  if (!gcc || !gpucc || !smmu || !gmu || !gpu || !rscc || !cmddb) {
    IOLog("CMI_A650: ml_io_map failed\n");
    return;
  }

  // 1. SM8250 GCC GPU clocks
  enableBranch(gcc, 0x71004u, "gcc_gpu_cfg_ahb");
  enableBranch(gcc, 0x7100cu, "gcc_gpu_memnoc_gfx");
  enableBranch(gcc, 0x71018u, "gcc_gpu_snoc_dvm");

  // 2. GPUCC CX GDSC (0x106c, hw 0x1540)
  uint32_t cx = rd32(gpucc, 0x106cu);
  uint32_t hw = rd32(gpucc, 0x1540u);
  if (((cx | hw) & kGdscPowerOn) == 0 && !(cx & kGdscHwCtrl)) {
    wr32(gpucc, 0x106cu, cx & ~kGdscSwCollapse);
    for (int i = 0; i < 200; ++i) {
      cx = rd32(gpucc, 0x106cu);
      hw = rd32(gpucc, 0x1540u);
      if ((cx | hw) & kGdscPowerOn) break;
      delay(1000);
    }
  }
  IOLog("CMI_A650: cx_gdscr=0x%x cx_hw=0x%x\n", cx, hw);

  // 3. GPUCC GMU clock (200 MHz from GPLL0_DIV / 1.5) & branches
  uint32_t vote = rd32(gcc, kGccPllVote);
  if (!(vote & kGccPllVoteGpuDiv)) {
    wr32(gcc, kGccPllVote, (vote & ~kCbcrOff) | kGccPllVoteGpuDiv);
    (void)rd32(gcc, kGccPllVote);
  }
  {
    uint32_t sel = kRcgGpll0Div(3);
    uint32_t was = rd32(gpucc, kGpuccGmuRcgr + 4u);
    if ((was & kRcgSourceMask) != sel) {
      wr32(gpucc, kGpuccGmuRcgr + 4u, (was & ~kRcgSourceMask) | sel);
      wr32(gpucc, kGpuccGmuRcgr, rd32(gpucc, kGpuccGmuRcgr) | kRcgUpdate);
    }
  }
  enableBranch(gpucc, 0x1004u, "gpucc_cxo_aon");
  enableBranch(gpucc, 0x109cu, "gpucc_cxo");
  enableBranch(gpucc, 0x1078u, "gpucc_ahb");
  enableBranch(gpucc, 0x1088u, "gpucc_cx_apb");
  enableBranch(gpucc, 0x1098u, "gpucc_cx_gmu");
  enableBranch(gpucc, 0x108cu, "gpucc_cx_snoc_dvm");
  enableBranch(gpucc, 0x1090u, "gpucc_rbbmtimer");
  enableBranch(gpucc, 0x5000u, "gpucc_smmu_vote");

  // 4. Allocate contiguous DMA buffer (256 KB) for GMU v2 + CP
  IOBufferMemoryDescriptor *dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) |
          static_cast<IOOptionBits>(kIOMemoryMapperNone) |
          kIOMemoryPhysicallyContiguous,
      kTotalDmaBytes, 0xFFFFFFFFF000ULL);
  if (!dmaDesc) {
    IOLog("CMI_A650: DMA alloc failed\n");
    return;
  }
  dmaDesc->prepare();
  IOByteCount segLen = 0;
  addr64_t dmaPa64 = dmaDesc->getPhysicalSegment(0, &segLen);
  uint8_t *g = reinterpret_cast<uint8_t *>(dmaDesc->getBytesNoCopy());
  if (!g || !dmaPa64 || segLen < kTotalDmaBytes) {
    IOLog("CMI_A650: DMA non-contiguous segLen=0x%llx\n", static_cast<unsigned long long>(segLen));
    dmaDesc->release();
    return;
  }
  uint64_t gmemPa = dmaPa64;
  memset(g, 0, kTotalDmaBytes);
  IOLog("CMI_A650: DMA pa=0x%llx bytes=0x%x\n", static_cast<unsigned long long>(gmemPa), kTotalDmaBytes);

  // 5. Build 3-level 4K page tables for GMU CB1 & initial CP CB0
  auto *l1 = reinterpret_cast<volatile uint64_t *>(g + kGmemL1);
  auto *l2 = reinterpret_cast<volatile uint64_t *>(g + kGmemL2);
  auto *l2hi = reinterpret_cast<volatile uint64_t *>(g + kGmemL2Hi);
  auto *l3a = reinterpret_cast<volatile uint64_t *>(g + kGmemL3a);
  auto *l3b = reinterpret_cast<volatile uint64_t *>(g + kGmemL3b);
  auto *l3cp = reinterpret_cast<volatile uint64_t *>(g + kCpL3);
  auto *l3p = reinterpret_cast<volatile uint64_t *>(g + kGmemL3Persist);

  l1[0] = static_cast<uint64_t>(gmemPa + kGmemL2) | kPteTable;   // 0x0000_0000..0x3FFF_FFFF
  l1[1] = static_cast<uint64_t>(gmemPa + kGmemL2Hi) | kPteTable; // 0x4000_0000..0x7FFF_FFFF
  l2[0] = static_cast<uint64_t>(gmemPa + kGmemL3a) | kPteTable; // 0x0000_0000..0x001F_FFFF
  l2hi[(kVaCpRing >> 21) & 0x1ff] = static_cast<uint64_t>(gmemPa + kCpL3) | kPteTable;
  l2hi[(kVaGmuPersist >> 21) & 0x1ff] = static_cast<uint64_t>(gmemPa + kGmemL3Persist) | kPteTable;

  for (uint32_t i = 0; i < kGmemCacheBytes / 0x1000u; ++i)
    l3a[((0x00004000u >> 12) & 0x1ff) + i] = static_cast<uint64_t>(gmemPa + kGmemCache + 0x1000u * i) | kPtePage;
  for (uint32_t i = 0; i < kGmemDdrBytes / 0x1000u; ++i)
    l3a[((kVaGmuDdr >> 12) & 0x1ff) + i] = static_cast<uint64_t>(gmemPa + kGmemDdr + 0x1000u * i) | kPtePage;
  for (uint32_t i = 0; i < kCpRingBytes / 0x1000u; ++i)
    l3cp[((kVaCpRing >> 12) & 0x1ff) + i] = static_cast<uint64_t>(gmemPa + kCpRing + 0x1000u * i) | kPtePage;
  for (uint32_t i = 0; i < kCpSqeBytes / 0x1000u; ++i)
    l3cp[((kVaCpSqe >> 12) & 0x1ff) + i] = static_cast<uint64_t>(gmemPa + kCpSqe + 0x1000u * i) | kPtePage;
  l3cp[(kVaCpScratch >> 12) & 0x1ff] = static_cast<uint64_t>(gmemPa + kCpScratch) | kPtePage;
  l3p[(kVaGmuPersist >> 12) & 0x1ff] = static_cast<uint64_t>(gmemPa + kGmemPersist) | kPtePage;
  for (uint32_t i = 0; i < kGmemHfiBytes / 0x1000u; ++i)
    l3p[((kVaHfi >> 12) & 0x1ff) + i] = static_cast<uint64_t>(gmemPa + kGmemHfi + 0x1000u * i) | kPtePage;
  for (uint32_t i = 0; i < kGmemDumpBytes / 0x1000u; ++i)
    l3p[((kVaDump >> 12) & 0x1ff) + i] = static_cast<uint64_t>(gmemPa + kGmemDump + 0x1000u * i) | kPtePage;
  l3p[(kVaLog >> 12) & 0x1ff] = static_cast<uint64_t>(gmemPa + kGmemLog) | kPtePage;
  l3p[(kVaDummy >> 12) & 0x1ff] = static_cast<uint64_t>(gmemPa + kGmemDummy) | kPtePage;

  // Copy a650_sqe.fw (skip 4-byte header)
  for (size_t i = 0; i + 4 < sizeof(kPolarisA630SqeFw) && i < kCpSqeBytes; ++i) {
    g[kCpSqe + i] = kPolarisA630SqeFw[i + 4];
  }

  // Build HFI queue table at kGmemHfi (SM8250 kgsl_hfi.c: sizes in DWORDS, 4 queues, prio << 8)
  auto *t = reinterpret_cast<volatile uint32_t *>(g + kGmemHfi);
  t[0] = 0u;             // version
  t[1] = 6u + 4u * 12u;  // size in dwords (54)
  t[2] = 6u;             // qhdr0_offset in dwords
  t[3] = 12u;            // qhdr_size in dwords
  t[4] = 4u;             // num_queues (CMD, MSG, DBG, DSP)
  t[5] = 4u;             // num_active_queues
  static const uint32_t kQPrio[4]   = {10u, 10u, 40u, 20u};
  static const uint32_t kQStatus[4] = {1u,  1u,  1u,  0u};
  for (uint32_t q = 0; q < 4; ++q) {
    volatile uint32_t *qh = t + 6 + q * 12;
    qh[0] = kQStatus[q];                    // status
    qh[1] = kVaHfi + 0x100u + q * 0x1000u;  // start_addr (0x60001100 + q*4K)
    qh[2] = (q & 0xffu) | ((kQPrio[q] & 0xffu) << 8); // QUEUE_HDR_TYPE(id, prio, 0, 0)
    qh[3] = 1024u;                          // size in dwords (4 KB)
    qh[4] = 0u; qh[5] = 0u; qh[6] = 0u; qh[7] = 0u;
    qh[8] = 0u; qh[9] = 0u; qh[10] = 0u; qh[11] = 0u;
  }

  // 6. Program QSMMU-v500 (0x03DA0000): enable SMMU (CLIENTPD=0), CB0 (gfx3d), CB1 (GMU)
  {
    uint32_t scr0_was = rd32(smmu, 0x00u);
    uint32_t scr0_new = (scr0_was & ~0x9u) | 0x406u;
    wr32(smmu, 0x00u, scr0_new);
    IOLog("CMI_A650: smmu scr0 0x%x -> 0x%x\n", scr0_was, rd32(smmu, 0x00u));
  }
  auto setupCb = [&](uint32_t cbIdx, uint64_t asid) {
    vm_offset_t cb = smmu + kSmmuCb(cbIdx);
    wr32(smmu, kSmmuGr1 + kSmmuCba2r(cbIdx), 1u);
    wr32(smmu, kSmmuGr1 + kSmmuCbar(cbIdx), (1u << 16) | (3u << 8) | (0xfu << 12));
    wr32(cb, 0x010u, 1u | (7u << 15) | (1u << 4));
    wr32(cb, 0x030u, (2u << 12) | (1u << 23) | 32u);
    *reinterpret_cast<volatile uint64_t *>(cb + 0x020u) =
        static_cast<uint64_t>(gmemPa + kGmemL1) | (asid << 48);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(cb, 0x038u, 0x0004ff44u);
    wr32(cb, 0x03cu, 0u);
    wr32(cb, 0x004u, 0x70000000u);
    wr32(cb, 0x058u, rd32(cb, 0x058u));
    wr32(cb, 0x618u, 0u);
    for (int i = 0; i < 100 && (rd32(cb, 0x7f4u) & 1u); ++i) delay(1000);
    wr32(cb, 0x000u, 0x00c01067u);
  };
  setupCb(0, 1ull);
  setupCb(1, 2ull);

  wr32(smmu, kSmmuS2cr(0), 0u);
  wr32(smmu, kSmmuSmr(0), (1u << 31) | (POLARIS_A630_GPU_SID_MASK << 16) | POLARIS_A630_GPU_SID);
  const uint32_t gmuSids[2] = {CMI_A650_GMU_KERNEL_SID, CMI_A650_GMU_USER_SID};
  for (uint32_t i = 0; i < 2; ++i) {
    wr32(smmu, kSmmuS2cr(i + 1u), (3u << 8) | 1u);
    wr32(smmu, kSmmuSmr(i + 1u), (1u << 31) | (CMI_A650_GMU_SID_MASK << 16) | gmuSids[i]);
  }
  wr32(smmu, kSmmuTlbiAllNsnh, 0u);
  for (int i = 0; i < 100 && (rd32(smmu, kSmmusTlbGstatus) & 1u); ++i) delay(1000);
  IOLog("CMI_A650: smmu cb0/cb1 ready smr0=0x%x smr1=0x%x sgfsr=0x%x\n",
        rd32(smmu, kSmmuSmr(0)), rd32(smmu, kSmmuSmr(1)), rd32(smmu, kSmmuSgfsr));

  // 7. Put GMU in reset, enable TCM retention & FAL10 veto, then load a650_gmu.bin
  wr32(gmu, 0x143c0u, 1u); // A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF (0x1F8F0)
  wr32(gmu, 0x14730u, 1u); // A6XX_GMU_GENERAL_7 (0x1F9CC) TCM retention
  wr32(gmu, kGmuSysreset, 1u);
  uint32_t fwOff = 0, loadedBlks = 0;
  while (fwOff + 16u <= sizeof(kPolarisA630GmuFw)) {
    const uint8_t *h = kPolarisA630GmuFw + fwOff;
    uint32_t addr = h[0] | (h[1] << 8) | (h[2] << 16) | (h[3] << 24);
    uint32_t sz   = h[4] | (h[5] << 8) | (h[6] << 16) | (h[7] << 24);
    fwOff += 16u;
    if (sz == 0) continue;
    if (fwOff + sz > sizeof(kPolarisA630GmuFw)) break;
    const uint8_t *pay = kPolarisA630GmuFw + fwOff;
    if (addr < 0x4000u && addr + sz <= 0x4000u) {
      // ITCM (16 KB: 0x00000000..0x00003fff)
      for (uint32_t i = 0; i < sz; i += 4) {
        uint32_t w = pay[i] | (pay[i+1] << 8) | (pay[i+2] << 16) | (pay[i+3] << 24);
        *reinterpret_cast<volatile uint32_t *>(gmu + kGmuItcm + addr + i) = w;
      }
      ++loadedBlks;
    } else if (addr >= 0x4000u && addr + sz <= 0x4000u + kGmemCacheBytes) {
      // GMU_CACHE DDR code (32 KB: 0x00004000..0x0000bfff)
      memcpy(g + kGmemCache + (addr - 0x4000u), pay, sz);
      ++loadedBlks;
    } else if (addr >= 0x10004000u && addr < 0x10008000u) {
      // DTCM (base 0x10004000 -> gmu + kGmuDtcm)
      uint32_t dstOff = addr - 0x10004000u;
      for (uint32_t i = 0; i < sz; i += 4) {
        uint32_t w = pay[i] | (pay[i+1] << 8) | (pay[i+2] << 16) | (pay[i+3] << 24);
        *reinterpret_cast<volatile uint32_t *>(gmu + kGmuDtcm + dstOff + i) = w;
      }
      ++loadedBlks;
    } else if (addr >= kVaGmuDdr && addr + sz <= kVaGmuDdr + kGmemDdrBytes) {
      // GMU DDR
      memcpy(g + kGmemDdr + (addr - kVaGmuDdr), pay, sz);
      ++loadedBlks;
    }
    fwOff += sz;
  }
  cleanDcache(g, kTotalDmaBytes);
  __asm__ volatile("dsb sy" ::: "memory");
  IOLog("CMI_A650: gmu fw loaded (%u payload blks) itcm0=0x%x dtcm0=0x%x ver=0x%x/0x%x/0x%x\n",
        loadedBlks, rd32(gmu, kGmuItcm), rd32(gmu, kGmuDtcm),
        rd32(gmu, kGmuVersions), rd32(gmu, kGmuVersions + 8), rd32(gmu, kGmuVersions + 16));

  // 8. RSCC (0x03DE0000) & PDC (0x0B290000, pdc_in_aop=true)
  if (!initRpmhA650(gmu, rscc)) return;

  // Clear GBIF_HALT before GMU boot (adreno_a6xx_gmu.c:382)
  cpWr(gpu, 0x3c45u, 0u); // A6XX_GBIF_HALT

  // 9. Configure & start GMU v2
  wr32(gmu, kGmuHfiSfr, kGmuChipId);
  wr32(gmu, kGmuHfiQtblInfo, 1u);
  wr32(gmu, kGmuHfiQtblAddr, kVaHfi);
  wr32(gmu, kGmuPwrColCpMsg, kVaLog);
  wr32(gmu, kGmuPwrColInterFrame, 0x9c40400u);
  wr32(gmu, kGmuRpmhCtrl, 0xf11u);
  wr32(gmu, kGmuSysBusConfig, 1u);
  wr32(gmu, kGmuIcacheConfig, 1u);
  wr32(gmu, kGmuDcacheConfig, 1u);
  wr32(gmu, kGmuBootConfig, 0x02u);
  wr32(gmu, kGmuAhbFenceRange, 0x80000000u | (0xau << 18) | 0xa0u);
  wr32(gmu, kGmuCm3Cfg, 0x4052u);

  wr32(gmu, kGmuFwInit, 0u);
  wr32(gmu, kGmuPwrColCpResp, 0u);
  __asm__ volatile("dsb sy" ::: "memory");
  wr32(gmu, kGmuSysreset, 0u);
  __asm__ volatile("dsb sy" ::: "memory");

  uint32_t fwInit = 0;
  bool gmuBooted = false;
  for (int i = 0; i < 200; ++i) {
    fwInit = rd32(gmu, kGmuFwInit);
    if (fwInit == 0xbabefaceu || (fwInit & 0x1ffu) == 0x100u) { gmuBooted = true; break; }
    delay(1000);
  }
  IOLog("CMI_A650: gmu fw_init=0x%x (%s) cb1_fsr=0x%x far=0x%x:%08x sgfsr=0x%x g2h=0x%x ao=0x%x\n",
        fwInit, gmuBooted ? "RUNNING" : "TIMEOUT",
        rd32(smmu + kSmmuCb(1), 0x58u), rd32(smmu + kSmmuCb(1), 0x64u), rd32(smmu + kSmmuCb(1), 0x60u),
        rd32(smmu, kSmmuSgfsr), rd32(gmu, kGmu2HostInfo), rd32(gmu, kGmuAoCounterL));
  if (!gmuBooted) return;

  // 10. Start HFI v2
  wr32(gmu, kGmuHfiCtrlInit, 1u);
  uint32_t hfiSt = 0;
  for (int i = 0; i < 100; ++i) {
    hfiSt = rd32(gmu, kGmuHfiStatus);
    if (hfiSt & 1u) break;
    delay(1000);
  }
  IOLog("CMI_A650: hfi_status=0x%x cb1_fsr=0x%x sgfsr=0x%x\n", hfiSt, rd32(smmu + kSmmuCb(1), 0x58u), rd32(smmu, kSmmuSgfsr));
  cmi_dump_klog("/private/var/local/a650_klog.txt"); if (!(hfiSt & 1u)) return;

  volatile uint32_t *qh0 = t + 6;
  volatile uint32_t *qh1 = t + 6 + 12;
  uint32_t seq = 1u;
  auto sendHfi = [&](uint32_t msgId, const uint32_t *payload, uint32_t nPay,
                     uint32_t *rsp0, uint32_t *rsp1) -> uint32_t {
    cleanDcache(g + kGmemHfi + 0x1000u, 256u);
    qh1[10] = qh1[11];
    uint32_t nw = 1u + nPay;
    uint32_t widx = qh0[11] % 1024u;
    volatile uint32_t *q0 = reinterpret_cast<volatile uint32_t *>(g + kGmemHfi + 0x100u);
    q0[widx] = ((seq++ & 0xfffu) << 20) | (0u << 16) | ((nw & 0xffu) << 8) | (msgId & 0xffu);
    for (uint32_t i = 0; i < nPay; ++i) q0[(widx + 1u + i) % 1024u] = payload[i];
    qh0[11] = (widx + nw) % 1024u;
    cleanDcache(g + kGmemHfi, 0x2000u);
    wr32(gmu, kHost2GmuSet, 1u);
    uint32_t rinfo = 0;
    for (int i = 0; i < 100; ++i) {
      rinfo = rd32(gmu, kGmu2HostInfo);
      if (rinfo & 1u) break;
      delay(1000);
    }
    if (rinfo & 1u) wr32(gmu, kGmu2HostClr, 1u);
    cleanDcache(g + kGmemHfi + 0x1000u, 256u);
    uint32_t ridx = qh1[10] % 1024u;
    volatile uint32_t *q1 = reinterpret_cast<volatile uint32_t *>(g + kGmemHfi + 0x1100u);
    if (rsp0) *rsp0 = q1[ridx];
    if (rsp1) *rsp1 = q1[(ridx + 1u) % 1024u];
    qh1[10] = qh1[11];
    return rinfo;
  };

  // H2F_MSG_FW_VER (id=1): supported_ver = 0x20000000 (v2.0)
  {
    uint32_t pay[1] = {0x20000000u};
    uint32_t r0 = 0, r1 = 0;
    uint32_t ri = sendHfi(1u, pay, 1u, &r0, &r1);
    IOLog("CMI_A650: hfi fw_ver(1) ri=0x%x r0=0x%x r1=0x%x\n", ri, r0, r1);
  }

  // Build H2F_MSG_PERF_TBL v2 (id=4): gpu_level_num=7 (0 + 6 freqs), gmu_level_num=2
  // Each gx_votes[i] = {vote, acd=0xFFFFFFFF, freq_khz} (3 dwords * 16 = 48 dwords)
  // Each cx_votes[i] = {vote, freq_khz} (2 dwords * 4 = 8 dwords)
  {
    uint16_t gfxLv[16], mxLv[16], cxLv[16];
    uint32_t dummyA = 0;
    cmddbLookup(cmddb, "gfx.lvl", &dummyA, gfxLv, 16);
    cmddbLookup(cmddb, "mx.lvl", &dummyA, mxLv, 16);
    cmddbLookup(cmddb, "cx.lvl", &dummyA, cxLv, 16);
    auto findIdx = [](const uint16_t *arr, uint16_t vlvl) -> uint32_t {
      uint32_t n = 1;
      while (n < 16 && !(arr[n - 1] && !arr[n])) ++n;
      for (uint32_t i = 0; i < n; ++i) if (arr[i] >= vlvl) return i;
      return n - 1u;
    };
    auto packVote = [](uint32_t gIdx, uint32_t mIdx) -> uint32_t {
      return (1u << 31) | ((mIdx & 0xfu) << 8) | (gIdx & 0xffu);
    };
    /* Directly from cmi_miui.dts gpu-opp-table_v2 (line 35048): includes opp-670000000 @ 0x140 (SD870 670MHz)! */
    static const uint32_t kFreqsKhz[8] = {0u, 305000u, 400000u, 441600u, 490000u, 525000u, 587000u, 670000u};
    static const uint16_t kVlvls[8]    = {0u, 0x40u,   0x80u,   0x90u,   0xc0u,   0xe0u,   0x100u,  0x140u};
    uint32_t pt[2 + 16 * 3 + 4 * 2] = {0};
    pt[0] = 8u; // gpu_level_num
    pt[1] = 2u; // gmu_level_num
    for (uint32_t i = 0; i < 8; ++i) {
      uint32_t gi = (i == 0) ? 0u : findIdx(gfxLv, kVlvls[i]);
      uint32_t mi = (i == 0) ? 0u : findIdx(mxLv, kVlvls[i]);
      pt[2 + i * 3 + 0] = packVote(gi, mi);
      pt[2 + i * 3 + 1] = 0xffffffffu; // acd disabled
      pt[2 + i * 3 + 2] = kFreqsKhz[i];
    }
    pt[2 + 48 + 0] = (1u << 31); // cx level 0
    pt[2 + 48 + 1] = 0u;
    pt[2 + 48 + 2] = (1u << 31) | (findIdx(cxLv, 0x40u) & 0xffu);
    pt[2 + 48 + 3] = 200000u; // 200 MHz GMU
    uint32_t r0 = 0, r1 = 0;
    uint32_t ri = sendHfi(4u, pt, 58u, &r0, &r1);
    IOLog("CMI_A650: hfi perf_tbl_v2 ri=0x%x r0=0x%x r1=0x%x gfx_lvl=[%x,%x,%x,%x,%x,%x,%x,%x,%x,%x] gi6=%u gi7=%u\n",
          ri, r0, r1, gfxLv[0], gfxLv[1], gfxLv[2], gfxLv[3], gfxLv[4], gfxLv[5], gfxLv[6], gfxLv[7], gfxLv[8], gfxLv[9],
          findIdx(gfxLv, 0x100u), findIdx(gfxLv, 0x140u));
  }

  // H2F_MSG_BW_VOTE_TBL (id=3): minimal 2-level SM8250 DDR BW table (MC0, SH0, ACV)
  {
    uint32_t mc0 = 0, sh0 = 0, acv = 0;
    cmddbLookup(cmddb, "MC0", &mc0, nullptr, 0);
    cmddbLookup(cmddb, "SH0", &sh0, nullptr, 0);
    cmddbLookup(cmddb, "ACV", &acv, nullptr, 0);
    // struct hfi_bwtable_cmd (SM8250 kgsl_gmu_core.h: MAX_CNOC_CMDS=6, MAX_CNOC_LEVELS=2, MAX_BW_CMDS=8, MAX_GX_LEVELS=16)
    // Excluding hdr: 5 + 6 + 2*6 + 8 + 16*8 = 159 dwords!
    uint32_t bw[159] = {0};
    bw[0] = 2u; // bw_level_num
    bw[1] = 0u; // cnoc_cmds_num
    bw[2] = (mc0 && sh0 && acv) ? 3u : 0u; // ddr_cmds_num
    bw[3] = 0u; // cnoc_wait_bitmask
    bw[4] = (mc0 && sh0 && acv) ? 7u : 0u; // ddr_wait_bitmask
    if (bw[2] == 3u) {
      // cnoc_cmd_addrs[6] = bw[5..10], cnoc_cmd_data[2][6] = bw[11..22]
      // ddr_cmd_addrs[8]  = bw[23..30]
      bw[23] = mc0;
      bw[24] = sh0;
      bw[25] = acv;
      // ddr_cmd_data[0][8] = bw[31..38] (level 0 = idle)
      // ddr_cmd_data[1][8] = bw[39..46] (level 1 = max LPDDR5 vote)
      bw[39] = 0x6fffffffu; // MC0 AB+IB max
      bw[40] = 0x6fffffffu; // SH0 AB+IB max
      bw[41] = 0x60000008u; // ACV
    }
    uint32_t r0 = 0, r1 = 0;
    uint32_t ri = sendHfi(3u, bw, 159u, &r0, &r1);
    IOLog("CMI_A650: hfi bw_tbl (mc0=0x%x sh0=0x%x acv=0x%x) ri=0x%x r0=0x%x\n", mc0, sh0, acv, ri, r0);
  }

  // H2F_MSG_CORE_FW_START (id=14): handle = 0
  {
    uint32_t pay[1] = {0u};
    uint32_t r0 = 0, r1 = 0;
    uint32_t ri = sendHfi(14u, pay, 1u, &r0, &r1);
    IOLog("CMI_A650: hfi core_fw_start ri=0x%x r0=0x%x r1=0x%x\n", ri, r0, r1);
  }

  // H2F_MSG_START (id=10): 0 payload dwords — powers on GX rail & clocks on SM8250!
  {
    uint32_t r0 = 0, r1 = 0;
    uint32_t ri = sendHfi(10u, nullptr, 0u, &r0, &r1);
    IOLog("CMI_A650: hfi start(10) ri=0x%x r0=0x%x r1=0x%x pwr=0x%x\n",
          ri, r0, r1, rd32(gmu, kGmuRpmhPowerState));
  }

  // H2F_MSG_GX_BW_PERF_VOTE (id=30): 3 payload dwords (ack_type=1, freq=587000 kHz, bw=1)
  {
    uint32_t pay[3] = {1u, 7u, 1u}; // perf_idx=7 (670MHz @ 0x140 SD870 max clock from cmi_miui.dts gpu-opp-table_v2)
    uint32_t r0 = 0, r1 = 0;
    uint32_t ri = sendHfi(30u, pay, 3u, &r0, &r1);
    IOLog("CMI_A650: hfi gx_perf_vote(670MHz) ri=0x%x r0=0x%x r1=0x%x pwr=0x%x\n",
          ri, r0, r1, rd32(gmu, kGmuRpmhPowerState));
  }

  // Send OOB_GPU (req=0 -> set=BIT(30), ack=BIT(31) on SM8250 GMU v2) to power on GX & open AHB fence!
  {
    wr32(gmu, kHost2GmuSet, 1u << 30);
    uint32_t g2h = 0;
    for (int i = 0; i < 200; ++i) {
      g2h = rd32(gmu, kGmu2HostInfo);
      if (g2h & (1u << 31)) break;
      delay(1000);
    }
    if (g2h & (1u << 31)) wr32(gmu, kGmu2HostClr, 1u << 31);
    uint32_t fence = rd32(gmu, 0x24c40u); // A6XX_GMU_AO_AHB_FENCE_CTRL (0x23B10)
    if (fence != 0u) { wr32(gmu, 0x24c40u, 0u); fence = rd32(gmu, 0x24c40u); }
    IOLog("CMI_A650: oob_gpu ack=%d g2h=0x%x fence=0x%x pwr=0x%x\n",
          (g2h & (1u << 31)) ? 1 : 0, g2h, fence, rd32(gmu, kGmuRpmhPowerState));
  }

  // Check GX power status (A6XX_GMU_SPTPRAC_PWR_CLK_STATUS = 0x1F8E0 -> gmu+0x14380)
  uint32_t sptp = rd32(gmu, 0x14340u); // A6XX_GMU_SPTPRAC_PWR_CLK_STATUS (0x1F8D0)
  uint32_t gxGdsc = rd32(gpucc, 0x1094u);
  IOLog("CMI_A650: gx_status sptprac=0x%x gx_gdscr=0x%x\n", sptp, gxGdsc);
  if ((sptp & 0x4u) == 0u && (gxGdsc & kGdscPowerOn) == 0u) {
    IOLog("CMI_A650: GX rail not powered yet, skipping GX reg access\n");
    return;
  }
  // Measure live GPU frequency & verify GX registers are accessible
  cpWr(gpu, 0x0500u, 1u); // A6XX_RBBM_PERFCTR_CNTL = enable
  cpWr(gpu, 0x08d0u, 0u); // A6XX_CP_PERFCTR_CP_SEL_0 = CP_ALWAYS_COUNT
  uint32_t c0 = rd32(gmu, kGmuAoCounterL);
  uint32_t rbbm = rd32(gpu, kCoreRbbmStatus);
  uint32_t cp1 = rd32(gpu, kCoreCpStatus1);
  uint64_t cyc0 = cpRd(gpu, 0x0400u);
  delay(2000);
  uint64_t cyc1 = cpRd(gpu, 0x0400u);
  uint32_t c1 = rd32(gmu, kGmuAoCounterL);
  uint32_t estMhz = static_cast<uint32_t>((cyc1 - cyc0) / 2000ull);
  IOLog("CMI_A650: GX LIVE rbbm=0x%x cp1=0x%x ao=0x%x->0x%x est_gpu_mhz=%u\n",
        rbbm, cp1, c0, c1, estMhz);

  uint32_t cpWptr = 0;
  if (!startCp) {
    state().gpu = gpu;
    state().smmu = smmu;
    state().gmu = gmu;
    state().g = g;
    state().dmaPa64 = dmaPa64;
    state().cpWptr = 0;
    state().ready = true;
  } else if (cpHwInit(gpu) && cpStart(gpu, g, cpWptr)) {
    if (cpNopTest(gpu, g, cpWptr)) {
      state().gpu = gpu;
      state().smmu = smmu;
      state().gmu = gmu;
      state().g = g;
      state().dmaPa64 = dmaPa64;
      state().cpWptr = cpWptr;
      state().ready = true;
    }
  }
}

} // namespace polaris_a630

#endif
