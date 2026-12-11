/** @file
  Start the secondary Cortex-A53 cores of MSM8916 / APQ8016 and park them
  for the ACPI parking protocol, so Windows can use all four cores.

  The stock Samsung TrustZone on SM-T550 has no PSCI.  Samsung's own kernel
  starts the cores with "qcom,arm-cortex-acc": tell TrustZone the boot
  address (SCM BOOT_SET_ADDR_MC) and power the core up through its ACC
  registers.  This is the same sequence lk2nd uses for 64-bit kernels
  (lk2nd/smp/cpu-boot.c and cortex-a.c).  If the firmware does implement
  PSCI, PSCI CPU_ON is used instead.

  Every secondary core runs the small loop in AArch64/MpParkSpin.S from the
  reserved "MPPark Code" region and waits for the OS to write its mailbox.
  The MADT (Prebuilt_8916/gen_madt.py) lists all four cores with their
  mailbox addresses, but only CPU0 is enabled in the table.  At ReadyToBoot
  this driver sets the Enabled flag for every core that reported in, so the
  OS never waits for a core that did not start.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <Library/ArmLib.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <IndustryStandard/Acpi.h>
#include <Guid/Acpi.h>
#include <Guid/EventGroup.h>

//
// Must match DeviceMemoryMap.h ("MPPark Code") and gen_madt.py (PARK_BASE).
//
#define PARK_BASE             0x80300000UL
#define PARK_SIZE             0x00040000UL
#define MAILBOX(n)            (PARK_BASE + 0x1000UL * ((n) + 1))
#define MB_PROCESSOR_ID       0x000
#define MB_JUMP_ADDRESS       0x008
#define MB_ALIVE              0x800
#define MB_CURRENT_EL         0x804
#define ALIVE_MAGIC           0x56494C41 /* 'ALIV' */
#define SCM_INDIRECT_OFFSET   0xF00      /* SCM extra arguments, page 0 */
#define SPIN_CODE_MAX         SCM_INDIRECT_OFFSET

#define CPU_COUNT             4
#define ALIVE_TIMEOUT_US      100000

//
// Per-core ACC (msm8916.dtsi / stock DT: clock-controller@b088000 ...).
//
#define ACC_BASE(n)           (0x0B088000UL + 0x10000UL * (n))
#define CPU_PWR_CTL           0x04
#define APC_PWR_GATE_CTL      0x14

#define CPU_PWR_CTL_CLAMP           BIT0
#define CPU_PWR_CTL_CORE_MEM_CLAMP  BIT1
#define CPU_PWR_CTL_CORE_MEM_HS     BIT3
#define CPU_PWR_CTL_CORE_RST        BIT4
#define CPU_PWR_CTL_COREPOR_RST     BIT5
#define CPU_PWR_CTL_CORE_PWRD_UP    BIT7

#define APC_PWR_GATE_CTL_GHDS_EN      BIT0
#define APC_PWR_GATE_CTL_GHDS_CNT(c)  ((UINT32)(c) << 24)

//
// Qualcomm SCM (ARMv8 SMC calling convention, SMC32 / SiP owner).
//
#define SCM_SIP_FNID(svc, cmd)        (0x02000000U | (((svc) << 8) | (cmd)))
#define SCM_SVC_BOOT                  0x01
#define SCM_SVC_INFO                  0x06
#define SCM_IS_CALL_AVAIL             0x01
#define SCM_BOOT_SET_ADDR_MC          0x11
#define SCM_BOOT_MC_FLAG_AARCH64      BIT0
#define SCM_BOOT_MC_FLAG_COLDBOOT     BIT1

#define PSCI_0_2_FN_PSCI_VERSION      0x84000000U
#define PSCI_0_2_FN64_CPU_ON          0xC4000003U
#define PSCI_RET_NOT_SUPPORTED        (-1)

extern UINT8  MpParkSpinStart[];
extern UINT8  MpParkSpinEnd[];

STATIC UINT32     mAliveMask;
STATIC EFI_EVENT  mReadyToBootEvent;
STATIC EFI_EVENT  mExitBootServicesEvent;

STATIC
INT32
SmcCall (
  IN  UINTN  Function,
  IN  UINTN  Arg1,
  IN  UINTN  Arg2,
  IN  UINTN  Arg3,
  IN  UINTN  Arg4,
  IN  UINTN  Arg5,
  OUT UINTN  *Ret1 OPTIONAL
  )
{
  ARM_SMC_ARGS  Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = Function;
  Args.Arg1 = Arg1;
  Args.Arg2 = Arg2;
  Args.Arg3 = Arg3;
  Args.Arg4 = Arg4;
  Args.Arg5 = Arg5;
  ArmCallSmc (&Args);

  if (Ret1 != NULL) {
    *Ret1 = Args.Arg1;
  }

  return (INT32)(UINT32)Args.Arg0;
}

/**
  ARMv8 SCM: IS_CALL_AVAILABLE.  Returns TRUE if the call returned success
  and reported the function as available.
**/
STATIC
BOOLEAN
ScmIsCallAvailable (
  IN UINT32  FunctionId
  )
{
  INT32  Ret;
  UINTN  Avail = 0;

  Ret = SmcCall (SCM_SIP_FNID (SCM_SVC_INFO, SCM_IS_CALL_AVAIL), 1,
                 FunctionId, 0, 0, 0, &Avail);
  return (BOOLEAN)((Ret == 0) && ((UINT32)Avail == 1));
}

/**
  SCM BOOT_SET_ADDR_MC for all cores, AArch64 cold boot (lk2nd
  cpu_boot_set_addr()).  Six arguments: three in x2-x4, the rest in an
  indirect list of 32-bit words whose physical address goes in x5.
**/
STATIC
INT32
ScmSetColdBootAddress (
  IN UINTN  Address
  )
{
  UINTN  List = PARK_BASE + SCM_INDIRECT_OFFSET;
  UINTN  Index;

  for (Index = 0; Index < 10; Index++) {
    MmioWrite32 (List + 4 * Index, 0);
  }

  MmioWrite32 (List + 0, 0xFFFFFFFF);     // affinity level 2: all
  MmioWrite32 (List + 4, 0xFFFFFFFF);     // reserved: all
  MmioWrite32 (List + 8, SCM_BOOT_MC_FLAG_AARCH64 | SCM_BOOT_MC_FLAG_COLDBOOT);
  ArmDataSynchronizationBarrier ();

  return SmcCall (SCM_SIP_FNID (SCM_SVC_BOOT, SCM_BOOT_SET_ADDR_MC),
                  6,                       // MAKE_SCM_ARGS(6), all values
                  Address,
                  0xFFFFFFFF,              // affinity level 0: all
                  0xFFFFFFFF,              // affinity level 1: all
                  List,
                  NULL);
}

/**
  Cortex-A53 power-up through the core's ACC (lk2nd cpu_boot_cortex_a()).
  The L2 cache is already powered: CPU0 runs from it.
**/
STATIC
VOID
AccPowerUpCore (
  IN UINTN  Cpu
  )
{
  UINTN   Base = ACC_BASE (Cpu);
  UINT32  PwrCtl;

  PwrCtl = CPU_PWR_CTL_CLAMP | CPU_PWR_CTL_CORE_MEM_CLAMP |
           CPU_PWR_CTL_CORE_RST | CPU_PWR_CTL_COREPOR_RST;
  MmioWrite32 (Base + CPU_PWR_CTL, PwrCtl);
  ArmDataSynchronizationBarrier ();

  MmioWrite32 (Base + APC_PWR_GATE_CTL,
               APC_PWR_GATE_CTL_GHDS_EN | APC_PWR_GATE_CTL_GHDS_CNT (16));
  ArmDataSynchronizationBarrier ();
  MicroSecondDelay (2);

  PwrCtl &= ~CPU_PWR_CTL_CORE_MEM_CLAMP;
  MmioWrite32 (Base + CPU_PWR_CTL, PwrCtl);
  ArmDataSynchronizationBarrier ();

  PwrCtl |= CPU_PWR_CTL_CORE_MEM_HS;
  MmioWrite32 (Base + CPU_PWR_CTL, PwrCtl);
  ArmDataSynchronizationBarrier ();
  MicroSecondDelay (2);

  PwrCtl &= ~CPU_PWR_CTL_CLAMP;
  MmioWrite32 (Base + CPU_PWR_CTL, PwrCtl);
  ArmDataSynchronizationBarrier ();
  MicroSecondDelay (2);

  PwrCtl &= ~(CPU_PWR_CTL_CORE_RST | CPU_PWR_CTL_COREPOR_RST);
  MmioWrite32 (Base + CPU_PWR_CTL, PwrCtl);
  ArmDataSynchronizationBarrier ();

  PwrCtl |= CPU_PWR_CTL_CORE_PWRD_UP;
  MmioWrite32 (Base + CPU_PWR_CTL, PwrCtl);
  ArmDataSynchronizationBarrier ();
}

STATIC
BOOLEAN
WaitForCore (
  IN UINTN  Cpu
  )
{
  UINTN  Waited;

  for (Waited = 0; Waited < ALIVE_TIMEOUT_US; Waited += 100) {
    if (MmioRead32 (MAILBOX (Cpu) + MB_ALIVE) == ALIVE_MAGIC) {
      return TRUE;
    }
    MicroSecondDelay (100);
  }

  return (BOOLEAN)(MmioRead32 (MAILBOX (Cpu) + MB_ALIVE) == ALIVE_MAGIC);
}

/**
  Enable the GICC entries of the cores that came up and fix the checksum.
**/
STATIC
VOID
PatchMadt (
  VOID
  )
{
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp = NULL;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Table;
  UINTN                                         Count;
  UINTN                                         Index;
  UINT8                                         *Ptr;
  UINT8                                         *End;
  UINTN                                         Enabled = 0;

  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid,
                                                 (VOID **)&Rsdp)) ||
      (Rsdp == NULL) || (Rsdp->XsdtAddress == 0)) {
    DEBUG ((DEBUG_ERROR, "MpPark: no ACPI 2.0 XSDT, MADT not patched\n"));
    return;
  }

  Xsdt  = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
  Count = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);

  for (Index = 0; Index < Count; Index++) {
    Table = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)ReadUnaligned64 (
              (UINT64 *)((UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER) +
                         Index * sizeof (UINT64)));
    if ((Table == NULL) ||
        (Table->Signature != EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE)) {
      continue;
    }

    Ptr = (UINT8 *)Table + sizeof (EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER);
    End = (UINT8 *)Table + Table->Length;
    while (Ptr + 2 <= End) {
      UINT8  Type   = Ptr[0];
      UINT8  Length = Ptr[1];

      if ((Length < 2) || (Ptr + Length > End)) {
        break;
      }

      if ((Type == EFI_ACPI_6_0_GIC) &&
          (Length >= sizeof (EFI_ACPI_6_0_GIC_STRUCTURE))) {
        EFI_ACPI_6_0_GIC_STRUCTURE  *Gicc = (EFI_ACPI_6_0_GIC_STRUCTURE *)Ptr;
        UINT32                      Uid   = Gicc->AcpiProcessorUid;

        if ((Uid < CPU_COUNT) && ((mAliveMask & (1U << Uid)) != 0)) {
          Gicc->Flags |= EFI_ACPI_6_0_GIC_ENABLED;
        }
        if ((Gicc->Flags & EFI_ACPI_6_0_GIC_ENABLED) != 0) {
          Enabled++;
        }
      }

      Ptr += Length;
    }

    Table->Checksum = 0;
    Table->Checksum = CalculateCheckSum8 ((UINT8 *)Table, Table->Length);
    DEBUG ((DEBUG_ERROR, "MpPark: MADT patched, %u of %u cores enabled\n",
            (UINT32)Enabled, CPU_COUNT));
    return;
  }

  DEBUG ((DEBUG_ERROR, "MpPark: MADT not found\n"));
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PatchMadt ();
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  //
  // Last firmware line on screen before the OS kernel runs.  If Windows
  // stops at its logo after this line, the hang is in the kernel, not in
  // the firmware or the boot loader.
  //
  DEBUG ((DEBUG_ERROR, "ExitBootServices: OS kernel starting (cores mask %x)\n",
          mAliveMask));
}

STATIC
VOID
StartSecondaryCores (
  VOID
  )
{
  UINTN    SpinSize = (UINTN)(MpParkSpinEnd - MpParkSpinStart);
  UINTN    BootCpu  = (UINTN)(ArmReadMpidr () & 0xFF);
  UINTN    Index;
  UINTN    Cpu;
  INT32    Ret;
  INT32    PsciVersion;
  BOOLEAN  UsePsci = FALSE;

  if ((SpinSize == 0) || (SpinSize > SPIN_CODE_MAX) || ((SpinSize & 3) != 0)) {
    DEBUG ((DEBUG_ERROR, "MpPark: bad spin code size %u\n", (UINT32)SpinSize));
    return;
  }

  if (BootCpu >= CPU_COUNT) {
    DEBUG ((DEBUG_ERROR, "MpPark: unexpected boot CPU MPIDR %lx\n", ArmReadMpidr ()));
    return;
  }

  mAliveMask = 1U << BootCpu;

  //
  // Spin code and mailboxes.  The region is mapped uncached, so plain
  // aligned word writes go straight to memory.
  //
  for (Index = 0; Index < SpinSize; Index += 4) {
    MmioWrite32 (PARK_BASE + Index, ReadUnaligned32 ((UINT32 *)(MpParkSpinStart + Index)));
  }

  for (Cpu = 0; Cpu < CPU_COUNT; Cpu++) {
    MmioWrite32 (MAILBOX (Cpu) + MB_PROCESSOR_ID, 0xFFFFFFFF);
    MmioWrite32 (MAILBOX (Cpu) + 0x004, 0);
    MmioWrite64 (MAILBOX (Cpu) + MB_JUMP_ADDRESS, 0);
    MmioWrite32 (MAILBOX (Cpu) + MB_ALIVE, 0);
    MmioWrite32 (MAILBOX (Cpu) + MB_CURRENT_EL, 0);
  }

  ArmDataSynchronizationBarrier ();
  ArmInstructionSynchronizationBarrier ();

  if (!ScmIsCallAvailable (SCM_SIP_FNID (SCM_SVC_INFO, SCM_IS_CALL_AVAIL))) {
    DEBUG ((DEBUG_ERROR, "MpPark: no ARMv8 SCM interface, secondary cores stay off\n"));
    return;
  }

  PsciVersion = SmcCall (PSCI_0_2_FN_PSCI_VERSION, 0, 0, 0, 0, 0, NULL);
  if (PsciVersion != PSCI_RET_NOT_SUPPORTED) {
    DEBUG ((DEBUG_ERROR, "MpPark: PSCI %u.%u present, using CPU_ON\n",
            (UINT32)PsciVersion >> 16, (UINT32)PsciVersion & 0xFFFF));
    UsePsci = TRUE;
  } else {
    if (!ScmIsCallAvailable (SCM_SIP_FNID (SCM_SVC_BOOT, SCM_BOOT_SET_ADDR_MC))) {
      DEBUG ((DEBUG_ERROR, "MpPark: SCM BOOT_SET_ADDR_MC unavailable, secondary cores stay off\n"));
      return;
    }

    Ret = ScmSetColdBootAddress (PARK_BASE);
    DEBUG ((DEBUG_ERROR, "MpPark: no PSCI, SCM boot address %lx: %d\n",
            (UINT64)PARK_BASE, Ret));
    if (Ret != 0) {
      return;
    }
  }

  for (Cpu = 0; Cpu < CPU_COUNT; Cpu++) {
    if (Cpu == BootCpu) {
      continue;
    }

    if (UsePsci) {
      Ret = SmcCall (PSCI_0_2_FN64_CPU_ON, Cpu, PARK_BASE, 0, 0, 0, NULL);
      if (Ret != 0) {
        DEBUG ((DEBUG_ERROR, "MpPark: CPU%u PSCI CPU_ON failed: %d\n", (UINT32)Cpu, Ret));
        continue;
      }
    } else {
      DEBUG ((DEBUG_ERROR, "MpPark: CPU%u power-up via ACC %lx\n",
              (UINT32)Cpu, (UINT64)ACC_BASE (Cpu)));
      AccPowerUpCore (Cpu);
    }

    if (WaitForCore (Cpu)) {
      mAliveMask |= 1U << Cpu;
      DEBUG ((DEBUG_ERROR, "MpPark: CPU%u parked (entered at EL%u)\n",
              (UINT32)Cpu, (MmioRead32 (MAILBOX (Cpu) + MB_CURRENT_EL) >> 2) & 3));
    } else {
      DEBUG ((DEBUG_ERROR, "MpPark: CPU%u did not start\n", (UINT32)Cpu));
    }
  }
}

EFI_STATUS
EFIAPI
MpParkDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  StartSecondaryCores ();
  DEBUG ((DEBUG_ERROR, "MpPark: cores up mask %x\n", mAliveMask));

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnReadyToBoot,
                               NULL, &gEfiEventReadyToBootGuid,
                               &mReadyToBootEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MpPark: ReadyToBoot event: %r\n", Status));
  }

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnExitBootServices,
                               NULL, &gEfiEventExitBootServicesGuid,
                               &mExitBootServicesEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MpPark: ExitBootServices event: %r\n", Status));
  }

  return EFI_SUCCESS;
}
