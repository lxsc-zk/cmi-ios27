/** @file
  Entry execution.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"

#include <Guid/Fdt.h>
#include <Protocol/UniXNULoader.h>

//
// Qualcomm PMIC PON protocol (from QcomPkg EFIPmicPon.h) for real hardware
// reboot-to-recovery and reboot-to-fastboot on SM8250 (PM8150).
//
#define UNIXNU_PM_PON_SOFT_SPARE  3

typedef EFI_STATUS (EFIAPI *UNIXNU_PM_PON_GET_SPARE_REG)(
  IN  UINT32  PmicDeviceIndex,
  IN  UINT32  SpareReg,
  OUT UINT8   *DataPtr
  );

typedef EFI_STATUS (EFIAPI *UNIXNU_PM_PON_SET_SPARE_REG)(
  IN UINT32  PmicDeviceIndex,
  IN UINT32  SpareReg,
  IN UINT8   SetValue,
  IN UINT8   Mask
  );

typedef struct {
  UINT64                       Revision;
  UNIXNU_PM_PON_GET_SPARE_REG  GetSpareReg;
  UNIXNU_PM_PON_SET_SPARE_REG  SetSpareReg;
} UNIXNU_QCOM_PMIC_PON_PROTOCOL;

STATIC CONST EFI_GUID  mQcomPmicPonProtocolGuid = {
  0x97044b58, 0xfea4, 0x4ad0,
  { 0x9d, 0x0b, 0xe4, 0x17, 0xd6, 0x0f, 0x11, 0xa1 }
};

//
// Reboot into a Qualcomm ABL target mode via PM8150 PON_SOFT_RB_SPARE
// bits [7:1] (mode << 1, mask 0xFE):
//   Mode 1 (0x02) = recovery (TWRP)
//   Mode 2 (0x04) = bootloader (Fastboot)
//
STATIC
VOID
QcomRebootWithMode (
  IN UINT8         PonMode,
  IN CONST CHAR16  *ReasonStr
  )
{
  EFI_STATUS                     Status;
  UNIXNU_QCOM_PMIC_PON_PROTOCOL  *PmicPon;
  UINT8                          Val;

  Val    = (UINT8)(PonMode << 1);
  Status = gBS->LocateProtocol ((EFI_GUID *)&mQcomPmicPonProtocolGuid, NULL, (VOID **)&PmicPon);
  if (!EFI_ERROR (Status) && (PmicPon != NULL) && (PmicPon->SetSpareReg != NULL)) {
    Status = PmicPon->SetSpareReg (0, UNIXNU_PM_PON_SOFT_SPARE, Val, 0xFE);
    UniXNULog ("action: PMIC PON_SOFT_SPARE set 0x%02x (%s): %r", Val, ReasonStr, Status);
  } else {
    UniXNULog ("action: PMIC PON protocol unavailable (%r), trying ResetPlatformSpecific '%s'", Status, ReasonStr);
    gRT->ResetSystem (EfiResetPlatformSpecific, EFI_SUCCESS, StrSize (ReasonStr), (VOID *)ReasonStr);
  }

  gBS->Stall (50000);
  gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
  gBS->Stall (50000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}

STATIC
EFI_STATUS
RunAction (
  IN UNIXNU_ENTRY  *Entry
  )
{
  switch (Entry->Action) {
    case UniXNUActionReset:
      UniXNULog ("action: reset");
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      break;
    case UniXNUActionShutdown:
      UniXNULog ("action: shutdown");
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      break;
    case UniXNUActionRecovery:
      UniXNULog ("action: reboot to recovery");
      QcomRebootWithMode (0x01, L"recovery");
      break;
    case UniXNUActionFastboot:
      UniXNULog ("action: reboot to fastboot");
      QcomRebootWithMode (0x02, L"bootloader");
      break;
    case UniXNUActionExit:
      UniXNULog ("action: exit");
      return EFI_SUCCESS;
    default:
      break;
  }

  return EFI_UNSUPPORTED;
}

//
// Seam for Darwin-style payloads; see Docs/Boundaries.md.
//
STATIC
EFI_STATUS
RunXnu (
  IN UNIXNU_CONFIG *Config,
  IN UNIXNU_ENTRY  *Entry,
  IN VOID      *Fdt,
  IN UINTN     FdtSize,
  IN VOID      *Ramdisk,
  IN UINTN     RamdiskSize
  )
{
  EFI_STATUS                     Status;
  UNIXNU_LOADER_PROTOCOL  *Loader;
  UNIXNU_LOADER_BOOT_REQUEST     Request;
  UNIXNU_LOADER_KEXT             *Kexts;
  UINTN                         KextCount;

  Status = gBS->LocateProtocol (&gUniXNULoaderProtocolGuid, NULL, (VOID **)&Loader);
  if (EFI_ERROR (Status)) {
    UniXNULog ("xnu: no loader protocol installed; UniXNU does not provide one");
    return EFI_UNSUPPORTED;
  }

  if (((Loader->Revision != UNIXNU_LOADER_REVISION_1) &&
       (Loader->Revision != UNIXNU_LOADER_REVISION)) || (Loader->Boot == NULL))
  {
    UniXNULog ("xnu: unsupported loader revision or missing Boot callback");
    return EFI_UNSUPPORTED;
  }

  Status = UniXNUStageKexts (Config, Entry, &Kexts, &KextCount);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((KextCount != 0) && (Loader->Revision == UNIXNU_LOADER_REVISION_1)) {
    UniXNULog ("xnu: loader revision 1 cannot accept kexts");
    UniXNUFreeKexts (Kexts, KextCount);
    return EFI_UNSUPPORTED;
  }

  ZeroMem (&Request, sizeof (Request));
  Request.Volume         = Entry->Volume;
  Request.KernelPath     = Entry->Path;
  Request.BootArgs       = Entry->Args;
  Request.DeviceTree     = Fdt;
  Request.DeviceTreeSize = FdtSize;
  Request.Ramdisk        = Ramdisk;
  Request.RamdiskSize    = RamdiskSize;
  Request.Kexts          = Kexts;
  Request.KextCount      = KextCount;
  UniXNULog ("xnu: handing off %u staged kext(s) to loader", (UINT32)KextCount);
  Status = Loader->Boot (Loader, &Request);
  UniXNUFreeKexts (Kexts, KextCount);
  return Status;
}

EFI_STATUS
UniXNUBootEntry (
  IN EFI_HANDLE  ImageHandle,
  IN UNIXNU_CONFIG   *Config,
  IN UNIXNU_ENTRY    *Entry
  )
{
  EFI_STATUS                 Status;
  VOID                       *Fdt;
  UINTN                      FdtSize;
  VOID                       *Initrd;
  UINTN                      InitrdSize;
  EFI_HANDLE                 InitrdHandle;
  EFI_DEVICE_PATH_PROTOCOL   *Path;
  EFI_HANDLE                 Image;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  UINTN                      ExitDataSize;
  CHAR16                     *ExitData;
  VOID                       *FirmwareFdt;

  UniXNULog ("boot: entry '%a' (%s)", (Entry->Id != NULL) ? Entry->Id : "?", Entry->Title);

  if (Entry->KextConfigError) {
    UniXNULog ("kext: invalid entry configuration; boot refused");
    return EFI_INVALID_PARAMETER;
  }

  if (Entry->Type == UniXNUEntryAction) {
    return RunAction (Entry);
  }

  if (Entry->Type == UniXNUEntryAndroid) {
    return UniXNUBootAndroid (ImageHandle, Config, Entry);
  }

  Fdt          = NULL;
  FdtSize      = 0;
  Initrd       = NULL;
  InitrdSize   = 0;
  InitrdHandle = NULL;

  UniXNUSetEntryVariables (Entry);

  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gFdtTableGuid, &FirmwareFdt))) {
    FirmwareFdt = NULL;
  }

  Status = UniXNUPrepareDeviceTree (Config, Entry, &Fdt, &FdtSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Entry->Initrd != NULL) {
    Status = UniXNUReadFile (Entry->Volume, Entry->Initrd, &Initrd, &InitrdSize);
    if (EFI_ERROR (Status)) {
      UniXNULog ("boot: cannot read initrd %s: %r", Entry->Initrd, Status);
      goto Done;
    }

    if (Entry->Type != UniXNUEntryXnu) {
      Status = UniXNUInstallInitrd (Initrd, InitrdSize, &InitrdHandle);
      if (EFI_ERROR (Status)) {
        UniXNULog ("boot: cannot publish initrd: %r", Status);
        goto Done;
      }

      UniXNULog ("boot: initrd %s, %u bytes on LoadFile2 initrd media", Entry->Initrd, (UINT32)InitrdSize);
    }
  }

  if (Entry->Type == UniXNUEntryXnu) {
    Status = RunXnu (Config, Entry, Fdt, FdtSize, Initrd, InitrdSize);
    goto Done;
  }

  //
  // efi and linux: a Linux kernel with the EFI stub is an EFI image whose
  // command line is its LoadOptions; initrd and DTB are published above.
  //
  Path = UniXNUResolveImagePath (Entry->Volume, Entry->Path);
  if (Path == NULL) {
    UniXNULog ("boot: cannot resolve %s", Entry->Path);
    Status = EFI_NOT_FOUND;
    goto Done;
  }

  Image  = NULL;
  Status = gBS->LoadImage (FALSE, ImageHandle, Path, NULL, 0, &Image);
  FreePool (Path);
  if (EFI_ERROR (Status)) {
    if ((Status == EFI_SECURITY_VIOLATION) && (Image != NULL)) {
      gBS->UnloadImage (Image);
    }

    UniXNULog ("boot: LoadImage %s: %r", Entry->Path, Status);
    goto Done;
  }

  if ((Entry->Args != NULL) &&
      !EFI_ERROR (gBS->HandleProtocol (Image, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)))
  {
    Loaded->LoadOptions     = Entry->Args;
    Loaded->LoadOptionsSize = (UINT32)StrSize (Entry->Args);
  }

  UniXNULog ("boot: starting %s", Entry->Path);
  ExitData     = NULL;
  ExitDataSize = 0;
  Status       = gBS->StartImage (Image, &ExitDataSize, &ExitData);
  UniXNULog ("boot: %s returned %r", Entry->Path, Status);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }

Done:
  //
  // The payload came back: put the firmware's own tree back so the next
  // entry starts from the same state.
  //
  if (Fdt != NULL) {
    gBS->InstallConfigurationTable (&gFdtTableGuid, FirmwareFdt);
  }

  UniXNUUninstallInitrd (InitrdHandle);
  if (Initrd != NULL) {
    FreePool (Initrd);
  }

  return Status;
}
