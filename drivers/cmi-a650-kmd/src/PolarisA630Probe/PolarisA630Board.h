/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef POLARIS_A630_BOARD_H
#define POLARIS_A630_BOARD_H

/*
 * Xiaomi Mi 10 Pro (cmi / Qualcomm SM8250 Kona) Adreno 650v3 board resources.
 * Extracted strictly from MIUI device tree (cmi_miui.dts), iomem_miui.txt,
 * interrupts_miui.txt, and kgsl_a650.txt.
 */

#define POLARIS_A630_GPU_BASE                 0x03D00000ULL
#define POLARIS_A630_GPU_BYTES                0x00040000ULL
#define POLARIS_A630_GPU_CX_DBGC_BASE         0x03D61000ULL
#define POLARIS_A630_GPU_CX_DBGC_BYTES        0x00000800ULL
#define POLARIS_A630_GPU_CX_MEM_BASE          0x03D9E000ULL
#define POLARIS_A630_GPU_CX_MEM_BYTES         0x00001000ULL
#define POLARIS_A630_GMU_BASE                 0x03D6A000ULL
#define POLARIS_A630_GMU_BYTES                0x00030000ULL
#define POLARIS_A630_GMU_PDC_BASE             0x0B290000ULL
#define POLARIS_A630_GMU_PDC_BYTES            0x00010000ULL
#define POLARIS_A630_SMMU_BASE                0x03DA0000ULL
#define POLARIS_A630_SMMU_BYTES               0x00010000ULL
#define POLARIS_A630_GPUCC_BASE               0x03D90000ULL
#define POLARIS_A630_GPUCC_BYTES              0x00009000ULL
#define POLARIS_A630_GCC_BASE                 0x00100000ULL
#define POLARIS_A630_GCC_BYTES                0x001F0000ULL
#define POLARIS_A630_PDC_BASE                 0x0B290000ULL
#define POLARIS_A630_PDC_BYTES                0x00010000ULL
#define POLARIS_A630_RSCC_BASE                0x03DE0000ULL
#define POLARIS_A630_RSCC_BYTES               0x00010000ULL
#define CMI_A650_LLCC_BCAST_BASE              0x09600000ULL
#define CMI_A650_LLCC_BCAST_BYTES             0x00050000ULL

/* GICv3 INTIDs (SPI + 32) from cmi_miui.dts & interrupts_miui.txt */
#define POLARIS_A630_GPU_IRQ_SPI              300U
#define POLARIS_A630_GPU_IRQ_INTID            (POLARIS_A630_GPU_IRQ_SPI + 32U) /* 332 */
#define POLARIS_A630_GMU_HFI_IRQ_SPI          304U
#define POLARIS_A630_GMU_HFI_IRQ_INTID        (POLARIS_A630_GMU_HFI_IRQ_SPI + 32U) /* 336 */
#define POLARIS_A630_GMU_IRQ_SPI              305U
#define POLARIS_A630_GMU_IRQ_INTID            (POLARIS_A630_GMU_IRQ_SPI + 32U) /* 337 */
#define POLARIS_A630_SMMU_GLOBAL_IRQ0_SPI     672U /* 0x2a0 -> INTID 704 */
#define POLARIS_A630_SMMU_GLOBAL_IRQ1_SPI     673U /* 0x2a1 -> INTID 705 */
#define POLARIS_A630_SMMU_CONTEXT_IRQ_FIRST_SPI 678U /* 0x2a6 -> INTID 710 */
#define POLARIS_A630_SMMU_CONTEXT_IRQ_COUNT   8U

/* QSMMU-v500 Stream IDs from cmi_miui.dts */
#define POLARIS_A630_GPU_SID                  0U
#define POLARIS_A630_GPU_SID_MASK             0x401U
#define POLARIS_A630_GPU_SECURE_SID_A         2U
#define POLARIS_A630_GPU_SECURE_SID_B         2U
#define POLARIS_A630_GPU_SID_COUNT            3U
#define CMI_A650_GMU_USER_SID                 4U
#define CMI_A650_GMU_KERNEL_SID               5U
#define CMI_A650_GMU_SID_MASK                 0x400U

/* qcom,chipid from cmi_miui.dts: 0x06050002 (Adreno 650v3) */
#define POLARIS_A630_CHIP_ID_REV0             0x06050000U
#define POLARIS_A630_CHIP_ID_REV1             0x06050002U
#define POLARIS_A630_CHIP_ID_DT_DECLARED      0x06050002U
#define POLARIS_A630_DT_INITIAL_PWRLEVEL      5U

/* SM8250 Adreno 650v3 geometry & UBWC 4.0 */
#define CMI_A650_GMEM_BYTES                   0x00120000U /* 1152 KB (SZ_1M + SZ_128K) */
#define CMI_A650_HIGHEST_BANK_BIT             16U         /* LPDDR5 */
#define CMI_A650_UBWC_VERSION                 4U          /* UBWC 4.0 */
#define CMI_A650_UBWC_SWIZZLE                 0x6U        /* LVL2 | LVL3 */

#endif
