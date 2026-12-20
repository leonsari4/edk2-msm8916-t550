/*
 * touch.c - SM-T550 touchscreen (Atmel maXTouch mXT1664T) as a Windows
 * multi-touch digitizer, through VHF (virtual HID framework).
 *
 * Hardware (stock DT / T550 UEFI, proven since UEFI v0.51):
 *   I2C address 0x4A on GPIO18 (SDA) / GPIO19 (SCL), bit-banged here
 *   CHG (message pending, active low) GPIO13, power enable GPIO73,
 *   reset GPIO114, I/O rail PM8916 L5.
 * Protocol: port of the UEFI AtmelMaXTouchDxe and Linux atmel_mxt_ts
 * (T5 message processor, T44 message count, T100 multi-touch, T15 keys).
 *
 * The capacitive keys (T15; bit 0 Recent, bit 1 Back as in Samsung's
 * mxt_t driver for board revision 3 and later): Recent = Win+Tab (Task
 * View); Back = Backspace by default, or Alt+Left, browser Back, Escape or
 * nothing (setting "BackKey", t550info).  A held key is always released
 * when the screen turns off or the controller is reset, so a key can never
 * stay down (Windows would repeat it).
 */
#include "../common/t550hw.h"
#include <initguid.h>
#include "../common/t550ioctl.h"
#include "../common/t550vhf.h"

#define GPIO_SDA        18
#define GPIO_SCL        19
#define GPIO_CHG        13
#define GPIO_PWR        73
#define GPIO_RST        114
#define PM8916_L5       0x14400
#define MXT_ADDR        0x4A

#define MXT_GEN_MESSAGE_T5      5
#define MXT_GEN_COMMAND_T6      6
#define MXT_TOUCH_MULTI_T9      9
#define MXT_TOUCH_KEYARRAY_T15  15
#define MXT_SPT_MESSAGECOUNT_T44 44
#define MXT_TOUCH_MULTI_T100    100
#define MXT_T100_CFG1           1
#define MXT_T100_XRANGE         13
#define MXT_T100_YRANGE         24
#define MXT_T100_SWITCHXY       0x20
#define MXT_T100_DETECT         0x80
#define MXT_T100_EVENT_DOWNUP   9
#define MXT_RPTID_NOMSG         0xFF

#define MAX_CONTACTS    10
#define MAX_OBJECTS     64
#define POLL_ACTIVE_US  8000
#define POLL_IDLE_US    16000
#define POLL_OFF_US     100000

/* Physical size of the 9.7" 4:3 panel, portrait (768 x 1024 px) in 0.1 mm */
#define PHYS_W          1475
#define PHYS_H          1966

/* ------------------------------------------------------------------ */
/* HID report descriptor                                              */
/* ------------------------------------------------------------------ */
#define RID_TOUCH       1
#define RID_MAXCOUNT    2
#define RID_CONFIG      3
#define RID_KBD         4
#define RID_CONSUMER    5

#define FINGER_DESC \
    0x05, 0x0D,             /*   Usage Page (Digitizer)            */ \
    0x09, 0x22,             /*   Usage (Finger)                    */ \
    0xA1, 0x02,             /*   Collection (Logical)              */ \
    0x09, 0x42,             /*     Usage (Tip Switch)              */ \
    0x15, 0x00,             /*     Logical Minimum (0)             */ \
    0x25, 0x01,             /*     Logical Maximum (1)             */ \
    0x75, 0x01,             /*     Report Size (1)                 */ \
    0x95, 0x01,             /*     Report Count (1)                */ \
    0x81, 0x02,             /*     Input (Data,Var,Abs)            */ \
    0x95, 0x07,             /*     Report Count (7)                */ \
    0x81, 0x03,             /*     Input (Const,Var,Abs)           */ \
    0x75, 0x08,             /*     Report Size (8)                 */ \
    0x95, 0x01,             /*     Report Count (1)                */ \
    0x25, 0x0F,             /*     Logical Maximum (15)            */ \
    0x09, 0x51,             /*     Usage (Contact Identifier)      */ \
    0x81, 0x02,             /*     Input (Data,Var,Abs)            */ \
    0x05, 0x01,             /*     Usage Page (Generic Desktop)    */ \
    0x75, 0x10,             /*     Report Size (16)                */ \
    0x26, 0xFF, 0x0F,       /*     Logical Maximum (4095)          */ \
    0x55, 0x0E,             /*     Unit Exponent (-2)              */ \
    0x65, 0x11,             /*     Unit (SI Linear: cm)            */ \
    0x35, 0x00,             /*     Physical Minimum (0)            */ \
    0x46, (PHYS_W & 0xFF), (PHYS_W >> 8), /* Physical Maximum (width)  */ \
    0x09, 0x30,             /*     Usage (X)                       */ \
    0x81, 0x02,             /*     Input (Data,Var,Abs)            */ \
    0x46, (PHYS_H & 0xFF), (PHYS_H >> 8), /* Physical Maximum (height) */ \
    0x09, 0x31,             /*     Usage (Y)                       */ \
    0x81, 0x02,             /*     Input (Data,Var,Abs)            */ \
    0x45, 0x00,             /*     Physical Maximum (0)            */ \
    0x55, 0x00,             /*     Unit Exponent (0)               */ \
    0x65, 0x00,             /*     Unit (None)                     */ \
    0xC0                    /*   End Collection                    */

static UCHAR g_ReportDescriptor[] = {
    /* touch screen */
    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x09, 0x04,             /* Usage (Touch Screen) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_TOUCH,        /*   Report ID */
    FINGER_DESC, FINGER_DESC, FINGER_DESC, FINGER_DESC, FINGER_DESC,
    FINGER_DESC, FINGER_DESC, FINGER_DESC, FINGER_DESC, FINGER_DESC,
    0x05, 0x0D,             /*   Usage Page (Digitizer) */
    0x55, 0x0C,             /*   Unit Exponent (-4) */
    0x66, 0x01, 0x10,       /*   Unit (Seconds) */
    0x47, 0xFF, 0xFF, 0x00, 0x00, /* Physical Maximum (65535) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535) */
    0x75, 0x10,             /*   Report Size (16) */
    0x95, 0x01,             /*   Report Count (1) */
    0x09, 0x56,             /*   Usage (Scan Time) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x45, 0x00,             /*   Physical Maximum (0) */
    0x55, 0x00,             /*   Unit Exponent (0) */
    0x65, 0x00,             /*   Unit (None) */
    0x09, 0x54,             /*   Usage (Contact Count) */
    0x25, 0x7F,             /*   Logical Maximum (127) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x85, RID_MAXCOUNT,     /*   Report ID */
    0x09, 0x55,             /*   Usage (Contact Count Maximum) */
    0x25, MAX_CONTACTS,     /*   Logical Maximum */
    0xB1, 0x02,             /*   Feature (Data,Var,Abs) */
    0xC0,                   /* End Collection */

    /* device configuration (Windows sets the input mode) */
    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x09, 0x0E,             /* Usage (Device Configuration) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_CONFIG,       /*   Report ID */
    0x09, 0x23,             /*   Usage (Device Settings) */
    0xA1, 0x02,             /*   Collection (Logical) */
    0x09, 0x52,             /*     Usage (Device Mode) */
    0x09, 0x53,             /*     Usage (Device Identifier) */
    0x15, 0x00,             /*     Logical Minimum (0) */
    0x25, 0x0A,             /*     Logical Maximum (10) */
    0x75, 0x08,             /*     Report Size (8) */
    0x95, 0x02,             /*     Report Count (2) */
    0xB1, 0x02,             /*     Feature (Data,Var,Abs) */
    0xC0,                   /*   End Collection */
    0xC0,                   /* End Collection */

    /* keyboard (Recent key -> Win+Tab; Back key -> Backspace, Alt+Left or Escape) */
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

    /* consumer control (Back key -> AC Back when set to "browser Back") */
    0x05, 0x0C,             /* Usage Page (Consumer) */
    0x09, 0x01,             /* Usage (Consumer Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_CONSUMER,     /*   Report ID */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x26, 0xFF, 0x03,       /*   Logical Maximum (1023) */
    0x19, 0x00,             /*   Usage Minimum (0) */
    0x2A, 0xFF, 0x03,       /*   Usage Maximum (1023) */
    0x75, 0x10,             /*   Report Size (16) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x00,             /*   Input (Data,Array) */
    0xC0,                   /* End Collection */
};

#pragma pack(push, 1)
typedef struct _HID_FINGER {
    UCHAR  Tip;
    UCHAR  Id;
    USHORT X;
    USHORT Y;
} HID_FINGER;

typedef struct _HID_TOUCH_REPORT {
    UCHAR      ReportId;
    HID_FINGER Finger[MAX_CONTACTS];
    USHORT     ScanTime;
    UCHAR      Count;
} HID_TOUCH_REPORT;

typedef struct _HID_KBD_REPORT {
    UCHAR ReportId;
    UCHAR Modifiers;
    UCHAR Reserved;
    UCHAR Keys[6];
} HID_KBD_REPORT;

typedef struct _HID_CONSUMER_REPORT {
    UCHAR  ReportId;
    USHORT Usage;
} HID_CONSUMER_REPORT;
#pragma pack(pop)

C_ASSERT(sizeof(HID_TOUCH_REPORT) == 64);

/* ------------------------------------------------------------------ */
/* device context                                                     */
/* ------------------------------------------------------------------ */
typedef struct _MXT_OBJ {
    UCHAR  Type;
    USHORT Start;
    UCHAR  SizeM1;
    UCHAR  InstM1;
    UCHAR  Rids;
} MXT_OBJ;

typedef struct _CONTACT {
    BOOLEAN Active;         /* finger on the screen */
    BOOLEAN SendUp;         /* report one "tip up" */
    BOOLEAN UpAfterReport;  /* quick tap: down now, up in the next report */
    USHORT  X;
    USHORT  Y;
} CONTACT;

typedef struct _TOUCH {
    WDFDEVICE        Device;
    T550_LOG         Log;
    KGUARDED_MUTEX   Lock;
    VHFHANDLE        Vhf;
    BOOLEAN          VhfStarted;
    BOOLEAN          Disabled;

    T550_MMIO        Tlmm;
    T550_SPMI_PERIPH Ldo5;
    T550_I2C         Bus;
    T550_WORKER      Worker;
    BOOLEAN          Running;
    PKEVENT          ScreenOn;
    HANDLE           ScreenOnHandle;

    BOOLEAN          ChipOk;
    UCHAR            Info[7];
    MXT_OBJ          Obj[MAX_OBJECTS];
    ULONG            NObj;
    USHORT           T5Start;
    ULONG            T5Stride;
    USHORT           T44Start;
    BOOLEAN          T44Burst;
    USHORT           T6Start;
    UCHAR            T100Min, T100Max;
    UCHAR            T9Min, T9Max;
    UCHAR            T15Min, T15Max;
    USHORT           RangeX, RangeY;
    UCHAR            Cfg1;

    CONTACT          C[MAX_CONTACTS];
    BOOLEAN          MoreReports;
    ULONG            T15Keys;
    BOOLEAN          BackDown, RecentDown;
    BOOLEAN          KeysSent;      /* the last key reports had a key down */
    ULONG            BackKey;       /* T550_BACKKEY_* */
    ULONG            BackPresses, RecentPresses;
    ULONGLONG        LastTouchUs;
    ULONGLONG        RetryAtUs;
    ULONG            FailStreak;
    ULONG            WindowXfers, WindowErrors;

    UCHAR            DeviceMode;
    UCHAR            DeviceId;

    ULONG            Messages, Reports, Polls, InitCount;
} TOUCH, *PTOUCH;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TOUCH, TouchGet)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD TouchDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY TouchD0Entry;
static EVT_WDF_DEVICE_D0_EXIT TouchD0Exit;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP TouchCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL TouchIoctl;
static EVT_VHF_ASYNC_OPERATION TouchGetFeature;
static EVT_VHF_ASYNC_OPERATION TouchSetFeature;

/* ------------------------------------------------------------------ */
/* maXTouch access                                                    */
/* ------------------------------------------------------------------ */
static VOID ReleaseKeys(PTOUCH T);

static NTSTATUS MxtRead(PTOUCH T, USHORT Reg, UCHAR *Buf, ULONG Len)
{
    UCHAR    a[2];
    NTSTATUS s;

    a[0] = (UCHAR)(Reg & 0xFF);
    a[1] = (UCHAR)(Reg >> 8);
    s = T550I2cXfer(&T->Bus, MXT_ADDR, a, 2, Buf, Len);
    T->WindowXfers++;
    if (!NT_SUCCESS(s)) {
        T->WindowErrors++;
    }
    return s;
}

static NTSTATUS MxtWrite(PTOUCH T, USHORT Reg, UCHAR Val)
{
    UCHAR b[3];

    b[0] = (UCHAR)(Reg & 0xFF);
    b[1] = (UCHAR)(Reg >> 8);
    b[2] = Val;
    return T550I2cXfer(&T->Bus, MXT_ADDR, b, 3, NULL, 0);
}

static NTSTATUS MxtReadRetry(PTOUCH T, USHORT Reg, UCHAR *Buf, ULONG Len)
{
    NTSTATUS s = STATUS_UNSUCCESSFUL;
    ULONG    i;

    for (i = 0; i < 8; i++) {
        s = MxtRead(T, Reg, Buf, Len);
        if (NT_SUCCESS(s)) {
            return s;
        }
        T550SleepMs(10);
        T550I2cRecover(&T->Bus);
    }
    return s;
}

static MXT_OBJ *MxtObj(PTOUCH T, UCHAR Type)
{
    ULONG i;

    for (i = 0; i < T->NObj; i++) {
        if (T->Obj[i].Type == Type) {
            return &T->Obj[i];
        }
    }
    return NULL;
}

static UCHAR MxtRidBase(PTOUCH T, MXT_OBJ *O)
{
    ULONG i;
    ULONG rid = 1;

    for (i = 0; i < T->NObj; i++) {
        if (&T->Obj[i] == O) {
            return (UCHAR)rid;
        }
        rid += (ULONG)T->Obj[i].Rids * (T->Obj[i].InstM1 + 1);
    }
    return 0;
}

static VOID TouchPowerOn(PTOUCH T)
{
    UCHAR st = 0, en = 0;

    /* L5 must be on (it is, from the UEFI); enable only if it is not ready */
    if (T->Ldo5.Open && NT_SUCCESS(T550SpmiRead(&T->Ldo5, 0x08, &st)) && !(st & 0x80)) {
        if (NT_SUCCESS(T550SpmiRead(&T->Ldo5, 0x46, &en))) {
            (VOID)T550SpmiWrite(&T->Ldo5, 0x46, (UCHAR)(en | 0x80));
            T550SleepMs(2);
            T550Log(&T->Log, "L5 was off, enabled (status %02x)", st);
        }
    }
    T550TlmmConfig(&T->Tlmm, GPIO_PWR, 0, TLMM_PULL_NONE, 2, FALSE);
    T550TlmmOutput(&T->Tlmm, GPIO_PWR, 1);
    T550TlmmConfig(&T->Tlmm, GPIO_RST, 0, TLMM_PULL_NONE, 2, FALSE);
    T550TlmmOutput(&T->Tlmm, GPIO_RST, 0);
    T550SleepMs(10);
    T550TlmmSetOut(&T->Tlmm, GPIO_RST, 1);
    T550TlmmConfig(&T->Tlmm, GPIO_CHG, 0, TLMM_PULL_NONE, 2, FALSE);
    T550SleepMs(100);
}

static NTSTATUS MxtInit(PTOUCH T)
{
    UCHAR    buf[MAX_OBJECTS * 6];
    NTSTATUS s;
    ULONG    size, off, i;
    MXT_OBJ *o;

    T->InitCount++;
    T->ChipOk = FALSE;
    ReleaseKeys(T);
    T->NObj = 0;
    T->T5Start = 0;
    T->T44Burst = FALSE;
    T->T100Min = T->T100Max = T->T9Min = T->T9Max = T->T15Min = T->T15Max = 0;

    TouchPowerOn(T);
    T550I2cInit(&T->Bus, &T->Tlmm, GPIO_SDA, GPIO_SCL, T->Bus.HalfUs ? T->Bus.HalfUs : 2);

    s = MxtReadRetry(T, 0, T->Info, 7);
    if (!NT_SUCCESS(s)) {
        T550Log(&T->Log, "no answer at 0x%02x (0x%08x)", MXT_ADDR, s);
        return s;
    }
    T550Log(&T->Log, "family %02x variant %02x version %02x build %02x matrix %ux%u objects %u",
            T->Info[0], T->Info[1], T->Info[2], T->Info[3], T->Info[4], T->Info[5], T->Info[6]);
    if (T->Info[6] == 0 || T->Info[6] > MAX_OBJECTS) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    T->NObj = T->Info[6];
    size = T->NObj * 6;
    T550SleepMs(10);
    for (off = 0; off < size; off += 16) {
        ULONG chunk = min(16, size - off);

        s = MxtReadRetry(T, (USHORT)(7 + off), buf + off, chunk);
        if (!NT_SUCCESS(s)) {
            T550Log(&T->Log, "object table read failed at %u", off);
            T->NObj = 0;
            return s;
        }
        T550SleepMs(2);
    }
    for (i = 0; i < T->NObj; i++) {
        UCHAR *p = &buf[i * 6];

        T->Obj[i].Type = p[0];
        T->Obj[i].Start = (USHORT)(p[1] | (p[2] << 8));
        T->Obj[i].SizeM1 = p[3];
        T->Obj[i].InstM1 = p[4];
        T->Obj[i].Rids = p[5];
    }

    o = MxtObj(T, MXT_GEN_MESSAGE_T5);
    if (o == NULL) {
        T550Log(&T->Log, "no T5 object");
        return STATUS_DEVICE_DATA_ERROR;
    }
    T->T5Start = o->Start;
    T->T5Stride = o->SizeM1;            /* object size - 1 (CRC byte not read), as Linux */
    if (T->T5Stride < 6) {
        T->T5Stride = 6;
    }
    if (T->T5Stride > 16) {
        T->T5Stride = 16;
    }
    o = MxtObj(T, MXT_SPT_MESSAGECOUNT_T44);
    if (o != NULL) {
        T->T44Start = o->Start;
        T->T44Burst = (o->Start + 1 == T->T5Start);
    }
    o = MxtObj(T, MXT_GEN_COMMAND_T6);
    T->T6Start = o ? o->Start : 0;

    o = MxtObj(T, MXT_TOUCH_KEYARRAY_T15);
    if (o != NULL) {
        T->T15Min = MxtRidBase(T, o);
        T->T15Max = (UCHAR)(T->T15Min + o->Rids * (o->InstM1 + 1) - 1);
    }
    o = MxtObj(T, MXT_TOUCH_MULTI_T9);
    if (o != NULL) {
        T->T9Min = MxtRidBase(T, o);
        T->T9Max = (UCHAR)(T->T9Min + o->Rids * (o->InstM1 + 1) - 1);
        T->RangeX = T->RangeY = 4095;
    }
    o = MxtObj(T, MXT_TOUCH_MULTI_T100);
    if (o != NULL) {
        UCHAR r[2];

        T->T100Min = MxtRidBase(T, o);
        T->T100Max = (UCHAR)(T->T100Min + o->Rids * (o->InstM1 + 1) - 1);
        T->RangeX = T->RangeY = 0;
        T->Cfg1 = 0;
        if (NT_SUCCESS(MxtReadRetry(T, (USHORT)(o->Start + MXT_T100_XRANGE), r, 2))) {
            T->RangeX = (USHORT)(r[0] | (r[1] << 8));
        }
        if (NT_SUCCESS(MxtReadRetry(T, (USHORT)(o->Start + MXT_T100_YRANGE), r, 2))) {
            T->RangeY = (USHORT)(r[0] | (r[1] << 8));
        }
        (VOID)MxtReadRetry(T, (USHORT)(o->Start + MXT_T100_CFG1), &T->Cfg1, 1);
        if (T->RangeX == 0) {
            T->RangeX = 4095;
        }
        if (T->RangeY == 0) {
            T->RangeY = 4095;
        }
        if (T->Cfg1 & MXT_T100_SWITCHXY) {
            USHORT tmp = T->RangeX;

            T->RangeX = T->RangeY;
            T->RangeY = tmp;
        }
    }
    if (T->T100Min == 0 && T->T9Min == 0) {
        T550Log(&T->Log, "no touch object (T100/T9)");
        return STATUS_DEVICE_DATA_ERROR;
    }
    T550Log(&T->Log, "T5 @%u stride %u, T44 @%u burst %u, T100 ids %u-%u, T9 ids %u-%u, T15 ids %u-%u, range %ux%u cfg1 %02x",
            T->T5Start, T->T5Stride, T->T44Start, T->T44Burst, T->T100Min, T->T100Max,
            T->T9Min, T->T9Max, T->T15Min, T->T15Max, T->RangeX, T->RangeY, T->Cfg1);

    if (T->T6Start != 0) {
        (VOID)MxtWrite(T, T->T6Start, 0x01);     /* T6 RESET */
        T550SleepMs(200);
    }
    T->ChipOk = TRUE;
    T->FailStreak = 0;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* reports                                                            */
/* ------------------------------------------------------------------ */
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

static VOID Submit(PTOUCH T, PVOID Report, ULONG Len, UCHAR Rid)
{
    HID_XFER_PACKET p;

    if (!T->VhfStarted) {
        return;
    }
    p.reportBuffer = (PUCHAR)Report;
    p.reportBufferLen = Len;
    p.reportId = Rid;
    (VOID)VhfReadReportSubmit(T->Vhf, &p);
}

static BOOLEAN ScreenIsOff(PTOUCH T)
{
    return (T->ScreenOn != NULL && KeReadStateEvent(T->ScreenOn) == 0);
}

static VOID SendTouch(PTOUCH T)
{
    HID_TOUCH_REPORT r;
    ULONG            i, n = 0;

    RtlZeroMemory(&r, sizeof(r));
    r.ReportId = RID_TOUCH;
    T->MoreReports = FALSE;
    for (i = 0; i < MAX_CONTACTS; i++) {
        CONTACT *c = &T->C[i];

        if (!c->Active && !c->SendUp) {
            continue;
        }
        r.Finger[n].Tip = c->Active ? 1 : 0;
        r.Finger[n].Id = (UCHAR)i;
        r.Finger[n].X = c->X;
        r.Finger[n].Y = c->Y;
        n++;
        c->SendUp = FALSE;
        if (c->UpAfterReport) {
            c->UpAfterReport = FALSE;
            c->Active = FALSE;
            c->SendUp = TRUE;
            T->MoreReports = TRUE;
        }
    }
    if (n == 0) {
        return;
    }
    r.Count = (UCHAR)n;
    r.ScanTime = (USHORT)(T550NowUs() / 100);
    Submit(T, &r, sizeof(r), RID_TOUCH);
    T->Reports++;
}

static const CHAR *BackKeyName(ULONG V)
{
    switch (V) {
    case T550_BACKKEY_BACKSPACE: return "Backspace";
    case T550_BACKKEY_ALT_LEFT: return "Alt+Left";      /* no ")" in names: the app reads up to ")" */
    case T550_BACKKEY_BROWSER: return "browser Back";
    case T550_BACKKEY_ESCAPE: return "Escape";
    default: return "nothing";
    }
}

/* Both reports every time: each one carries the full state, so a release always gets through */
static VOID SendKeys(PTOUCH T)
{
    HID_KBD_REPORT      k;
    HID_CONSUMER_REPORT c;
    BOOLEAN             any = FALSE;

    RtlZeroMemory(&k, sizeof(k));
    k.ReportId = RID_KBD;
    c.ReportId = RID_CONSUMER;
    c.Usage = 0;
    if (T->RecentDown) {
        k.Modifiers = HID_KBD_LEFT_GUI_BIT;     /* Recent wins if both are touched */
        k.Keys[0] = HID_KBD_TAB;
        any = TRUE;
    } else if (T->BackDown) {
        switch (T->BackKey) {
        case T550_BACKKEY_BACKSPACE:
            k.Keys[0] = HID_KBD_BACKSPACE;
            any = TRUE;
            break;
        case T550_BACKKEY_ALT_LEFT:
            k.Modifiers = HID_KBD_LEFT_ALT_BIT;
            k.Keys[0] = HID_KBD_LEFT_ARROW;
            any = TRUE;
            break;
        case T550_BACKKEY_BROWSER:
            c.Usage = HID_CONS_AC_BACK;
            any = TRUE;
            break;
        case T550_BACKKEY_ESCAPE:
            k.Keys[0] = HID_KBD_ESCAPE;
            any = TRUE;
            break;
        default:
            break;
        }
    }
    Submit(T, &k, sizeof(k), RID_KBD);
    Submit(T, &c, sizeof(c), RID_CONSUMER);
    T->KeysSent = any;
}

/* forget the keys and release whatever Windows was told is down */
static VOID ReleaseKeys(PTOUCH T)
{
    BOOLEAN wasDown = T->KeysSent || T->BackDown || T->RecentDown;

    T->BackDown = T->RecentDown = FALSE;
    T->T15Keys = 0;
    if (wasDown) {
        SendKeys(T);
    }
}

static USHORT Scale(ULONG V, ULONG Range)
{
    ULONG r = (Range == 0) ? 4095 : Range;
    ULONG v = (V * 4095) / r;

    return (USHORT)min(v, 4095);
}

/* Returns FALSE if the controller had nothing queued */
static BOOLEAN HandleMessage(PTOUCH T, const UCHAR *M, BOOLEAN *TouchChanged, BOOLEAN *KeysChanged)
{
    UCHAR rid = M[0];

    if (rid == MXT_RPTID_NOMSG || rid == 0) {
        return FALSE;
    }
    T->Messages++;

    if (T->T100Min != 0 && rid >= T->T100Min && rid <= T->T100Max) {
        ULONG    id;
        UCHAR    status = M[1];
        UCHAR    type = (status >> 4) & 7;
        BOOLEAN  touching;
        CONTACT *c;

        if (rid < T->T100Min + 2) {
            return TRUE;    /* screen status, not a contact */
        }
        id = rid - T->T100Min - 2;
        if (id >= MAX_CONTACTS) {
            return TRUE;
        }
        c = &T->C[id];
        /* finger (1), passive stylus (2), glove (5); hover (4) and suppressed large touch (6) are not contacts */
        touching = (status & MXT_T100_DETECT) && (type == 1 || type == 2 || type == 5);
        if (touching) {
            c->X = Scale((ULONG)(M[2] | (M[3] << 8)), T->RangeX);
            c->Y = Scale((ULONG)(M[4] | (M[5] << 8)), T->RangeY);
            c->Active = TRUE;
            c->SendUp = FALSE;
            c->UpAfterReport = FALSE;
            T->LastTouchUs = T550NowUs();
            *TouchChanged = TRUE;
        } else if (c->Active) {
            c->Active = FALSE;
            c->SendUp = TRUE;
            *TouchChanged = TRUE;
        } else if ((status & 0x0F) == MXT_T100_EVENT_DOWNUP) {
            /* press and lift within one scan: report a down, then an up */
            c->X = Scale((ULONG)(M[2] | (M[3] << 8)), T->RangeX);
            c->Y = Scale((ULONG)(M[4] | (M[5] << 8)), T->RangeY);
            c->Active = TRUE;
            c->UpAfterReport = TRUE;
            T->LastTouchUs = T550NowUs();
            *TouchChanged = TRUE;
        }
        return TRUE;
    }

    if (T->T9Min != 0 && rid >= T->T9Min && rid <= T->T9Max) {
        ULONG    id = rid - T->T9Min;
        CONTACT *c;

        if (id >= MAX_CONTACTS) {
            return TRUE;
        }
        c = &T->C[id];
        if (M[1] & 0x80) {
            c->X = Scale((ULONG)((M[2] << 4) | (M[4] >> 4)), T->RangeX);
            c->Y = Scale((ULONG)((M[3] << 4) | (M[4] & 0x0F)), T->RangeY);
            c->Active = TRUE;
            c->SendUp = FALSE;
            T->LastTouchUs = T550NowUs();
        } else if (c->Active) {
            c->Active = FALSE;
            c->SendUp = TRUE;
        }
        *TouchChanged = TRUE;
        return TRUE;
    }

    if (T->T15Min != 0 && rid >= T->T15Min && rid <= T->T15Max) {
        ULONG keys = (ULONG)M[2] | ((ULONG)M[3] << 8) | ((ULONG)M[4] << 16) | ((ULONG)M[5] << 24);

        if ((keys & 0x1) && !(T->T15Keys & 0x1)) {
            T->RecentPresses++;
        }
        if ((keys & 0x2) && !(T->T15Keys & 0x2)) {
            T->BackPresses++;
        }
        T->T15Keys = keys;
        T->RecentDown = (keys & 0x1) ? TRUE : FALSE;
        T->BackDown = (keys & 0x2) ? TRUE : FALSE;
        *KeysChanged = TRUE;
        return TRUE;
    }
    return TRUE;
}

static VOID ReadMessages(PTOUCH T)
{
    UCHAR    buf[1 + 16 * 16];
    BOOLEAN  touchChanged = FALSE, keysChanged = FALSE;
    ULONG    rounds;
    NTSTATUS s;

    for (rounds = 0; rounds < 8; rounds++) {
        if (T550TlmmGet(&T->Tlmm, GPIO_CHG)) {
            break;      /* CHG released: queue empty */
        }
        if (T->T44Burst) {
            ULONG count, i, done;

            s = MxtRead(T, T->T44Start, buf, 1 + T->T5Stride);
            if (!NT_SUCCESS(s)) {
                goto fail;
            }
            count = buf[0];
            if (count == 0) {
                break;
            }
            (VOID)HandleMessage(T, buf + 1, &touchChanged, &keysChanged);
            done = 1;
            while (done < count) {
                ULONG n = min(count - done, 16u);

                s = MxtRead(T, T->T5Start, buf, n * T->T5Stride);
                if (!NT_SUCCESS(s)) {
                    goto fail;
                }
                for (i = 0; i < n; i++) {
                    (VOID)HandleMessage(T, buf + i * T->T5Stride, &touchChanged, &keysChanged);
                }
                done += n;
            }
        } else {
            s = MxtRead(T, T->T5Start, buf, T->T5Stride);
            if (!NT_SUCCESS(s)) {
                goto fail;
            }
            if (!HandleMessage(T, buf, &touchChanged, &keysChanged)) {
                break;
            }
        }
        T->FailStreak = 0;
    }
    goto report;

fail:
    T->FailStreak++;
    if (T->FailStreak >= 20) {
        T550Log(&T->Log, "20 failed reads in a row - re-initialising");
        T->ChipOk = FALSE;
        T->RetryAtUs = T550NowUs() + 1000000;
        ReleaseKeys(T);
    }

report:
    if (ScreenIsOff(T)) {
        /* screen off: forget contacts, send no touches; release a held key */
        RtlZeroMemory(T->C, sizeof(T->C));
        ReleaseKeys(T);
        return;
    }
    if (touchChanged || T->MoreReports) {
        SendTouch(T);
    }
    if (keysChanged) {
        SendKeys(T);
    }
}

/* Slow the bus down if it is unreliable at the current speed */
static VOID AdaptBusSpeed(PTOUCH T)
{
    if (T->WindowXfers < 200) {
        return;
    }
    if (T->WindowErrors * 50 > T->WindowXfers && T->Bus.HalfUs < 10) {   /* > 2 % errors */
        ULONG next = (T->Bus.HalfUs < 5) ? 5 : 10;

        T550Log(&T->Log, "%u/%u transfers failed at %u us - slowing to %u us", T->WindowErrors,
                T->WindowXfers, T->Bus.HalfUs, next);
        T->Bus.HalfUs = next;
    }
    T->WindowXfers = 0;
    T->WindowErrors = 0;
}

static VOID TouchTick(PVOID Context)
{
    PTOUCH    T = (PTOUCH)Context;
    ULONGLONG now = T550NowUs();
    ULONG     period;

    KeAcquireGuardedMutex(&T->Lock);
    T->Polls++;
    if (!T->ChipOk) {
        if (now >= T->RetryAtUs && T->InitCount < 50) {
            if (!NT_SUCCESS(MxtInit(T))) {
                T->RetryAtUs = now + 5000000;
            }
        }
        KeReleaseGuardedMutex(&T->Lock);
        return;
    }
    ReadMessages(T);
    AdaptBusSpeed(T);
    KeReleaseGuardedMutex(&T->Lock);

    if (ScreenIsOff(T)) {
        period = POLL_OFF_US;
    } else if (now - T->LastTouchUs < 2000000) {
        period = POLL_ACTIVE_US;
    } else {
        period = POLL_IDLE_US;
    }
    T550WorkerSetPeriod(&T->Worker, period);
}

/* ------------------------------------------------------------------ */
/* VHF feature reports                                                */
/* ------------------------------------------------------------------ */
static VOID TouchGetFeature(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PTOUCH   T = (PTOUCH)Ctx;
    NTSTATUS s = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(OpCtx);
    if (Pkt->reportId == RID_MAXCOUNT && Pkt->reportBufferLen >= 2) {
        Pkt->reportBuffer[0] = RID_MAXCOUNT;
        Pkt->reportBuffer[1] = MAX_CONTACTS;
        s = STATUS_SUCCESS;
    } else if (Pkt->reportId == RID_CONFIG && Pkt->reportBufferLen >= 3) {
        Pkt->reportBuffer[0] = RID_CONFIG;
        Pkt->reportBuffer[1] = T->DeviceMode;
        Pkt->reportBuffer[2] = T->DeviceId;
        s = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, s);
}

static VOID TouchSetFeature(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PTOUCH   T = (PTOUCH)Ctx;
    NTSTATUS s = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(OpCtx);
    if (Pkt->reportId == RID_CONFIG && Pkt->reportBufferLen >= 3) {
        T->DeviceMode = Pkt->reportBuffer[1];
        T->DeviceId = Pkt->reportBuffer[2];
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

    WDF_DRIVER_CONFIG_INIT(&cfg, TouchDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static NTSTATUS TouchDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    VHF_CONFIG                   vcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key;
    PTOUCH                       T;
    NTSTATUS                     s;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = TouchD0Entry;
    pnp.EvtDeviceD0Exit = TouchD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, TOUCH);
    attr.EvtCleanupCallback = TouchCleanup;
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    T = TouchGet(dev);
    RtlZeroMemory(T, sizeof(*T));
    T->Device = dev;
    KeInitializeGuardedMutex(&T->Lock);
    T550LogInit(&T->Log);
    T->Bus.HalfUs = 2;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        UNICODE_STRING n;
        ULONG          v = 0;

        RtlInitUnicodeString(&n, L"Disable");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v)) && v != 0) {
            T->Disabled = TRUE;
        }
        RtlInitUnicodeString(&n, L"I2cHalfPeriodUs");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v)) && v >= 1 && v <= 20) {
            T->Bus.HalfUs = v;
        }
        RtlInitUnicodeString(&n, L"BackKey");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v)) && v <= T550_BACKKEY_MAX) {
            T->BackKey = v;
        }
        WdfRegistryClose(key);
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_TOUCH, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = TouchIoctl;
    s = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) {
        return s;
    }

    VHF_CONFIG_INIT(&vcfg, WdfDeviceWdmGetDeviceObject(dev), (USHORT)sizeof(g_ReportDescriptor), g_ReportDescriptor);
    vcfg.VhfClientContext = T;
    vcfg.VendorID = 0x0EEF;     /* placeholder IDs for a virtual device */
    vcfg.ProductID = 0x5502;
    vcfg.VersionNumber = 0x0100;
    vcfg.EvtVhfAsyncOperationGetFeature = TouchGetFeature;
    vcfg.EvtVhfAsyncOperationSetFeature = TouchSetFeature;
    s = VhfCreate(&vcfg, &T->Vhf);
    if (!NT_SUCCESS(s)) {
        T550Log(&T->Log, "VhfCreate failed 0x%08x", s);
        T->Vhf = NULL;
        return STATUS_SUCCESS;  /* keep the device so the status can be read */
    }
    s = VhfStart(T->Vhf);
    if (NT_SUCCESS(s)) {
        T->VhfStarted = TRUE;
    } else {
        T550Log(&T->Log, "VhfStart failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static VOID TouchCleanup(WDFOBJECT Object)
{
    PTOUCH T = TouchGet((WDFDEVICE)Object);

    if (T->Vhf != NULL) {
        T->VhfStarted = FALSE;
        VhfDelete(T->Vhf, TRUE);
        T->Vhf = NULL;
    }
}

static NTSTATUS TouchD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PTOUCH         T = TouchGet(Device);
    NTSTATUS       s;
    UNICODE_STRING name;

    UNREFERENCED_PARAMETER(PreviousState);
    if (T->Disabled) {
        T550Log(&T->Log, "disabled in the registry");
        return STATUS_SUCCESS;
    }
    s = T550MmioMap(&T->Tlmm, TLMM_BASE, TLMM_SIZE);
    if (!NT_SUCCESS(s)) {
        T550Log(&T->Log, "TLMM map failed 0x%08x", s);
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(T550SpmiOpen(&T->Ldo5, PM8916_L5))) {
        T550Log(&T->Log, "L5 not found on SPMI");
    }
    RtlInitUnicodeString(&name, T550_SCREEN_ON_EVENT);
    T->ScreenOn = IoCreateNotificationEvent(&name, &T->ScreenOnHandle);

    KeAcquireGuardedMutex(&T->Lock);
    RtlZeroMemory(T->C, sizeof(T->C));
    s = MxtInit(T);
    if (!NT_SUCCESS(s)) {
        T->RetryAtUs = T550NowUs() + 5000000;
    }
    KeReleaseGuardedMutex(&T->Lock);

    s = T550WorkerStart(&T->Worker, POLL_IDLE_US, TRUE, LOW_REALTIME_PRIORITY + 2, TouchTick, T);
    if (NT_SUCCESS(s)) {
        T->Running = TRUE;
    } else {
        T550Log(&T->Log, "worker start failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS TouchD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PTOUCH T = TouchGet(Device);
    ULONG  i;

    UNREFERENCED_PARAMETER(TargetState);
    if (T->Running) {
        T550WorkerStop(&T->Worker);
        T->Running = FALSE;
    }
    /* lift any finger Windows still thinks is down */
    for (i = 0; i < MAX_CONTACTS; i++) {
        if (T->C[i].Active) {
            T->C[i].Active = FALSE;
            T->C[i].SendUp = TRUE;
        }
    }
    SendTouch(T);
    ReleaseKeys(T);
    if (T->ScreenOnHandle != NULL) {
        ZwClose(T->ScreenOnHandle);
        T->ScreenOnHandle = NULL;
        T->ScreenOn = NULL;
    }
    T550SpmiClose(&T->Ldo5);
    T550MmioUnmap(&T->Tlmm);
    T->ChipOk = FALSE;
    return STATUS_SUCCESS;
}

static VOID TouchIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PTOUCH   T = TouchGet(WdfIoQueueGetDevice(Queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    size_t   info = 0;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);
    if (Code == IOCTL_T550_GET_STATUS) {
        CHAR     *buf;
        size_t    len;
        T550_TEXT t;
        ULONG     i, active = 0;

        s = WdfRequestRetrieveOutputBuffer(Request, 256, (PVOID *)&buf, &len);
        if (NT_SUCCESS(s)) {
            T550TextInit(&t, buf, len);
            T550Text(&t, "T550 touchscreen driver 1.0%s\r\n", T->Disabled ? " (DISABLED in the registry)" : "");
            KeAcquireGuardedMutex(&T->Lock);
            for (i = 0; i < MAX_CONTACTS; i++) {
                active += T->C[i].Active ? 1 : 0;
            }
            T550Text(&t, "Controller     : %s, family %02x variant %02x fw %u.%u build %02x, %u objects\r\n",
                     T->ChipOk ? "working" : "NOT working", T->Info[0], T->Info[1], T->Info[2] >> 4,
                     T->Info[2] & 0xF, T->Info[3], T->NObj);
            T550Text(&t, "Range          : %u x %u (cfg1 %02x), fingers down: %u\r\n", T->RangeX, T->RangeY,
                     T->Cfg1, active);
            T550Text(&t, "I2C            : %u us half period (%u kHz), %u transfers, %u errors, %u recoveries\r\n",
                     T->Bus.HalfUs, 500 / T->Bus.HalfUs, T->Bus.Transfers, T->Bus.Errors, T->Bus.Recoveries);
            T550Text(&t, "Counters       : %u polls, %u messages, %u reports, %u inits, VHF %s\r\n", T->Polls,
                     T->Messages, T->Reports, T->InitCount, T->VhfStarted ? "started" : "NOT started");
            T550Text(&t, "Screen         : %s, Windows input mode %u\r\n", ScreenIsOff(T) ? "off" : "on",
                     T->DeviceMode);
            if (T->T15Min != 0) {
                T550Text(&t, "Keys           : Back %s (%u x, sends %s), Recent %s (%u x, Task View), raw %02x\r\n",
                         T->BackDown ? "DOWN" : "up", T->BackPresses, BackKeyName(T->BackKey),
                         T->RecentDown ? "DOWN" : "up", T->RecentPresses, T->T15Keys & 0xFF);
            } else {
                T550Text(&t, "Keys           : no key object (T15) in this controller - Back/Recent not available\r\n");
            }
            KeReleaseGuardedMutex(&T->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&T->Log, t.Buf + t.Used, t.Size - t.Used);
            info = min(t.Used + 1, len);
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(T550_SET_VALUE), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            if (in->Key == T550_KEY_TOUCH_BACKKEY && in->Value >= 0 && in->Value <= T550_BACKKEY_MAX) {
                KeAcquireGuardedMutex(&T->Lock);
                ReleaseKeys(T);             /* nothing may stay down under the old meaning */
                T->BackKey = (ULONG)in->Value;
                T550Log(&T->Log, "Back key now sends %s", BackKeyName(T->BackKey));
                KeReleaseGuardedMutex(&T->Lock);
                RegSet(L"BackKey", (ULONG)in->Value);
            } else {
                s = STATUS_INVALID_PARAMETER;
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
