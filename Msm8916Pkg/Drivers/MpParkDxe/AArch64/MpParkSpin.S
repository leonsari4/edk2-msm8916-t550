//
// Secondary core entry for MSM8916 (ACPI parking protocol).
//
// MpParkDxe copies everything between MpParkSpinStart and MpParkSpinEnd to
// the start of the reserved "MPPark Code" region (PARK_BASE) and asks
// TrustZone to start every secondary core there (SCM BOOT_SET_ADDR_MC,
// AArch64 cold boot).  The code is position independent and runs with the
// MMU and caches off, so all memory accesses are device accesses and see the
// OS writes directly.
//
// Mailbox of CPU n (ACPI "Multi-processor Startup for ARM Platforms"):
//   PARK_BASE + 0x1000 * (n + 1)
//     +0x000  UINT32 ProcessorId   (written last by the OS)
//     +0x008  UINT64 JumpAddress
//     +0x800  firmware area: UINT32 'ALIV' marker, +0x804 CurrentEL at entry
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

  .section .text.MpParkSpin, "ax"
  .balign 16
  .global MpParkSpinStart
  .global MpParkSpinEnd

MpParkSpinStart:
  msr     daifset, #0xf

  // TrustZone/hyp should enter at EL1 like the boot CPU.  If we are at EL2
  // anyway, set up a plain AArch64 EL1 and drop to it.
  mrs     x0, CurrentEL
  ubfx    x0, x0, #2, #2
  cmp     x0, #2
  b.ne    1f

  mov     x1, #(1 << 31)              // HCR_EL2.RW: EL1 is AArch64
  msr     hcr_el2, x1
  mrs     x1, cnthctl_el2
  orr     x1, x1, #3                  // EL1PCTEN | EL1PCEN
  msr     cnthctl_el2, x1
  msr     cntvoff_el2, xzr
  mrs     x1, midr_el1
  msr     vpidr_el2, x1
  mrs     x1, mpidr_el1
  msr     vmpidr_el2, x1
  mov     x1, #0x33ff                 // CPTR_EL2: no FP/SIMD traps
  msr     cptr_el2, x1
  msr     hstr_el2, xzr
  movz    x1, #0x0800
  movk    x1, #0x30d0, lsl #16        // SCTLR_EL1 RES1 bits, MMU/caches off
  msr     sctlr_el1, x1
  mov     x1, #0x3c5                  // EL1h, DAIF masked
  msr     spsr_el2, x1
  adr     x1, 1f
  msr     elr_el2, x1
  isb
  eret

1:
  // EL1: make sure the MMU and data cache are off.
  mrs     x1, sctlr_el1
  bic     x1, x1, #1                  // M
  bic     x1, x1, #4                  // C
  msr     sctlr_el1, x1
  isb

  mrs     x2, mpidr_el1
  and     x2, x2, #0xff               // Aff0 = core = ACPI processor UID
  adr     x3, MpParkSpinStart         // PARK_BASE (code runs from there)
  add     x4, x2, #1
  add     x4, x3, x4, lsl #12         // this core's mailbox

  mrs     x5, CurrentEL
  str     w5, [x4, #0x804]
  movz    w6, #0x4c41
  movk    w6, #0x5649, lsl #16        // 'ALIV'
  str     w6, [x4, #0x800]
  dsb     sy

2:
  ldr     w7, [x4]                    // ProcessorId
  cmp     w7, w2
  b.ne    3f
  ldr     x8, [x4, #8]                // JumpAddress
  cbz     x8, 3f
  str     xzr, [x4, #8]               // acknowledge (protocol v1.1)
  dsb     sy
  mov     x0, x4                      // x0 = mailbox address
  mov     x1, xzr
  mov     x2, xzr
  mov     x3, xzr
  br      x8

3:
  mov     x9, #2000
4:
  subs    x9, x9, #1
  b.ne    4b
  b       2b

  .balign 16
MpParkSpinEnd:
