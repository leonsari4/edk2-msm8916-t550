/*
 * tsens.c - MSM8916 temperature sensors (TSENS v0.1), read only.
 *
 * Port of Linux drivers/thermal/qcom/tsens-v0_1.c (calibrate_8916, legacy
 * QFPROM layout) and tsens.c (compute_intercept_slope, code_to_degc).
 * The sensors are enabled by the boot firmware; this code never enables or
 * reconfigures them.
 */
#include "plat.h"

#define TSENS_SROT_PHYS     0x004A8000ULL
#define TSENS_TM_PHYS       0x004A9000ULL
#define SROT_CTRL           0x0000
#define TM_SN_STATUS(hw)    (0x0030 + 4 * (hw))
#define TM_TRDY             0x005C

/* QFPROM 0x5C000 window (P->Qfprom2) */
#define CAL_DATA0           0x0D0
#define CAL_DATA1           0x0D4
#define CAL_SEL             0x0EC

#define ONE_PT_CALIB        1
#define ONE_PT_CALIB2       2
#define TWO_PT_CALIB        3
#define SLOPE_FACTOR        1000
#define SLOPE_DEFAULT       3200
#define CAL_DEGC_PT1        30
#define CAL_DEGC_PT2        120

const ULONG g_TsensHwId[TSENS_N] = { 0, 1, 2, 4, 5 };

/* tsens_8916_nvmem: { word, shift } of p1 and p2 for each sensor; 5 bits each */
static const UCHAR s_P1[TSENS_N][2] = { {0, 7},  {0, 17}, {0, 27}, {1, 5},  {1, 15} };
static const UCHAR s_P2[TSENS_N][2] = { {0, 12}, {0, 22}, {1, 0},  {1, 10}, {1, 20} };

static ULONG Cell(const ULONG *D, UCHAR Word, UCHAR Shift, UCHAR Len)
{
    ULONG v = D[Word] >> Shift;

    if (Shift + Len > 32) {
        v |= D[Word + 1] << (32 - Shift);
    }
    return v & ((1u << Len) - 1);
}

NTSTATUS TsensInit(PPLAT P)
{
    PTSENS   S = &P->Tsens;
    NTSTATUS s;
    ULONG    d[2], sel, invalid, base1, base2, i;
    ULONG    p1[TSENS_N], p2[TSENS_N];

    RtlZeroMemory(S, sizeof(*S));
    if (P->Qfprom2.Va == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    s = T550MmioMap(&S->Srot, TSENS_SROT_PHYS, 0x1000);
    if (NT_SUCCESS(s)) {
        s = T550MmioMap(&S->Tm, TSENS_TM_PHYS, 0x1000);
    }
    if (!NT_SUCCESS(s)) {
        return s;
    }
    if (!(T550Rd(&S->Srot, SROT_CTRL) & 1)) {
        T550Log(&P->Log, "TSENS: not enabled by firmware - no temperatures");
        return STATUS_DEVICE_NOT_READY;
    }

    d[0] = S->CalWord[0] = T550Rd(&P->Qfprom2, CAL_DATA0);
    d[1] = S->CalWord[1] = T550Rd(&P->Qfprom2, CAL_DATA1);
    sel = S->CalWord[2] = T550Rd(&P->Qfprom2, CAL_SEL);

    S->Mode = (sel >> 29) & 3;
    invalid = (sel >> 31) & 1;
    if (invalid) {
        S->Mode = 0;
    }
    base1 = Cell(d, 0, 0, 7);
    base2 = Cell(d, 1, 25, 7);
    for (i = 0; i < TSENS_N; i++) {
        p1[i] = Cell(d, s_P1[i][0], s_P1[i][1], 5);
        p2[i] = Cell(d, s_P2[i][0], s_P2[i][1], 5);
    }
    switch (S->Mode) {
    case ONE_PT_CALIB:
        for (i = 0; i < TSENS_N; i++) {
            p1[i] = p1[i] + (base1 << 3);
        }
        break;
    case TWO_PT_CALIB:
        for (i = 0; i < TSENS_N; i++) {
            p2[i] = (p2[i] + base2) << 3;
        }
        /* fall through */
    case ONE_PT_CALIB2:
        for (i = 0; i < TSENS_N; i++) {
            p1[i] = (p1[i] + base1) << 3;
        }
        break;
    default:
        for (i = 0; i < TSENS_N; i++) {
            p1[i] = 500;
            p2[i] = 780;
        }
        break;
    }
    for (i = 0; i < TSENS_N; i++) {
        S->Slope[i] = SLOPE_DEFAULT;
        if (S->Mode == TWO_PT_CALIB) {
            S->Slope[i] = ((LONG)p2[i] - (LONG)p1[i]) * SLOPE_FACTOR / (CAL_DEGC_PT2 - CAL_DEGC_PT1);
        }
        if (S->Slope[i] <= 0) {
            S->Slope[i] = SLOPE_DEFAULT;    /* corrupt calibration: keep the formula sane */
        }
        S->Offset[i] = (LONG)p1[i] * SLOPE_FACTOR - CAL_DEGC_PT1 * S->Slope[i];
    }
    S->Present = TRUE;
    T550Log(&P->Log, "TSENS: mode %u, cal %08x %08x %08x", S->Mode, S->CalWord[0], S->CalWord[1], S->CalWord[2]);
    TsensRead(P);
    return STATUS_SUCCESS;
}

VOID TsensDeinit(PPLAT P)
{
    T550MmioUnmap(&P->Tsens.Srot);
    T550MmioUnmap(&P->Tsens.Tm);
    P->Tsens.Present = FALSE;
}

VOID TsensRead(PPLAT P)
{
    PTSENS S = &P->Tsens;
    ULONG  i;

    if (!S->Present) {
        return;
    }
    if (!(T550Rd(&S->Tm, TM_TRDY) & 1)) {
        for (i = 0; i < TSENS_N; i++) {
            S->Valid[i] = FALSE;
        }
        return;
    }
    for (i = 0; i < TSENS_N; i++) {
        ULONG code = T550Rd(&S->Tm, TM_SN_STATUS(g_TsensHwId[i])) & 0x3FF;
        LONG  num = (LONG)code * SLOPE_FACTOR - S->Offset[i];
        LONG  den = S->Slope[i];
        LONG  degc;

        if (num > 0) {
            degc = (num + den / 2) / den;
        } else if (num < 0) {
            degc = (num - den / 2) / den;
        } else {
            degc = 0;
        }
        S->Code[i] = code;
        S->DegC[i] = degc;
        S->Valid[i] = (degc > -40 && degc < 150);
    }
}

VOID TsensStatus(PPLAT P, T550_TEXT *T)
{
    PTSENS S = &P->Tsens;
    ULONG  i;

    if (!S->Present) {
        T550Text(T, "Temperatures   : not available\r\n");
        return;
    }
    T550Text(T, "Temperatures   :");
    for (i = 0; i < TSENS_N; i++) {
        if (S->Valid[i]) {
            T550Text(T, " s%u=%d C", g_TsensHwId[i], S->DegC[i]);
        } else {
            T550Text(T, " s%u=?(%u)", g_TsensHwId[i], S->Code[i]);
        }
    }
    T550Text(T, "  (CPU: s4, s5; calibration mode %u)\r\n", S->Mode);
}
