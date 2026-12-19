/*
 * t550hw.c - time, MMIO, TLMM, log and worker helpers for the T550 drivers.
 */
#include "t550hw.h"

/* ------------------------------------------------------------------ */
/* time                                                               */
/* ------------------------------------------------------------------ */
VOID T550DelayUs(ULONG Us)
{
    KeStallExecutionProcessor(Us);
}

VOID T550SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;

    t.QuadPart = -(LONGLONG)Ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

ULONGLONG T550NowUs(VOID)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER now = KeQueryPerformanceCounter(&freq);
    ULONGLONG f = (ULONGLONG)freq.QuadPart;
    ULONGLONG c = (ULONGLONG)now.QuadPart;

    if (f == 0) {
        return 0;
    }
    return (c / f) * 1000000ULL + ((c % f) * 1000000ULL) / f;
}

/* ------------------------------------------------------------------ */
/* MMIO                                                               */
/* ------------------------------------------------------------------ */
NTSTATUS T550MmioMap(PT550_MMIO Mmio, ULONGLONG Phys, SIZE_T Size)
{
    PHYSICAL_ADDRESS pa;

    RtlZeroMemory(Mmio, sizeof(*Mmio));
    pa.QuadPart = (LONGLONG)Phys;
    Mmio->Va = (volatile UCHAR *)MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
    if (Mmio->Va == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Mmio->Phys = Phys;
    Mmio->Size = Size;
    return STATUS_SUCCESS;
}

VOID T550MmioUnmap(PT550_MMIO Mmio)
{
    if (Mmio->Va != NULL) {
        MmUnmapIoSpace((PVOID)Mmio->Va, Mmio->Size);
        Mmio->Va = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* TLMM                                                               */
/* ------------------------------------------------------------------ */
ULONG T550TlmmCfgValue(ULONG Func, ULONG Pull, ULONG DriveMa, BOOLEAN Oe)
{
    ULONG drv;

    if (DriveMa < 2) {
        DriveMa = 2;
    }
    if (DriveMa > 16) {
        DriveMa = 16;
    }
    drv = (DriveMa / 2) - 1;
    return (Pull & 0x3) | ((Func & 0xF) << 2) | ((drv & 0x7) << 6) | (Oe ? TLMM_CFG_OE : 0);
}

VOID T550TlmmConfig(PT550_MMIO Tlmm, ULONG Gpio, ULONG Func, ULONG Pull, ULONG DriveMa, BOOLEAN Oe)
{
    ULONG v = T550Rd(Tlmm, TLMM_CFG(Gpio));

    v = (v & ~0x3FFu) | T550TlmmCfgValue(Func, Pull, DriveMa, Oe);
    T550Wr(Tlmm, TLMM_CFG(Gpio), v);
}

ULONG T550TlmmGet(PT550_MMIO Tlmm, ULONG Gpio)
{
    return T550Rd(Tlmm, TLMM_IO(Gpio)) & TLMM_IO_IN;
}

VOID T550TlmmSetOut(PT550_MMIO Tlmm, ULONG Gpio, ULONG Value)
{
    ULONG v = T550Rd(Tlmm, TLMM_IO(Gpio));

    if (Value) {
        v |= TLMM_IO_OUT;
    } else {
        v &= ~TLMM_IO_OUT;
    }
    T550Wr(Tlmm, TLMM_IO(Gpio), v);
}

VOID T550TlmmOutput(PT550_MMIO Tlmm, ULONG Gpio, ULONG Value)
{
    T550TlmmSetOut(Tlmm, Gpio, Value);
    T550Wr(Tlmm, TLMM_CFG(Gpio), T550Rd(Tlmm, TLMM_CFG(Gpio)) | TLMM_CFG_OE);
}

VOID T550TlmmInput(PT550_MMIO Tlmm, ULONG Gpio)
{
    T550Wr(Tlmm, TLMM_CFG(Gpio), T550Rd(Tlmm, TLMM_CFG(Gpio)) & ~TLMM_CFG_OE);
}

/* ------------------------------------------------------------------ */
/* log                                                                */
/* ------------------------------------------------------------------ */
VOID T550LogInit(PT550_LOG Log)
{
    RtlZeroMemory(Log, sizeof(*Log));
    KeInitializeSpinLock(&Log->Lock);
    Log->StartUs = T550NowUs();
}

VOID T550Log(PT550_LOG Log, const CHAR *Fmt, ...)
{
    CHAR      tmp[T550_LOG_LINE_LEN];
    va_list   args;
    KIRQL     irql;
    ULONGLONG t = T550NowUs() - Log->StartUs;
    size_t    used = 0;

    (VOID)RtlStringCbPrintfA(tmp, sizeof(tmp), "[%5u.%03u] ",
                             (ULONG)(t / 1000000), (ULONG)((t / 1000) % 1000));
    (VOID)RtlStringCbLengthA(tmp, sizeof(tmp), &used);
    va_start(args, Fmt);
    (VOID)RtlStringCbVPrintfA(tmp + used, sizeof(tmp) - used, Fmt, args);
    va_end(args);

    KeAcquireSpinLock(&Log->Lock, &irql);
    RtlCopyMemory(Log->Line[Log->Next % T550_LOG_LINES], tmp, sizeof(tmp));
    Log->Line[Log->Next % T550_LOG_LINES][T550_LOG_LINE_LEN - 1] = 0;
    Log->Next++;
    KeReleaseSpinLock(&Log->Lock, irql);
}

SIZE_T T550LogDump(PT550_LOG Log, CHAR *Buf, SIZE_T Size)
{
    T550_TEXT t;
    ULONG     first;
    ULONG     i;
    KIRQL     irql;
    CHAR      line[T550_LOG_LINE_LEN];

    T550TextInit(&t, Buf, Size);
    KeAcquireSpinLock(&Log->Lock, &irql);
    first = (Log->Next > T550_LOG_LINES) ? Log->Next - T550_LOG_LINES : 0;
    KeReleaseSpinLock(&Log->Lock, irql);

    for (i = first; ; i++) {
        BOOLEAN have = FALSE;

        KeAcquireSpinLock(&Log->Lock, &irql);
        if (i < Log->Next && i + T550_LOG_LINES >= Log->Next) {
            RtlCopyMemory(line, Log->Line[i % T550_LOG_LINES], sizeof(line));
            have = TRUE;
        }
        KeReleaseSpinLock(&Log->Lock, irql);
        if (!have) {
            break;
        }
        line[sizeof(line) - 1] = 0;
        T550Text(&t, "%s\r\n", line);
    }
    return t.Used;
}

VOID T550TextInit(T550_TEXT *T, CHAR *Buf, SIZE_T Size)
{
    T->Buf = Buf;
    T->Size = Size;
    T->Used = 0;
    if (Size != 0) {
        Buf[0] = 0;
    }
}

VOID T550Text(T550_TEXT *T, const CHAR *Fmt, ...)
{
    va_list args;
    CHAR   *end = NULL;
    size_t  left = 0;

    if (T->Size == 0 || T->Used + 1 >= T->Size) {
        return;
    }
    va_start(args, Fmt);
    (VOID)RtlStringCbVPrintfExA(T->Buf + T->Used, T->Size - T->Used, &end, &left,
                                STRSAFE_IGNORE_NULLS, Fmt, args);
    va_end(args);
    if (end != NULL) {
        T->Used = (SIZE_T)(end - T->Buf);
    }
}

/* ------------------------------------------------------------------ */
/* worker                                                             */
/* ------------------------------------------------------------------ */
static VOID T550WorkerTimerCb(PEX_TIMER Timer, PVOID Context)
{
    PT550_WORKER w = (PT550_WORKER)Context;

    UNREFERENCED_PARAMETER(Timer);
    KeSetEvent(&w->Tick, IO_NO_INCREMENT, FALSE);
}

static VOID T550WorkerThread(PVOID Context)
{
    PT550_WORKER w = (PT550_WORKER)Context;
    PVOID        objs[2];

    KeSetPriorityThread(KeGetCurrentThread(), w->Priority);
    objs[0] = &w->StopEvent;
    objs[1] = &w->Tick;

    for (;;) {
        LONGLONG due = -(LONGLONG)w->PeriodUs * 10;

        ExSetTimer(w->Timer, due, 0, NULL);
        (VOID)KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode, FALSE, NULL, NULL);
        if (InterlockedCompareExchange(&w->Stop, 0, 0) != 0) {
            break;
        }
        w->Fn(w->Context);
    }
    ExCancelTimer(w->Timer, NULL);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS T550WorkerStart(PT550_WORKER W, ULONG PeriodUs, BOOLEAN HighRes, KPRIORITY Priority, T550_TICK_FN *Fn, PVOID Context)
{
    NTSTATUS          status;
    HANDLE            h;
    OBJECT_ATTRIBUTES oa;

    RtlZeroMemory(W, sizeof(*W));
    KeInitializeEvent(&W->Tick, SynchronizationEvent, FALSE);
    KeInitializeEvent(&W->StopEvent, NotificationEvent, FALSE);
    W->PeriodUs = PeriodUs;
    W->Fn = Fn;
    W->Context = Context;
    W->Priority = Priority;

    W->Timer = ExAllocateTimer(T550WorkerTimerCb, W, HighRes ? EX_TIMER_HIGH_RESOLUTION : 0);
    if (W->Timer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, T550WorkerThread, W);
    if (!NT_SUCCESS(status)) {
        ExDeleteTimer(W->Timer, TRUE, TRUE, NULL);
        W->Timer = NULL;
        return status;
    }
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                       (PVOID *)&W->Thread, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(status)) {
        /* The thread runs but cannot be waited for: ask it to stop. */
        InterlockedExchange(&W->Stop, 1);
        KeSetEvent(&W->StopEvent, IO_NO_INCREMENT, FALSE);
        W->Thread = NULL;
        return status;
    }
    return STATUS_SUCCESS;
}

VOID T550WorkerSetPeriod(PT550_WORKER W, ULONG PeriodUs)
{
    W->PeriodUs = PeriodUs;
}

VOID T550WorkerStop(PT550_WORKER W)
{
    if (W->Thread != NULL) {
        InterlockedExchange(&W->Stop, 1);
        KeSetEvent(&W->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(W->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(W->Thread);
        W->Thread = NULL;
    }
    if (W->Timer != NULL) {
        ExDeleteTimer(W->Timer, TRUE, TRUE, NULL);
        W->Timer = NULL;
    }
}
