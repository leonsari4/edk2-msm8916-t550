/*
 * driver.c - KMDF shell of the T550 platform driver (ACPI\T5500001).
 *
 * D0Entry: read fuses and the boot state, open the RPM channel, start the
 * governor.  D0Exit: stop the governor and put the CPU back to the boot
 * speed and voltage.  The device always starts, so t550info.exe can show
 * why scaling is off when a check fails.
 *
 * Shut down: the firmware ends Windows' shutdown by dropping PS_HOLD, and
 * the PMIC is set to "hard reset" at boot, so the tablet restarted.  When
 * Windows powers off (shut down, or hibernate for fast startup) D0Exit now
 * sets the PS_HOLD reset type to "shut down" first, with the sequence of
 * LK / the firmware's pm8x41_reset_configure.  Restart keeps "hard reset".
 */
#include "plat.h"

#define PMIC_PON_BASE           0x000800    /* PM8916 SID 0, PON */
#define PON_PS_HOLD_RESET_CTL   0x5A        /* [3:0] reset type */
#define PON_PS_HOLD_RESET_CTL2  0x5B        /* bit 7: S2_RESET_EN */
#define   PON_S2_RESET_EN       0x80
#define PON_TYPE_SHUTDOWN       0x04
#define PON_TYPE_HARD_RESET     0x07

#define USB_PHYS                0x078D9000ULL

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD PlatDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY PlatD0Entry;
static EVT_WDF_DEVICE_D0_EXIT PlatD0Exit;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PlatIoctl;

static BOOLEAN g_Disabled;

static ULONG RegDword(WDFKEY Key, PCWSTR Name, ULONG Default)
{
    UNICODE_STRING n;
    ULONG          v = 0;

    if (Key == NULL) {
        return Default;
    }
    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)) ? v : Default;
}

static VOID RegSetDword(WDFDRIVER Driver, PCWSTR Name, ULONG Value)
{
    WDFKEY         key;
    UNICODE_STRING n;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&n, Name);
        (VOID)WdfRegistryAssignULong(key, &n, Value);
        WdfRegistryClose(key);
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, PlatDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static NTSTATUS PlatDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key = NULL;
    PPLAT                        P;
    NTSTATUS                     s;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = PlatD0Entry;
    pnp.EvtDeviceD0Exit = PlatD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, PLAT);
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    P = PlatGet(dev);
    RtlZeroMemory(P, sizeof(*P));
    P->Device = dev;
    KeInitializeGuardedMutex(&P->Lock);
    T550LogInit(&P->Log);

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        g_Disabled = (RegDword(key, L"Disable", 0) != 0);
        P->CfgMaxKhz = RegDword(key, L"MaxKhz", 0);
        P->CfgMinKhz = RegDword(key, L"MinKhz", 400000);
        P->CfgDisableTurbo = RegDword(key, L"DisableTurbo", 0);
        P->Mode = (LONG)RegDword(key, L"Mode", T550_PLAT_MODE_AUTO);
        P->UserMaxKhz = (LONG)RegDword(key, L"UserMaxKhz", 0);
        WdfRegistryClose(key);
    } else {
        P->CfgMinKhz = 400000;
    }
    if ((ULONG)P->Mode > T550_PLAT_MODE_FIXED) {
        P->Mode = T550_PLAT_MODE_AUTO;
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_PLAT, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = PlatIoctl;
    return WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

/* PS_HOLD reset type, as pm8x41_reset_configure (LK and the T550 firmware) */
static NTSTATUS PonSetResetType(PPLAT P, UCHAR Type)
{
    NTSTATUS s, s2;
    UCHAR    rb = 0;

    if (!P->Pon.Open) {
        return STATUS_DEVICE_NOT_READY;
    }
    s = T550SpmiWrite(&P->Pon, PON_PS_HOLD_RESET_CTL2, 0x00);      /* disable PS_HOLD reset */
    KeStallExecutionProcessor(300);                                 /* "delay needed for disable to kick in" */
    if (NT_SUCCESS(s)) {
        s = T550SpmiWrite(&P->Pon, PON_PS_HOLD_RESET_CTL, Type);
    }
    s2 = T550SpmiWrite(&P->Pon, PON_PS_HOLD_RESET_CTL2, PON_S2_RESET_EN);  /* always enable again */
    if (NT_SUCCESS(s)) {
        s = s2;
    }
    if (NT_SUCCESS(s)) {
        ULONG i;

        /* read back; t550keys reads the PON block too, so allow a retry */
        for (i = 0; i < 3; i++) {
            s = T550SpmiRead(&P->Pon, PON_PS_HOLD_RESET_CTL, &rb);
            if (NT_SUCCESS(s) && (rb & 0x0F) == Type) {
                break;
            }
            if (NT_SUCCESS(s)) {
                s = STATUS_DEVICE_DATA_ERROR;
            }
            KeStallExecutionProcessor(50);
        }
    }
    return s;
}

static const CHAR *PonTypeName(UCHAR Type)
{
    switch (Type & 0x0F) {
    case 0x01: return "warm reset";
    case PON_TYPE_SHUTDOWN: return "power off";
    case PON_TYPE_HARD_RESET: return "restart (hard reset)";
    default: return "other";
    }
}

static VOID UsbStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *speed[4] = { "full speed (12 Mbit/s)", "low speed (1.5 Mbit/s)", "high speed (480 Mbit/s)", "?" };
    static const CHAR *line[4] = { "SE0", "K", "J", "?" };
    static const CHAR *mode[4] = { "idle", "?", "device", "host" };
    ULONG cmd, sts, sc, md;

    if (P->Usb.Va == NULL) {
        return;
    }
    cmd = T550Rd(&P->Usb, 0x140);
    sts = T550Rd(&P->Usb, 0x144);
    sc = T550Rd(&P->Usb, 0x184);
    md = T550Rd(&P->Usb, 0x1A8);
    if (sc & 0x1) {
        T550Text(T, "USB port       : device connected, %s, %s%s%s\r\n", (sc & 0x4) ? "enabled" : "NOT enabled",
                 speed[(sc >> 26) & 3], (sc & (1u << 24)) ? ", forced full speed" : "",
                 (sc & (1u << 7)) ? ", suspended" : "");
    } else {
        T550Text(T, "USB port       : nothing connected (line %s)%s\r\n", line[(sc >> 10) & 3],
                 (sc & (1u << 23)) ? ", PHY in low power" : "");
    }
    T550Text(T, "USB controller : %s mode%s, %s; usbcmd %08x usbsts %08x portsc %08x usbmode %08x\r\n",
             mode[md & 3], (md & 0x10) ? " (streaming off)" : "", (cmd & 1) ? "running" : "stopped",
             cmd, sts, sc, md);
    T550Text(T, "USB vendor regs: sbuscfg %08x ahb_mode %08x genconfig %08x genconfig_2 %08x\r\n",
             T550Rd(&P->Usb, 0x090), T550Rd(&P->Usb, 0x098), T550Rd(&P->Usb, 0x09C), T550Rd(&P->Usb, 0x0A0));
}

/*
 * PM8916 L17 = 2.85 V supply of the accelerometer (stock DT: 8916_l17,
 * 2850000..3100000 uV, init 2850000).  Only this driver talks to the RPM,
 * so it switches the sensor rail on for t550accel.
 */
static VOID SensorRails(PPLAT P)
{
    RPM_KVP  kv[2];
    NTSTATUS s;

    kv[0].Key = RPM_KEY_SWEN;
    kv[0].Value = 1;
    kv[1].Key = RPM_KEY_UV;
    kv[1].Value = 2850000;
    s = RpmVote(P, RPM_TYPE_LDOA, 17, kv, 2);
    P->SensorRailOk = NT_SUCCESS(s);
    T550Log(&P->Log, "sensor rail L17 2.85 V on: 0x%08x", s);
}

static NTSTATUS PlatD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PPLAT    P = PlatGet(Device);
    NTSTATUS s;

    UNREFERENCED_PARAMETER(PreviousState);
    if (g_Disabled) {
        T550Log(&P->Log, "disabled in the registry (Parameters\\Disable)");
        return STATUS_SUCCESS;
    }

    KeAcquireGuardedMutex(&P->Lock);
    if (!P->Pon.Open && !NT_SUCCESS(T550SpmiOpen(&P->Pon, PMIC_PON_BASE))) {
        T550Log(&P->Log, "PON: no SPMI channel - shutting down will restart the tablet");
    }
    if (P->PonShutdown) {
        /* back from a power-off that did not happen (e.g. hibernate cancelled) */
        if (NT_SUCCESS(PonSetResetType(P, PON_TYPE_HARD_RESET))) {
            P->PonShutdown = FALSE;
        }
    }
    if (P->Usb.Va == NULL && !NT_SUCCESS(T550MmioMap(&P->Usb, USB_PHYS, 0x1000))) {
        RtlZeroMemory(&P->Usb, sizeof(P->Usb));
    }
    s = DvfsInit(P);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "init: 0x%08x - CPU speed stays as it is", s);
    }
    (VOID)TsensInit(P);
    /* the RPM doorbell lives in the APCS block mapped by DvfsInit */
    if (P->Apcs.Va != NULL && NT_SUCCESS(RpmOpen(P))) {
        SensorRails(P);
        if (P->HwOk && P->VoltOk && !P->CfgDisableTurbo) {
            DvfsInitVotes(P);
        }
    }
    KeReleaseGuardedMutex(&P->Lock);

    if (P->HwOk) {
        s = GovStart(P);
        if (!NT_SUCCESS(s)) {
            T550Log(&P->Log, "governor start failed 0x%08x", s);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PlatD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PPLAT        P = PlatGet(Device);
    POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);

    UNREFERENCED_PARAMETER(TargetState);
    GovStop(P);
    KeAcquireGuardedMutex(&P->Lock);
    DvfsRestoreBoot(P);
    RpmClose(P);
    TsensDeinit(P);
    DvfsDeinit(P);
    P->HwOk = FALSE;
    if (!g_Disabled && P->Pon.Open) {
        if (action == PowerActionShutdown || action == PowerActionShutdownOff ||
            action == PowerActionHibernate) {
            /* Windows powers off next (fast startup = hibernate, then off) */
            P->PonShutdown = NT_SUCCESS(PonSetResetType(P, PON_TYPE_SHUTDOWN));
        } else if (action == PowerActionShutdownReset) {
            (VOID)PonSetResetType(P, PON_TYPE_HARD_RESET);
            P->PonShutdown = FALSE;
        }
    }
    if (action == PowerActionNone) {
        /* driver stopped or updated: release everything */
        T550SpmiClose(&P->Pon);
        T550MmioUnmap(&P->Usb);
    }
    KeReleaseGuardedMutex(&P->Lock);
    return STATUS_SUCCESS;
}

static VOID PlatIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PPLAT    P = PlatGet(WdfIoQueueGetDevice(Queue));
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
            T550Text(&t, "T550 CPU speed driver 1.0\r\n");
            if (g_Disabled) {
                T550Text(&t, "DISABLED in the registry.\r\n");
            }
            KeAcquireGuardedMutex(&P->Lock);
            if (P->Apcs.Va != NULL) {
                DvfsStatus(P, &t);
                GovStatus(P, &t);
                TsensStatus(P, &t);
            } else {
                T550Text(&t, "Hardware not mapped.\r\n");
            }
            if (P->Pon.Open) {
                UCHAR rt = 0;

                if (NT_SUCCESS(T550SpmiRead(&P->Pon, PON_PS_HOLD_RESET_CTL, &rt))) {
                    T550Text(&t, "Shut down      : PMIC end-of-power action now: %s (switched to power off when "
                             "Windows shuts down)\r\n", PonTypeName(rt));
                }
            }
            UsbStatus(P, &t);
            KeReleaseGuardedMutex(&P->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&P->Log, t.Buf + t.Used, t.Size - t.Used);
            info = t.Used + 1;
            if (info > len) {
                info = len;
            }
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;
        WDFDRIVER       drv = WdfGetDriver();

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(T550_SET_VALUE), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            switch (in->Key) {
            case T550_KEY_PLAT_MODE:
                if (in->Value < T550_PLAT_MODE_AUTO || in->Value > T550_PLAT_MODE_FIXED) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->Mode, in->Value);
                RegSetDword(drv, L"Mode", (ULONG)in->Value);
                T550Log(&P->Log, "mode set to %d", in->Value);
                break;
            case T550_KEY_PLAT_MAXKHZ:
                if (in->Value < 0 || (in->Value != 0 && in->Value < 200000)) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->UserMaxKhz, in->Value);
                RegSetDword(drv, L"UserMaxKhz", (ULONG)in->Value);
                T550Log(&P->Log, "user cap set to %d kHz", in->Value);
                break;
            default:
                s = STATUS_INVALID_PARAMETER;
                break;
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
