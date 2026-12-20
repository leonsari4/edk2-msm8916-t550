/*
 * batt.c - SM-T550 battery, charger and USB-OTG power, as a Windows
 * battery miniclass driver (battc.sys).
 *
 *   Fuel gauge  MAX77849 FG at 0x36 on GPIO14 (SDA) / GPIO15 (SCL)
 *               (ModelGauge registers, Rsense 10 mOhm, stock DT)
 *   Charger     MAX77849 charger at 0x66 and MUIC at 0x25 on GPIO2 / GPIO3
 *
 * What it does:
 *   - battery percent, voltage, current, temperature for Windows
 *     (same registers and scaling as Samsung's max77849_fuelgauge.c)
 *   - "plugged in" / charging state from the charger
 *   - charging on when a charger is plugged in: Android clears CHG_CNFG_00
 *     CHG whenever no cable is attached (max77849_set_charger_state) and
 *     nothing else sets it again under Windows
 *   - charger setup as max77849_charger_initialize (fast-charge timer off,
 *     4.30 V float voltage from the stock DT, 6 A battery-to-system limit)
 *     and Samsung's recharge / swelling rules (stock DT battery node)
 *   - charging speed as on Android: input / charge current by charger type
 *     (stock DT input_current_limit / fast_charging_current, soft-start)
 *   - stops charging below -5 C and above 60 C (stock limits)
 *   - USB-OTG power hot-plug: 5 V on when an OTG adapter is plugged in,
 *     off when it is removed (port of the UEFI UsbHostDxe monitor)
 */
#include "../common/t550hw.h"
#include <batclass.h>
#include <initguid.h>
#include "../common/t550ioctl.h"

#define GPIO_FG_SDA     14
#define GPIO_FG_SCL     15
#define GPIO_PM_SDA     2
#define GPIO_PM_SCL     3
#define FG_ADDR         0x36
#define CHG_ADDR        0x66
#define MUIC_ADDR       0x25

/* fuel gauge */
#define FG_STATUS       0x00
#define FG_REPSOC       0x06
#define FG_TEMP         0x08
#define FG_VCELL        0x09
#define FG_CURRENT      0x0A
#define FG_AVGCURRENT   0x0B
#define FG_FULLCAP      0x10
#define FG_CYCLES       0x17
#define FG_DESIGNCAP    0x18
#define FG_AVGVCELL     0x19
#define FG_VFSOC        0xFF

/* charger */
#define CHG_DTLS_00     0xB3        /* CHGIN_DTLS [6:5], 3 = valid input */
#define CHG_DTLS_01     0xB4        /* CHG_DTLS [3:0], BAT_DTLS [6:4] */
#define CHG_DTLS_02     0xB5        /* BYP_DTLS [3:0]; bit 0 = over current (OTG) */
#define CHG_CNFG_00     0xB7
#define   CNFG00_MASK       0x2F    /* CHG, OTG, BUCK, BOOST, DIS_MUIC_CTRL */
#define   CNFG00_OTG_ON     0x2A
#define   CNFG00_CHG_BUCK   0x05
#define   CNFG00_CHG        0x01
#define CHG_CNFG_01     0xB8
#define   CNFG01_SAMSUNG    0x30    /* fast-charge timer off, restart threshold off */
#define CHG_CNFG_02     0xB9        /* bit7 OTG 1.2 A, [5:0] charge current, 40 mA */
#define CHG_CNFG_04     0xBB        /* CHG_CV_PRM [4:0] */
#define   CV_MASK           0x1F
#define   CV_4300           0x1A    /* max77849_get_float_voltage_data(4300), DT chg_float_voltage */
#define   CV_4100           0x12    /* (4100), DT swelling_drop_float_voltage */
#define CHG_CNFG_06     0xBD
#define   CNFG06_UNLOCK     0x0C    /* CHGPROT [3:2] = 3 */
#define CHG_CNFG_09     0xC0        /* [6:0] input current limit, 25 mA */
#define CHG_CNFG_11     0xC2
#define   CNFG11_OTG_5V     0x50
#define   CNFG11_OTG_OFF    0x00    /* Samsung writes 0x00 (3 V) when OTG goes off */
#define CHG_CNFG_12     0xC3
#define   CNFG12_B2SOVRC    0x07    /* [2:0] battery-to-system over current 6 A */

/* MUIC */
#define MUIC_STATUS1    0x04        /* ADC [4:0]: 0x00 = OTG adapter (ID grounded) */
#define MUIC_STATUS2    0x05        /* CHGTYP [2:0], CHGDETRUN bit3 */
#define MUIC_CTRL1      0x0C
#define MUIC_CTRL2      0x0D
#define ADC_GND         0x00

#define CHGTYP_USB      1
#define CHGTYP_CDP      2
#define CHGTYP_DCP      3
#define CHGTYP_1A       5

#define CHG_DTLS_TOPOFF 3
#define CHG_DTLS_DONE   4

/* stock DT battery node */
#define RECHARGE_MV         4230    /* recharge_condition_vcell */
#define RECHARGE_SWELL_MV   3950    /* swelling_*_rechg_voltage */
#define SWELL_HOT_BLOCK     410     /* 0.1 C: swelling_high_temp_block */
#define SWELL_HOT_RECOV     390
#define SWELL_COLD_BLOCK    150     /* swelling_low_temp_block_1st */
#define SWELL_COLD_RECOV    200

#define POLL_US         500000
#define FG_EVERY_US     10000000ULL
#define NOTIFY_EVERY_US 60000000ULL
#define NOMINAL_MV      3800

#ifndef BATTERY_UNKNOWN_VOLTAGE
#define BATTERY_UNKNOWN_VOLTAGE 0xFFFFFFFF
#endif
#ifndef BATTERY_TAG_INVALID
#define BATTERY_TAG_INVALID 0
#endif
#define DEFAULT_MAH     6000

typedef struct _BATT {
    WDFDEVICE      Device;
    T550_LOG       Log;
    KGUARDED_MUTEX Lock;
    WDFWAITLOCK    ClassLock;
    PVOID          ClassHandle;
    BOOLEAN        Disabled;

    T550_MMIO      Tlmm;
    T550_I2C       Fg;
    T550_I2C       Pm;
    T550_WORKER    Worker;
    BOOLEAN        Running;

    /* settings */
    ULONG          OtgMode;         /* 0 never, 1 automatic */
    ULONG          ChargeMode;      /* 0 leave alone, 1 by charger type, 2 always fast */

    /* fuel gauge */
    BOOLEAN        FgOk;
    BOOLEAN        FgEverOk;
    ULONG          RawSoc;          /* 0.1 % */
    ULONG          VfSoc;
    ULONG          ScaleMax;        /* 0.1 %; RawSoc at "full" */
    ULONG          Pct;             /* shown to Windows */
    BOOLEAN        PctValid;
    ULONG          VcellMv, AvgVcellMv;
    LONG           CurrentMa, AvgCurrentMa;
    LONG           TempDeci;        /* 0.1 C */
    BOOLEAN        TempValid;
    ULONG          FullMah, DesignMah, Cycles;
    BOOLEAN        Absent;
    ULONGLONG      NextFgUs;
    ULONG          FgReads;

    /* charger / MUIC */
    BOOLEAN        PmOk;
    UCHAR          Dtls00, Dtls01, Cnfg00, Status1, Status2;
    UCHAR          BootCnfg02, BootCnfg09;
    BOOLEAN        BootSaved;
    BOOLEAN        ExtPower;
    ULONG          ExtPowerCount;   /* consecutive polls with input present */
    BOOLEAN        FastApplied;
    ULONG          InputMa, ChargeMa;
    BOOLEAN        TempBlocked;     /* charging stopped: battery too hot / cold */
    BOOLEAN        FastTempOk;
    BOOLEAN        InitDone;        /* Samsung charger setup written */
    BOOLEAN        Swelling;        /* battery hot / cold: 4.10 V float voltage */
    UCHAR          Cnfg01, Cnfg04, Dtls02;
    ULONG          ChgOnFixes;      /* times charging had to be switched on */
    ULONG          Recharges;
    ULONGLONG      LastRechargeUs;
    ULONG          FgFailRun;       /* consecutive failed gauge readings */

    /* OTG */
    UCHAR          LastAdc;
    BOOLEAN        AdcHandled;
    BOOLEAN        BoostOn;
    ULONG          OtgOn, OtgOff;
    ULONG          OtgOverloads;    /* BYP_DTLS over-current seen with USB power on */
    ULONG          OtgRestarts;
    BOOLEAN        OtgGaveUp;       /* second overload: USB power stays off until unplugged */
    ULONGLONG      OtgOffAtUs;      /* overload: when USB power was cut */
    ULONGLONG      OtgRestartAtUs;  /* last automatic restart */

    /* Windows notification */
    ULONG          Tag;
    ULONG          LastState;
    ULONG          LastPct;
    ULONGLONG      LastNotifyUs;
    ULONG          Notifies;
    ULONG          Polls;
} BATT, *PBATT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BATT, BattGet)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD BattDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY BattD0Entry;
static EVT_WDF_DEVICE_D0_EXIT BattD0Exit;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT BattSelfManagedIoInit;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP BattSelfManagedIoCleanup;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS BattWdmDeviceControl;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BattIoctl;

/* ------------------------------------------------------------------ */
/* register access                                                    */
/* ------------------------------------------------------------------ */
static NTSTATUS FgRead16(PBATT B, UCHAR Reg, USHORT *Val)
{
    UCHAR    d[2];
    NTSTATUS s;

    s = T550I2cReadBlock(&B->Fg, FG_ADDR, Reg, d, 2);
    if (NT_SUCCESS(s)) {
        *Val = (USHORT)(d[0] | (d[1] << 8));
    }
    return s;
}

static NTSTATUS ChgRead(PBATT B, UCHAR Reg, UCHAR *Val)
{
    return T550I2cRead8(&B->Pm, CHG_ADDR, Reg, Val);
}

static NTSTATUS ChgWrite(PBATT B, UCHAR Reg, UCHAR Val)
{
    return T550I2cWrite8(&B->Pm, CHG_ADDR, Reg, Val);
}

static NTSTATUS ChgUpdate(PBATT B, UCHAR Reg, UCHAR Mask, UCHAR Val)
{
    return T550I2cUpdate8(&B->Pm, CHG_ADDR, Reg, Mask, Val);
}

static BOOLEAN VbusValid(PBATT B)
{
    UCHAR d = 0;

    if (!NT_SUCCESS(ChgRead(B, CHG_DTLS_00, &d))) {
        return FALSE;
    }
    return ((d >> 5) & 3) == 3;
}

/* ------------------------------------------------------------------ */
/* fuel gauge                                                         */
/* ------------------------------------------------------------------ */
static BOOLEAN FgPoll(PBATT B, BOOLEAN Full)
{
    USHORT v;

    if (!NT_SUCCESS(FgRead16(B, FG_STATUS, &v))) {
        return FALSE;
    }
    B->Absent = (v & 0x0008) ? TRUE : FALSE;        /* Bst */
    if (!NT_SUCCESS(FgRead16(B, FG_REPSOC, &v))) {
        return FALSE;
    }
    B->RawSoc = min((ULONG)v * 10 / 256, 1000u);
    if (NT_SUCCESS(FgRead16(B, FG_VFSOC, &v))) {
        B->VfSoc = min((ULONG)v * 10 / 256, 1000u);
    }
    if (NT_SUCCESS(FgRead16(B, FG_VCELL, &v))) {
        B->VcellMv = (ULONG)v * 625 / 8000;         /* 78.125 uV */
    }
    if (NT_SUCCESS(FgRead16(B, FG_AVGVCELL, &v))) {
        B->AvgVcellMv = (ULONG)v * 625 / 8000;
    }
    if (NT_SUCCESS(FgRead16(B, FG_CURRENT, &v))) {
        B->CurrentMa = (LONG)(SHORT)v * 15625 / 100000;     /* 156.25 uA */
    }
    if (NT_SUCCESS(FgRead16(B, FG_AVGCURRENT, &v))) {
        B->AvgCurrentMa = (LONG)(SHORT)v * 15625 / 100000;
    }
    if (!B->Absent && NT_SUCCESS(FgRead16(B, FG_TEMP, &v))) {
        LONG t = (LONG)(SHORT)v * 10 / 256;

        B->TempValid = (t > -400 && t < 1000);
        if (B->TempValid) {
            B->TempDeci = t;
        }
    } else {
        B->TempValid = FALSE;
    }
    if (Full || B->DesignMah == 0) {
        ULONG design = DEFAULT_MAH, full;

        if (NT_SUCCESS(FgRead16(B, FG_DESIGNCAP, &v)) && v >= 8000 && v <= 16000) {
            design = v / 2;                                 /* 0.5 mAh */
        }
        B->DesignMah = design;
        full = design;
        if (NT_SUCCESS(FgRead16(B, FG_FULLCAP, &v)) && (ULONG)v / 2 >= design * 3 / 10 &&
            (ULONG)v / 2 <= design * 13 / 10) {
            full = (ULONG)v / 2;
        }
        B->FullMah = full;
        if (NT_SUCCESS(FgRead16(B, FG_CYCLES, &v))) {
            B->Cycles = v / 100;                            /* 1 % of a cycle */
        }
    }
    return TRUE;
}

/* Percent shown to Windows: Samsung's scaling (capacity_max) and smoothing */
static VOID UpdatePercent(PBATT B, BOOLEAN ChargeDone)
{
    ULONG target;

    if (ChargeDone && B->RawSoc >= 900 && B->RawSoc < B->ScaleMax) {
        B->ScaleMax = B->RawSoc;                    /* this level is "100 %" */
        T550Log(&B->Log, "charge complete at raw %u.%u %%: shown as 100 %%", B->RawSoc / 10, B->RawSoc % 10);
    }
    if (B->RawSoc > B->ScaleMax) {
        B->ScaleMax = min(B->RawSoc, 1000u);
    }
    target = min(B->RawSoc * 1000 / max(B->ScaleMax, 1u), 1000u) / 10;

    if (!B->PctValid) {
        B->Pct = target;
        B->PctValid = TRUE;
    } else if (target > B->Pct) {
        if (B->ExtPower) {
            B->Pct++;                               /* never rises while discharging */
        }
    } else if (target < B->Pct) {
        B->Pct--;                                   /* one step per reading */
    }
}

/* ------------------------------------------------------------------ */
/* charger                                                            */
/* ------------------------------------------------------------------ */
static VOID SaveBootCurrents(PBATT B)
{
    UCHAR c2, c9;

    if (B->BootSaved) {
        return;
    }
    if (NT_SUCCESS(ChgRead(B, CHG_CNFG_02, &c2)) && NT_SUCCESS(ChgRead(B, CHG_CNFG_09, &c9))) {
        B->BootCnfg02 = c2;
        B->BootCnfg09 = c9;
        B->BootSaved = TRUE;
        T550Log(&B->Log, "charger at start: charge current %u mA, input limit %u mA", (c2 & 0x3F) * 40,
                (c9 & 0x7F) * 25);
    }
}

static VOID RestoreCurrents(PBATT B, const CHAR *Why)
{
    if (!B->FastApplied || !B->BootSaved) {
        return;
    }
    (VOID)ChgWrite(B, CHG_CNFG_06, CNFG06_UNLOCK);
    (VOID)ChgUpdate(B, CHG_CNFG_02, 0x3F, (UCHAR)(B->BootCnfg02 & 0x3F));
    (VOID)ChgWrite(B, CHG_CNFG_09, B->BootCnfg09);
    B->FastApplied = FALSE;
    B->InputMa = (B->BootCnfg09 & 0x7F) * 25;
    B->ChargeMa = (B->BootCnfg02 & 0x3F) * 40;
    T550Log(&B->Log, "charge currents back to %u / %u mA (%s)", B->InputMa, B->ChargeMa, Why);
}

/* Soft-start of the input current limit, as max77849_set_input_current */
static VOID ApplyCurrents(PBATT B, ULONG InputMa, ULONG ChargeMa)
{
    UCHAR cur = 0;
    ULONG target = InputMa / 25, now, step, delayMs;

    (VOID)ChgWrite(B, CHG_CNFG_06, CNFG06_UNLOCK);
    if (!NT_SUCCESS(ChgUpdate(B, CHG_CNFG_02, 0x3F, (UCHAR)min(ChargeMa / 40, 0x3Fu)))) {
        T550Log(&B->Log, "setting the charge current failed");
        return;
    }
    if (!NT_SUCCESS(ChgRead(B, CHG_CNFG_09, &cur))) {
        return;
    }
    now = cur & 0x7F;
    if (now == 0) {
        now = 100 / 25;
        (VOID)ChgWrite(B, CHG_CNFG_09, (UCHAR)now);
        T550SleepMs(100);
    }
    if (InputMa < 1000) {
        step = 1;
        delayMs = 50;
    } else {
        step = 200 / 25;
        delayMs = 20;
    }
    now += step;
    while (now < target) {
        (VOID)ChgWrite(B, CHG_CNFG_09, (UCHAR)now);
        T550SleepMs(delayMs);
        if (!VbusValid(B)) {
            /* the charger cannot deliver this much: back off */
            now = (now > step * 3) ? now - step * 3 : now;
            now = max(now, 300u / 25);
            step /= 2;
            (VOID)ChgWrite(B, CHG_CNFG_09, (UCHAR)now);
            T550Log(&B->Log, "input sagged at %u mA, holding %u mA", (now + step * 3) * 25, now * 25);
            if (step < 2) {
                target = now;
                break;
            }
            T550SleepMs(50);
        } else {
            now += step;
        }
    }
    (VOID)ChgWrite(B, CHG_CNFG_09, (UCHAR)min(target, 0x7Fu));
    B->FastApplied = TRUE;
    B->InputMa = min(target, 0x7Fu) * 25;
    B->ChargeMa = min(ChargeMa / 40, 0x3Fu) * 40;
    T550Log(&B->Log, "charging at input %u mA, charge current %u mA (charger type %u)", B->InputMa, B->ChargeMa,
            B->Status2 & 7);
}

static VOID ChargeSpeed(PBATT B)
{
    ULONG in = 0, chg = 0;
    UCHAR type = B->Status2 & 7;

    if (!B->ExtPower) {
        RestoreCurrents(B, "charger unplugged");
        return;
    }
    /* stock "swelling" range: full current only between 15 and 41 C */
    if (B->TempValid) {
        if (B->FastTempOk && (B->TempDeci > 410 || B->TempDeci < 150)) {
            B->FastTempOk = FALSE;
        } else if (!B->FastTempOk && B->TempDeci <= 400 && B->TempDeci >= 200) {
            B->FastTempOk = TRUE;
        }
    }
    if (B->ChargeMode == 0 || !B->FastTempOk) {
        RestoreCurrents(B, B->ChargeMode == 0 ? "fast charging off" : "battery temperature");
        return;
    }
    if (B->FastApplied || B->ExtPowerCount < 4 || (B->Status2 & 0x08)) {
        return;     /* done already, or still debouncing / detecting */
    }
    /* stock DT input_current_limit / fast_charging_current by cable type */
    if (B->ChargeMode == 2 || type == CHGTYP_DCP) {
        in = 1800;                  /* MAINS */
        chg = 2100;
    } else if (type == CHGTYP_CDP || type == CHGTYP_1A) {
        in = 1000;                  /* USB_CDP */
        chg = 1000;
    } else {
        in = 460;                   /* USB (PC port) and unknown chargers */
        chg = 520;
    }
    SaveBootCurrents(B);
    if (B->BootSaved) {
        ApplyCurrents(B, in, chg);
    }
}

/* float voltage of a CHG_CV_PRM code (inverse of max77849_get_float_voltage_data) */
static ULONG CvMv(UCHAR Code)
{
    Code &= CV_MASK;
    if (Code <= 0x05) {
        return 4425 + 25 * Code;
    }
    if (Code <= 0x1B) {
        return 3800 + 25 * (Code - 0x06);
    }
    if (Code == 0x1C) {
        return 4340;
    }
    return 4350 + 25 * (Code - 0x1D);
}

/* CHGPROT unlock with read-back (max77849_charger_unlock) */
static BOOLEAN ChgUnlock(PBATT B)
{
    UCHAR v = 0;
    ULONG i;

    for (i = 0; i < 3; i++) {
        if (NT_SUCCESS(ChgRead(B, CHG_CNFG_06, &v)) && (v & 0x0C) == 0x0C) {
            return TRUE;
        }
        (VOID)ChgWrite(B, CHG_CNFG_06, CNFG06_UNLOCK);
        T550SleepMs(20);
    }
    return NT_SUCCESS(ChgRead(B, CHG_CNFG_06, &v)) && (v & 0x0C) == 0x0C;
}

/* Once per start: the parts of max77849_charger_initialize that matter here */
static VOID ChargerSetup(PBATT B)
{
    UCHAR c1 = 0, c4 = 0, c12 = 0;

    if (B->InitDone) {
        return;
    }
    B->InitDone = TRUE;             /* once, even if a write fails */
    (VOID)ChgRead(B, CHG_CNFG_01, &c1);
    (VOID)ChgRead(B, CHG_CNFG_04, &c4);
    (VOID)ChgRead(B, CHG_CNFG_12, &c12);
    if (!ChgUnlock(B)) {
        T550Log(&B->Log, "charger setup: register protection did not unlock - left as it is");
        return;
    }
    (VOID)ChgWrite(B, CHG_CNFG_01, CNFG01_SAMSUNG);
    (VOID)ChgUpdate(B, CHG_CNFG_04, CV_MASK, B->Swelling ? CV_4100 : CV_4300);
    (VOID)ChgUpdate(B, CHG_CNFG_12, CNFG12_B2SOVRC, CNFG12_B2SOVRC);
    (VOID)ChgRead(B, CHG_CNFG_01, &B->Cnfg01);
    (VOID)ChgRead(B, CHG_CNFG_04, &B->Cnfg04);
    T550Log(&B->Log, "charger setup: timer/restart %02x -> %02x, float voltage %u -> %u mV, cnfg12 %02x", c1,
            B->Cnfg01, CvMv(c4), CvMv(B->Cnfg04), c12);
}

/* Battery too warm / cold: 4.10 V float voltage (stock DT swelling values) */
static VOID SwellingCheck(PBATT B)
{
    UCHAR cv;

    if (B->TempValid) {
        if (!B->Swelling && (B->TempDeci >= SWELL_HOT_BLOCK || B->TempDeci <= SWELL_COLD_BLOCK)) {
            B->Swelling = TRUE;
        } else if (B->Swelling && B->TempDeci <= SWELL_HOT_RECOV && B->TempDeci >= SWELL_COLD_RECOV) {
            B->Swelling = FALSE;
        }
    }
    (VOID)ChgRead(B, CHG_CNFG_01, &B->Cnfg01);
    if (!NT_SUCCESS(ChgRead(B, CHG_CNFG_04, &B->Cnfg04)) || !B->InitDone) {
        return;                     /* the setup writes the right value */
    }
    cv = B->Swelling ? CV_4100 : CV_4300;
    if ((B->Cnfg04 & CV_MASK) != cv) {
        (VOID)ChgWrite(B, CHG_CNFG_06, CNFG06_UNLOCK);
        if (NT_SUCCESS(ChgUpdate(B, CHG_CNFG_04, CV_MASK, cv))) {
            (VOID)ChgRead(B, CHG_CNFG_04, &B->Cnfg04);
            T550Log(&B->Log, "battery at %s%d.%d C: float voltage %u mV", B->TempDeci < 0 ? "-" : "",
                    T550_ABS(B->TempDeci) / 10, T550_ABS(B->TempDeci) % 10, CvMv(B->Cnfg04));
        }
    }
}

/*
 * Charger plugged in: make sure charging is on (Android switches it off at
 * every unplug) and start a new charge after "done" when the battery has
 * dropped (Samsung recharge rule; the charger's own restart is off).
 */
static VOID ChargeControl(PBATT B, ULONGLONG Now)
{
    UCHAR chg = B->Dtls01 & 0x0F;

    if (B->BoostOn || !B->ExtPower || (B->Cnfg00 & 0x0A) != 0) {
        return;                     /* USB power mode, or no charger */
    }
    ChargerSetup(B);
    if (B->TempBlocked) {
        return;
    }
    if ((B->Cnfg00 & CNFG00_CHG_BUCK) != CNFG00_CHG_BUCK) {
        UCHAR before = B->Cnfg00;

        (VOID)ChgWrite(B, CHG_CNFG_06, CNFG06_UNLOCK);
        if (NT_SUCCESS(ChgUpdate(B, CHG_CNFG_00, CNFG00_CHG_BUCK, CNFG00_CHG_BUCK)) &&
            NT_SUCCESS(ChgRead(B, CHG_CNFG_00, &B->Cnfg00))) {
            B->ChgOnFixes++;
            T550Log(&B->Log, "charging was switched off (CNFG_00 %02x): switched on (%02x)", before, B->Cnfg00);
        }
        return;
    }
    if (chg == CHG_DTLS_DONE && B->FgOk && B->VcellMv != 0 &&
        B->VcellMv < (B->Swelling ? RECHARGE_SWELL_MV : RECHARGE_MV) &&
        (B->LastRechargeUs == 0 || Now - B->LastRechargeUs > 60000000ULL)) {
        B->LastRechargeUs = Now;
        if (NT_SUCCESS(ChgUpdate(B, CHG_CNFG_00, CNFG00_CHG, 0))) {
            T550SleepMs(100);
            (VOID)ChgUpdate(B, CHG_CNFG_00, CNFG00_CHG, CNFG00_CHG);
            (VOID)ChgRead(B, CHG_CNFG_00, &B->Cnfg00);
            B->Recharges++;
            T550Log(&B->Log, "battery at %u mV after full charge: charging again", B->VcellMv);
        }
    }
}

static VOID TempProtect(PBATT B)
{
    if (!B->TempValid || B->BoostOn) {
        return;
    }
    if (!B->TempBlocked && B->ExtPower && (B->TempDeci >= 600 || B->TempDeci <= -50)) {
        if (NT_SUCCESS(ChgUpdate(B, CHG_CNFG_00, CNFG00_CHG, 0))) {
            B->TempBlocked = TRUE;
            T550Log(&B->Log, "battery at %d.%d C: charging stopped", B->TempDeci / 10, T550_ABS(B->TempDeci % 10));
        }
    } else if (B->TempBlocked && B->TempDeci <= 450 && B->TempDeci >= 0) {
        if (NT_SUCCESS(ChgUpdate(B, CHG_CNFG_00, CNFG00_CHG, CNFG00_CHG))) {
            B->TempBlocked = FALSE;
            T550Log(&B->Log, "battery at %d.%d C: charging allowed again", B->TempDeci / 10, T550_ABS(B->TempDeci % 10));
        }
    }
}

/* ------------------------------------------------------------------ */
/* OTG (port of UsbHostDxe OtgMonitorNotify)                          */
/* ------------------------------------------------------------------ */
static VOID RouteMuicToUsb(PBATT B)
{
    (VOID)T550I2cUpdate8(&B->Pm, MUIC_ADDR, MUIC_CTRL1, 0x3F, 0x09);   /* D+/D- to the SoC */
    (VOID)T550I2cUpdate8(&B->Pm, MUIC_ADDR, MUIC_CTRL2, 0x05, 0x04);   /* charge pump on */
}

static NTSTATUS SetBoost(PBATT B, BOOLEAN On)
{
    NTSTATUS s;

    if (On == B->BoostOn) {
        return STATUS_SUCCESS;
    }
    if (On) {
        s = ChgWrite(B, CHG_CNFG_06, CNFG06_UNLOCK);
        if (NT_SUCCESS(s)) {
            s = ChgUpdate(B, CHG_CNFG_02, 0x80, 0x80);                 /* 1.2 A limit */
        }
        if (NT_SUCCESS(s)) {
            s = ChgUpdate(B, CHG_CNFG_00, CNFG00_MASK, CNFG00_OTG_ON);
        }
        if (NT_SUCCESS(s)) {
            s = ChgWrite(B, CHG_CNFG_11, CNFG11_OTG_5V);
        }
        if (!NT_SUCCESS(s)) {
            T550Log(&B->Log, "turning USB power on failed 0x%08x", s);
            return s;
        }
        B->BoostOn = TRUE;
        B->OtgOn++;
        T550Log(&B->Log, "OTG adapter: USB power on (5 V, 1.2 A)");
    } else {
        UCHAR v = CNFG00_CHG_BUCK;

        if (B->TempBlocked) {
            v &= (UCHAR)~CNFG00_CHG;
        }
        s = ChgUpdate(B, CHG_CNFG_00, CNFG00_MASK, v);
        if (!NT_SUCCESS(s)) {
            T550Log(&B->Log, "turning USB power off failed 0x%08x", s);
            return s;
        }
        (VOID)ChgWrite(B, CHG_CNFG_11, CNFG11_OTG_OFF);
        B->BoostOn = FALSE;
        B->OtgOff++;
        T550Log(&B->Log, "USB power off");
    }
    return STATUS_SUCCESS;
}

/*
 * USB power overloaded (BYP_DTLS bit 0, which Samsung's bypass interrupt
 * handler treats as over current and answers by switching OTG off).  We
 * switch it off too, then on again once after 1 s - with the device already
 * plugged in, like at boot.  A second overload within 10 s: off until the
 * adapter is unplugged.
 */
static VOID OtgOverload(PBATT B, ULONGLONG Now)
{
    if (!B->BoostOn || !NT_SUCCESS(ChgRead(B, CHG_DTLS_02, &B->Dtls02)) || (B->Dtls02 & 0x01) == 0) {
        return;
    }
    B->OtgOverloads++;
    T550Log(&B->Log, "USB power overloaded (BYP_DTLS %x)", B->Dtls02 & 0x0F);
    if (!NT_SUCCESS(SetBoost(B, FALSE))) {
        return;
    }
    B->OtgOffAtUs = Now;
    if (B->OtgRestartAtUs != 0 && Now - B->OtgRestartAtUs < 10000000ULL) {
        B->OtgGaveUp = TRUE;
        T550Log(&B->Log, "the USB device needs more power than the tablet gives: USB power stays off "
                "until the adapter is unplugged (use a powered hub)");
    }
}

static VOID OtgMonitor(PBATT B, ULONGLONG Now)
{
    UCHAR adc = B->Status1 & 0x1F;

    if (adc != B->LastAdc) {
        B->LastAdc = adc;           /* act only on a value seen twice in a row */
        B->AdcHandled = FALSE;
        return;
    }
    if (adc != ADC_GND) {
        B->OtgGaveUp = FALSE;       /* adapter unplugged: forget overloads */
        B->OtgOffAtUs = 0;
        B->OtgRestartAtUs = 0;
    }
    if (adc == ADC_GND && !B->BoostOn) {
        if (B->OtgMode == 0 || B->OtgGaveUp) {
            return;
        }
        if (B->OtgOffAtUs != 0) {
            if (Now - B->OtgOffAtUs < 1000000ULL) {
                return;             /* 1 s off after an overload */
            }
            B->OtgOffAtUs = 0;
            if (NT_SUCCESS(SetBoost(B, TRUE))) {
                B->OtgRestarts++;
                B->OtgRestartAtUs = Now;
                RouteMuicToUsb(B);
                T550Log(&B->Log, "USB power on again after the overload");
            }
            B->AdcHandled = TRUE;
            return;
        }
        if (VbusValid(B)) {
            /* powered hub / Y-cable drives VBUS itself: only route D+/D- */
            if (!B->AdcHandled) {
                T550Log(&B->Log, "OTG adapter with its own power: USB power stays off");
                RouteMuicToUsb(B);
                B->AdcHandled = TRUE;
            }
            return;
        }
        if (NT_SUCCESS(SetBoost(B, TRUE))) {
            RouteMuicToUsb(B);
        }
    } else if (adc != ADC_GND && B->BoostOn) {
        T550Log(&B->Log, "OTG adapter removed");
        (VOID)SetBoost(B, FALSE);
    }
    B->AdcHandled = TRUE;
}

/* ------------------------------------------------------------------ */
/* polling                                                            */
/* ------------------------------------------------------------------ */
static ULONG PowerStateLocked(PBATT B)
{
    ULONG st = 0;
    ULONG chg = B->Dtls01 & 0x0F;

    if (B->ExtPower) {
        st |= BATTERY_POWER_ON_LINE;
        if (!B->TempBlocked && (B->Cnfg00 & CNFG00_CHG) &&
            (chg <= 2 || (chg == CHG_DTLS_TOPOFF && B->Pct < 100))) {
            st |= BATTERY_CHARGING;
        }
    } else {
        st |= BATTERY_DISCHARGING;
        if (B->PctValid && (B->Pct == 0 || (B->VcellMv != 0 && B->VcellMv < 3350))) {
            st |= BATTERY_CRITICAL;
        }
    }
    return st;
}

static VOID BattTick(PVOID Context)
{
    PBATT     B = (PBATT)Context;
    ULONGLONG now = T550NowUs();
    BOOLEAN   notify = FALSE;
    ULONG     st;

    KeAcquireGuardedMutex(&B->Lock);
    B->Polls++;

    /* charger and MUIC, every poll */
    if (NT_SUCCESS(T550I2cRead8(&B->Pm, MUIC_ADDR, MUIC_STATUS1, &B->Status1)) &&
        NT_SUCCESS(T550I2cRead8(&B->Pm, MUIC_ADDR, MUIC_STATUS2, &B->Status2)) &&
        NT_SUCCESS(ChgRead(B, CHG_DTLS_00, &B->Dtls00)) &&
        NT_SUCCESS(ChgRead(B, CHG_DTLS_01, &B->Dtls01)) &&
        NT_SUCCESS(ChgRead(B, CHG_CNFG_00, &B->Cnfg00))) {
        BOOLEAN ext;

        if (!B->PmOk) {
            T550Log(&B->Log, "charger answering (MUIC adc %02x, input %u)", B->Status1 & 0x1F, (B->Dtls00 >> 5) & 3);
        }
        B->PmOk = TRUE;
        ChargerSetup(B);            /* once per start, as Samsung's probe */
        B->BoostOn = ((B->Cnfg00 & CNFG00_MASK) == CNFG00_OTG_ON);
        ext = (((B->Dtls00 >> 5) & 3) == 3) && !B->BoostOn;     /* with boost on, CHGIN is our own 5 V */
        B->ExtPowerCount = ext ? B->ExtPowerCount + 1 : 0;
        if (ext != B->ExtPower) {
            B->ExtPower = ext;
            T550Log(&B->Log, "%s", ext ? "charger plugged in" : "running on battery");
            B->NextFgUs = 0;        /* refresh the gauge now */
        }
        OtgOverload(B, now);
        OtgMonitor(B, now);
        TempProtect(B);
        ChargeControl(B, now);
        ChargeSpeed(B);
    } else if (B->PmOk) {
        B->PmOk = FALSE;
        T550Log(&B->Log, "charger not answering (0x%08x)", B->Pm.LastError);
    }

    /* fuel gauge, every 10 s (and right after a plug change) */
    if (now >= B->NextFgUs) {
        BOOLEAN ok = FgPoll(B, (B->FgReads++ % 6) == 0);       /* capacities once a minute */

        if (ok) {
            B->FgFailRun = 0;
            if (!B->FgOk) {
                T550Log(&B->Log, "fuel gauge: %u.%u %%, %u mV, %d mA, %d.%d C, %u/%u mAh", B->RawSoc / 10,
                        B->RawSoc % 10, B->VcellMv, B->AvgCurrentMa, B->TempDeci / 10, T550_ABS(B->TempDeci % 10),
                        B->FullMah, B->DesignMah);
                notify = TRUE;
            }
            B->FgOk = TRUE;
            B->FgEverOk = TRUE;
            UpdatePercent(B, B->ExtPower && ((B->Dtls01 & 0x0F) == 3 || (B->Dtls01 & 0x0F) == 4));
            if (B->PmOk) {
                SwellingCheck(B);
            }
        } else if (++B->FgFailRun >= 3 && B->FgOk) {
            /* three failed readings in a row (one alone makes Windows show "no battery") */
            B->FgOk = FALSE;
            T550Log(&B->Log, "fuel gauge not answering (0x%08x)", B->Fg.LastError);
            notify = TRUE;
        }
        B->NextFgUs = now + (ok ? FG_EVERY_US : 1000000ULL);
    }

    st = PowerStateLocked(B);
    if (st != B->LastState || B->Pct != B->LastPct || now - B->LastNotifyUs >= NOTIFY_EVERY_US) {
        B->LastState = st;
        B->LastPct = B->Pct;
        B->LastNotifyUs = now;
        notify = TRUE;
    }
    KeReleaseGuardedMutex(&B->Lock);

    if (notify) {
        WdfWaitLockAcquire(B->ClassLock, NULL);
        if (B->ClassHandle != NULL) {
            BatteryClassStatusNotify(B->ClassHandle);
            B->Notifies++;
        }
        WdfWaitLockRelease(B->ClassLock);
    }
}

/* ------------------------------------------------------------------ */
/* battery class callbacks (no hardware access: cached values only)   */
/* ------------------------------------------------------------------ */
static ULONG FullMwh(PBATT B)
{
    return B->FullMah * NOMINAL_MV / 1000;
}

static NTSTATUS BattQueryTag(PVOID Context, PULONG BatteryTag)
{
    PBATT B = (PBATT)Context;

    if (!B->FgOk || B->Absent) {
        *BatteryTag = BATTERY_TAG_INVALID;
        return STATUS_NO_SUCH_DEVICE;
    }
    *BatteryTag = B->Tag;
    return STATUS_SUCCESS;
}

static NTSTATUS PutString(PCWSTR Str, PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    ULONG n = 0, size;

    while (Str[n] != 0) {
        n++;
    }
    size = (n + 1) * sizeof(WCHAR);

    *ReturnedLength = size;
    if (BufferLength < size) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Buffer, Str, size);
    return STATUS_SUCCESS;
}

static NTSTATUS BattQueryInformation(PVOID Context, ULONG BatteryTag, BATTERY_QUERY_INFORMATION_LEVEL Level,
                                     LONG AtRate, PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    PBATT    B = (PBATT)Context;
    NTSTATUS s = STATUS_SUCCESS;
    union {
        BATTERY_INFORMATION     Info;
        BATTERY_REPORTING_SCALE Scale;
        ULONG                   Value;
    } d;
    ULONG size = 0;

    *ReturnedLength = 0;
    if (BatteryTag != B->Tag || !B->FgOk) {
        return STATUS_NO_SUCH_DEVICE;
    }
    RtlZeroMemory(&d, sizeof(d));

    switch (Level) {
    case BatteryInformation:
        KeAcquireGuardedMutex(&B->Lock);
        d.Info.Capabilities = BATTERY_SYSTEM_BATTERY;
        d.Info.Technology = 1;                      /* rechargeable */
        RtlCopyMemory(d.Info.Chemistry, "LION", 4);
        d.Info.DesignedCapacity = B->DesignMah * NOMINAL_MV / 1000;
        d.Info.FullChargedCapacity = FullMwh(B);
        d.Info.DefaultAlert1 = FullMwh(B) * 7 / 100;
        d.Info.DefaultAlert2 = FullMwh(B) * 4 / 100;
        d.Info.CriticalBias = 0;
        d.Info.CycleCount = B->Cycles;
        KeReleaseGuardedMutex(&B->Lock);
        size = sizeof(d.Info);
        break;

    case BatteryGranularityInformation:
        d.Scale.Granularity = max(FullMwh(B) / 100, 1u);
        d.Scale.Capacity = FullMwh(B);
        size = sizeof(d.Scale);
        break;

    case BatteryTemperature:
        if (!B->TempValid) {
            return STATUS_INVALID_DEVICE_REQUEST;
        }
        d.Value = (ULONG)(B->TempDeci + 2732);      /* 0.1 K */
        size = sizeof(ULONG);
        break;

    case BatteryEstimatedTime: {
        LONG rateMw;

        KeAcquireGuardedMutex(&B->Lock);
        rateMw = (AtRate != 0) ? AtRate : (LONG)(B->AvgCurrentMa * (LONG)max(B->AvgVcellMv, 3000u) / 1000);
        d.Value = BATTERY_UNKNOWN_TIME;
        if (!B->ExtPower && rateMw < -50) {
            ULONG remain = (FullMwh(B) * B->Pct) / 100;

            d.Value = (ULONG)((ULONGLONG)remain * 3600 / (ULONG)(-rateMw));
        }
        KeReleaseGuardedMutex(&B->Lock);
        size = sizeof(ULONG);
        break;
    }

    case BatteryDeviceName:
        return PutString(L"EB-BT550ABE", Buffer, BufferLength, ReturnedLength);
    case BatteryManufactureName:
        return PutString(L"Samsung SDI", Buffer, BufferLength, ReturnedLength);
    case BatteryUniqueID:
        return PutString(L"SM-T550-BATTERY", Buffer, BufferLength, ReturnedLength);

    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    *ReturnedLength = size;
    if (BufferLength < size) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Buffer, &d, size);
    return s;
}

static NTSTATUS BattQueryStatus(PVOID Context, ULONG BatteryTag, PBATTERY_STATUS BatteryStatus)
{
    PBATT B = (PBATT)Context;
    ULONG full;

    if (BatteryTag != B->Tag || !B->FgOk) {
        return STATUS_NO_SUCH_DEVICE;
    }
    KeAcquireGuardedMutex(&B->Lock);
    full = FullMwh(B);
    BatteryStatus->PowerState = PowerStateLocked(B);
    BatteryStatus->Capacity = (full * B->Pct + 99) / 100;      /* rounded up: Windows shows exactly Pct */
    BatteryStatus->Voltage = B->VcellMv ? B->VcellMv : BATTERY_UNKNOWN_VOLTAGE;
    BatteryStatus->Rate = (B->AvgVcellMv != 0) ? (LONG)(B->AvgCurrentMa * (LONG)B->AvgVcellMv / 1000)
                                               : (LONG)BATTERY_UNKNOWN_RATE;
    KeReleaseGuardedMutex(&B->Lock);
    return STATUS_SUCCESS;
}

static NTSTATUS BattSetStatusNotify(PVOID Context, ULONG BatteryTag, PBATTERY_NOTIFY BatteryNotify)
{
    PBATT B = (PBATT)Context;

    UNREFERENCED_PARAMETER(BatteryNotify);
    /* the poll loop notifies on every change of state or percent */
    return (BatteryTag == B->Tag && B->FgOk) ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS BattDisableStatusNotify(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

static NTSTATUS BattSetInformation(PVOID Context, ULONG BatteryTag, BATTERY_SET_INFORMATION_LEVEL Level, PVOID Buffer)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);
    return STATUS_NOT_SUPPORTED;
}

/* ------------------------------------------------------------------ */
/* WDF                                                                */
/* ------------------------------------------------------------------ */
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, BattDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static ULONG RegGet(WDFKEY Key, PCWSTR Name, ULONG Default)
{
    UNICODE_STRING n;
    ULONG          v;

    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)) ? v : Default;
}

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

static NTSTATUS BattDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key;
    PBATT                        B;
    NTSTATUS                     s;

    s = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, BattWdmDeviceControl, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = BattD0Entry;
    pnp.EvtDeviceD0Exit = BattD0Exit;
    pnp.EvtDeviceSelfManagedIoInit = BattSelfManagedIoInit;
    pnp.EvtDeviceSelfManagedIoCleanup = BattSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, BATT);
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    B = BattGet(dev);
    RtlZeroMemory(B, sizeof(*B));
    B->Device = dev;
    KeInitializeGuardedMutex(&B->Lock);
    T550LogInit(&B->Log);
    B->OtgMode = 1;
    B->ChargeMode = 1;
    B->ScaleMax = 1000;
    B->Tag = 1;
    B->LastAdc = 0xFF;
    B->FastTempOk = TRUE;

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    s = WdfWaitLockCreate(&attr, &B->ClassLock);
    if (!NT_SUCCESS(s)) {
        return s;
    }

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        B->Disabled = (RegGet(key, L"Disable", 0) != 0);
        B->OtgMode = RegGet(key, L"OtgPower", 1) ? 1 : 0;
        B->ChargeMode = min(RegGet(key, L"FastCharge", 1), 2u);
        WdfRegistryClose(key);
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_BATT, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = BattIoctl;
    return WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

static NTSTATUS BattWdmDeviceControl(WDFDEVICE Device, PIRP Irp)
{
    PBATT    B = BattGet(Device);
    NTSTATUS s = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(B->ClassLock, NULL);
    if (B->ClassHandle != NULL) {
        s = BatteryClassIoctl(B->ClassHandle, Irp);
    }
    WdfWaitLockRelease(B->ClassLock);
    if (s == STATUS_NOT_SUPPORTED) {
        /* not a battery request: our own status / settings queue */
        IoSkipCurrentIrpStackLocation(Irp);
        s = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    return s;
}

static NTSTATUS BattSelfManagedIoInit(WDFDEVICE Device)
{
    PBATT                 B = BattGet(Device);
    BATTERY_MINIPORT_INFO info;
    NTSTATUS              s;

    if (B->Disabled) {
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(&info, sizeof(info));
    info.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    info.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
    info.Context = B;
    info.QueryTag = BattQueryTag;
    info.QueryInformation = BattQueryInformation;
    info.SetInformation = BattSetInformation;
    info.QueryStatus = BattQueryStatus;
    info.SetStatusNotify = BattSetStatusNotify;
    info.DisableStatusNotify = BattDisableStatusNotify;
    info.Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    info.DeviceName = NULL;

    WdfWaitLockAcquire(B->ClassLock, NULL);
    s = BatteryClassInitializeDevice(&info, &B->ClassHandle);
    if (!NT_SUCCESS(s)) {
        B->ClassHandle = NULL;
    }
    WdfWaitLockRelease(B->ClassLock);
    if (!NT_SUCCESS(s)) {
        T550Log(&B->Log, "BatteryClassInitializeDevice failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static VOID BattSelfManagedIoCleanup(WDFDEVICE Device)
{
    PBATT B = BattGet(Device);

    WdfWaitLockAcquire(B->ClassLock, NULL);
    if (B->ClassHandle != NULL) {
        BatteryClassUnload(B->ClassHandle);
        B->ClassHandle = NULL;
    }
    WdfWaitLockRelease(B->ClassLock);
}

static NTSTATUS BattD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PBATT    B = BattGet(Device);
    NTSTATUS s;

    UNREFERENCED_PARAMETER(PreviousState);
    if (B->Disabled) {
        T550Log(&B->Log, "disabled in the registry");
        return STATUS_SUCCESS;
    }
    s = T550MmioMap(&B->Tlmm, TLMM_BASE, TLMM_SIZE);
    if (!NT_SUCCESS(s)) {
        T550Log(&B->Log, "TLMM map failed 0x%08x", s);
        return STATUS_SUCCESS;
    }
    T550I2cInit(&B->Fg, &B->Tlmm, GPIO_FG_SDA, GPIO_FG_SCL, 4);
    T550I2cInit(&B->Pm, &B->Tlmm, GPIO_PM_SDA, GPIO_PM_SCL, 4);
    B->PctValid = FALSE;
    B->NextFgUs = 0;
    B->LastAdc = 0xFF;
    B->InitDone = FALSE;
    B->FgFailRun = 0;
    BattTick(B);    /* first readings before Windows asks */
    s = T550WorkerStart(&B->Worker, POLL_US, FALSE, LOW_REALTIME_PRIORITY, BattTick, B);
    if (NT_SUCCESS(s)) {
        B->Running = TRUE;
    } else {
        T550Log(&B->Log, "worker start failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS BattD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PBATT B = BattGet(Device);

    UNREFERENCED_PARAMETER(TargetState);
    if (B->Running) {
        T550WorkerStop(&B->Worker);
        B->Running = FALSE;
    }
    if (B->Tlmm.Va != NULL) {
        KeAcquireGuardedMutex(&B->Lock);
        /* leave the charger as the stock kernel does at shutdown: USB power off, charging on */
        if (B->PmOk) {
            RestoreCurrents(B, "driver stopping");
            if (B->BoostOn || B->TempBlocked) {
                B->TempBlocked = FALSE;
                B->BoostOn = TRUE;          /* force the write */
                (VOID)SetBoost(B, FALSE);
            }
        }
        KeReleaseGuardedMutex(&B->Lock);
        T550MmioUnmap(&B->Tlmm);
    }
    return STATUS_SUCCESS;
}

static VOID BattIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PBATT    B = BattGet(WdfIoQueueGetDevice(Queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    size_t   info = 0;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);
    if (Code == IOCTL_T550_GET_STATUS) {
        CHAR     *buf;
        size_t    len;
        T550_TEXT t;
        static const char *chgNames[16] = {
            "pre-charge", "fast charge (CC)", "fast charge (CV)", "top-off", "done (full)", "high temperature",
            "timer fault", "thermistor suspend", "off", "?", "charger too hot", "watchdog expired", "?", "?",
            "?", "?"};
        static const char *inNames[4] = { "none", "too low", "over voltage", "valid" };

        s = WdfRequestRetrieveOutputBuffer(Request, 256, (PVOID *)&buf, &len);
        if (NT_SUCCESS(s)) {
            T550TextInit(&t, buf, len);
            T550Text(&t, "T550 battery driver 1.0%s\r\n", B->Disabled ? " (DISABLED in the registry)" : "");
            KeAcquireGuardedMutex(&B->Lock);
            T550Text(&t, "Battery        : %u %% shown (gauge %u.%u %%, voltage-based %u.%u %%, full = %u.%u %%)\r\n",
                     B->Pct, B->RawSoc / 10, B->RawSoc % 10, B->VfSoc / 10, B->VfSoc % 10, B->ScaleMax / 10,
                     B->ScaleMax % 10);
            T550Text(&t, "Cell           : %u mV, %d mA now, %d mA average, %s%d.%d C%s\r\n", B->VcellMv,
                     B->CurrentMa, B->AvgCurrentMa, B->TempDeci < 0 ? "-" : "", T550_ABS(B->TempDeci) / 10,
                     T550_ABS(B->TempDeci) % 10, B->TempValid ? "" : " (no reading)");
            T550Text(&t, "Capacity       : %u mAh full, %u mAh design, %u cycles, gauge %s\r\n", B->FullMah,
                     B->DesignMah, B->Cycles, B->FgOk ? "OK" : "NOT answering");
            T550Text(&t, "Charger        : %s, %s, input type %u, %u / %u mA%s%s\r\n",
                     B->PmOk ? "OK" : "NOT answering", B->ExtPower ? "plugged in" : "on battery", B->Status2 & 7,
                     B->InputMa, B->ChargeMa, B->FastApplied ? " (fast)" : "",
                     B->TempBlocked ? ", STOPPED (battery temperature)" : "");
            T550Text(&t, "Charge state   : %s, input %s, charging %s, float %u mV%s\r\n", chgNames[B->Dtls01 & 0x0F],
                     inNames[(B->Dtls00 >> 5) & 3],
                     (B->Cnfg00 & CNFG00_CHG) ? "allowed" : (B->ExtPower ? "SWITCHED OFF" : "off (no charger)"),
                     CvMv(B->Cnfg04), B->Swelling ? " (battery warm/cold)" : "");
            T550Text(&t, "Registers      : dtls %02x %02x %02x, cnfg00 %02x, cnfg01 %02x, cnfg04 %02x; switched on %u x, "
                     "recharged %u x\r\n", B->Dtls00, B->Dtls01, B->Dtls02, B->Cnfg00, B->Cnfg01, B->Cnfg04,
                     B->ChgOnFixes, B->Recharges);
            T550Text(&t, "USB-OTG power  : %s, adapter %s, %u on / %u off, mode %s\r\n", B->BoostOn ? "ON" : "off",
                     ((B->Status1 & 0x1F) == ADC_GND) ? "plugged in" : "not plugged in", B->OtgOn, B->OtgOff,
                     B->OtgMode ? "automatic" : "never");
            T550Text(&t, "USB overloads  : %u (restarted %u x)%s, MUIC adc %02x, charger type %u\r\n", B->OtgOverloads,
                     B->OtgRestarts, B->OtgGaveUp ? ", USB POWER OFF: device needs too much power" : "",
                     B->Status1 & 0x1F, B->Status2 & 7);
            T550Text(&t, "Fast charging  : %s; I2C errors gauge %u / charger %u; %u notifications\r\n",
                     B->ChargeMode == 0 ? "off" : B->ChargeMode == 1 ? "by charger type" : "always", B->Fg.Errors,
                     B->Pm.Errors, B->Notifies);
            KeReleaseGuardedMutex(&B->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&B->Log, t.Buf + t.Used, t.Size - t.Used);
            info = min(t.Used + 1, len);
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            if (in->Key == T550_KEY_BATT_OTG && (in->Value == 0 || in->Value == 1)) {
                KeAcquireGuardedMutex(&B->Lock);
                B->OtgMode = (ULONG)in->Value;
                if (B->OtgMode == 0 && B->BoostOn && B->PmOk) {
                    (VOID)SetBoost(B, FALSE);
                }
                B->AdcHandled = FALSE;
                KeReleaseGuardedMutex(&B->Lock);
                RegSet(L"OtgPower", (ULONG)in->Value);
            } else if (in->Key == T550_KEY_BATT_CHARGE && in->Value >= 0 && in->Value <= 2) {
                KeAcquireGuardedMutex(&B->Lock);
                B->ChargeMode = (ULONG)in->Value;
                if (B->PmOk) {
                    RestoreCurrents(B, "setting changed");     /* re-evaluated at the next poll */
                }
                KeReleaseGuardedMutex(&B->Lock);
                RegSet(L"FastCharge", (ULONG)in->Value);
            } else {
                s = STATUS_INVALID_PARAMETER;
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
