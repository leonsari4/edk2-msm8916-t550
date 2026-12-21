/** @file
  Real time clock on the PM8916's RTC (SPMI 0x6000), which keeps counting while
  the tablet is switched off.

  The RTC is a 32-bit seconds counter.  SetTime() stores the date as seconds
  since 1970 in it, GetTime() reads it back, before and after the OS has taken
  over (the two SPMI channel pages are runtime MMIO).  The time zone is whatever
  the caller uses (Windows: local time, Linux: normally UTC), as on a PC.

  A counter below 2020 was never set through here (the stock Android kernel only
  lets it count and keeps an offset of its own): GetTime() then reports
  2019-01-01 plus the counter, so that an OS takes its own, later time.

  Registers: Linux drivers/rtc/rtc-pm8xxx.c (pm8941) and the vendor qpnp-rtc.c.
**/

#include <PiDxe.h>

#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/TimeBaseLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>

#define SPMI_APID_MAP(n)     (0x0200F800 + 4 * (n))
#define SPMI_APID_OWNER(n)   (0x0200A700 + 4 * (n))
#define SPMI_APID_COUNT      0x200
#define SPMI_WR_CHAN(n)      (0x02400000 + 0x8000 * (UINTN)(n))
#define SPMI_RD_CHAN(n)      (0x02C00000 + 0x8000 * (UINTN)(n))
#define SPMI_CHAN_SIZE       0x1000
#define SPMI_CMD             0x00
#define SPMI_STATUS          0x08
#define SPMI_WDATA0          0x10
#define SPMI_RDATA0          0x18
#define SPMI_EXT_WRITEL      0
#define SPMI_EXT_READL       1

#define RTC_PPID             0x060      /* SID 0, peripheral 0x60 */
#define RTC_WRITE            0x40       /* 4 bytes, little endian */
#define RTC_CTL              0x46
#define RTC_CTL_ENABLE       BIT7
#define RTC_READ             0x48       /* 4 bytes, little endian */

#define EPOCH_2019           1546300800U
#define EPOCH_2020           1577836800U

STATIC UINTN      mRead;                /* channel pages; 0 = no RTC */
STATIC UINTN      mWrite;
STATIC EFI_EVENT  mVirtualEvent;

STATIC
EFI_STATUS
WaitDone (
  IN UINTN  Chan
  )
{
  UINT32  Status;
  UINTN   Timeout;

  for (Timeout = 1000; Timeout > 0; Timeout--) {
    Status = MmioRead32 (Chan + SPMI_STATUS);
    if ((Status & BIT0) != 0) {
      return ((Status & (BIT1 | BIT2 | BIT3)) != 0) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
    }
    MicroSecondDelay (1);
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
ReadOnce (
  IN  UINT8  Reg,
  OUT UINT8  *Val
  )
{
  EFI_STATUS  Status;

  MmioWrite32 (mRead + SPMI_CMD, (SPMI_EXT_READL << 27) | ((UINT32)Reg << 4));
  Status = WaitDone (mRead);
  if (!EFI_ERROR (Status)) {
    *Val = (UINT8)MmioRead32 (mRead + SPMI_RDATA0);
  }
  return Status;
}

/**
  Single reads can come back as 0 with a good status while the bus is shared
  (seen from Windows drivers): accept a value after 2 equal reads, a 0 after 4.
**/
STATIC
EFI_STATUS
ReadReg (
  IN  UINT8  Reg,
  OUT UINT8  *Val
  )
{
  UINTN  Try;
  UINTN  Same = 0;
  UINT8  Now  = 0;
  UINT8  Last = 0;

  for (Try = 0; Try < 16; Try++) {
    if (EFI_ERROR (ReadOnce (Reg, &Now))) {
      Same = 0;
      continue;
    }
    Same = ((Same != 0) && (Now == Last)) ? Same + 1 : 1;
    Last = Now;
    if (Same >= ((Now == 0) ? 4U : 2U)) {
      *Val = Now;
      return EFI_SUCCESS;
    }
    if (Now == 0) {
      MicroSecondDelay (20);
    }
  }
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
WriteReg (
  IN UINT8  Reg,
  IN UINT8  Val
  )
{
  EFI_STATUS  Status = EFI_DEVICE_ERROR;
  UINTN       Try;

  for (Try = 0; Try < 3 && EFI_ERROR (Status); Try++) {
    MmioWrite32 (mWrite + SPMI_WDATA0, Val);
    MmioWrite32 (mWrite + SPMI_CMD, (SPMI_EXT_WRITEL << 27) | ((UINT32)Reg << 4));
    Status = WaitDone (mWrite);
  }
  return Status;
}

/** The bytes are read one by one while it counts: two readings must be at most 1 s apart. **/
STATIC
EFI_STATUS
ReadCounter (
  OUT UINT32  *Seconds
  )
{
  UINT32  Now;
  UINT32  Last = 0;
  UINTN   Try;
  UINT8   Index;
  UINT8   Val;

  if (mRead == 0) {
    return EFI_NOT_FOUND;
  }
  for (Try = 0; Try < 5; Try++) {
    Now = 0;
    for (Index = 0; Index < 4; Index++) {
      if (EFI_ERROR (ReadReg (RTC_READ + Index, &Val))) {
        return EFI_DEVICE_ERROR;
      }
      Now |= (UINT32)Val << (8 * Index);
    }
    if ((Try != 0) && (Now - Last <= 1)) {
      *Seconds = Now;
      return EFI_SUCCESS;
    }
    Last = Now;
  }
  return EFI_DEVICE_ERROR;
}

EFI_STATUS
EFIAPI
LibGetTime (
  OUT EFI_TIME               *Time,
  OUT EFI_TIME_CAPABILITIES  *Capabilities
  )
{
  UINT32  Seconds;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (EFI_ERROR (ReadCounter (&Seconds))) {
    /* no RTC: time since switch-on, enough for relative time (Windows Boot Manager) */
    Seconds = (UINT32)(GetTimeInNanoSecond (GetPerformanceCounter ()) / 1000000000ULL);
  }
  if (Seconds < EPOCH_2020) {
    Seconds = EPOCH_2019 + (Seconds % (EPOCH_2020 - EPOCH_2019));
  }
  EpochToEfiTime (Seconds, Time);
  if (Capabilities != NULL) {
    Capabilities->Resolution = 1;
    Capabilities->Accuracy   = 50000000;        /* 50 ppm */
    Capabilities->SetsToZero = FALSE;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibSetTime (
  IN EFI_TIME  *Time
  )
{
  UINTN       Epoch;
  UINT32      Seconds;
  UINT32      Back;
  UINT8       Ctl;
  EFI_STATUS  Status;

  if (mWrite == 0) {
    return EFI_UNSUPPORTED;
  }
  if ((Time->Year < 2020) || (Time->Year > 2105)) {
    return EFI_INVALID_PARAMETER;
  }
  Epoch   = EfiTimeToEpoch (Time);
  Seconds = (UINT32)Epoch;

  /* lowest byte 0 first, so that no carry runs into the others while they are written (qpnp-rtc.c) */
  Status = WriteReg (RTC_WRITE, 0);
  if (!EFI_ERROR (Status)) {
    Status = WriteReg (RTC_WRITE + 1, (UINT8)(Seconds >> 8));
  }
  if (!EFI_ERROR (Status)) {
    Status = WriteReg (RTC_WRITE + 2, (UINT8)(Seconds >> 16));
  }
  if (!EFI_ERROR (Status)) {
    Status = WriteReg (RTC_WRITE + 3, (UINT8)(Seconds >> 24));
  }
  if (!EFI_ERROR (Status)) {
    Status = WriteReg (RTC_WRITE, (UINT8)Seconds);
  }
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }
  if (EFI_ERROR (ReadReg (RTC_CTL, &Ctl))) {
    return EFI_DEVICE_ERROR;
  }
  if ((Ctl & RTC_CTL_ENABLE) == 0) {
    Status = WriteReg (RTC_CTL, Ctl | RTC_CTL_ENABLE);
  }
  MicroSecondDelay (100);                       /* the new value shows after a few 32 kHz cycles */
  if (EFI_ERROR (Status) || EFI_ERROR (ReadCounter (&Back)) || (Back - Seconds > 3)) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibGetWakeupTime (
  OUT BOOLEAN   *Enabled,
  OUT BOOLEAN   *Pending,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibSetWakeupTime (
  IN BOOLEAN    Enabled,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

STATIC
VOID
EFIAPI
VirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mRead != 0) {
    EfiConvertPointer (0x0, (VOID **)&mRead);
  }
  if (mWrite != 0) {
    EfiConvertPointer (0x0, (VOID **)&mWrite);
  }
}

/** Runtime MMIO, as Msm8916ResetSystemLib does for PS_HOLD. **/
STATIC
EFI_STATUS
MakeRuntimePage (
  IN UINTN  Page
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;

  Status = gDS->GetMemorySpaceDescriptor (Page, &Desc);
  if (EFI_ERROR (Status) || (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent)) {
    Status = gDS->AddMemorySpace (
                    EfiGcdMemoryTypeMemoryMappedIo,
                    Page,
                    SPMI_CHAN_SIZE,
                    EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP
                    );
  } else {
    Status = gDS->SetMemorySpaceCapabilities (
                    Page,
                    SPMI_CHAN_SIZE,
                    Desc.Capabilities | EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP
                    );
  }
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return gDS->SetMemorySpaceAttributes (
                Page,
                SPMI_CHAN_SIZE,
                EFI_MEMORY_UC | EFI_MEMORY_RUNTIME | EFI_MEMORY_XP
                );
}

EFI_STATUS
EFIAPI
LibRtcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       Apid;
  UINT32      Map;
  UINT32      Owner;
  UINT32      Seconds;
  UINT8       Ctl = 0;

  for (Apid = 0; Apid < SPMI_APID_COUNT; Apid++) {
    Map = MmioRead32 (SPMI_APID_MAP (Apid));
    if ((Map != 0) && (((Map >> 8) & 0xFFF) == RTC_PPID)) {
      break;
    }
  }
  if (Apid == SPMI_APID_COUNT) {
    DEBUG ((DEBUG_ERROR, "RTC: not in the SPMI channel map, time counts from switch-on\n"));
    return EFI_SUCCESS;
  }
  Owner = MmioRead32 (SPMI_APID_OWNER (Apid)) & 0x7;

  Status = MakeRuntimePage (SPMI_RD_CHAN (Apid));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "RTC: read channel: %r\n", Status));
    return EFI_SUCCESS;
  }
  mRead = SPMI_RD_CHAN (Apid);
  if (Owner == 0) {                             /* 0 = the application processor: we may write */
    Status = MakeRuntimePage (SPMI_WR_CHAN (Apid));
    if (!EFI_ERROR (Status)) {
      mWrite = SPMI_WR_CHAN (Apid);
    }
  }
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  VirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mVirtualEvent
                  );
  if (EFI_ERROR (Status)) {                     /* physical addresses must not be used after the hand-over */
    mRead  = 0;
    mWrite = 0;
    DEBUG ((DEBUG_ERROR, "RTC: no address change event: %r\n", Status));
    return EFI_SUCCESS;
  }

  if (!EFI_ERROR (ReadReg (RTC_CTL, &Ctl)) && !EFI_ERROR (ReadCounter (&Seconds))) {
    DEBUG ((DEBUG_ERROR, "RTC: %u s, ctl %02x, owner EE%u%a\n", Seconds, Ctl, Owner,
            (Seconds < EPOCH_2020) ? ", never set" : ""));
  } else {
    DEBUG ((DEBUG_ERROR, "RTC: not readable, owner EE%u\n", Owner));
  }
  return EFI_SUCCESS;
}

VOID
EFIAPI
LibRtcVirtualNotifyEvent (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
}
