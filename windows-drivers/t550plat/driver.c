/*
 * driver.c - KMDF shell of the T550 platform driver (ACPI\T5500001).
 *
 * D0Entry: read fuses and the boot state, open the RPM channel, start the
 * governor.  D0Exit: stop the governor and put the CPU back to the boot
 * speed and voltage.  The device always starts, so t550info.exe can show
 * why scaling is off when a check fails.
 */
#include "plat.h"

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
    PPLAT P = PlatGet(Device);

    UNREFERENCED_PARAMETER(TargetState);
    GovStop(P);
    KeAcquireGuardedMutex(&P->Lock);
    DvfsRestoreBoot(P);
    RpmClose(P);
    TsensDeinit(P);
    DvfsDeinit(P);
    P->HwOk = FALSE;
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
