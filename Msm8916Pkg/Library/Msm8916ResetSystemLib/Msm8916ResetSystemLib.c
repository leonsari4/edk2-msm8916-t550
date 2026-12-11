/** @file
  ResetSystemLib for MSM8916 / APQ8016 without PSCI.

  The stock Samsung TrustZone on SM-T550 does not implement PSCI, so the
  ArmSmcPsciResetSystemLib SMCs never return.  This library resets the SoC
  the same way LK does: it drops PS_HOLD (MPM2_MPM_PS_HOLD) and lets the
  PMIC act on it.  The PMIC PS_HOLD reset type is configured to "hard reset"
  by PlatformBootManagerLib before an OS is started.

  The PS_HOLD page is registered as EFI_MEMORY_RUNTIME MMIO so the OS maps
  it for ResetSystem() after SetVirtualAddressMap().

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>

#include <Guid/EventGroup.h>

#define MSM8916_PS_HOLD_PAGE    0x004AB000ULL
#define MSM8916_PS_HOLD_OFFSET  0x0
#define MSM8916_PS_HOLD_LENGTH  SIZE_4KB

STATIC UINTN      mPsHoldBase = (UINTN)MSM8916_PS_HOLD_PAGE;
STATIC EFI_EVENT  mVirtualAddressChangeEvent = NULL;

STATIC
VOID
Msm8916DropPsHold (
  VOID
  )
{
  ArmDataSynchronizationBarrier ();
  MmioWrite32 (mPsHoldBase + MSM8916_PS_HOLD_OFFSET, 0);
  ArmDataSynchronizationBarrier ();

  //
  // The PMIC takes a few milliseconds to act on PS_HOLD.
  //
  CpuDeadLoop ();
}

/**
  This function causes a system-wide reset (cold reset).
**/
VOID
EFIAPI
ResetCold (
  VOID
  )
{
  Msm8916DropPsHold ();
}

/**
  This function causes a system-wide initialization (warm reset).
**/
VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  Msm8916DropPsHold ();
}

/**
  This function causes the system to enter a power state equivalent
  to the ACPI G2/S5 or G3 states.

  Shutting the PMIC down requires reprogramming PON over SPMI, which is not
  available at runtime here; fall back to a reset so the call never hangs.
**/
VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  Msm8916DropPsHold ();
}

/**
  This function causes a systemwide reset. The exact type of the reset is
  defined by the EFI_GUID that follows the Null-terminated Unicode string passed
  into ResetData.
**/
VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  Msm8916DropPsHold ();
}

/**
  The ResetSystem function resets the entire platform.
**/
VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  switch (ResetType) {
    case EfiResetWarm:
      ResetWarm ();
      break;

    case EfiResetShutdown:
      ResetShutdown ();
      break;

    case EfiResetPlatformSpecific:
      ResetPlatformSpecific (DataSize, ResetData);
      break;

    case EfiResetCold:
    default:
      ResetCold ();
      break;
  }
}

STATIC
VOID
EFIAPI
Msm8916ResetVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EfiConvertPointer (0x0, (VOID **)&mPsHoldBase);
}

/**
  Mark the PS_HOLD page as runtime MMIO and track its virtual address.
**/
EFI_STATUS
EFIAPI
Msm8916ResetSystemLibConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;

  Status = gDS->GetMemorySpaceDescriptor (MSM8916_PS_HOLD_PAGE, &Desc);
  if (EFI_ERROR (Status) || (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent)) {
    Status = gDS->AddMemorySpace (
                    EfiGcdMemoryTypeMemoryMappedIo,
                    MSM8916_PS_HOLD_PAGE,
                    MSM8916_PS_HOLD_LENGTH,
                    EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP
                    );
  } else {
    Status = gDS->SetMemorySpaceCapabilities (
                    MSM8916_PS_HOLD_PAGE,
                    MSM8916_PS_HOLD_LENGTH,
                    Desc.Capabilities | EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP
                    );
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8916Reset: PS_HOLD space setup failed: %r\n", Status));
  }

  Status = gDS->SetMemorySpaceAttributes (
                  MSM8916_PS_HOLD_PAGE,
                  MSM8916_PS_HOLD_LENGTH,
                  EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8916Reset: PS_HOLD runtime attribute failed: %r\n", Status));
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  Msm8916ResetVirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mVirtualAddressChangeEvent
                  );
  ASSERT_EFI_ERROR (Status);

  return EFI_SUCCESS;
}
