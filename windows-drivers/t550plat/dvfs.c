/*
 * dvfs.c - A53 cluster frequency and voltage control for the SM-T550.
 *
 * Frequency: APCS mux (0x0B011050) selecting GPLL0 (800 MHz, divided) or
 * the A53 "SR2" PLL (0x0B016000), exactly as the stock clock-a53-8916 +
 * clock-pll (clk_ops_sr2_pll) code does, including the switch to the
 * 400 MHz safe frequency around every change.
 *
 * Voltage: PM8916 S2 (ULT HF buck) set point, written over SPMI (the stock
 * spm-regulator fallback path) and read back.  Open-loop per-corner voltages
 * are computed like the stock cpr-regulator does from the fuses, including
 * Samsung's CONFIG_APC_CPR_QUOT_BOOST (+50 mV, clamped to the ceiling).
 *
 * Ordering (stock cpr_scale_voltage): going up MX vote -> APC voltage ->
 * mem-acc -> frequency; going down frequency -> mem-acc -> APC voltage ->
 * MX vote (the MX vote is lowered later by the governor).
 */
#include "plat.h"

/* APCS (0x0B011000) */
#define APCS_PHYS           0x0B011000ULL
#define APCS_CMD_RCGR       0x50
#define APCS_CFG_RCGR       0x54
#define   CMD_UPDATE        0x1
#define   CMD_DIRTY_MASK    0xF0
#define   CFG_DIV_MASK      0x1F
#define   CFG_SRC_SHIFT     8
#define   CFG_SRC_MASK      (7u << 8)
#define SRC_GPLL0           4
#define SRC_A53PLL          5

/* A53 PLL (0x0B016000) */
#define PLL_PHYS            0x0B016000ULL
#define PLL_MODE            0x00
#define PLL_L               0x04
#define PLL_M               0x08
#define PLL_N               0x0C
#define PLL_USER_CTL        0x10
#define PLL_STATUS          0x1C
#define   PLL_OUTCTRL       0x1
#define   PLL_BYPASSNL      0x2
#define   PLL_RESET_N       0x4
#define   PLL_MODE_MASK     0xF
#define   PLL_LOCKED        (1u << 16)
#define   UCTL_MAIN_OUT     (1u << 0)
#define   UCTL_POST_DIV     (3u << 8)
#define   UCTL_PRE_DIV      (1u << 12)
#define   UCTL_MN_EN        (1u << 24)
#define   UCTL_VCO          (3u << 28)

/* L2 SAW2 (0x0B012000) - only read */
#define SAW2_PHYS           0x0B012000ULL
#define SAW2_ID             0x04
#define SAW2_PMIC_STS       0x14
#define SAW2_VCTL           0x1C
#define SAW2_AVS_CTL        0x20
#define SAW2_SPM_CTL        0x30
#define SAW2_VERSION        0xFD0

/* mem-acc, fuses */
#define MEMACC_PHYS         0x01946000ULL
#define MEMACC_MASK         0x1FF
#define QFPROM_PHYS         0x00058000ULL
#define QFPROM2_PHYS        0x0005C000ULL

/* PMIC regulator registers */
#define REG_TYPE            0x04
#define REG_SUBTYPE         0x05
#define REG_STATUS1         0x08
#define REG_VSET            0x41
#define REG_EN_CTL          0x46
#define REG_STEP_CTRL       0x61
#define ULT_HF_TYPE         0x22
#define ULT_HF_SUBTYPE      0x0D

/* TURBO needs MX at the SUPER_TURBO corner; accept the vote only if L3 rose this high */
#define MX_TURBO_MIN_UV     1237500

const FREQ_ENTRY g_Freq[NFREQ] = {
    /*   kHz   corner fuse        src         div  L  */
    {  200000, 1, FUSE_SVS,   SRC_GPLL0,  7,  0 },  /* 800 / 4   */
    {  400000, 2, FUSE_SVS,   SRC_GPLL0,  3,  0 },  /* 800 / 2   */
    {  533333, 3, FUSE_NOM,   SRC_GPLL0,  2,  0 },  /* 800 / 1.5 */
    {  800000, 4, FUSE_NOM,   SRC_GPLL0,  1,  0 },  /* 800 / 1   */
    {  998400, 5, FUSE_TURBO, SRC_A53PLL, 1, 52 },  /* 19.2 * 52 */
    { 1094400, 6, FUSE_TURBO, SRC_A53PLL, 1, 57 },  /* 19.2 * 57 */
    { 1190400, 7, FUSE_TURBO, SRC_A53PLL, 1, 62 },  /* 19.2 * 62 */
};

/* stock cpr-regulator properties */
static const ULONG s_RefUv[4]   = { 0, 1050000, 1150000, 1350000 };
static const ULONG s_CeilUv[4]  = { 0, 1050000, 1150000, 1350000 };
static const ULONG s_FloorUv[4] = { 0, 1050000, 1050000, 1162500 };
#define CPR_INIT_STEP_UV    10000
#define CPR_VOLT_STEP_UV    12500
#define CPR_QUOT_BOOST_UV   50000

/* ------------------------------------------------------------------ */
/* PMIC helpers                                                       */
/* ------------------------------------------------------------------ */
static ULONG UltHfUv(UCHAR Vset)
{
    if (Vset < 0x60) {
        return 375000 + (ULONG)Vset * 12500;
    }
    return 750000 + (ULONG)(Vset & ~0x60) * 25000;
}

ULONG PmicSmpsUv(PT550_SPMI_PERIPH Smps, BOOLEAN *Enabled)
{
    UCHAR v = 0, en = 0;

    if (Enabled != NULL) {
        *Enabled = FALSE;
        if (NT_SUCCESS(T550SpmiRead(Smps, REG_EN_CTL, &en))) {
            *Enabled = (en & 0x80) ? TRUE : FALSE;
        }
    }
    if (!NT_SUCCESS(T550SpmiRead(Smps, REG_VSET, &v))) {
        return 0;
    }
    return UltHfUv(v);
}

/* L1-L3 are ULT N-LDOs (375 mV + 12.5 mV steps), L4-L18 ULT P-LDOs (1750 mV + 12.5 mV steps) */
ULONG PmicLdoUv(PT550_SPMI_PERIPH Ldo, BOOLEAN *Enabled)
{
    UCHAR v = 0, en = 0;
    ULONG num = ((Ldo->Base >> 8) & 0xFF) - 0x40 + 1;

    if (Enabled != NULL) {
        *Enabled = FALSE;
        if (NT_SUCCESS(T550SpmiRead(Ldo, REG_EN_CTL, &en))) {
            *Enabled = (en & 0x80) ? TRUE : FALSE;
        }
    }
    if (!NT_SUCCESS(T550SpmiRead(Ldo, REG_VSET, &v))) {
        return 0;
    }
    return (num <= 3 ? 375000 : 1750000) + (ULONG)v * 12500;
}

ULONG DvfsReadApcUv(PPLAT P)
{
    UCHAR v = 0;

    if (!NT_SUCCESS(T550SpmiRead(&P->S2, REG_VSET, &v))) {
        return 0;
    }
    return UltHfUv(v);
}

/* Compute the S2 set point for a voltage, rounding up like the stock driver */
static BOOLEAN ApcVsetFor(PPLAT P, ULONG Uv, UCHAR *Vset, ULONG *Actual)
{
    ULONG lv;

    if (P->ApcRange == 0) {
        lv = (Uv - 375000 + 12499) / 12500;
        if (lv >= 0x60) {
            return FALSE;
        }
        *Vset = (UCHAR)lv;
        *Actual = 375000 + lv * 12500;
    } else {
        lv = (Uv - 750000 + 24999) / 25000;
        if (lv > 0x1F) {
            return FALSE;
        }
        *Vset = (UCHAR)(lv | 0x60);
        *Actual = 750000 + lv * 25000;
    }
    return (*Actual >= APC_MIN_UV && *Actual <= APC_MAX_UV);
}

static NTSTATUS ApcSetUv(PPLAT P, ULONG Uv)
{
    UCHAR    vset = 0, rb = 0;
    ULONG    actual = 0, old = P->CurApcUv;
    NTSTATUS s;

    if (!P->VoltOk) {
        return STATUS_NOT_SUPPORTED;
    }
    if (Uv < APC_MIN_UV || Uv > APC_MAX_UV || !ApcVsetFor(P, Uv, &vset, &actual)) {
        T550Log(&P->Log, "APC: refused %u uV (outside %u..%u)", Uv, APC_MIN_UV, APC_MAX_UV);
        return STATUS_INVALID_PARAMETER;
    }
    if (actual == old) {
        return STATUS_SUCCESS;
    }
    s = T550SpmiWrite(&P->S2, REG_VSET, vset);
    if (NT_SUCCESS(s)) {
        s = T550SpmiRead(&P->S2, REG_VSET, &rb);
        if (NT_SUCCESS(s) && rb != vset) {
            s = STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (!NT_SUCCESS(s)) {
        /* Find out what the regulator is really at */
        ULONG now = DvfsReadApcUv(P);

        T550Log(&P->Log, "APC: setting %u uV failed (0x%08x), reads %u uV", actual, s, now);
        if (now != 0) {
            P->CurApcUv = now;
        }
        P->VoltOk = FALSE;
        (VOID)RtlStringCbCopyA(P->NoVoltReason, sizeof(P->NoVoltReason), "voltage write failed");
        return s;
    }
    if (actual > old) {
        /* wait for the ramp (stock: DIV_ROUND_UP(delta, step_rate)) plus margin */
        ULONG us = (actual - old + P->ApcStepRate - 1) / P->ApcStepRate + 20;

        if (us < 1000) {
            KeStallExecutionProcessor(us);
        } else {
            T550SleepMs((us + 999) / 1000);
        }
    }
    P->CurApcUv = actual;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* clocks                                                             */
/* ------------------------------------------------------------------ */
static NTSTATUS MuxSet(PPLAT P, ULONG Src, ULONG DivField)
{
    ULONG cfg, cmd, n;

    cmd = T550Rd(&P->Apcs, APCS_CMD_RCGR);
    if (cmd & (CMD_UPDATE | CMD_DIRTY_MASK)) {
        /* a configuration is pending: give it time */
        for (n = 0; n < 500 && (T550Rd(&P->Apcs, APCS_CMD_RCGR) & CMD_UPDATE); n++) {
            KeStallExecutionProcessor(1);
        }
    }
    cfg = T550Rd(&P->Apcs, APCS_CFG_RCGR);
    cfg = (cfg & ~(CFG_DIV_MASK | CFG_SRC_MASK)) | (DivField & CFG_DIV_MASK) | ((Src & 7) << CFG_SRC_SHIFT);
    T550Wr(&P->Apcs, APCS_CFG_RCGR, cfg);
    T550Wr(&P->Apcs, APCS_CMD_RCGR, T550Rd(&P->Apcs, APCS_CMD_RCGR) | CMD_UPDATE);
    for (n = 0; n < 500; n++) {
        if (!(T550Rd(&P->Apcs, APCS_CMD_RCGR) & CMD_UPDATE)) {
            ULONG rb = T550Rd(&P->Apcs, APCS_CFG_RCGR);

            if ((rb & (CFG_DIV_MASK | CFG_SRC_MASK)) != (cfg & (CFG_DIV_MASK | CFG_SRC_MASK))) {
                return STATUS_DEVICE_DATA_ERROR;
            }
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

static VOID PllDisable(PPLAT P)
{
    T550Wr(&P->Pll, PLL_MODE, T550Rd(&P->Pll, PLL_MODE) & ~PLL_MODE_MASK);
    KeMemoryBarrier();
}

static NTSTATUS PllEnable(PPLAT P)
{
    ULONG mode = T550Rd(&P->Pll, PLL_MODE);
    ULONG n;

    mode |= PLL_BYPASSNL;
    T550Wr(&P->Pll, PLL_MODE, mode);
    KeMemoryBarrier();
    KeStallExecutionProcessor(10);
    mode |= PLL_RESET_N;
    T550Wr(&P->Pll, PLL_MODE, mode);
    for (n = 0; n < 200; n++) {
        if (T550Rd(&P->Pll, PLL_STATUS) & PLL_LOCKED) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    if (!(T550Rd(&P->Pll, PLL_STATUS) & PLL_LOCKED)) {
        PllDisable(P);
        return STATUS_IO_TIMEOUT;
    }
    mode |= PLL_OUTCTRL;
    T550Wr(&P->Pll, PLL_MODE, mode);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

/* local_pll_clk_set_rate: disable, program L/M/N and USER_CTL, enable */
static NTSTATUS PllSetL(PPLAT P, ULONG L)
{
    ULONG u;

    PllDisable(P);
    T550Wr(&P->Pll, PLL_L, L);
    T550Wr(&P->Pll, PLL_M, 0);
    T550Wr(&P->Pll, PLL_N, 1);
    u = T550Rd(&P->Pll, PLL_USER_CTL);
    u &= ~(UCTL_PRE_DIV | UCTL_POST_DIV | UCTL_VCO);
    u |= UCTL_MAIN_OUT;
    T550Wr(&P->Pll, PLL_USER_CTL, u);
    return PllEnable(P);
}

static ULONG CfgToKhz(PPLAT P, ULONG Cfg)
{
    ULONG src = (Cfg & CFG_SRC_MASK) >> CFG_SRC_SHIFT;
    ULONG half = (Cfg & CFG_DIV_MASK);     /* doubled divider - 1; 0 = bypass */
    ULONG dbl = (half == 0) ? 2 : half + 1;

    if (src == SRC_GPLL0) {
        return (ULONG)((800000ULL * 2) / dbl);
    }
    if (src == SRC_A53PLL) {
        ULONG l = T550Rd(&P->Pll, PLL_L) & 0xFF;

        return (ULONG)((19200ULL * l * 2) / dbl);
    }
    return 0;
}

static VOID MemAccSet(PPLAT P, ULONG Fuse)
{
    ULONG v = T550Rd(&P->MemAcc, 0);

    v = (v & ~MEMACC_MASK) | (P->MemAccMap[Fuse] & MEMACC_MASK);
    T550Wr(&P->MemAcc, 0, v);
    KeMemoryBarrier();
}

/* ------------------------------------------------------------------ */
/* RPM votes                                                          */
/* ------------------------------------------------------------------ */
static NTSTATUS VoteCorner(PPLAT P, ULONG Type, ULONG Id, ULONG Corner)
{
    RPM_KVP kvp[2];

    kvp[0].Key = RPM_KEY_SWEN;
    kvp[0].Value = 1;
    kvp[1].Key = RPM_KEY_CORN;
    kvp[1].Value = Corner;
    return RpmVote(P, Type, Id, kvp, 2);
}

NTSTATUS DvfsVoteMx(PPLAT P, ULONG Corner)
{
    NTSTATUS s;

    if (Corner == P->MxVote) {
        return STATUS_SUCCESS;
    }
    s = VoteCorner(P, RPM_TYPE_LDOA, 3, Corner);
    if (NT_SUCCESS(s)) {
        P->MxVote = Corner;
    }
    return s;
}

/*
 * Find the lowest corner vote (starting at NORMAL) that keeps the rail at
 * or above the level it had at boot.  Votes only ever add to the RPM's
 * aggregate, but check anyway.
 */
static ULONG VoteFloor(PPLAT P, ULONG Type, ULONG Id, PT550_SPMI_PERIPH Reg, BOOLEAN Ldo,
                       ULONG BootUv, const CHAR *Name)
{
    ULONG c;

    for (c = RPM_CORNER_NORMAL; c <= RPM_CORNER_SUPER_TURBO; c++) {
        ULONG uv;

        if (!NT_SUCCESS(VoteCorner(P, Type, Id, c))) {
            T550Log(&P->Log, "%s: vote %u failed", Name, c);
            return 0;
        }
        KeStallExecutionProcessor(200);
        uv = Ldo ? PmicLdoUv(Reg, NULL) : PmicSmpsUv(Reg, NULL);
        T550Log(&P->Log, "%s: vote %u -> %u uV (boot %u uV)", Name, c, uv, BootUv);
        if (uv != 0 && uv >= BootUv) {
            return c;
        }
    }
    return RPM_CORNER_SUPER_TURBO;
}

VOID DvfsInitVotes(PPLAT P)
{
    RPM_KVP kvp[2];
    BOOLEAN en = FALSE;
    ULONG   uv;

    if (!P->Rpm.Ready) {
        (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "RPM channel not available");
        return;
    }

    /* A53 PLL analog supply: L7 1.8 V, as the stock vdd_sr2_pll vote */
    kvp[0].Key = RPM_KEY_SWEN;
    kvp[0].Value = 1;
    kvp[1].Key = RPM_KEY_UV;
    kvp[1].Value = 1800000;
    if (NT_SUCCESS(RpmVote(P, RPM_TYPE_LDOA, 7, kvp, 2))) {
        uv = PmicLdoUv(&P->L7, &en);
        T550Log(&P->Log, "L7: %u uV, enable bit %u", uv, en);
        P->PllOk = (uv >= 1750000 && uv <= 1900000);
    }

    /* CX (vdd_sr2_dig: NORMAL needed above 1 GHz) */
    P->CxFloor = VoteFloor(P, RPM_TYPE_SMPA, 1, &P->S1, FALSE, P->BootCxUv, "CX");
    P->CxVote = P->CxFloor;
    if (P->CxFloor == 0) {
        P->PllOk = FALSE;
    }

    /* MX (memory rail) */
    P->MxFloor = VoteFloor(P, RPM_TYPE_LDOA, 3, &P->L3, TRUE, P->BootMxUv, "MX");
    P->MxVote = P->MxFloor;

    if (!P->PllOk) {
        (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "PLL supplies not confirmed");
    } else if (P->MxFloor == 0) {
        (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "MX vote failed");
    }
}

/* Raise MX for TURBO and check it really went up */
static NTSTATUS TurboPrepare(PPLAT P)
{
    ULONG uv;

    if (!P->Rpm.Ready || P->MxFloor == 0 || !P->PllOk) {
        return STATUS_NOT_SUPPORTED;
    }
    if (P->MxVote == RPM_CORNER_SUPER_TURBO && P->TurboOk) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(DvfsVoteMx(P, RPM_CORNER_SUPER_TURBO))) {
        (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "MX TURBO vote failed");
        P->MaxIdxAllowed = min(P->MaxIdxAllowed, IDX_800);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    KeStallExecutionProcessor(200);
    uv = PmicLdoUv(&P->L3, NULL);
    if (uv < MX_TURBO_MIN_UV) {
        T550Log(&P->Log, "MX: only %u uV after TURBO vote - TURBO disabled", uv);
        (VOID)RtlStringCbPrintfA(P->NoTurboReason, sizeof(P->NoTurboReason), "MX only %u uV", uv);
        (VOID)DvfsVoteMx(P, P->MxFloor);
        P->MaxIdxAllowed = min(P->MaxIdxAllowed, IDX_800);
        return STATUS_NOT_SUPPORTED;
    }
    if (!P->TurboOk) {
        T550Log(&P->Log, "MX: %u uV at TURBO vote - TURBO available", uv);
    }
    P->TurboOk = TRUE;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* operating point change                                             */
/* ------------------------------------------------------------------ */
NTSTATUS DvfsSetIndex(PPLAT P, ULONG Idx)
{
    const FREQ_ENTRY *t;
    ULONG    from = P->CurIdx;
    ULONG    newFuse, newUv;
    NTSTATUS s;
    BOOLEAN  usedPll;

    if (!P->HwOk || Idx >= NFREQ || Idx > P->MaxIdxAllowed) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Idx == from) {
        return STATUS_SUCCESS;
    }
    t = &g_Freq[Idx];
    newFuse = t->Fuse;

    if (!P->VoltOk) {
        /* no voltage control: only GPLL0 rates at or below the boot rate */
        if (t->Src != SRC_GPLL0 || Idx > IDX_800) {
            return STATUS_NOT_SUPPORTED;
        }
        newUv = P->CurApcUv;
    } else {
        newUv = P->CornerUv[newFuse];
    }

    if (t->Src == SRC_A53PLL) {
        if (!P->PllOk) {
            return STATUS_NOT_SUPPORTED;
        }
        s = TurboPrepare(P);
        if (!NT_SUCCESS(s)) {
            return s;
        }
    }

    /* 1. going up: APC voltage, then mem-acc */
    if (P->VoltOk && newUv > P->CurApcUv) {
        s = ApcSetUv(P, newUv);
        if (!NT_SUCCESS(s)) {
            P->Failures++;
            return s;
        }
    }
    if (P->VoltOk && newFuse > P->CurFuse) {
        MemAccSet(P, newFuse);
        P->CurFuse = newFuse;
    }

    /* 2. frequency: safe 400 MHz, PLL if needed, target */
    usedPll = (g_Freq[from].Src == SRC_A53PLL);
    s = MuxSet(P, SRC_GPLL0, g_Freq[IDX_400].DivField);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "mux: switch to safe rate failed 0x%08x - scaling stopped", s);
        P->HwOk = FALSE;
        P->Failures++;
        return s;
    }
    P->CurIdx = IDX_400;
    if (t->Src == SRC_A53PLL) {
        s = PllSetL(P, t->PllL);
        if (!NT_SUCCESS(s)) {
            T550Log(&P->Log, "PLL: no lock at L=%u - PLL disabled", t->PllL);
            P->PllOk = FALSE;
            (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "A53 PLL did not lock");
            P->MaxIdxAllowed = min(P->MaxIdxAllowed, IDX_800);
            P->Failures++;
            return s;
        }
    }
    if (Idx != IDX_400) {
        s = MuxSet(P, t->Src, t->DivField);
        if (!NT_SUCCESS(s)) {
            T550Log(&P->Log, "mux: switch to %u kHz failed 0x%08x - scaling stopped", t->Khz, s);
            P->HwOk = FALSE;
            P->Failures++;
            return s;
        }
    }
    P->CurIdx = Idx;
    if (usedPll && t->Src != SRC_A53PLL) {
        PllDisable(P);
    }
    if (g_Freq[from].Fuse == FUSE_TURBO && newFuse != FUSE_TURBO) {
        P->TurboLeftUs = T550NowUs();
    }

    /* 3. going down: mem-acc, then APC voltage (MX later, by the governor) */
    if (P->VoltOk && newFuse < P->CurFuse) {
        MemAccSet(P, newFuse);
        P->CurFuse = newFuse;
    }
    if (P->VoltOk && newUv < P->CurApcUv) {
        (VOID)ApcSetUv(P, newUv);   /* failure leaves a higher voltage: safe */
    }
    P->Transitions++;
    return STATUS_SUCCESS;
}

/* Lower the MX vote again some time after leaving TURBO */
VOID DvfsMaintenance(PPLAT P)
{
    if (P->Rpm.Ready && P->MxFloor != 0 && P->MxVote > P->MxFloor &&
        g_Freq[P->CurIdx].Fuse != FUSE_TURBO &&
        T550NowUs() - P->TurboLeftUs > 2000000) {
        (VOID)DvfsVoteMx(P, P->MxFloor);
    }
}

/* Back to the boot operating point (GPLL0 rate and voltage found at start) */
VOID DvfsRestoreBoot(PPLAT P)
{
    BOOLEAN up;
    BOOLEAN wasPll;

    if (!P->HwOk) {
        return;
    }
    up = (P->VoltOk && P->BootApcUv > P->CurApcUv);
    wasPll = (g_Freq[P->CurIdx].Src == SRC_A53PLL);

    if (up) {
        /* voltage, mem-acc, then frequency */
        (VOID)ApcSetUv(P, P->BootApcUv);
        T550Wr(&P->MemAcc, 0, (T550Rd(&P->MemAcc, 0) & ~MEMACC_MASK) | (P->BootMemAcc & MEMACC_MASK));
    }
    if (NT_SUCCESS(MuxSet(P, SRC_GPLL0, g_Freq[IDX_400].DivField)) &&
        NT_SUCCESS(MuxSet(P, SRC_GPLL0, g_Freq[P->BootIdx].DivField))) {
        if (wasPll) {
            PllDisable(P);
        }
        P->CurIdx = P->BootIdx;
    } else {
        T550Log(&P->Log, "restore: mux switch failed");
        P->HwOk = FALSE;
        return;
    }
    if (P->VoltOk && !up) {
        /* frequency done: mem-acc, then voltage */
        T550Wr(&P->MemAcc, 0, (T550Rd(&P->MemAcc, 0) & ~MEMACC_MASK) | (P->BootMemAcc & MEMACC_MASK));
        (VOID)ApcSetUv(P, P->BootApcUv);
    }
    P->CurFuse = g_Freq[P->BootIdx].Fuse;
    T550Log(&P->Log, "restored boot state: %u kHz, %u uV, mem-acc %03x",
            CfgToKhz(P, T550Rd(&P->Apcs, APCS_CFG_RCGR)), DvfsReadApcUv(P),
            T550Rd(&P->MemAcc, 0) & MEMACC_MASK);
}

/* ------------------------------------------------------------------ */
/* init                                                               */
/* ------------------------------------------------------------------ */
static VOID ReadFuses(PPLAT P)
{
    static const UCHAR shift[4] = { 0, 36, 18, 0 };     /* SVS, NOM, TURBO in row 27 */
    ULONGLONG row27, row0, row1;
    ULONG     f;

    P->FuseRow27Lo = T550Rd(&P->Qfprom, 27 * 8);
    P->FuseRow27Hi = T550Rd(&P->Qfprom, 27 * 8 + 4);
    P->FuseRow0Hi  = T550Rd(&P->Qfprom, 0 * 8 + 4);
    P->FuseRow1Hi  = T550Rd(&P->Qfprom, 1 * 8 + 4);
    row27 = ((ULONGLONG)P->FuseRow27Hi << 32) | P->FuseRow27Lo;
    row0  = (ULONGLONG)P->FuseRow0Hi << 32;
    row1  = (ULONGLONG)P->FuseRow1Hi << 32;

    for (f = FUSE_SVS; f <= FUSE_TURBO; f++) {
        ULONG bits = (ULONG)((row27 >> shift[f]) & 0x3F);
        LONG  steps = (LONG)(bits & 0x1F);
        LONG  uv;

        if (bits & 0x20) {
            steps = -steps;
        }
        P->FuseSteps[f] = steps;
        uv = (LONG)s_RefUv[f] + steps * CPR_INIT_STEP_UV;
        uv = ((uv + CPR_VOLT_STEP_UV - 1) / CPR_VOLT_STEP_UV) * CPR_VOLT_STEP_UV;
        uv += CPR_QUOT_BOOST_UV;                    /* Samsung CONFIG_APC_CPR_QUOT_BOOST */
        if (uv > (LONG)s_CeilUv[f]) {
            uv = (LONG)s_CeilUv[f];
        }
        if (uv < (LONG)s_FloorUv[f]) {
            uv = (LONG)s_FloorUv[f];
        }
        P->CornerUv[f] = (ULONG)uv;
    }
    P->CprDisabledFuse = (BOOLEAN)((row27 >> 57) & 1);
    P->SpeedBin = (ULONG)((row1 >> 34) & 7);
    P->MemAccOverride = (BOOLEAN)(((row0 >> 52) & 1) == 1);

    P->MemAccMap[0] = 0;
    P->MemAccMap[FUSE_SVS] = 0x000;
    P->MemAccMap[FUSE_NOM] = 0x100;
    P->MemAccMap[FUSE_TURBO] = P->MemAccOverride ? 0x100 : 0x101;
}

NTSTATUS DvfsInit(PPLAT P)
{
    NTSTATUS s;
    UCHAR    b = 0;
    ULONG    i, bootSrc;
    BOOLEAN  ok = TRUE;

    P->HwOk = FALSE;
    P->VoltOk = FALSE;
    P->PllOk = FALSE;
    P->TurboOk = FALSE;
    (VOID)RtlStringCbCopyA(P->NoVoltReason, sizeof(P->NoVoltReason), "-");
    (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "-");

    s = T550MmioMap(&P->Apcs, APCS_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&P->Pll, PLL_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&P->Saw2, SAW2_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&P->MemAcc, MEMACC_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&P->Qfprom, QFPROM_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&P->Qfprom2, QFPROM2_PHYS, 0x1000);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "map failed 0x%08x", s);
        return s;
    }
    s = T550SpmiOpen(&P->S1, 0x11400);
    if (NT_SUCCESS(s)) s = T550SpmiOpen(&P->S2, 0x11700);
    if (NT_SUCCESS(s)) s = T550SpmiOpen(&P->L3, 0x14200);
    if (NT_SUCCESS(s)) s = T550SpmiOpen(&P->L7, 0x14600);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "SPMI open failed 0x%08x", s);
        return s;
    }

    ReadFuses(P);
    T550Log(&P->Log, "fuses: row27 %08x%08x row0hi %08x row1hi %08x", P->FuseRow27Hi, P->FuseRow27Lo,
            P->FuseRow0Hi, P->FuseRow1Hi);
    T550Log(&P->Log, "open-loop: SVS %u NOM %u TURBO %u uV (steps %d %d %d), bin %u, cpr-off %u",
            P->CornerUv[1], P->CornerUv[2], P->CornerUv[3], P->FuseSteps[1], P->FuseSteps[2],
            P->FuseSteps[3], P->SpeedBin, P->CprDisabledFuse);

    /* boot clock */
    P->BootCfg = T550Rd(&P->Apcs, APCS_CFG_RCGR);
    P->BootKhz = CfgToKhz(P, P->BootCfg);
    bootSrc = (P->BootCfg & CFG_SRC_MASK) >> CFG_SRC_SHIFT;
    P->BootIdx = NFREQ;
    for (i = 0; i < NFREQ; i++) {
        ULONG half = P->BootCfg & CFG_DIV_MASK;

        if (g_Freq[i].Src == bootSrc && g_Freq[i].DivField == (half ? half : 1) && bootSrc == SRC_GPLL0) {
            P->BootIdx = i;
        }
    }
    P->BootMemAcc = T550Rd(&P->MemAcc, 0) & MEMACC_MASK;

    /* rails */
    (VOID)T550SpmiRead(&P->S2, REG_TYPE, &P->ApcType);
    (VOID)T550SpmiRead(&P->S2, REG_SUBTYPE, &P->ApcSubtype);
    (VOID)T550SpmiRead(&P->S2, REG_STEP_CTRL, &P->ApcStepCtrl);
    (VOID)T550SpmiRead(&P->S2, REG_VSET, &b);
    P->ApcRange = (b < 0x60) ? 0 : 1;
    P->BootApcUv = UltHfUv(b);
    P->CurApcUv = P->BootApcUv;
    P->BootCxUv = PmicSmpsUv(&P->S1, NULL);
    P->BootMxUv = PmicLdoUv(&P->L3, NULL);
    /* stock qpnp_smps_init_step_rate for ULT HF: 19200 * step_uV / (1000 * (20 << delay)) * 4/5 */
    P->ApcStepRate = (19200 * (P->ApcRange ? 25000 : 12500)) / (1000 * (20u << (P->ApcStepCtrl & 7)));
    P->ApcStepRate = P->ApcStepRate * 4 / 5;
    if (P->ApcStepRate == 0) {
        P->ApcStepRate = 1;
    }

    P->Saw2Version = T550Rd(&P->Saw2, SAW2_VERSION);
    P->Saw2Id = T550Rd(&P->Saw2, SAW2_ID);
    P->Saw2SpmCtl = T550Rd(&P->Saw2, SAW2_SPM_CTL);
    P->Saw2AvsCtl = T550Rd(&P->Saw2, SAW2_AVS_CTL);
    P->Saw2Vctl = T550Rd(&P->Saw2, SAW2_VCTL);
    P->Saw2PmicSts = T550Rd(&P->Saw2, SAW2_PMIC_STS);

    T550Log(&P->Log, "boot: mux cfg %08x = %u kHz, APC %u uV (S2 type %02x/%02x step %02x, owner %u), CX %u uV, MX %u uV, mem-acc %03x",
            P->BootCfg, P->BootKhz, P->BootApcUv, P->ApcType, P->ApcSubtype, P->ApcStepCtrl, P->S2.Owner,
            P->BootCxUv, P->BootMxUv, P->BootMemAcc);
    T550Log(&P->Log, "SAW2: ver %08x id %08x spm_ctl %08x avs_ctl %08x vctl %08x pmic_sts %08x",
            P->Saw2Version, P->Saw2Id, P->Saw2SpmCtl, P->Saw2AvsCtl, P->Saw2Vctl, P->Saw2PmicSts);

    if (P->BootIdx >= NFREQ) {
        T550Log(&P->Log, "boot clock not in the table - no frequency changes");
        return STATUS_NOT_SUPPORTED;
    }
    P->CurIdx = P->BootIdx;
    P->CurFuse = g_Freq[P->BootIdx].Fuse;
    P->HwOk = TRUE;

    /* Is voltage scaling safe here? */
    if (P->ApcType != ULT_HF_TYPE || P->ApcSubtype != ULT_HF_SUBTYPE) {
        (VOID)RtlStringCbCopyA(P->NoVoltReason, sizeof(P->NoVoltReason), "S2 is not the expected ULT HF buck");
        ok = FALSE;
    } else if (P->S2.Owner != 0) {
        (VOID)RtlStringCbPrintfA(P->NoVoltReason, sizeof(P->NoVoltReason), "S2 owned by EE %u", P->S2.Owner);
        ok = FALSE;
    } else if (P->Saw2SpmCtl & 1) {
        (VOID)RtlStringCbCopyA(P->NoVoltReason, sizeof(P->NoVoltReason), "L2 SPM active");
        ok = FALSE;
    } else if (P->Saw2AvsCtl & 1) {
        (VOID)RtlStringCbCopyA(P->NoVoltReason, sizeof(P->NoVoltReason), "SAW2 AVS active");
        ok = FALSE;
    } else if (P->BootApcUv < 900000 || P->BootApcUv > APC_MAX_UV) {
        (VOID)RtlStringCbPrintfA(P->NoVoltReason, sizeof(P->NoVoltReason), "boot APC %u uV unexpected", P->BootApcUv);
        ok = FALSE;
    }
    P->VoltOk = ok;

    P->MaxIdxAllowed = IDX_TOP;
    if (!P->VoltOk) {
        P->MaxIdxAllowed = IDX_800;
        T550Log(&P->Log, "voltage scaling off: %s (max 800 MHz)", P->NoVoltReason);
    } else if (P->SpeedBin != 0) {
        P->MaxIdxAllowed = IDX_998;
        T550Log(&P->Log, "speed bin %u: max 998 MHz", P->SpeedBin);
    }
    if (P->CfgDisableTurbo) {
        P->MaxIdxAllowed = min(P->MaxIdxAllowed, IDX_800);
        (VOID)RtlStringCbCopyA(P->NoTurboReason, sizeof(P->NoTurboReason), "disabled in settings");
    }
    return STATUS_SUCCESS;
}

VOID DvfsDeinit(PPLAT P)
{
    T550SpmiClose(&P->S1);
    T550SpmiClose(&P->S2);
    T550SpmiClose(&P->L3);
    T550SpmiClose(&P->L7);
    T550MmioUnmap(&P->Apcs);
    T550MmioUnmap(&P->Pll);
    T550MmioUnmap(&P->Saw2);
    T550MmioUnmap(&P->MemAcc);
    T550MmioUnmap(&P->Qfprom);
    T550MmioUnmap(&P->Qfprom2);
}

VOID DvfsStatus(PPLAT P, T550_TEXT *T)
{
    BOOLEAN en7 = FALSE;

    T550Text(T, "CPU clock      : %u MHz (table %u kHz)\r\n",
             P->HwOk ? CfgToKhz(P, T550Rd(&P->Apcs, APCS_CFG_RCGR)) / 1000 : 0, g_Freq[P->CurIdx].Khz);
    T550Text(T, "CPU voltage    : %u mV (set %u mV), mem-acc %03x\r\n", DvfsReadApcUv(P) / 1000,
             P->CurApcUv / 1000, P->MemAcc.Va != NULL ? (T550Rd(&P->MemAcc, 0) & MEMACC_MASK) : 0);
    T550Text(T, "CX / MX        : %u / %u mV (votes %u / %u, floors %u / %u)\r\n",
             PmicSmpsUv(&P->S1, NULL) / 1000, PmicLdoUv(&P->L3, NULL) / 1000,
             P->CxVote, P->MxVote, P->CxFloor, P->MxFloor);
    T550Text(T, "L7 (PLL 1.8 V) : %u mV\r\n", PmicLdoUv(&P->L7, &en7) / 1000);
    T550Text(T, "Max allowed    : %u MHz   voltage control: %s   TURBO: %s\r\n",
             g_Freq[P->MaxIdxAllowed].Khz / 1000, P->VoltOk ? "yes" : P->NoVoltReason,
             P->TurboOk ? "confirmed" : (P->NoTurboReason[0] != '-' ? P->NoTurboReason : "not used yet"));
    T550Text(T, "Open-loop      : SVS %u  NOM %u  TURBO %u mV (fuse steps %d %d %d, +50 mV Samsung boost)\r\n",
             P->CornerUv[1] / 1000, P->CornerUv[2] / 1000, P->CornerUv[3] / 1000,
             P->FuseSteps[1], P->FuseSteps[2], P->FuseSteps[3]);
    T550Text(T, "Boot state     : %u MHz, %u mV, CX %u mV, MX %u mV\r\n", P->BootKhz / 1000,
             P->BootApcUv / 1000, P->BootCxUv / 1000, P->BootMxUv / 1000);
    T550Text(T, "RPM            : %s%s, requests %u, acks %u, errors %u, last ack %u us%s%s\r\n",
             P->Rpm.Ready ? "open" : "closed",
             P->Rpm.Ready ? (P->Rpm.InfoExt != 0 ? " (channel in RPM message RAM)" : " (channel in SMEM)") : "",
             P->Rpm.Requests, P->Rpm.Acks, P->Rpm.Errors,
             P->Rpm.LastAckUs, P->Rpm.LastError[0] ? ", last error: " : "", P->Rpm.LastError);
    T550Text(T, "Sensor rail    : L17 2.85 V %s (needed by the rotation sensor)\r\n",
             P->SensorRailOk ? "switched on" : "NOT switched on");
}
