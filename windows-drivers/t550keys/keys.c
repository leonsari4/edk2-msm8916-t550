/*
 * keys.c - SM-T550 buttons, cover sensor and backlight.
 *
 *   Volume Up   TLMM GPIO107, active low   -> consumer Volume Up
 *   Volume Down PM8916 PON RESIN           -> consumer Volume Down
 *   Home        TLMM GPIO109, active low   -> Windows key
 *   Power       PM8916 PON KPDPWR          -> screen off / on
 *   Cover       TLMM GPIO52 (hall sensor)  -> screen off when closed
 *   Backlight   TI LP8558 at 0x2C on GPIO24 (SDA) / GPIO25 (SCL), register
 *               0x00 = brightness (stock DT, board REV06/REV07).
 *
 * "Screen off" sets the LP8558 brightness to 0 (nothing else is touched).
 * When the user turns the screen off (power key, cover) the named event
 * \BaseNamedObjects\T550ScreenOn is cleared so the touch driver ignores
 * the dark panel.  The backlight also follows Windows' own display state
 * (Settings > Power: "turn off the screen after"): dimmed / off / on; a
 * touch then wakes it like any other input.  When the driver stops, the
 * screen is always turned back on.
 */
#include "../common/t550hw.h"
#include <initguid.h>
#include "../common/t550ioctl.h"
#include "../common/t550vhf.h"

/* {6FE69556-704A-47A0-8F24-C28D936FDA47}: 0 = display off, 1 = on, 2 = dimmed */
DEFINE_GUID(T550_GUID_CONSOLE_DISPLAY_STATE, 0x6fe69556, 0x704a, 0x47a0, 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47);

#define GPIO_VOLUP      107
#define GPIO_HOME       109
#define GPIO_HALL       52
#define GPIO_BL_SDA     24
#define GPIO_BL_SCL     25
#define LP8558_ADDR     0x2C
#define LP8558_BRIGHT   0x00
#define PON_BASE        0x00800
#define PON_RT_STS      0x10
#define PON_KPDPWR      0x01
#define PON_RESIN       0x02

#define POLL_US         20000
#define COVER_STABLE    4           /* samples (about 100 ms) */

#define RID_KBD         1
#define RID_CONSUMER    2

static UCHAR g_ReportDescriptor[] = {
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x06,             /* Usage (Keyboard) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_KBD,          /*   Report ID */
    0x05, 0x07,             /*   Usage Page (Keyboard) */
    0x19, 0xE0,             /*   Usage Minimum (Left Control) */
    0x29, 0xE7,             /*   Usage Maximum (Right GUI) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x08,             /*   Report Count (8) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x03,             /*   Input (Const) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x06,             /*   Report Count (6) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x65,             /*   Logical Maximum (101) */
    0x19, 0x00,             /*   Usage Minimum (0) */
    0x29, 0x65,             /*   Usage Maximum (101) */
    0x81, 0x00,             /*   Input (Data,Array) */
    0xC0,                   /* End Collection */

    0x05, 0x0C,             /* Usage Page (Consumer) */
    0x09, 0x01,             /* Usage (Consumer Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_CONSUMER,     /*   Report ID */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x26, 0xFF, 0x03,       /*   Logical Maximum (1023) */
    0x19, 0x00,             /*   Usage Minimum (0) */
    0x2A, 0xFF, 0x03,       /*   Usage Maximum (1023) */
    0x75, 0x10,             /*   Report Size (16) */
    0x95, 0x02,             /*   Report Count (2) */
    0x81, 0x00,             /*   Input (Data,Array) */
    0xC0,                   /* End Collection */
};

#pragma pack(push, 1)
typedef struct _KBD_REPORT {
    UCHAR ReportId;
    UCHAR Modifiers;
    UCHAR Reserved;
    UCHAR Keys[6];
} KBD_REPORT;

typedef struct _CONSUMER_REPORT {
    UCHAR  ReportId;
    USHORT Usage[2];
} CONSUMER_REPORT;
#pragma pack(pop)

typedef struct _KEYS {
    WDFDEVICE        Device;
    T550_LOG         Log;
    KGUARDED_MUTEX   Lock;
    VHFHANDLE        Vhf;
    BOOLEAN          VhfStarted;
    BOOLEAN          Disabled;

    T550_MMIO        Tlmm;
    T550_SPMI_PERIPH Pon;
    T550_I2C         Bl;
    T550_WORKER      Worker;
    BOOLEAN          Running;
    PKEVENT          ScreenOnEvent;
    HANDLE           ScreenOnHandle;
    PVOID            DisplayCb;

    /* settings */
    ULONG            CoverControl;
    ULONG            PowerLock;
    ULONG            SavedBrightness;

    /* state */
    BOOLEAN          BlOk;
    UCHAR            Brightness;        /* level used when the screen is on */
    UCHAR            BootBrightness;
    BOOLEAN          ScreenOff;
    BOOLEAN          UserOff;           /* off by power key / cover: touch ignored */
    BOOLEAN          Dimmed;
    ULONG            WinDisplay;        /* last Windows display state */
    ULONG            Raw;               /* last sampled bits */
    ULONG            Stable;            /* debounced bits */
    BOOLEAN          HomeAsWake;        /* Home pressed while the screen was off */
    ULONG            CoverOpenLevel;
    ULONG            CoverLevel;
    ULONG            CoverCount;
    BOOLEAN          CoverClosed;
    BOOLEAN          PonOk;
    ULONG            Presses[5];
    ULONG            Samples;
} KEYS, *PKEYS;

#define BIT_VOLUP   0x01
#define BIT_VOLDN   0x02
#define BIT_HOME    0x04
#define BIT_POWER   0x08

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(KEYS, KeysGet)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD KeysDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY KeysD0Entry;
static EVT_WDF_DEVICE_D0_EXIT KeysD0Exit;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP KeysCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL KeysIoctl;

static VOID RegSet(PCWSTR Name, ULONG Value)
{
    WDFKEY         key;
    UNICODE_STRING n;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&n, Name);
        (VOID)WdfRegistryAssignULong(key, &n, Value);
        WdfRegistryClose(key);
    }
}

static VOID Submit(PKEYS K, PVOID Report, ULONG Len, UCHAR Rid)
{
    HID_XFER_PACKET p;

    if (!K->VhfStarted) {
        return;
    }
    p.reportBuffer = (PUCHAR)Report;
    p.reportBufferLen = Len;
    p.reportId = Rid;
    (VOID)VhfReadReportSubmit(K->Vhf, &p);
}

static VOID SendKeyboard(PKEYS K, UCHAR Modifiers, UCHAR Key)
{
    KBD_REPORT r;

    RtlZeroMemory(&r, sizeof(r));
    r.ReportId = RID_KBD;
    r.Modifiers = Modifiers;
    r.Keys[0] = Key;
    Submit(K, &r, sizeof(r), RID_KBD);
}

static VOID SendConsumer(PKEYS K, BOOLEAN Up, BOOLEAN Down)
{
    CONSUMER_REPORT r;
    ULONG           n = 0;

    RtlZeroMemory(&r, sizeof(r));
    r.ReportId = RID_CONSUMER;
    if (Up) {
        r.Usage[n++] = HID_CONS_VOL_UP;
    }
    if (Down) {
        r.Usage[n++] = HID_CONS_VOL_DOWN;
    }
    Submit(K, &r, sizeof(r), RID_CONSUMER);
}

/* ------------------------------------------------------------------ */
/* backlight                                                          */
/* ------------------------------------------------------------------ */
static NTSTATUS BlWrite(PKEYS K, UCHAR Level)
{
    NTSTATUS s;
    UCHAR    rb = 0;

    if (!K->BlOk) {
        return STATUS_DEVICE_NOT_READY;
    }
    s = T550I2cWrite8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, Level);
    if (NT_SUCCESS(s)) {
        s = T550I2cRead8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, &rb);
        if (NT_SUCCESS(s) && rb != Level) {
            s = STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (!NT_SUCCESS(s)) {
        /* one retry after a bus recovery */
        T550I2cRecover(&K->Bl);
        s = T550I2cWrite8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, Level);
    }
    return s;
}

static VOID SignalTouch(PKEYS K, BOOLEAN Allowed)
{
    if (K->ScreenOnEvent != NULL) {
        if (Allowed) {
            KeSetEvent(K->ScreenOnEvent, IO_NO_INCREMENT, FALSE);
        } else {
            KeClearEvent(K->ScreenOnEvent);
        }
    }
}

static UCHAR DimLevel(PKEYS K)
{
    return (UCHAR)max(K->Brightness / 4, 8);
}

/* User = TRUE: power key / cover / Home / t550info; FALSE: Windows display state */
static VOID SetScreen(PKEYS K, BOOLEAN Off, const CHAR *Why, BOOLEAN User)
{
    if (Off == K->ScreenOff) {
        if (!Off) {
            K->UserOff = FALSE;
            SignalTouch(K, TRUE);
        }
        return;
    }
    if (!K->BlOk) {
        T550Log(&K->Log, "screen %s (%s) ignored: no backlight control", Off ? "off" : "on", Why);
        return;
    }
    if (Off) {
        if (NT_SUCCESS(BlWrite(K, 0))) {
            K->ScreenOff = TRUE;
            K->UserOff = User;
            if (User) {
                SignalTouch(K, FALSE);
                if (K->PowerLock) {
                    /* Win+L locks Windows */
                    SendKeyboard(K, HID_KBD_LEFT_GUI_BIT, HID_KBD_L);
                    SendKeyboard(K, 0, 0);
                }
            }
        }
    } else {
        if (NT_SUCCESS(BlWrite(K, K->Dimmed ? DimLevel(K) : K->Brightness))) {
            K->ScreenOff = FALSE;
            K->UserOff = FALSE;
            SignalTouch(K, TRUE);
        }
    }
    T550Log(&K->Log, "screen %s (%s)", K->ScreenOff ? "off" : "on", Why);
}

/* Windows display state: PASSIVE_LEVEL, also called once at registration */
static NTSTATUS DisplayStateCallback(LPCGUID Setting, PVOID Value, ULONG ValueLength, PVOID Context)
{
    PKEYS K = (PKEYS)Context;
    ULONG state;

    UNREFERENCED_PARAMETER(Setting);
    if (Value == NULL || ValueLength < sizeof(ULONG)) {
        return STATUS_SUCCESS;
    }
    state = *(ULONG *)Value;
    KeAcquireGuardedMutex(&K->Lock);
    if (state != K->WinDisplay) {
        K->WinDisplay = state;
        if (state == 0) {
            SetScreen(K, TRUE, "Windows turned the display off", FALSE);
        } else if (state == 2) {
            K->Dimmed = TRUE;
            if (!K->ScreenOff && K->BlOk) {
                (VOID)BlWrite(K, DimLevel(K));
                T550Log(&K->Log, "screen dimmed by Windows");
            }
        } else {
            BOOLEAN wasDimmed = K->Dimmed;

            K->Dimmed = FALSE;
            if (K->ScreenOff) {
                SetScreen(K, FALSE, "Windows turned the display on", FALSE);
            } else if (wasDimmed && K->BlOk) {
                (VOID)BlWrite(K, K->Brightness);
            }
        }
    }
    KeReleaseGuardedMutex(&K->Lock);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* polling                                                            */
/* ------------------------------------------------------------------ */
static ULONG SampleButtons(PKEYS K)
{
    ULONG b = 0;
    UCHAR pon = 0;

    if (!T550TlmmGet(&K->Tlmm, GPIO_VOLUP)) {
        b |= BIT_VOLUP;
    }
    if (!T550TlmmGet(&K->Tlmm, GPIO_HOME)) {
        b |= BIT_HOME;
    }
    if (K->PonOk && NT_SUCCESS(T550SpmiRead(&K->Pon, PON_RT_STS, &pon))) {
        if (pon & PON_RESIN) {
            b |= BIT_VOLDN;
        }
        if (pon & PON_KPDPWR) {
            b |= BIT_POWER;
        }
    } else {
        b |= (K->Stable & (BIT_VOLDN | BIT_POWER));     /* keep the last state on a read error */
    }
    return b;
}

static VOID KeysTick(PVOID Context)
{
    PKEYS K = (PKEYS)Context;
    ULONG b, changed, level;

    KeAcquireGuardedMutex(&K->Lock);
    K->Samples++;
    b = SampleButtons(K);

    /* debounce: accept a state seen in two samples in a row */
    if (b == K->Raw) {
        changed = b ^ K->Stable;
        if (changed != 0) {
            ULONG pressed = changed & b;

            K->Stable = b;
            if (pressed & BIT_VOLUP) K->Presses[0]++;
            if (pressed & BIT_VOLDN) K->Presses[1]++;
            if (pressed & BIT_HOME) K->Presses[2]++;
            if (pressed & BIT_POWER) K->Presses[3]++;

            if (changed & (BIT_VOLUP | BIT_VOLDN)) {
                SendConsumer(K, (b & BIT_VOLUP) != 0, (b & BIT_VOLDN) != 0);
            }
            if (changed & BIT_HOME) {
                if (b & BIT_HOME) {
                    if (K->ScreenOff) {
                        K->HomeAsWake = TRUE;
                        SetScreen(K, FALSE, "Home key", TRUE);
                    } else {
                        SendKeyboard(K, HID_KBD_LEFT_GUI_BIT, 0);
                    }
                } else {
                    if (K->HomeAsWake) {
                        K->HomeAsWake = FALSE;
                    } else {
                        SendKeyboard(K, 0, 0);
                    }
                }
            }
            if (pressed & BIT_POWER) {
                SetScreen(K, !K->ScreenOff, "power key", TRUE);
            }
        }
    }
    K->Raw = b;

    /* cover: act on a level that differs from the "open" level and is stable */
    level = T550TlmmGet(&K->Tlmm, GPIO_HALL);
    if (level == K->CoverLevel) {
        if (K->CoverCount < COVER_STABLE) {
            K->CoverCount++;
            if (K->CoverCount == COVER_STABLE) {
                BOOLEAN closed = (level != K->CoverOpenLevel);

                if (closed != K->CoverClosed) {
                    K->CoverClosed = closed;
                    K->Presses[4]++;
                    if (K->CoverControl) {
                        SetScreen(K, closed, closed ? "cover closed" : "cover opened", TRUE);
                    }
                }
            }
        }
    } else {
        K->CoverLevel = level;
        K->CoverCount = 0;
    }
    KeReleaseGuardedMutex(&K->Lock);
}

/* ------------------------------------------------------------------ */
/* WDF                                                                */
/* ------------------------------------------------------------------ */
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, KeysDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static ULONG RegGet(WDFKEY Key, PCWSTR Name, ULONG Default)
{
    UNICODE_STRING n;
    ULONG          v;

    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)) ? v : Default;
}

static NTSTATUS KeysDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    VHF_CONFIG                   vcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key;
    PKEYS                        K;
    NTSTATUS                     s;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = KeysD0Entry;
    pnp.EvtDeviceD0Exit = KeysD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, KEYS);
    attr.EvtCleanupCallback = KeysCleanup;
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    K = KeysGet(dev);
    RtlZeroMemory(K, sizeof(*K));
    K->Device = dev;
    KeInitializeGuardedMutex(&K->Lock);
    T550LogInit(&K->Log);
    K->CoverControl = 1;
    K->CoverOpenLevel = 2;      /* 2 = take the level at start as "open" */

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        K->Disabled = (RegGet(key, L"Disable", 0) != 0);
        K->CoverControl = RegGet(key, L"CoverControl", 1);
        K->PowerLock = RegGet(key, L"PowerLock", 0);
        K->SavedBrightness = RegGet(key, L"Brightness", 0);
        K->CoverOpenLevel = RegGet(key, L"CoverOpenLevel", 2);
        WdfRegistryClose(key);
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_KEYS, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = KeysIoctl;
    s = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) {
        return s;
    }

    VHF_CONFIG_INIT(&vcfg, WdfDeviceWdmGetDeviceObject(dev), (USHORT)sizeof(g_ReportDescriptor), g_ReportDescriptor);
    vcfg.VhfClientContext = K;
    vcfg.VendorID = 0x0EEF;
    vcfg.ProductID = 0x5503;
    vcfg.VersionNumber = 0x0100;
    s = VhfCreate(&vcfg, &K->Vhf);
    if (!NT_SUCCESS(s)) {
        T550Log(&K->Log, "VhfCreate failed 0x%08x", s);
        K->Vhf = NULL;
        return STATUS_SUCCESS;
    }
    s = VhfStart(K->Vhf);
    if (NT_SUCCESS(s)) {
        K->VhfStarted = TRUE;
    } else {
        T550Log(&K->Log, "VhfStart failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static VOID KeysCleanup(WDFOBJECT Object)
{
    PKEYS K = KeysGet((WDFDEVICE)Object);

    if (K->Vhf != NULL) {
        K->VhfStarted = FALSE;
        VhfDelete(K->Vhf, TRUE);
        K->Vhf = NULL;
    }
}

static NTSTATUS KeysD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PKEYS          K = KeysGet(Device);
    NTSTATUS       s;
    UNICODE_STRING name;
    UCHAR          v = 0;

    UNREFERENCED_PARAMETER(PreviousState);
    if (K->Disabled) {
        T550Log(&K->Log, "disabled in the registry");
        return STATUS_SUCCESS;
    }
    s = T550MmioMap(&K->Tlmm, TLMM_BASE, TLMM_SIZE);
    if (!NT_SUCCESS(s)) {
        T550Log(&K->Log, "TLMM map failed 0x%08x", s);
        return STATUS_SUCCESS;
    }
    /* same pin setup as the UEFI keypad: GPIO function, 2 mA, pull-up, input */
    T550TlmmConfig(&K->Tlmm, GPIO_VOLUP, 0, TLMM_PULL_UP, 2, FALSE);
    T550TlmmConfig(&K->Tlmm, GPIO_HOME, 0, TLMM_PULL_UP, 2, FALSE);
    T550TlmmConfig(&K->Tlmm, GPIO_HALL, 0, TLMM_PULL_UP, 2, FALSE);
    KeStallExecutionProcessor(50);

    K->PonOk = NT_SUCCESS(T550SpmiOpen(&K->Pon, PON_BASE));
    if (!K->PonOk) {
        T550Log(&K->Log, "PON not found on SPMI: no power / volume-down key");
    }

    RtlInitUnicodeString(&name, T550_SCREEN_ON_EVENT);
    K->ScreenOnEvent = IoCreateNotificationEvent(&name, &K->ScreenOnHandle);
    SignalTouch(K, TRUE);

    /* backlight probe: read the brightness register */
    T550I2cInit(&K->Bl, &K->Tlmm, GPIO_BL_SDA, GPIO_BL_SCL, 4);
    if (NT_SUCCESS(T550I2cRead8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, &v))) {
        K->BlOk = TRUE;
        K->BootBrightness = v;
        K->Brightness = (v >= 8) ? v : 0xCD;
        if (K->SavedBrightness >= 8 && K->SavedBrightness <= 255) {
            K->Brightness = (UCHAR)K->SavedBrightness;
            (VOID)BlWrite(K, K->Brightness);
        }
        T550Log(&K->Log, "LP8558 backlight found, brightness %u (boot %u)", K->Brightness, v);
    } else {
        T550Log(&K->Log, "no LP8558 at 0x2C on GPIO24/25: screen off and brightness not available");
    }
    K->ScreenOff = FALSE;
    K->UserOff = FALSE;
    K->Dimmed = FALSE;
    K->WinDisplay = 1;

    K->CoverLevel = T550TlmmGet(&K->Tlmm, GPIO_HALL);
    K->CoverCount = COVER_STABLE;
    if (K->CoverOpenLevel > 1) {
        K->CoverOpenLevel = K->CoverLevel;
    }
    K->CoverClosed = (K->CoverLevel != K->CoverOpenLevel);
    T550Log(&K->Log, "cover sensor level %u (open level %u)", K->CoverLevel, K->CoverOpenLevel);

    K->Raw = K->Stable = SampleButtons(K);
    s = T550WorkerStart(&K->Worker, POLL_US, FALSE, LOW_REALTIME_PRIORITY, KeysTick, K);
    if (NT_SUCCESS(s)) {
        K->Running = TRUE;
    } else {
        T550Log(&K->Log, "worker start failed 0x%08x", s);
    }
    if (K->BlOk) {
        s = PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(Device), &T550_GUID_CONSOLE_DISPLAY_STATE,
                                           DisplayStateCallback, K, &K->DisplayCb);
        if (!NT_SUCCESS(s)) {
            K->DisplayCb = NULL;
            T550Log(&K->Log, "display state notification failed 0x%08x", s);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS KeysD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PKEYS K = KeysGet(Device);

    UNREFERENCED_PARAMETER(TargetState);
    if (K->DisplayCb != NULL) {
        PoUnregisterPowerSettingCallback(K->DisplayCb);
        K->DisplayCb = NULL;
    }
    if (K->Running) {
        T550WorkerStop(&K->Worker);
        K->Running = FALSE;
    }
    /* never leave the screen dark */
    K->Dimmed = FALSE;
    if (K->ScreenOff) {
        SetScreen(K, FALSE, "driver stopping", TRUE);
    }
    if (K->Stable != 0) {
        SendConsumer(K, FALSE, FALSE);
        SendKeyboard(K, 0, 0);
        K->Stable = 0;
    }
    if (K->ScreenOnHandle != NULL) {
        SignalTouch(K, TRUE);
        ZwClose(K->ScreenOnHandle);
        K->ScreenOnHandle = NULL;
        K->ScreenOnEvent = NULL;
    }
    T550SpmiClose(&K->Pon);
    T550MmioUnmap(&K->Tlmm);
    K->BlOk = FALSE;
    return STATUS_SUCCESS;
}

static VOID KeysIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PKEYS    K = KeysGet(WdfIoQueueGetDevice(Queue));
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
            T550Text(&t, "T550 buttons driver 1.0%s\r\n", K->Disabled ? " (DISABLED in the registry)" : "");
            KeAcquireGuardedMutex(&K->Lock);
            T550Text(&t, "Buttons now    : %s%s%s%s\r\n", (K->Stable & BIT_VOLUP) ? "VolUp " : "",
                     (K->Stable & BIT_VOLDN) ? "VolDown " : "", (K->Stable & BIT_HOME) ? "Home " : "",
                     (K->Stable & BIT_POWER) ? "Power " : "");
            T550Text(&t, "Presses        : VolUp %u, VolDown %u, Home %u, Power %u, cover changes %u\r\n",
                     K->Presses[0], K->Presses[1], K->Presses[2], K->Presses[3], K->Presses[4]);
            T550Text(&t, "Screen         : %s%s, brightness %u (boot %u), backlight chip %s, Windows display %s\r\n",
                     K->ScreenOff ? (K->UserOff ? "off (by you)" : "off (by Windows)") : "on",
                     K->Dimmed ? " dimmed" : "", K->Brightness, K->BootBrightness, K->BlOk ? "found" : "not found",
                     K->WinDisplay == 0 ? "off" : K->WinDisplay == 2 ? "dimmed" : "on");
            T550Text(&t, "Cover          : %s (sensor %u, open level %u), cover control %s, lock on power %s\r\n",
                     K->CoverClosed ? "closed" : "open", K->CoverLevel, K->CoverOpenLevel,
                     K->CoverControl ? "on" : "off", K->PowerLock ? "on" : "off");
            T550Text(&t, "I2C (backlight): %u transfers, %u errors; power key chip %s; VHF %s\r\n",
                     K->Bl.Transfers, K->Bl.Errors, K->PonOk ? "OK" : "missing",
                     K->VhfStarted ? "started" : "NOT started");
            KeReleaseGuardedMutex(&K->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&K->Log, t.Buf + t.Used, t.Size - t.Used);
            info = min(t.Used + 1, len);
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            PCWSTR regName = NULL;
            ULONG  regValue = 0;

            KeAcquireGuardedMutex(&K->Lock);
            switch (in->Key) {
            case T550_KEY_KEYS_BRIGHTNESS:
                if (in->Value < 8 || in->Value > 255) {
                    s = STATUS_INVALID_PARAMETER;
                } else if (!K->BlOk) {
                    s = STATUS_DEVICE_NOT_READY;
                } else {
                    K->Brightness = (UCHAR)in->Value;
                    if (!K->ScreenOff) {
                        s = BlWrite(K, K->Brightness);
                    }
                    regName = L"Brightness";
                    regValue = (ULONG)in->Value;
                }
                break;
            case T550_KEY_KEYS_SCREEN:
                SetScreen(K, in->Value == 0, "t550info", TRUE);
                break;
            case T550_KEY_KEYS_COVER:
                K->CoverControl = in->Value ? 1 : 0;
                regName = L"CoverControl";
                regValue = K->CoverControl;
                break;
            case T550_KEY_KEYS_POWERLOCK:
                K->PowerLock = in->Value ? 1 : 0;
                regName = L"PowerLock";
                regValue = K->PowerLock;
                break;
            default:
                s = STATUS_INVALID_PARAMETER;
                break;
            }
            KeReleaseGuardedMutex(&K->Lock);
            if (regName != NULL) {
                RegSet(regName, regValue);
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
