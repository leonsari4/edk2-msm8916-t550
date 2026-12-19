/*
 * t550hw.h - hardware helpers shared by the SM-T550 kernel drivers.
 *
 * The drivers program the SoC directly through fixed physical addresses
 * (the T550 firmware gives Windows no Qualcomm GPIO/I2C/SPMI drivers).
 * Everything here is a port of code that already runs on the tablet in the
 * T550 UEFI firmware (GpioI2cLib, UsbHostDxe SPMI helpers).
 */
#ifndef T550HW_H
#define T550HW_H

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>

#define T550_POOL_TAG  'x55T'
#define T550_ABS(x)    (((x) < 0) ? -(x) : (x))

/* ------------------------------------------------------------------ */
/* time                                                               */
/* ------------------------------------------------------------------ */
VOID      T550DelayUs(ULONG Us);          /* busy wait */
VOID      T550SleepMs(ULONG Ms);          /* PASSIVE_LEVEL only */
ULONGLONG T550NowUs(VOID);                /* monotonic microseconds */

/* ------------------------------------------------------------------ */
/* MMIO                                                               */
/* ------------------------------------------------------------------ */
typedef struct _T550_MMIO {
    ULONGLONG       Phys;
    SIZE_T          Size;
    volatile UCHAR *Va;
} T550_MMIO, *PT550_MMIO;

NTSTATUS T550MmioMap(_Out_ PT550_MMIO Mmio, _In_ ULONGLONG Phys, _In_ SIZE_T Size);
VOID     T550MmioUnmap(_Inout_ PT550_MMIO Mmio);

static __forceinline ULONG T550Rd(_In_ PT550_MMIO Mmio, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Mmio->Va + Offset));
}

static __forceinline VOID T550Wr(_In_ PT550_MMIO Mmio, _In_ ULONG Offset, _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Mmio->Va + Offset), Value);
}

/* ------------------------------------------------------------------ */
/* TLMM (GPIO)                                                        */
/* ------------------------------------------------------------------ */
#define TLMM_BASE           0x01000000ULL
#define TLMM_SIZE           0x00080000      /* GPIO 0..121, 4 KiB each */
#define TLMM_NGPIO          122
#define TLMM_CFG(g)         ((ULONG)(g) * 0x1000 + 0x0)
#define TLMM_IO(g)          ((ULONG)(g) * 0x1000 + 0x4)
#define   TLMM_IO_IN        0x1
#define   TLMM_IO_OUT       0x2
#define TLMM_PULL_NONE      0
#define TLMM_PULL_DOWN      1
#define TLMM_PULL_KEEPER    2
#define TLMM_PULL_UP        3
#define TLMM_CFG_OE         (1u << 9)

ULONG T550TlmmCfgValue(ULONG Func, ULONG Pull, ULONG DriveMa, BOOLEAN Oe);
VOID  T550TlmmConfig(_In_ PT550_MMIO Tlmm, ULONG Gpio, ULONG Func, ULONG Pull, ULONG DriveMa, BOOLEAN Oe);
ULONG T550TlmmGet(_In_ PT550_MMIO Tlmm, ULONG Gpio);
VOID  T550TlmmSetOut(_In_ PT550_MMIO Tlmm, ULONG Gpio, ULONG Value);
VOID  T550TlmmOutput(_In_ PT550_MMIO Tlmm, ULONG Gpio, ULONG Value);  /* OUT then OE=1 */
VOID  T550TlmmInput(_In_ PT550_MMIO Tlmm, ULONG Gpio);                /* OE=0 */

/* ------------------------------------------------------------------ */
/* bit-banged I2C (port of the UEFI GpioI2cLib)                       */
/* ------------------------------------------------------------------ */
typedef struct _T550_I2C {
    PT550_MMIO Tlmm;
    ULONG      Sda;
    ULONG      Scl;
    ULONG      HalfUs;       /* half clock period, microseconds */
    ULONG      SdaCfgIn;     /* cached CFG values: released (input) / driven low */
    ULONG      SdaCfgOut;
    ULONG      SclCfgIn;
    ULONG      SclCfgOut;
    ULONG      Transfers;
    ULONG      Errors;
    ULONG      Recoveries;
    NTSTATUS   LastError;
} T550_I2C, *PT550_I2C;

VOID     T550I2cInit(_Out_ PT550_I2C Bus, _In_ PT550_MMIO Tlmm, ULONG Sda, ULONG Scl, ULONG HalfUs);
VOID     T550I2cRecover(_Inout_ PT550_I2C Bus);
NTSTATUS T550I2cXfer(_Inout_ PT550_I2C Bus, UCHAR Addr,
                     _In_reads_opt_(WrLen) const UCHAR *Wr, ULONG WrLen,
                     _Out_writes_opt_(RdLen) UCHAR *Rd, ULONG RdLen);
NTSTATUS T550I2cRead8(_Inout_ PT550_I2C Bus, UCHAR Addr, UCHAR Reg, _Out_ UCHAR *Val);
NTSTATUS T550I2cWrite8(_Inout_ PT550_I2C Bus, UCHAR Addr, UCHAR Reg, UCHAR Val);
NTSTATUS T550I2cUpdate8(_Inout_ PT550_I2C Bus, UCHAR Addr, UCHAR Reg, UCHAR Mask, UCHAR Val);
NTSTATUS T550I2cReadBlock(_Inout_ PT550_I2C Bus, UCHAR Addr, UCHAR Reg,
                          _Out_writes_(Len) UCHAR *Buf, ULONG Len);

/* ------------------------------------------------------------------ */
/* SPMI PMIC arbiter v2 (port of the UEFI UsbHostDxe helpers)         */
/* ------------------------------------------------------------------ */
#define SPMI_CORE_BASE      0x0200F000ULL   /* APID map at +0x800 */
#define SPMI_CNFG_BASE      0x0200A000ULL   /* APID owner table at +0x700 */
#define SPMI_CHNLS_BASE     0x02400000ULL   /* write channels: +0x8000*apid (EE0) */
#define SPMI_OBSRVR_BASE    0x02C00000ULL   /* read channels:  +0x8000*apid (EE0) */
#define SPMI_NO_APID        0xFFFF

/* PMIC register address: (SID << 16) | (PID << 8) | reg */
typedef struct _T550_SPMI_PERIPH {
    ULONG     Base;          /* (SID << 16) | (PID << 8) */
    USHORT    Apid;
    UCHAR     Owner;         /* EE that owns the peripheral (0 = apps) */
    BOOLEAN   Open;
    T550_MMIO Wr;            /* write channel page */
    T550_MMIO Rd;            /* observer (read) channel page */
} T550_SPMI_PERIPH, *PT550_SPMI_PERIPH;

NTSTATUS T550SpmiOpen(_Out_ PT550_SPMI_PERIPH P, ULONG Base);
VOID     T550SpmiClose(_Inout_ PT550_SPMI_PERIPH P);
NTSTATUS T550SpmiRead(_In_ PT550_SPMI_PERIPH P, UCHAR Reg, _Out_ UCHAR *Val);
NTSTATUS T550SpmiWrite(_In_ PT550_SPMI_PERIPH P, UCHAR Reg, UCHAR Val);

/* ------------------------------------------------------------------ */
/* text log (shown by t550info.exe)                                   */
/* ------------------------------------------------------------------ */
#define T550_LOG_LINES      48
#define T550_LOG_LINE_LEN   112

typedef struct _T550_LOG {
    KSPIN_LOCK Lock;
    ULONG      Next;          /* total lines written */
    ULONGLONG  StartUs;
    CHAR       Line[T550_LOG_LINES][T550_LOG_LINE_LEN];
} T550_LOG, *PT550_LOG;

VOID T550LogInit(_Out_ PT550_LOG Log);
VOID T550Log(_Inout_ PT550_LOG Log, _In_z_ _Printf_format_string_ const CHAR *Fmt, ...);
/* Append the log, oldest first, to a text buffer.  Returns bytes used. */
SIZE_T T550LogDump(_In_ PT550_LOG Log, _Out_writes_(Size) CHAR *Buf, SIZE_T Size);

/* Append formatted text to a status buffer (keeps it NUL-terminated). */
typedef struct _T550_TEXT {
    CHAR  *Buf;
    SIZE_T Size;
    SIZE_T Used;
} T550_TEXT;

VOID T550TextInit(_Out_ T550_TEXT *T, _Out_writes_(Size) CHAR *Buf, SIZE_T Size);
VOID T550Text(_Inout_ T550_TEXT *T, _In_z_ _Printf_format_string_ const CHAR *Fmt, ...);

/* ------------------------------------------------------------------ */
/* worker thread with a high-resolution period                        */
/* ------------------------------------------------------------------ */
typedef VOID T550_TICK_FN(_In_ PVOID Context);

typedef struct _T550_WORKER {
    PKTHREAD      Thread;
    PEX_TIMER     Timer;
    KEVENT        Tick;
    KEVENT        StopEvent;
    volatile LONG Stop;
    ULONG         PeriodUs;
    T550_TICK_FN *Fn;
    PVOID         Context;
    KPRIORITY     Priority;
} T550_WORKER, *PT550_WORKER;

NTSTATUS T550WorkerStart(_Out_ PT550_WORKER W, ULONG PeriodUs, BOOLEAN HighRes, KPRIORITY Priority,
                         _In_ T550_TICK_FN *Fn, _In_opt_ PVOID Context);
VOID     T550WorkerSetPeriod(_Inout_ PT550_WORKER W, ULONG PeriodUs);
VOID     T550WorkerStop(_Inout_ PT550_WORKER W);

#endif /* T550HW_H */
