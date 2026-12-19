/*
 * spmi.c - PMIC register access through the SPMI PMIC arbiter (v2).
 *
 * Port of the SpmiFindApid/SpmiRead/SpmiWrite helpers of the T550 UEFI
 * (Msm8916Pkg/Drivers/UsbHostDxe), which run on the tablet.  Reads use the
 * observer channel, writes the apps (EE0) channel of the peripheral's APID.
 * Callers serialise access to one peripheral.
 */
#include "t550hw.h"

#define SPMI_CMD        0x00
#define SPMI_STATUS     0x08
#define SPMI_WDATA0     0x10
#define SPMI_RDATA0     0x18
#define SPMI_OP_EXT_WRITEL  0
#define SPMI_OP_EXT_READL   1

NTSTATUS T550SpmiOpen(PT550_SPMI_PERIPH P, ULONG Base)
{
    T550_MMIO core;
    T550_MMIO cnfg;
    NTSTATUS  s;
    ULONG     ppid = (Base >> 8) & 0xFFF;   /* SID << 8 | PID */
    ULONG     apid;

    RtlZeroMemory(P, sizeof(*P));
    P->Base = Base & 0xFFFF00;
    P->Apid = SPMI_NO_APID;

    s = T550MmioMap(&core, SPMI_CORE_BASE, 0x1000);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    for (apid = 0; 0x800 + 4 * apid < 0x1000; apid++) {
        ULONG v = T550Rd(&core, 0x800 + 4 * apid);

        if (v != 0 && ((v >> 8) & 0xFFF) == ppid) {
            P->Apid = (USHORT)apid;
            break;
        }
    }
    T550MmioUnmap(&core);
    if (P->Apid == SPMI_NO_APID) {
        return STATUS_NOT_FOUND;
    }

    s = T550MmioMap(&cnfg, SPMI_CNFG_BASE, 0x1000);
    if (NT_SUCCESS(s)) {
        P->Owner = (UCHAR)(T550Rd(&cnfg, 0x700 + 4 * P->Apid) & 0x7);
        T550MmioUnmap(&cnfg);
    }

    s = T550MmioMap(&P->Wr, SPMI_CHNLS_BASE + 0x8000ULL * P->Apid, 0x1000);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    s = T550MmioMap(&P->Rd, SPMI_OBSRVR_BASE + 0x8000ULL * P->Apid, 0x1000);
    if (!NT_SUCCESS(s)) {
        T550MmioUnmap(&P->Wr);
        return s;
    }
    P->Open = TRUE;
    return STATUS_SUCCESS;
}

VOID T550SpmiClose(PT550_SPMI_PERIPH P)
{
    T550MmioUnmap(&P->Wr);
    T550MmioUnmap(&P->Rd);
    P->Open = FALSE;
}

static NTSTATUS SpmiWaitDone(PT550_MMIO Chan)
{
    ULONG t;

    for (t = 0; t < 1000; t++) {
        ULONG st = T550Rd(Chan, SPMI_STATUS);

        if (st & 0x1) {
            if (st & 0x4) {
                return STATUS_ACCESS_DENIED;
            }
            return (st & 0xA) ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

NTSTATUS T550SpmiRead(PT550_SPMI_PERIPH P, UCHAR Reg, UCHAR *Val)
{
    NTSTATUS s;

    if (!P->Open) {
        return STATUS_DEVICE_NOT_READY;
    }
    T550Wr(&P->Rd, SPMI_CMD, (SPMI_OP_EXT_READL << 27) | ((ULONG)Reg << 4));
    s = SpmiWaitDone(&P->Rd);
    if (NT_SUCCESS(s)) {
        *Val = (UCHAR)(T550Rd(&P->Rd, SPMI_RDATA0) & 0xFF);
    }
    return s;
}

NTSTATUS T550SpmiWrite(PT550_SPMI_PERIPH P, UCHAR Reg, UCHAR Val)
{
    if (!P->Open) {
        return STATUS_DEVICE_NOT_READY;
    }
    T550Wr(&P->Wr, SPMI_WDATA0, Val);
    T550Wr(&P->Wr, SPMI_CMD, (SPMI_OP_EXT_WRITEL << 27) | ((ULONG)Reg << 4));
    return SpmiWaitDone(&P->Wr);
}
