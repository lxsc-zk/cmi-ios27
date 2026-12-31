/** @file
  Native Android Boot Image (v0/v1/v2) loader for ARM64 Linux kernels.
  Loads raw ARM64 Image + gzip ramdisk from android_boot.img, merges
  cmdline with the device's captured ABL FDT (android.dtb), updates
  /chosen/linux,initrd-{start,end}, exits Boot Services, disables MMU/D-cache,
  and jumps to the Linux ARM64 entry point (x0 = FDT PA).

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"

#include <Library/FdtLib.h>

#define ANDROID_BOOT_MAGIC       "ANDROID!"
#define ANDROID_BOOT_MAGIC_SIZE  8
#define ANDROID_BOOT_NAME_SIZE   16
#define ANDROID_BOOT_ARGS_SIZE   512
#define ANDROID_BOOT_EXTRA_SIZE  1024

#define ARM64_IMAGE_MAGIC        0x644D5241U  // "ARMd"
#define ARM64_ALIGN_2MB          (2ULL * 1024ULL * 1024ULL)

#pragma pack(1)
typedef struct {
  UINT8   Magic[ANDROID_BOOT_MAGIC_SIZE];
  UINT32  KernelSize;
  UINT32  KernelAddr;
  UINT32  RamdiskSize;
  UINT32  RamdiskAddr;
  UINT32  SecondSize;
  UINT32  SecondAddr;
  UINT32  TagsAddr;
  UINT32  PageSize;
  UINT32  HeaderVersion;
  UINT32  OsVersion;
  CHAR8   Name[ANDROID_BOOT_NAME_SIZE];
  CHAR8   Cmdline[ANDROID_BOOT_ARGS_SIZE];
  UINT32  Id[8];
  CHAR8   ExtraCmdline[ANDROID_BOOT_EXTRA_SIZE];
  UINT32  RecoveryDtboSize;
  UINT64  RecoveryDtboOffset;
  UINT32  HeaderSize;
  UINT32  DtbSize;
  UINT64  DtbAddr;
} ANDROID_BOOT_IMG_HDR_V2;

typedef struct {
  UINT32  Code0;
  UINT32  Code1;
  UINT64  TextOffset;
  UINT64  ImageSize;
  UINT64  Flags;
  UINT64  Res2;
  UINT64  Res3;
  UINT64  Res4;
  UINT32  Magic;
  UINT32  Res5;
} ARM64_LINUX_HEADER;
#pragma pack()

STATIC
UINT64
AlignUp64 (
  IN UINT64  Val,
  IN UINT64  Align
  )
{
  return (Val + Align - 1) & ~(Align - 1);
}

STATIC
VOID
PutBe64 (
  OUT UINT8   *Buf,
  IN  UINT64  Val
  )
{
  Buf[0] = (UINT8)(Val >> 56);
  Buf[1] = (UINT8)(Val >> 48);
  Buf[2] = (UINT8)(Val >> 40);
  Buf[3] = (UINT8)(Val >> 32);
  Buf[4] = (UINT8)(Val >> 24);
  Buf[5] = (UINT8)(Val >> 16);
  Buf[6] = (UINT8)(Val >> 8);
  Buf[7] = (UINT8)(Val);
}

STATIC
VOID
CleanInvalidateRange (
  IN UINTN  Start,
  IN UINTN  Size
  )
{
  UINTN  Addr;
  UINTN  End;

  Addr = Start & ~(UINTN)63;
  End  = Start + Size;
  while (Addr < End) {
    __asm__ __volatile__ ("dc civac, %0" : : "r" (Addr) : "memory");
    Addr += 64;
  }

  __asm__ __volatile__ ("dsb sy" : : : "memory");
}

STATIC
VOID
__attribute__ ((noinline, noreturn))
JumpToArm64Linux (
  IN UINTN  KernelEntry,
  IN UINTN  DtbPhysAddr
  )
{
  __asm__ __volatile__ (
    "msr daifset, #0xf\n"
    "dsb sy\n"
    "mrs x9, sctlr_el1\n"
    "bic x9, x9, #0x1\n"    // Clear M (MMU)
    "bic x9, x9, #0x4\n"    // Clear C (D-cache)
    "bic x9, x9, #0x1000\n" // Clear I (I-cache)
    "msr sctlr_el1, x9\n"
    "isb\n"
    "ic iallu\n"
    "dsb sy\n"
    "isb\n"
    "mov x0, %0\n"
    "mov x1, xzr\n"
    "mov x2, xzr\n"
    "mov x3, xzr\n"
    "br  %1\n"
    :
    : "r" (DtbPhysAddr), "r" (KernelEntry)
    : "x0", "x1", "x2", "x3", "x9", "memory"
    );

  for ( ; ;) {
    __asm__ __volatile__ ("wfe");
  }
}

STATIC
CONST CHAR8 *
FindAsciiSubstr (
  IN CONST CHAR8  *Haystack,
  IN CONST CHAR8  *Needle
  )
{
  UINTN  Hlen;
  UINTN  Nlen;
  UINTN  I;

  if ((Haystack == NULL) || (Needle == NULL)) {
    return NULL;
  }

  Hlen = AsciiStrLen (Haystack);
  Nlen = AsciiStrLen (Needle);
  if ((Nlen == 0) || (Nlen > Hlen)) {
    return NULL;
  }

  for (I = 0; I <= Hlen - Nlen; I++) {
    if (CompareMem (Haystack + I, Needle, Nlen) == 0) {
      return Haystack + I;
    }
  }

  return NULL;
}

STATIC
EFI_STATUS
MergeAndroidCmdline (
  IN  VOID                        *Fdt,
  IN  CONST ANDROID_BOOT_IMG_HDR_V2 *Hdr,
  OUT CHAR8                       *OutBuf,
  IN  UINTN                       OutBufSize
  )
{
  INT32        Chosen;
  CONST CHAR8  *OrigArgs;
  INT32        OrigLen;
  CONST CHAR8  *AblSuffix;
  CONST CHAR8  *ConsolePos;
  CHAR8        BootCmd[ANDROID_BOOT_ARGS_SIZE + ANDROID_BOOT_EXTRA_SIZE + 4];
  UINTN        PrefixLen;

  ZeroMem (OutBuf, OutBufSize);
  ZeroMem (BootCmd, sizeof (BootCmd));

  CopyMem (BootCmd, Hdr->Cmdline, ANDROID_BOOT_ARGS_SIZE);
  BootCmd[ANDROID_BOOT_ARGS_SIZE] = '\0';
  if (Hdr->ExtraCmdline[0] != '\0') {
    UINTN  Len = AsciiStrLen (BootCmd);
    if ((Len > 0) && (Len + 1 < sizeof (BootCmd))) {
      BootCmd[Len++] = ' ';
    }

    AsciiStrnCatS (BootCmd, sizeof (BootCmd), Hdr->ExtraCmdline, ANDROID_BOOT_EXTRA_SIZE);
  }

  OrigArgs = NULL;
  Chosen   = FdtPathOffset (Fdt, "/chosen");
  if (Chosen >= 0) {
    OrigArgs = (CONST CHAR8 *)FdtGetProp (Fdt, Chosen, "bootargs", &OrigLen);
  }

  if ((OrigArgs != NULL) && (OrigLen > 0)) {
    //
    // Preserve leading kernel early-boot flags before "console=" (e.g.
    // ramoops_memreserve=4M rcupdate.rcu_expedited=1 rcu_nocbs=0-7).
    //
    ConsolePos = FindAsciiSubstr (OrigArgs, "console=");
    if ((ConsolePos != NULL) && (ConsolePos > OrigArgs)) {
      PrefixLen = (UINTN)(ConsolePos - OrigArgs);
      if (PrefixLen < OutBufSize / 4) {
        CopyMem (OutBuf, OrigArgs, PrefixLen);
        OutBuf[PrefixLen] = '\0';
      }
    }

    AsciiStrCatS (OutBuf, OutBufSize, BootCmd);

    //
    // Append Qualcomm ABL hardware/display suffix starting from
    // "androidboot.verifiedbootstate=", stripping any recovery-captured
    // "androidboot.vbmeta.*" and "androidboot.veritymode=*" tokens so
    // normal Android first_stage_init (libfs_avb) will not fail with
    // "total vbmeta size mismatch: 9088 (expected: 1024)".
    //
    AblSuffix = FindAsciiSubstr (OrigArgs, "androidboot.verifiedbootstate=");
    if (AblSuffix != NULL) {
      CONST CHAR8  *P = AblSuffix;
      while (*P != '\0') {
        CONST CHAR8  *TokStart;
        UINTN        TokLen;
        while (*P == ' ' || *P == '\t') {
          P++;
        }

        if (*P == '\0') {
          break;
        }

        TokStart = P;
        while (*P != '\0' && *P != ' ' && *P != '\t') {
          P++;
        }

        TokLen = (UINTN)(P - TokStart);
        if ((TokLen >= 19 && CompareMem (TokStart, "androidboot.vbmeta.", 19) == 0) ||
            (TokLen >= 23 && CompareMem (TokStart, "androidboot.veritymode=", 23) == 0))
        {
          continue;
        }

        {
          UINTN  CurLen = AsciiStrLen (OutBuf);
          if (CurLen + 1 + TokLen + 1 < OutBufSize) {
            if (CurLen > 0 && OutBuf[CurLen - 1] != ' ') {
              OutBuf[CurLen++] = ' ';
            }

            CopyMem (OutBuf + CurLen, TokStart, TokLen);
            OutBuf[CurLen + TokLen] = '\0';
          }
        }
      }
    }
  } else {
    AsciiStrCpyS (OutBuf, OutBufSize, BootCmd);
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ExitBootServicesClean (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  EFI_MEMORY_DESCRIPTOR  *Map;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  UINTN                  Try;

  Map     = NULL;
  MapSize = 0;

  for (Try = 0; Try < 8; Try++) {
    Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      if (Map != NULL) {
        FreePool (Map);
      }

      MapSize += 4096;
      Map      = AllocatePool (MapSize);
      if (Map == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
    }

    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = gBS->ExitBootServices (ImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }
  }

  return Status;
}

EFI_STATUS
UniXNUBootAndroid (
  IN EFI_HANDLE     ImageHandle,
  IN UNIXNU_CONFIG  *Config,
  IN UNIXNU_ENTRY   *Entry
  )
{
  EFI_STATUS               Status;
  VOID                     *BootImg;
  UINTN                    BootImgSize;
  VOID                     *RawDtb;
  UINTN                    RawDtbSize;
  ANDROID_BOOT_IMG_HDR_V2  *Hdr;
  UINT32                   PageSize;
  UINTN                    KernelOff;
  UINTN                    RamdiskOff;
  ARM64_LINUX_HEADER       *ArmHdr;
  UINT64                   TextOff;
  UINT64                   ImageSize;
  EFI_PHYSICAL_ADDRESS     KernelAlloc;
  UINTN                    KernelPages;
  UINTN                    KernelEntry;
  EFI_PHYSICAL_ADDRESS     RamdiskAlloc;
  UINTN                    RamdiskPages;
  EFI_PHYSICAL_ADDRESS     FdtAlloc;
  UINTN                    FdtPages;
  UINTN                    FdtBufSize;
  INT32                    Chosen;
  INT32                    FdtErr;
  UINT8                    Be64[8];
  CHAR8                    MergedCmd[3072];

  (VOID)Config;
  BootImg      = NULL;
  RawDtb       = NULL;
  KernelAlloc  = 0;
  RamdiskAlloc = 0;
  FdtAlloc     = 0;

  if ((Entry->Path == NULL) || (Entry->Dtb == NULL)) {
    UniXNULog ("android: entry requires both 'path' (android_boot.img) and 'dtb' (android.dtb)");
    return EFI_INVALID_PARAMETER;
  }

  Status = UniXNUReadFile (Entry->Volume, Entry->Path, &BootImg, &BootImgSize);
  if (EFI_ERROR (Status)) {
    UniXNULog ("android: cannot read %s: %r", Entry->Path, Status);
    return Status;
  }

  if (BootImgSize < sizeof (ANDROID_BOOT_IMG_HDR_V2)) {
    UniXNULog ("android: boot image too small (%u bytes)", (UINT32)BootImgSize);
    Status = EFI_LOAD_ERROR;
    goto Fail;
  }

  Hdr = (ANDROID_BOOT_IMG_HDR_V2 *)BootImg;
  if (CompareMem (Hdr->Magic, ANDROID_BOOT_MAGIC, ANDROID_BOOT_MAGIC_SIZE) != 0) {
    UniXNULog ("android: invalid ANDROID! magic in %s", Entry->Path);
    Status = EFI_LOAD_ERROR;
    goto Fail;
  }

  PageSize   = (Hdr->PageSize != 0) ? Hdr->PageSize : 4096;
  KernelOff  = PageSize;
  RamdiskOff = KernelOff + (UINTN)AlignUp64 (Hdr->KernelSize, PageSize);
  if ((KernelOff + Hdr->KernelSize > BootImgSize) ||
      (RamdiskOff + Hdr->RamdiskSize > BootImgSize))
  {
    UniXNULog ("android: truncated boot image (ksz=%u rsz=%u total=%u)", Hdr->KernelSize, Hdr->RamdiskSize, (UINT32)BootImgSize);
    Status = EFI_LOAD_ERROR;
    goto Fail;
  }

  ArmHdr = (ARM64_LINUX_HEADER *)((UINT8 *)BootImg + KernelOff);
  if (ArmHdr->Magic != ARM64_IMAGE_MAGIC) {
    UniXNULog ("android: kernel is not uncompressed ARM64 Image (magic=0x%08x)", ArmHdr->Magic);
    Status = EFI_UNSUPPORTED;
    goto Fail;
  }

  TextOff   = ArmHdr->TextOffset;
  ImageSize = (ArmHdr->ImageSize >= Hdr->KernelSize) ? ArmHdr->ImageSize : Hdr->KernelSize;

  UniXNULog (
    "android: v%u ksz=%u imgSz=0x%lx textOff=0x%lx rsz=%u",
    Hdr->HeaderVersion,
    Hdr->KernelSize,
    ImageSize,
    TextOff,
    Hdr->RamdiskSize
    );

  //
  // Load device DTB (captured from /sys/firmware/fdt).
  //
  Status = UniXNUReadFile (Entry->Volume, Entry->Dtb, &RawDtb, &RawDtbSize);
  if (EFI_ERROR (Status)) {
    UniXNULog ("android: cannot read dtb %s: %r", Entry->Dtb, Status);
    goto Fail;
  }

  //
  // Allocate 2 MiB-aligned + TextOff contiguous physical memory for Linux Image.
  //
  KernelPages = (UINTN)EFI_SIZE_TO_PAGES (ImageSize + TextOff + ARM64_ALIGN_2MB);
  Status      = gBS->AllocatePages (AllocateAnyPages, EfiLoaderData, KernelPages, &KernelAlloc);
  if (EFI_ERROR (Status)) {
    UniXNULog ("android: AllocatePages(kernel, %u pages) failed: %r", (UINT32)KernelPages, Status);
    goto Fail;
  }

  KernelEntry = (UINTN)AlignUp64 (KernelAlloc, ARM64_ALIGN_2MB) + (UINTN)TextOff;
  ZeroMem ((VOID *)KernelEntry, (UINTN)ImageSize);
  CopyMem ((VOID *)KernelEntry, (UINT8 *)BootImg + KernelOff, Hdr->KernelSize);

  //
  // Allocate contiguous physical memory for ramdisk.
  //
  if (Hdr->RamdiskSize > 0) {
    RamdiskPages = (UINTN)EFI_SIZE_TO_PAGES (Hdr->RamdiskSize);
    Status       = gBS->AllocatePages (AllocateAnyPages, EfiLoaderData, RamdiskPages, &RamdiskAlloc);
    if (EFI_ERROR (Status)) {
      UniXNULog ("android: AllocatePages(ramdisk) failed: %r", Status);
      goto Fail;
    }

    CopyMem ((VOID *)(UINTN)RamdiskAlloc, (UINT8 *)BootImg + RamdiskOff, Hdr->RamdiskSize);
  }

  //
  // Prepare writable FDT with merged bootargs and initrd addresses.
  //
  FdtBufSize = RawDtbSize + 65536;
  FdtPages   = (UINTN)EFI_SIZE_TO_PAGES (FdtBufSize);
  Status     = gBS->AllocatePages (AllocateAnyPages, EfiLoaderData, FdtPages, &FdtAlloc);
  if (EFI_ERROR (Status)) {
    UniXNULog ("android: AllocatePages(fdt) failed: %r", Status);
    goto Fail;
  }

  FdtErr = FdtOpenInto (RawDtb, (VOID *)(UINTN)FdtAlloc, (INT32)FdtBufSize);
  if (FdtErr != 0) {
    UniXNULog ("android: FdtOpenInto failed: %d", FdtErr);
    Status = EFI_LOAD_ERROR;
    goto Fail;
  }

  MergeAndroidCmdline ((VOID *)(UINTN)FdtAlloc, Hdr, MergedCmd, sizeof (MergedCmd));

  Chosen = FdtPathOffset ((VOID *)(UINTN)FdtAlloc, "/chosen");
  if (Chosen < 0) {
    Chosen = FdtAddSubnode ((VOID *)(UINTN)FdtAlloc, 0, "chosen");
  }

  if (Chosen >= 0) {
    FdtSetProp ((VOID *)(UINTN)FdtAlloc, Chosen, "bootargs", MergedCmd, (UINT32)(AsciiStrLen (MergedCmd) + 1));
    if (Hdr->RamdiskSize > 0) {
      PutBe64 (Be64, (UINT64)RamdiskAlloc);
      FdtSetProp ((VOID *)(UINTN)FdtAlloc, Chosen, "linux,initrd-start", Be64, 8);
      PutBe64 (Be64, (UINT64)RamdiskAlloc + (UINT64)Hdr->RamdiskSize);
      FdtSetProp ((VOID *)(UINTN)FdtAlloc, Chosen, "linux,initrd-end", Be64, 8);
    }
  }

  FdtPack ((VOID *)(UINTN)FdtAlloc);

  UniXNULog (
    "android: jumping entry=0x%lx dtb=0x%lx initrd=0x%lx..0x%lx",
    (UINT64)KernelEntry,
    (UINT64)FdtAlloc,
    (UINT64)RamdiskAlloc,
    (UINT64)RamdiskAlloc + Hdr->RamdiskSize
    );

  //
  // Free temporary file buffers before ExitBootServices.
  //
  FreePool (BootImg);
  FreePool (RawDtb);
  BootImg = NULL;
  RawDtb  = NULL;

  //
  // Flush Kernel, Ramdisk, FDT and trampoline code to PoC before disabling D-cache.
  //
  CleanInvalidateRange (KernelEntry, (UINTN)ImageSize);
  if (Hdr->RamdiskSize > 0) {
    CleanInvalidateRange ((UINTN)RamdiskAlloc, Hdr->RamdiskSize);
  }

  CleanInvalidateRange ((UINTN)FdtAlloc, FdtBufSize);
  CleanInvalidateRange ((UINTN)&JumpToArm64Linux & ~(UINTN)4095, 4096);

  Status = ExitBootServicesClean (ImageHandle);
  if (EFI_ERROR (Status)) {
    UniXNULog ("android: ExitBootServices failed: %r", Status);
    return Status;
  }

  JumpToArm64Linux (KernelEntry, (UINTN)FdtAlloc);

Fail:
  if (BootImg != NULL) {
    FreePool (BootImg);
  }

  if (RawDtb != NULL) {
    FreePool (RawDtb);
  }

  if (KernelAlloc != 0) {
    gBS->FreePages (KernelAlloc, KernelPages);
  }

  if (RamdiskAlloc != 0) {
    gBS->FreePages (RamdiskAlloc, RamdiskPages);
  }

  if (FdtAlloc != 0) {
    gBS->FreePages (FdtAlloc, FdtPages);
  }

  return Status;
}
