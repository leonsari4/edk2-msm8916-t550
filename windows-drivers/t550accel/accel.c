/*
 * accel.c - SM-T550 accelerometer (ST LIS2HH12, "k2hh" in the stock kernel)
 * as a Windows HID sensor through VHF, for automatic screen rotation.
 *
 *   I2C address 0x1D on GPIO6 (SDA) / GPIO7 (SCL), bit-banged
 *   VDD = PM8916 L17 (2.85 V, switched on by t550plat through the RPM),
 *   VDDIO = L5 (1.8 V, on)
 *
 * Axes (stock DT, all board revisions): device X = -chip Y, Y = chip X,
 * Z = -chip Z in Android's convention (+1 g on an axis pointing up).
 * Windows uses the opposite sign (lying face up = Z -1 g), so by default:
 *   Windows X = chip Y, Windows Y = -chip X, Windows Z = chip Z.
 * The mapping can be changed with the "Mount" setting (0..7) if rotation
 * turns out wrong on a particular tablet.
 */
#include "../common/t550hw.h"
#include <initguid.h>
#include "../common/t550ioctl.h"
#include "../common/t550vhf.h"

#define GPIO_SDA        6
#define GPIO_SCL        7
#define ACC_ADDR        0x1D
#define PM8916_L17      0x15000

#define LIS_WHO_AM_I    0x0F
#define   LIS_ID        0x41
#define LIS_CTRL1       0x20        /* ODR[6:4], BDU bit3, Z/Y/X enable */
#define   CTRL1_50HZ    0x2F
#define   CTRL1_OFF     0x00
#define LIS_CTRL4       0x23        /* FS[5:4] = 0: +-2 g, IF_ADD_INC bit2 */
#define   CTRL4_2G_INC  0x04
#define LIS_STATUS      0x27
#define LIS_OUT_X_L     0x28

#define RID_SENSOR      1

/* HID sensor usage page (0x20) */
#define HID_USAGE16(u)  0x0A, ((u) & 0xFF), ((u) >> 8)

static UCHAR g_ReportDescriptor[] = {
    0x05, 0x20,                         /* Usage Page (Sensor) */
    0x09, 0x73,                         /* Usage (Accelerometer 3D) */
    0xA1, 0x00,                         /* Collection (Physical) */
    0x85, RID_SENSOR,                   /*   Report ID */

    /* ---- feature report ---- */
    HID_USAGE16(0x0309),                /*   Sensor Connection Type */
    0x15, 0x00, 0x25, 0x02, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02,                         /*   Collection (Logical) */
    HID_USAGE16(0x0830),                /*     PC Integrated */
    HID_USAGE16(0x0831),                /*     PC Attached */
    HID_USAGE16(0x0832),                /*     PC External */
    0xB1, 0x00,                         /*     Feature (Data,Arr,Abs) */
    0xC0,
    HID_USAGE16(0x0316),                /*   Reporting State */
    0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02,
    HID_USAGE16(0x0840), HID_USAGE16(0x0841), HID_USAGE16(0x0842),
    HID_USAGE16(0x0843), HID_USAGE16(0x0844), HID_USAGE16(0x0845),
    0xB1, 0x00,
    0xC0,
    HID_USAGE16(0x0319),                /*   Power State */
    0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02,
    HID_USAGE16(0x0850), HID_USAGE16(0x0851), HID_USAGE16(0x0852),
    HID_USAGE16(0x0853), HID_USAGE16(0x0854), HID_USAGE16(0x0855),
    0xB1, 0x00,
    0xC0,
    HID_USAGE16(0x0201),                /*   Sensor State */
    0x15, 0x00, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02,
    HID_USAGE16(0x0800), HID_USAGE16(0x0801), HID_USAGE16(0x0802), HID_USAGE16(0x0803),
    HID_USAGE16(0x0804), HID_USAGE16(0x0805), HID_USAGE16(0x0806),
    0xB1, 0x00,
    0xC0,
    HID_USAGE16(0x030E),                /*   Report Interval (ms) */
    0x15, 0x00, 0x27, 0xFF, 0xFF, 0xFF, 0xFF, 0x75, 0x20, 0x95, 0x01, 0x55, 0x00,
    0xB1, 0x02,                         /*   Feature (Data,Var,Abs) */
    HID_USAGE16(0x1452),                /*   Acceleration | Change Sensitivity Abs */
    0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0D,
    0xB1, 0x02,
    HID_USAGE16(0x2452),                /*   Acceleration | Max */
    0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0D,
    0xB1, 0x02,
    HID_USAGE16(0x3452),                /*   Acceleration | Min */
    0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0D,
    0xB1, 0x02,

    /* ---- input report ---- */
    HID_USAGE16(0x0201),                /*   Sensor State */
    0x15, 0x00, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01, 0x55, 0x00,
    0xA1, 0x02,
    HID_USAGE16(0x0800), HID_USAGE16(0x0801), HID_USAGE16(0x0802), HID_USAGE16(0x0803),
    HID_USAGE16(0x0804), HID_USAGE16(0x0805), HID_USAGE16(0x0806),
    0x81, 0x00,                         /*     Input (Data,Arr,Abs) */
    0xC0,
    HID_USAGE16(0x0202),                /*   Sensor Event */
    0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02,
    HID_USAGE16(0x0810), HID_USAGE16(0x0811), HID_USAGE16(0x0812),
    HID_USAGE16(0x0813), HID_USAGE16(0x0814), HID_USAGE16(0x0815),
    0x81, 0x00,
    0xC0,
    HID_USAGE16(0x0453),                /*   Acceleration X (milli-g) */
    0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0D,
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */
    HID_USAGE16(0x0454),                /*   Acceleration Y */
    0x81, 0x02,
    HID_USAGE16(0x0455),                /*   Acceleration Z */
    0x81, 0x02,
    0xC0                                /* End Collection */
};

#pragma pack(push, 1)
typedef struct _FEATURE_REPORT {
    UCHAR  ReportId;
    UCHAR  ConnectionType;      /* 0 = PC integrated */
    UCHAR  ReportingState;      /* 0 none, 1 all, 2 threshold, 3..5 same with wake */
    UCHAR  PowerState;          /* 1 = D0 */
    UCHAR  SensorState;         /* 1 = ready */
    ULONG  ReportInterval;      /* ms */
    USHORT Sensitivity;         /* milli-g */
    SHORT  Max;
    SHORT  Min;
} FEATURE_REPORT;

typedef struct _INPUT_REPORT {
    UCHAR ReportId;
    UCHAR SensorState;
    UCHAR Event;                /* 3 = data updated, 4 = poll response */
    SHORT X;
    SHORT Y;
    SHORT Z;
} INPUT_REPORT;
#pragma pack(pop)

#define STATE_READY         1
#define STATE_NO_DATA       3
#define STATE_INITIALIZING  4
#define STATE_ERROR         6
#define EVENT_STATE_CHANGED 1
#define EVENT_DATA_UPDATED  3

typedef struct _ACCEL {
    WDFDEVICE        Device;
    T550_LOG         Log;
    KGUARDED_MUTEX   Lock;
    VHFHANDLE        Vhf;
    BOOLEAN          VhfStarted;
    BOOLEAN          Disabled;

    T550_MMIO        Tlmm;
    T550_I2C         Bus;
    T550_SPMI_PERIPH L17;
    T550_WORKER      Worker;
    BOOLEAN          Running;

    ULONG            Mount;
    BOOLEAN          ChipOk;
    BOOLEAN          Active;        /* chip measuring */
    ULONG            Tries;
    ULONGLONG        RetryAtUs;
    ULONG            Fails;

    /* Windows-side properties */
    UCHAR            ReportingState;
    UCHAR            PowerState;
    ULONG            IntervalMs;
    USHORT           Sensitivity;
    UCHAR            SensorState;
    BOOLEAN          SendNext;

    LONG             RawX, RawY, RawZ;      /* chip, milli-g */
    SHORT            WinX, WinY, WinZ;      /* reported, milli-g */
    SHORT            LastX, LastY, LastZ;
    ULONG            Reports, Reads;
} ACCEL, *PACCEL;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ACCEL, AccelGet)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AccelDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY AccelD0Entry;
static EVT_WDF_DEVICE_D0_EXIT AccelD0Exit;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP AccelCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AccelIoctl;
static EVT_VHF_ASYNC_OPERATION AccelGetFeature;
static EVT_VHF_ASYNC_OPERATION AccelSetFeature;
static EVT_VHF_ASYNC_OPERATION AccelGetInput;

/* ------------------------------------------------------------------ */
static VOID MapAxes(PACCEL A)
{
    /* base = Windows convention per the stock DT (see the header comment) */
    LONG bx = A->RawY, by = -A->RawX, bz = A->RawZ;
    LONG x, y, z;

    switch (A->Mount & 3) {
    default:
    case 0: x = bx;  y = by;  break;
    case 1: x = -bx; y = -by; break;    /* upside down */
    case 2: x = by;  y = -bx; break;    /* quarter turn */
    case 3: x = -by; y = bx;  break;    /* quarter turn the other way */
    }
    z = (A->Mount & 4) ? -bz : bz;
    A->WinX = (SHORT)max(min(x, 32767), -32767);
    A->WinY = (SHORT)max(min(y, 32767), -32767);
    A->WinZ = (SHORT)max(min(z, 32767), -32767);
}

static NTSTATUS ChipOn(PACCEL A, BOOLEAN On)
{
    NTSTATUS s;

    s = T550I2cWrite8(&A->Bus, ACC_ADDR, LIS_CTRL1, On ? CTRL1_50HZ : CTRL1_OFF);
    if (NT_SUCCESS(s)) {
        A->Active = On;
    }
    return s;
}

static NTSTATUS ChipInit(PACCEL A)
{
    UCHAR    id = 0;
    NTSTATUS s;

    A->Tries++;
    s = T550I2cRead8(&A->Bus, ACC_ADDR, LIS_WHO_AM_I, &id);
    if (!NT_SUCCESS(s) || id != LIS_ID) {
        UCHAR st = 0;

        if (A->Tries == 1 || (A->Tries % 10) == 0) {
            if (A->L17.Open && NT_SUCCESS(T550SpmiRead(&A->L17, 0x08, &st))) {
                T550Log(&A->Log, "no LIS2HH12 at 0x1D (%s id %02x); L17 is %s", NT_SUCCESS(s) ? "wrong" : "no",
                        id, (st & 0x80) ? "on" : "OFF (needs the CPU-speed driver t550plat)");
            } else {
                T550Log(&A->Log, "no LIS2HH12 at 0x1D (0x%08x, id %02x)", s, id);
            }
        }
        return NT_SUCCESS(s) ? STATUS_DEVICE_DATA_ERROR : s;
    }
    s = T550I2cWrite8(&A->Bus, ACC_ADDR, LIS_CTRL4, CTRL4_2G_INC);
    if (NT_SUCCESS(s)) {
        s = ChipOn(A, FALSE);
    }
    if (NT_SUCCESS(s)) {
        A->ChipOk = TRUE;
        A->Fails = 0;
        T550Log(&A->Log, "LIS2HH12 found (try %u)", A->Tries);
    }
    return s;
}

static NTSTATUS ChipRead(PACCEL A)
{
    UCHAR    d[6];
    NTSTATUS s;

    s = T550I2cReadBlock(&A->Bus, ACC_ADDR, LIS_OUT_X_L, d, 6);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    A->Reads++;
    /* +-2 g: 0.061 mg per LSB */
    A->RawX = (LONG)(SHORT)(d[0] | (d[1] << 8)) * 61 / 1000;
    A->RawY = (LONG)(SHORT)(d[2] | (d[3] << 8)) * 61 / 1000;
    A->RawZ = (LONG)(SHORT)(d[4] | (d[5] << 8)) * 61 / 1000;
    MapAxes(A);
    return STATUS_SUCCESS;
}

static VOID SendInput(PACCEL A, UCHAR Event)
{
    INPUT_REPORT    r;
    HID_XFER_PACKET p;

    if (!A->VhfStarted) {
        return;
    }
    r.ReportId = RID_SENSOR;
    r.SensorState = A->SensorState;
    r.Event = Event;
    r.X = A->WinX;
    r.Y = A->WinY;
    r.Z = A->WinZ;
    p.reportBuffer = (PUCHAR)&r;
    p.reportBufferLen = sizeof(r);
    p.reportId = RID_SENSOR;
    if (NT_SUCCESS(VhfReadReportSubmit(A->Vhf, &p))) {
        A->Reports++;
        A->LastX = A->WinX;
        A->LastY = A->WinY;
        A->LastZ = A->WinZ;
    }
}

static BOOLEAN Wanted(PACCEL A)
{
    /* reporting events (all / threshold, with or without wake) and full power */
    return (A->ReportingState != 0 && A->ReportingState != 3) && (A->PowerState == 0 || A->PowerState == 1);
}

static VOID AccelTick(PVOID Context)
{
    PACCEL    A = (PACCEL)Context;
    ULONGLONG now = T550NowUs();
    ULONG     period;

    KeAcquireGuardedMutex(&A->Lock);
    if (!A->ChipOk) {
        if (now >= A->RetryAtUs) {
            if (!NT_SUCCESS(ChipInit(A))) {
                /* every 3 s for 10 minutes, then every 30 s (its supply comes from t550plat) */
                A->RetryAtUs = now + (A->Tries < 200 ? 3000000 : 30000000);
            } else {
                A->SensorState = STATE_READY;
                A->SendNext = TRUE;
            }
        }
        KeReleaseGuardedMutex(&A->Lock);
        T550WorkerSetPeriod(&A->Worker, 500000);
        return;
    }
    if (!Wanted(A)) {
        if (A->Active) {
            (VOID)ChipOn(A, FALSE);
        }
        KeReleaseGuardedMutex(&A->Lock);
        T550WorkerSetPeriod(&A->Worker, 250000);
        return;
    }
    if (!A->Active) {
        if (NT_SUCCESS(ChipOn(A, TRUE))) {
            A->SendNext = TRUE;
        }
        KeReleaseGuardedMutex(&A->Lock);
        T550WorkerSetPeriod(&A->Worker, 40000);    /* first sample after power-up */
        return;
    }
    if (NT_SUCCESS(ChipRead(A))) {
        LONG sens = max(A->Sensitivity, 1);

        A->Fails = 0;
        if (A->SensorState != STATE_READY) {
            A->SensorState = STATE_READY;
            A->SendNext = TRUE;
        }
        if (A->SendNext || A->ReportingState == 1 || A->ReportingState == 4 ||
            T550_ABS(A->WinX - A->LastX) >= sens || T550_ABS(A->WinY - A->LastY) >= sens || T550_ABS(A->WinZ - A->LastZ) >= sens) {
            SendInput(A, EVENT_DATA_UPDATED);
            A->SendNext = FALSE;
        }
    } else if (++A->Fails >= 10) {
        T550Log(&A->Log, "10 failed reads: re-initialising");
        A->ChipOk = FALSE;
        A->Active = FALSE;
        A->SensorState = STATE_ERROR;
        SendInput(A, EVENT_STATE_CHANGED);
        A->RetryAtUs = now + 1000000;
        T550I2cRecover(&A->Bus);
    }
    period = max(min(A->IntervalMs, 1000u), 20u) * 1000;
    KeReleaseGuardedMutex(&A->Lock);
    T550WorkerSetPeriod(&A->Worker, period);
}

/* ------------------------------------------------------------------ */
/* VHF callbacks                                                      */
/* ------------------------------------------------------------------ */
static VOID FillFeature(PACCEL A, FEATURE_REPORT *F)
{
    RtlZeroMemory(F, sizeof(*F));
    F->ReportId = RID_SENSOR;
    F->ConnectionType = 0;
    F->ReportingState = A->ReportingState;
    F->PowerState = A->PowerState;
    F->SensorState = A->SensorState;
    F->ReportInterval = A->IntervalMs;
    F->Sensitivity = A->Sensitivity;
    F->Max = 2000;
    F->Min = -2000;
}

static VOID AccelGetFeature(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PACCEL         A = (PACCEL)Ctx;
    FEATURE_REPORT f;
    NTSTATUS       s = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(OpCtx);
    if (Pkt->reportId == RID_SENSOR && Pkt->reportBufferLen >= sizeof(f)) {
        KeAcquireGuardedMutex(&A->Lock);
        FillFeature(A, &f);
        KeReleaseGuardedMutex(&A->Lock);
        RtlCopyMemory(Pkt->reportBuffer, &f, sizeof(f));
        s = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, s);
}

static VOID AccelSetFeature(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PACCEL   A = (PACCEL)Ctx;
    NTSTATUS s = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(OpCtx);
    if (Pkt->reportId == RID_SENSOR && Pkt->reportBufferLen >= sizeof(FEATURE_REPORT)) {
        FEATURE_REPORT f;

        RtlCopyMemory(&f, Pkt->reportBuffer, sizeof(f));
        KeAcquireGuardedMutex(&A->Lock);
        if (f.ReportingState <= 5) {
            A->ReportingState = f.ReportingState;
        }
        if (f.PowerState <= 5) {
            A->PowerState = f.PowerState;
        }
        if (f.ReportInterval != 0) {
            A->IntervalMs = max(min(f.ReportInterval, 1000u), 20u);
        }
        A->Sensitivity = f.Sensitivity;
        A->SendNext = TRUE;
        KeReleaseGuardedMutex(&A->Lock);
        s = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, s);
}

static VOID AccelGetInput(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PACCEL       A = (PACCEL)Ctx;
    INPUT_REPORT r;
    NTSTATUS     s = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(OpCtx);
    if (Pkt->reportId == RID_SENSOR && Pkt->reportBufferLen >= sizeof(r)) {
        KeAcquireGuardedMutex(&A->Lock);
        r.ReportId = RID_SENSOR;
        r.SensorState = A->SensorState;
        r.Event = 4;    /* poll response */
        r.X = A->WinX;
        r.Y = A->WinY;
        r.Z = A->WinZ;
        KeReleaseGuardedMutex(&A->Lock);
        RtlCopyMemory(Pkt->reportBuffer, &r, sizeof(r));
        s = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, s);
}

/* ------------------------------------------------------------------ */
/* WDF                                                                */
/* ------------------------------------------------------------------ */
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, AccelDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static NTSTATUS AccelDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    VHF_CONFIG                   vcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key;
    PACCEL                       A;
    NTSTATUS                     s;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = AccelD0Entry;
    pnp.EvtDeviceD0Exit = AccelD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, ACCEL);
    attr.EvtCleanupCallback = AccelCleanup;
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    A = AccelGet(dev);
    RtlZeroMemory(A, sizeof(*A));
    A->Device = dev;
    KeInitializeGuardedMutex(&A->Lock);
    T550LogInit(&A->Log);
    A->ReportingState = 0;
    A->PowerState = 1;
    A->IntervalMs = 100;
    A->Sensitivity = 20;            /* 0.02 g */
    A->SensorState = STATE_INITIALIZING;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        UNICODE_STRING n;
        ULONG          v = 0;

        RtlInitUnicodeString(&n, L"Disable");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v)) && v != 0) {
            A->Disabled = TRUE;
        }
        RtlInitUnicodeString(&n, L"Mount");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v)) && v <= 7) {
            A->Mount = v;
        }
        WdfRegistryClose(key);
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_ACCEL, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = AccelIoctl;
    s = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    if (A->Disabled) {
        return STATUS_SUCCESS;      /* no sensor for Windows at all */
    }

    VHF_CONFIG_INIT(&vcfg, WdfDeviceWdmGetDeviceObject(dev), (USHORT)sizeof(g_ReportDescriptor), g_ReportDescriptor);
    vcfg.VhfClientContext = A;
    vcfg.VendorID = 0x0EEF;
    vcfg.ProductID = 0x5505;
    vcfg.VersionNumber = 0x0100;
    vcfg.EvtVhfAsyncOperationGetFeature = AccelGetFeature;
    vcfg.EvtVhfAsyncOperationSetFeature = AccelSetFeature;
    vcfg.EvtVhfAsyncOperationGetInputReport = AccelGetInput;
    s = VhfCreate(&vcfg, &A->Vhf);
    if (!NT_SUCCESS(s)) {
        T550Log(&A->Log, "VhfCreate failed 0x%08x", s);
        A->Vhf = NULL;
        return STATUS_SUCCESS;
    }
    s = VhfStart(A->Vhf);
    if (NT_SUCCESS(s)) {
        A->VhfStarted = TRUE;
    } else {
        T550Log(&A->Log, "VhfStart failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static VOID AccelCleanup(WDFOBJECT Object)
{
    PACCEL A = AccelGet((WDFDEVICE)Object);

    if (A->Vhf != NULL) {
        A->VhfStarted = FALSE;
        VhfDelete(A->Vhf, TRUE);
        A->Vhf = NULL;
    }
}

static NTSTATUS AccelD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PACCEL   A = AccelGet(Device);
    NTSTATUS s;

    UNREFERENCED_PARAMETER(PreviousState);
    if (A->Disabled) {
        T550Log(&A->Log, "disabled in the registry");
        return STATUS_SUCCESS;
    }
    s = T550MmioMap(&A->Tlmm, TLMM_BASE, TLMM_SIZE);
    if (!NT_SUCCESS(s)) {
        T550Log(&A->Log, "TLMM map failed 0x%08x", s);
        return STATUS_SUCCESS;
    }
    (VOID)T550SpmiOpen(&A->L17, PM8916_L17);        /* read-only: status display */
    T550I2cInit(&A->Bus, &A->Tlmm, GPIO_SDA, GPIO_SCL, 4);
    A->ChipOk = FALSE;
    A->Active = FALSE;
    A->RetryAtUs = 0;
    s = T550WorkerStart(&A->Worker, 100000, FALSE, LOW_REALTIME_PRIORITY, AccelTick, A);
    if (NT_SUCCESS(s)) {
        A->Running = TRUE;
    } else {
        T550Log(&A->Log, "worker start failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AccelD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PACCEL A = AccelGet(Device);

    UNREFERENCED_PARAMETER(TargetState);
    if (A->Running) {
        T550WorkerStop(&A->Worker);
        A->Running = FALSE;
    }
    if (A->Tlmm.Va != NULL) {
        if (A->ChipOk) {
            (VOID)ChipOn(A, FALSE);
        }
        T550SpmiClose(&A->L17);
        T550MmioUnmap(&A->Tlmm);
    }
    A->ChipOk = FALSE;
    return STATUS_SUCCESS;
}

static VOID AccelIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PACCEL   A = AccelGet(WdfIoQueueGetDevice(Queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    size_t   info = 0;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);
    if (Code == IOCTL_T550_GET_STATUS) {
        CHAR     *buf;
        size_t    len;
        T550_TEXT t;

        s = WdfRequestRetrieveOutputBuffer(Request, 256, (PVOID *)&buf, &len);
        if (NT_SUCCESS(s)) {
            T550TextInit(&t, buf, len);
            T550Text(&t, "T550 rotation sensor driver 1.0%s\r\n", A->Disabled ? " (DISABLED in the registry)" : "");
            KeAcquireGuardedMutex(&A->Lock);
            T550Text(&t, "Sensor         : %s, %s, %u reads, %u reports to Windows\r\n",
                     A->ChipOk ? "LIS2HH12 working" : "NOT found", A->Active ? "measuring" : "idle", A->Reads,
                     A->Reports);
            T550Text(&t, "Chip axes      : x %ld  y %ld  z %ld milli-g\r\n", A->RawX, A->RawY, A->RawZ);
            T550Text(&t, "Windows axes   : x %d  y %d  z %d milli-g (mount variant %u)\r\n", A->WinX, A->WinY,
                     A->WinZ, A->Mount);
            T550Text(&t, "Windows asks   : reporting %u, power %u, every %u ms, change %u milli-g\r\n",
                     A->ReportingState, A->PowerState, A->IntervalMs, A->Sensitivity);
            KeReleaseGuardedMutex(&A->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&A->Log, t.Buf + t.Used, t.Size - t.Used);
            info = min(t.Used + 1, len);
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            if (in->Key == T550_KEY_ACCEL_MOUNT && in->Value >= 0 && in->Value <= 7) {
                WDFKEY         key;
                UNICODE_STRING n;

                KeAcquireGuardedMutex(&A->Lock);
                A->Mount = (ULONG)in->Value;
                MapAxes(A);
                A->SendNext = TRUE;
                KeReleaseGuardedMutex(&A->Lock);
                if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_WRITE,
                                                                  WDF_NO_OBJECT_ATTRIBUTES, &key))) {
                    RtlInitUnicodeString(&n, L"Mount");
                    (VOID)WdfRegistryAssignULong(key, &n, (ULONG)in->Value);
                    WdfRegistryClose(key);
                }
            } else {
                s = STATUS_INVALID_PARAMETER;
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
