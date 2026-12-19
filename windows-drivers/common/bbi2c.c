/*
 * bbi2c.c - bit-banged I2C master on TLMM GPIOs.
 *
 * Port of Msm8916Pkg/Library/GpioI2cLib (proven on the T550 with the
 * maXTouch and the MAX77849).  Both lines are open drain: the output latch
 * stays 0, driving low = output enable on, releasing = output enable off
 * (the pull-up makes the high level).  A slave may stretch SCL; every
 * release waits for the line to read high, with a timeout.
 *
 * The CFG register values for "released" and "driven low" are computed once
 * in T550I2cInit, so each line change is one register write.
 */
#include "t550hw.h"

#define I2C_STRETCH_TIMEOUT_US  5000
#define I2C_RISE_TIMEOUT_US     1000

static __forceinline VOID SdaLow(PT550_I2C b)     { T550Wr(b->Tlmm, TLMM_CFG(b->Sda), b->SdaCfgOut); }
static __forceinline VOID SdaRelease(PT550_I2C b) { T550Wr(b->Tlmm, TLMM_CFG(b->Sda), b->SdaCfgIn); }
static __forceinline VOID SclLow(PT550_I2C b)     { T550Wr(b->Tlmm, TLMM_CFG(b->Scl), b->SclCfgOut); }
static __forceinline VOID SclRelease(PT550_I2C b) { T550Wr(b->Tlmm, TLMM_CFG(b->Scl), b->SclCfgIn); }
static __forceinline ULONG SdaGet(PT550_I2C b)    { return T550TlmmGet(b->Tlmm, b->Sda); }
static __forceinline ULONG SclGet(PT550_I2C b)    { return T550TlmmGet(b->Tlmm, b->Scl); }
static __forceinline VOID Half(PT550_I2C b)       { KeStallExecutionProcessor(b->HalfUs); }

static NTSTATUS WaitHigh(PT550_I2C b, ULONG Gpio, ULONG TimeoutUs)
{
    ULONG t = TimeoutUs;

    while (!T550TlmmGet(b->Tlmm, Gpio)) {
        if (t-- == 0) {
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS SclHigh(PT550_I2C b)
{
    SclRelease(b);
    return WaitHigh(b, b->Scl, I2C_STRETCH_TIMEOUT_US);
}

static NTSTATUS Start(PT550_I2C b)
{
    NTSTATUS s;

    /* idle -> START: SDA falls while SCL is high */
    SdaRelease(b);
    s = WaitHigh(b, b->Sda, I2C_RISE_TIMEOUT_US);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    s = SclHigh(b);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    Half(b);
    SdaLow(b);
    Half(b);
    SclLow(b);
    Half(b);
    return STATUS_SUCCESS;
}

static VOID Stop(PT550_I2C b)
{
    /* STOP: SDA rises while SCL is high */
    SdaLow(b);
    Half(b);
    (VOID)SclHigh(b);
    Half(b);
    SdaRelease(b);
    (VOID)WaitHigh(b, b->Sda, I2C_RISE_TIMEOUT_US);
    Half(b);
    Half(b);
}

static NTSTATUS WriteByte(PT550_I2C b, UCHAR Byte)
{
    NTSTATUS s;
    LONG     bit;
    ULONG    nack;

    for (bit = 7; bit >= 0; bit--) {
        if (Byte & (1u << bit)) {
            SdaRelease(b);
        } else {
            SdaLow(b);
        }
        Half(b);
        s = SclHigh(b);
        if (!NT_SUCCESS(s)) {
            return s;
        }
        Half(b);
        SclLow(b);
        Half(b);
    }

    /* ACK bit: the slave pulls SDA low */
    SdaRelease(b);
    Half(b);
    s = SclHigh(b);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    Half(b);
    nack = SdaGet(b);
    SclLow(b);
    Half(b);
    SdaRelease(b);
    return nack ? STATUS_DEVICE_DATA_ERROR : STATUS_SUCCESS;
}

static NTSTATUS ReadByte(PT550_I2C b, UCHAR *Byte, BOOLEAN Ack)
{
    NTSTATUS s;
    ULONG    bit;
    UCHAR    v = 0;

    SdaRelease(b);
    for (bit = 0; bit < 8; bit++) {
        Half(b);
        s = SclHigh(b);
        if (!NT_SUCCESS(s)) {
            return s;
        }
        Half(b);
        v = (UCHAR)((v << 1) | (SdaGet(b) ? 1 : 0));
        SclLow(b);
        Half(b);
    }

    /* master ACK (low) or NACK (released) */
    if (Ack) {
        SdaLow(b);
    } else {
        SdaRelease(b);
    }
    Half(b);
    s = SclHigh(b);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    Half(b);
    SclLow(b);
    Half(b);
    SdaRelease(b);
    *Byte = v;
    return STATUS_SUCCESS;
}

VOID T550I2cRecover(PT550_I2C b)
{
    ULONG n;

    SdaRelease(b);
    SclRelease(b);
    Half(b);
    /* A slave holding SDA low is clocked out with up to nine pulses. */
    for (n = 0; n < 9 && !SdaGet(b); n++) {
        SclLow(b);
        Half(b);
        if (!NT_SUCCESS(SclHigh(b))) {
            break;
        }
        Half(b);
    }
    Stop(b);
    b->Recoveries++;
}

VOID T550I2cInit(PT550_I2C b, PT550_MMIO Tlmm, ULONG Sda, ULONG Scl, ULONG HalfUs)
{
    ULONG cfg;

    RtlZeroMemory(b, sizeof(*b));
    b->Tlmm = Tlmm;
    b->Sda = Sda;
    b->Scl = Scl;
    b->HalfUs = HalfUs ? HalfUs : 1;

    /* GPIO function, 2 mA, pull-up, input (released), output latch 0 */
    T550TlmmSetOut(Tlmm, Sda, 0);
    T550TlmmSetOut(Tlmm, Scl, 0);
    T550TlmmConfig(Tlmm, Sda, 0, TLMM_PULL_UP, 2, FALSE);
    T550TlmmConfig(Tlmm, Scl, 0, TLMM_PULL_UP, 2, FALSE);

    cfg = T550Rd(Tlmm, TLMM_CFG(Sda)) & ~TLMM_CFG_OE;
    b->SdaCfgIn = cfg;
    b->SdaCfgOut = cfg | TLMM_CFG_OE;
    cfg = T550Rd(Tlmm, TLMM_CFG(Scl)) & ~TLMM_CFG_OE;
    b->SclCfgIn = cfg;
    b->SclCfgOut = cfg | TLMM_CFG_OE;

    T550I2cRecover(b);
    b->Recoveries = 0;
}

static NTSTATUS XferOnce(PT550_I2C b, UCHAR Addr, const UCHAR *Wr, ULONG WrLen, UCHAR *Rd, ULONG RdLen)
{
    NTSTATUS s;
    ULONG    i;

    s = Start(b);
    if (!NT_SUCCESS(s)) {
        goto out;
    }
    if (WrLen != 0) {
        s = WriteByte(b, (UCHAR)(Addr << 1));
        if (!NT_SUCCESS(s)) {
            goto out;
        }
        for (i = 0; i < WrLen; i++) {
            s = WriteByte(b, Wr[i]);
            if (!NT_SUCCESS(s)) {
                goto out;
            }
        }
        if (RdLen != 0) {
            /* repeated START: SDA must be high before SCL rises again */
            s = Start(b);
            if (!NT_SUCCESS(s)) {
                goto out;
            }
        }
    }
    if (RdLen != 0) {
        s = WriteByte(b, (UCHAR)((Addr << 1) | 1));
        if (!NT_SUCCESS(s)) {
            goto out;
        }
        for (i = 0; i < RdLen; i++) {
            s = ReadByte(b, &Rd[i], (BOOLEAN)(i + 1 < RdLen));
            if (!NT_SUCCESS(s)) {
                goto out;
            }
        }
    }
out:
    Stop(b);
    return s;
}

NTSTATUS T550I2cXfer(PT550_I2C b, UCHAR Addr, const UCHAR *Wr, ULONG WrLen, UCHAR *Rd, ULONG RdLen)
{
    NTSTATUS s;

    b->Transfers++;
    s = XferOnce(b, Addr, Wr, WrLen, Rd, RdLen);

    /*
     * Some PMIC-style slaves do not decode a repeated START and only answer
     * a register read if the write phase ends with a STOP: retry those as
     * two separate bus cycles (same as the UEFI GpioI2cLib).
     */
    if (!NT_SUCCESS(s) && WrLen != 0 && RdLen != 0) {
        s = XferOnce(b, Addr, Wr, WrLen, NULL, 0);
        if (NT_SUCCESS(s)) {
            KeStallExecutionProcessor(100);
            s = XferOnce(b, Addr, NULL, 0, Rd, RdLen);
        }
    }
    if (!NT_SUCCESS(s)) {
        b->Errors++;
        b->LastError = s;
        T550I2cRecover(b);
    }
    return s;
}

NTSTATUS T550I2cRead8(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR *Val)
{
    return T550I2cXfer(b, Addr, &Reg, 1, Val, 1);
}

NTSTATUS T550I2cWrite8(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR Val)
{
    UCHAR buf[2];

    buf[0] = Reg;
    buf[1] = Val;
    return T550I2cXfer(b, Addr, buf, 2, NULL, 0);
}

NTSTATUS T550I2cUpdate8(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR Mask, UCHAR Val)
{
    UCHAR    v;
    NTSTATUS s = T550I2cRead8(b, Addr, Reg, &v);

    if (!NT_SUCCESS(s)) {
        return s;
    }
    v = (UCHAR)((v & ~Mask) | (Val & Mask));
    return T550I2cWrite8(b, Addr, Reg, v);
}

NTSTATUS T550I2cReadBlock(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR *Buf, ULONG Len)
{
    return T550I2cXfer(b, Addr, &Reg, 1, Buf, Len);
}
