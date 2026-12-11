/* SimpleFbDxe: Simple FrameBuffer */
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <PiDxe.h>
#include <Protocol/GraphicsOutput.h>
#include <Uefi.h>

/// Defines
/*
 * Convert enum video_log2_bpp to bytes and bits. Note we omit the outer
 * brackets to allow multiplication by fractional pixels.
 */
#define VNBYTES(bpix) (1 << (bpix)) / 8
#define VNBITS(bpix) (1 << (bpix))

#define FB_BITS_PER_PIXEL (32)
#define FB_BYTES_PER_PIXEL (FB_BITS_PER_PIXEL / 8)

/*
 * Bits per pixel selector. Each value n is such that the bits-per-pixel is
 * 2 ^ n
 */
enum video_log2_bpp {
  VIDEO_BPP1 = 0,
  VIDEO_BPP2,
  VIDEO_BPP4,
  VIDEO_BPP8,
  VIDEO_BPP16,
  VIDEO_BPP32,
};

typedef struct {
  VENDOR_DEVICE_PATH DisplayDevicePath;
  EFI_DEVICE_PATH    EndDevicePath;
} DISPLAY_DEVICE_PATH;

DISPLAY_DEVICE_PATH mDisplayDevicePath = {
    {{HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
          (UINT8)(sizeof(VENDOR_DEVICE_PATH)),
          (UINT8)((sizeof(VENDOR_DEVICE_PATH)) >> 8),
      }},
     EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID},
    {END_DEVICE_PATH_TYPE,
     END_ENTIRE_DEVICE_PATH_SUBTYPE,
     {sizeof(EFI_DEVICE_PATH_PROTOCOL), 0}}};

/// Declares

//
// Mode 0 is the whole panel.  With an on-screen keyboard
// (PcdTouchKeyboardHeight != 0) mode 1 is the same framebuffer without the
// bottom keyboard strip; it is the initial mode, so GraphicsConsole (whose
// 800x600 default does not exist here) keeps text above the keyboard.  The
// keyboard driver switches back to mode 0 before an OS loader runs.
//
#define SIMPLEFB_MAX_MODES 2

STATIC EFI_GRAPHICS_OUTPUT_MODE_INFORMATION mModeInfo[SIMPLEFB_MAX_MODES];
STATIC FRAME_BUFFER_CONFIGURE              *mFrameBufferBltLibConfigure[SIMPLEFB_MAX_MODES];
STATIC UINTN                                mFrameBufferBltLibConfigureSize[SIMPLEFB_MAX_MODES];
STATIC UINT32                               mModeCount;

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber,
    OUT UINTN *SizeOfInfo, OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info);

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber);

STATIC
EFI_STATUS
EFIAPI
DisplayBlt(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
    IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *            BltBuffer,
    OPTIONAL IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation,
    IN UINTN SourceX, IN UINTN SourceY, IN UINTN DestinationX,
    IN UINTN DestinationY, IN UINTN Width, IN UINTN Height,
    IN UINTN Delta OPTIONAL);

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mDisplay = {
    DisplayQueryMode, DisplaySetMode, DisplayBlt, NULL};

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber,
    OUT UINTN *SizeOfInfo, OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info)
{
  EFI_STATUS Status;

  if ((This == NULL) || (SizeOfInfo == NULL) || (Info == NULL) ||
      (ModeNumber >= mModeCount)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->AllocatePool(
      EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
      (VOID **)Info);
  if (EFI_ERROR(Status)) {
    return Status;
  }

  *SizeOfInfo = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  CopyMem(*Info, &mModeInfo[ModeNumber], sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber)
{
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
  EFI_TPL                               Tpl;

  if (ModeNumber >= mModeCount) {
    return EFI_UNSUPPORTED;
  }

  Info = &mModeInfo[ModeNumber];

  Tpl = gBS->RaiseTPL(TPL_NOTIFY);
  mDisplay.Mode->Mode = ModeNumber;
  CopyMem(mDisplay.Mode->Info, Info, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));
  mDisplay.Mode->FrameBufferSize =
      (UINTN)Info->PixelsPerScanLine * Info->VerticalResolution * FB_BYTES_PER_PIXEL;

  /* UEFI: SetMode clears the visible screen to black. */
  ZeroMem((VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->FrameBufferSize);
  gBS->RestoreTPL(Tpl);

  WriteBackInvalidateDataCacheRange(
      (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->FrameBufferSize);

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplayBlt(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
    IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *            BltBuffer,
    OPTIONAL IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation,
    IN UINTN SourceX, IN UINTN SourceY, IN UINTN DestinationX,
    IN UINTN DestinationY, IN UINTN Width, IN UINTN Height,
    IN UINTN Delta OPTIONAL)
{

  RETURN_STATUS Status;
  EFI_TPL       Tpl;
  //
  // We have to raise to TPL_NOTIFY, so we make an atomic write to the frame
  // buffer. We would not want a timer based event (Cursor, ...) to come in
  // while we are doing this operation.
  //
  Tpl    = gBS->RaiseTPL(TPL_NOTIFY);
  Status = FrameBufferBlt(
      mFrameBufferBltLibConfigure[mDisplay.Mode->Mode], BltBuffer, BltOperation,
      SourceX, SourceY, DestinationX, DestinationY, Width, Height, Delta);
  gBS->RestoreTPL(Tpl);

  WriteBackInvalidateDataCacheRange(
      (void *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->FrameBufferSize);

  return RETURN_ERROR(Status) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

STATIC
EFI_STATUS
ConfigureBlt(IN UINT32 ModeNumber)
{
  RETURN_STATUS Status;

  mFrameBufferBltLibConfigureSize[ModeNumber] = 0;
  Status = FrameBufferBltConfigure(
      (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, &mModeInfo[ModeNumber],
      NULL, &mFrameBufferBltLibConfigureSize[ModeNumber]);
  if (Status != RETURN_BUFFER_TOO_SMALL) {
    return EFI_DEVICE_ERROR;
  }

  mFrameBufferBltLibConfigure[ModeNumber] =
      AllocatePool(mFrameBufferBltLibConfigureSize[ModeNumber]);
  if (mFrameBufferBltLibConfigure[ModeNumber] == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = FrameBufferBltConfigure(
      (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, &mModeInfo[ModeNumber],
      mFrameBufferBltLibConfigure[ModeNumber],
      &mFrameBufferBltLibConfigureSize[ModeNumber]);
  return RETURN_ERROR(Status) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
SimpleFbDxeInitialize(
    IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{

  EFI_STATUS Status             = EFI_SUCCESS;
  EFI_HANDLE hUEFIDisplayHandle = NULL;
  UINT32     Index;
  UINT32     InitialMode;

  /* Retrieve simple frame buffer from pre-SEC bootloader */
  DEBUG(
      (EFI_D_ERROR,
       "SimpleFbDxe: Retrieve MIPI FrameBuffer parameters from PCD\n"));
  UINT32 MipiFrameBufferAddr   = FixedPcdGet32(PcdMipiFrameBufferAddress);
  UINT32 MipiFrameBufferWidth  = FixedPcdGet32(PcdMipiFrameBufferWidth);
  UINT32 MipiFrameBufferHeight = FixedPcdGet32(PcdMipiFrameBufferHeight);
  UINT32 KeyboardHeight        = FixedPcdGet32(PcdTouchKeyboardHeight);

  /* Sanity check */
  if (MipiFrameBufferAddr == 0 || MipiFrameBufferWidth == 0 ||
      MipiFrameBufferHeight == 0) {
    DEBUG((EFI_D_ERROR, "SimpleFbDxe: Invalid FrameBuffer parameters\n"));
    return EFI_DEVICE_ERROR;
  }

  /* Prepare struct */
  if (mDisplay.Mode == NULL) {
    Status = gBS->AllocatePool(
        EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE),
        (VOID **)&mDisplay.Mode);

    ASSERT_EFI_ERROR(Status);
    if (EFI_ERROR(Status))
      return Status;

    ZeroMem(mDisplay.Mode, sizeof(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE));
  }

  if (mDisplay.Mode->Info == NULL) {
    Status = gBS->AllocatePool(
        EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
        (VOID **)&mDisplay.Mode->Info);

    ASSERT_EFI_ERROR(Status);
    if (EFI_ERROR(Status))
      return Status;

    ZeroMem(mDisplay.Mode->Info, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));
  }

  /* SimpleFB runs on a8r8g8b8 (VIDEO_BPP32) */
  mModeCount = 1;
  mModeInfo[0].Version              = 0;
  mModeInfo[0].HorizontalResolution = MipiFrameBufferWidth;
  mModeInfo[0].VerticalResolution   = MipiFrameBufferHeight;
  mModeInfo[0].PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  mModeInfo[0].PixelsPerScanLine    = MipiFrameBufferWidth;

  if ((KeyboardHeight != 0) && (KeyboardHeight < MipiFrameBufferHeight / 2)) {
    CopyMem(&mModeInfo[1], &mModeInfo[0], sizeof(mModeInfo[0]));
    mModeInfo[1].VerticalResolution = MipiFrameBufferHeight - KeyboardHeight;
    mModeCount = 2;
  }
  InitialMode = mModeCount - 1;

  mDisplay.Mode->MaxMode         = mModeCount;
  mDisplay.Mode->Mode            = InitialMode;
  mDisplay.Mode->SizeOfInfo      = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mDisplay.Mode->FrameBufferBase = (EFI_PHYSICAL_ADDRESS)MipiFrameBufferAddr;
  CopyMem(mDisplay.Mode->Info, &mModeInfo[InitialMode], sizeof(mModeInfo[0]));
  mDisplay.Mode->FrameBufferSize =
      (UINTN)MipiFrameBufferWidth * mModeInfo[InitialMode].VerticalResolution *
      FB_BYTES_PER_PIXEL;

  //
  // Create the FrameBufferBltLib configuration for every mode.
  //
  for (Index = 0; Index < mModeCount; Index++) {
    Status = ConfigureBlt(Index);
    if (EFI_ERROR(Status)) {
      DEBUG((EFI_D_ERROR, "SimpleFbDxe: blt config for mode %u: %r\n", Index, Status));
      return Status;
    }
  }

  /* Clear the whole panel, including a keyboard strip. */
  ZeroMem((void *)(UINTN)MipiFrameBufferAddr,
          (UINTN)MipiFrameBufferWidth * MipiFrameBufferHeight * FB_BYTES_PER_PIXEL);
  WriteBackInvalidateDataCacheRange(
      (void *)(UINTN)MipiFrameBufferAddr,
      (UINTN)MipiFrameBufferWidth * MipiFrameBufferHeight * FB_BYTES_PER_PIXEL);

  DEBUG((EFI_D_ERROR, "SimpleFbDxe: %u mode(s), starting in %ux%u\n",
         mModeCount, mModeInfo[InitialMode].HorizontalResolution,
         mModeInfo[InitialMode].VerticalResolution));

  /* Register handle */
  Status = gBS->InstallMultipleProtocolInterfaces(
      &hUEFIDisplayHandle, &gEfiDevicePathProtocolGuid, &mDisplayDevicePath,
      &gEfiGraphicsOutputProtocolGuid, &mDisplay, NULL);

  ASSERT_EFI_ERROR(Status);

  return Status;
}
