/*
 * gov.c - CPU frequency governor modelled on Android's "interactive"
 * governor, plus the stock msm-thermal limits.
 *
 * Load = busiest CPU's non-idle share over the last sample, from
 * ZwQuerySystemInformation(SystemProcessorPerformanceInformation).
 */
#include "plat.h"

typedef struct _SPPI {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;   /* includes idle time */
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG         InterruptCount;
} SPPI;

#define SystemProcessorPerformanceInformation 8

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(
    _In_ ULONG SystemInformationClass,
    _Out_writes_bytes_opt_(SystemInformationLength) PVOID SystemInformation,
    _In_ ULONG SystemInformationLength,
    _Out_opt_ PULONG ReturnLength);

#define GOV_PERIOD_US           30000
#define GO_HISPEED_LOAD         90
#define HISPEED_IDX             IDX_998
#define MIN_SAMPLE_US           80000
#define ABOVE_HISPEED_DELAY_US  40000
#define THERMAL_EVERY           8       /* ticks: about 250 ms like stock poll-ms */

/* target load per frequency (percent) */
static const ULONG s_TargetLoad[NFREQ] = { 75, 75, 80, 85, 90, 90, 90 };

static ULONG KhzToIdxCeil(ULONG Khz)
{
    ULONG i;

    for (i = 0; i < NFREQ; i++) {
        if (g_Freq[i].Khz >= Khz) {
            return i;
        }
    }
    return NFREQ - 1;
}

static ULONG KhzToIdxFloor(ULONG Khz)
{
    ULONG i, r = 0;

    for (i = 0; i < NFREQ; i++) {
        if (g_Freq[i].Khz <= Khz) {
            r = i;
        }
    }
    return r;
}

static ULONG SampleLoad(PPLAT P)
{
    SPPI    *cur = (SPPI *)P->PerfBuf;
    SPPI    *prev = (SPPI *)P->PrevPerf;
    ULONG    ret = 0, i, n, maxLoad = 0;
    NTSTATUS s;

    s = ZwQuerySystemInformation(SystemProcessorPerformanceInformation, cur, P->PerfBufSize, &ret);
    if (!NT_SUCCESS(s) || ret < sizeof(SPPI)) {
        return P->Load;
    }
    n = ret / sizeof(SPPI);
    if (n > P->NumCpu) {
        n = P->NumCpu;
    }
    for (i = 0; i < n; i++) {
        LONGLONG idle = cur[i].IdleTime.QuadPart - prev[i].IdleTime.QuadPart;
        LONGLONG total = (cur[i].KernelTime.QuadPart - prev[i].KernelTime.QuadPart) +
                         (cur[i].UserTime.QuadPart - prev[i].UserTime.QuadPart);
        ULONG    load = 0;

        if (total > 0) {
            if (idle < 0) {
                idle = 0;
            }
            if (idle > total) {
                idle = total;
            }
            load = (ULONG)(((total - idle) * 100) / total);
        }
        if (i < ARRAYSIZE(P->LoadCpu)) {
            P->LoadCpu[i] = load;
        }
        if (load > maxLoad) {
            maxLoad = load;
        }
    }
    RtlCopyMemory(prev, cur, n * sizeof(SPPI));
    return maxLoad;
}

static VOID ThermalUpdate(PPLAT P)
{
    PTSENS S = &P->Tsens;
    LONG   t = -1000;
    ULONG  i;

    TsensRead(P);
    for (i = 0; i < TSENS_N; i++) {
        if ((g_TsensHwId[i] == 4 || g_TsensHwId[i] == 5) && S->Valid[i] && S->DegC[i] > t) {
            t = S->DegC[i];
        }
    }
    P->CpuTempValid = (t > -1000);
    if (!P->CpuTempValid) {
        P->ThermalCapIdx = IDX_998;     /* no temperature: stay below the top speeds */
        P->ThermalFloorIdx = 0;
        return;
    }
    P->CpuTemp = t;

    /* stock msm-thermal: limit 80 C, hysteresis 10 C, freq-step 2 */
    if (t >= 80) {
        P->ThermalCapIdx = (P->ThermalCapIdx > IDX_400 + 2) ? P->ThermalCapIdx - 2 : IDX_400;
    } else if (t < 70) {
        P->ThermalCapIdx = min(P->ThermalCapIdx + 2, (ULONG)IDX_TOP);
    }
    /* core-limit-temp 85 C (stock takes a core offline): cap at 800 MHz instead */
    if (t >= 85 && P->ThermalCapIdx > IDX_800) {
        P->ThermalCapIdx = IDX_800;
    }
    /* freq-mitigation 105 C -> 400 MHz, hysteresis 15 C */
    if (t >= 105) {
        P->Hot105 = TRUE;
    } else if (t < 90) {
        P->Hot105 = FALSE;
    }
    /* vdd-restriction below 5 C (hysteresis 10 C): keep at least the NOM corner */
    if (t < 5) {
        P->ThermalFloorIdx = IDX_533;
    } else if (t > 15) {
        P->ThermalFloorIdx = 0;
    }
}

static VOID GovTick(PVOID Context)
{
    PPLAT     P = (PPLAT)Context;
    ULONGLONG now;
    ULONG     load, cur, target, maxIdx, minIdx, mode, userMax;

    load = SampleLoad(P);       /* outside the lock: worker-only data */

    KeAcquireGuardedMutex(&P->Lock);

    now = T550NowUs();
    P->Load = load;
    if (P->TickCount++ % THERMAL_EVERY == 0) {
        ThermalUpdate(P);
    }
    cur = P->CurIdx;
    P->TimeInIdxUs[cur] += now - P->IdxSinceUs;
    P->IdxSinceUs = now;

    if (!P->HwOk) {
        KeReleaseGuardedMutex(&P->Lock);
        return;
    }

    /* limits */
    mode = (ULONG)InterlockedCompareExchange(&P->Mode, 0, 0);
    userMax = (ULONG)InterlockedCompareExchange(&P->UserMaxKhz, 0, 0);
    maxIdx = P->MaxIdxAllowed;
    if (!P->PllOk || (P->Rpm.Ready == FALSE)) {
        maxIdx = min(maxIdx, (ULONG)IDX_800);
    }
    maxIdx = min(maxIdx, P->ThermalCapIdx);
    if (P->Hot105) {
        maxIdx = min(maxIdx, (ULONG)IDX_400);
    }
    if (userMax != 0) {
        maxIdx = min(maxIdx, KhzToIdxFloor(userMax));
    }
    if (P->CfgMaxKhz != 0) {
        maxIdx = min(maxIdx, KhzToIdxFloor(P->CfgMaxKhz));
    }
    if (mode == T550_PLAT_MODE_SAVER || mode == T550_PLAT_MODE_FIXED) {
        maxIdx = min(maxIdx, (ULONG)IDX_800);
    }
    minIdx = KhzToIdxCeil(P->CfgMinKhz);
    minIdx = max(minIdx, P->ThermalFloorIdx);
    if (mode == T550_PLAT_MODE_FIXED) {
        minIdx = IDX_800;
    }
    if (minIdx > maxIdx) {
        minIdx = maxIdx;
    }

    /* interactive-style choice */
    if (mode == T550_PLAT_MODE_MAX || mode == T550_PLAT_MODE_FIXED) {
        target = maxIdx;
    } else {
        if (load >= GO_HISPEED_LOAD && cur < HISPEED_IDX) {
            target = HISPEED_IDX;
            P->HispeedSinceUs = now;
        } else {
            ULONGLONG want = (ULONGLONG)g_Freq[cur].Khz * load;
            ULONG     i;

            target = NFREQ - 1;
            for (i = 0; i < NFREQ; i++) {
                if ((ULONGLONG)g_Freq[i].Khz * s_TargetLoad[i] >= want) {
                    target = i;
                    break;
                }
            }
            /* above_hispeed_delay */
            if (target > HISPEED_IDX && target > cur && now - P->HispeedSinceUs < ABOVE_HISPEED_DELAY_US) {
                target = max(cur, (ULONG)HISPEED_IDX);
            }
        }
        /* min_sample_time before going down */
        if (target >= cur) {
            P->HoldUntilUs = now + MIN_SAMPLE_US;
        } else if (now < P->HoldUntilUs) {
            target = cur;
        }
    }
    if (target > maxIdx) {
        target = maxIdx;
    }
    if (target < minIdx) {
        target = minIdx;
    }

    if (target != cur) {
        NTSTATUS s = DvfsSetIndex(P, target);

        if (!NT_SUCCESS(s) && target > cur) {
            /* could not go up (e.g. TURBO refused): limits are updated, retry later */
            T550Log(&P->Log, "gov: %u -> %u kHz refused (0x%08x)", g_Freq[cur].Khz, g_Freq[target].Khz, s);
        }
        if (P->CurIdx >= HISPEED_IDX && cur < HISPEED_IDX) {
            P->HispeedSinceUs = now;
        }
    }
    DvfsMaintenance(P);
    KeReleaseGuardedMutex(&P->Lock);
}

NTSTATUS GovStart(PPLAT P)
{
    NTSTATUS s;
    ULONG    ret = 0;

    P->NumCpu = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (P->NumCpu == 0 || P->NumCpu > 64) {
        P->NumCpu = 4;
    }
    P->PerfBufSize = P->NumCpu * sizeof(SPPI);
#pragma warning(push)
#pragma warning(disable: 4996)
    P->PerfBuf = ExAllocatePoolWithTag(NonPagedPoolNx, P->PerfBufSize, T550_POOL_TAG);
    P->PrevPerf = ExAllocatePoolWithTag(NonPagedPoolNx, P->PerfBufSize, T550_POOL_TAG);
#pragma warning(pop)
    if (P->PerfBuf == NULL || P->PrevPerf == NULL) {
        GovStop(P);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(P->PerfBuf, P->PerfBufSize);
    RtlZeroMemory(P->PrevPerf, P->PerfBufSize);
    (VOID)ZwQuerySystemInformation(SystemProcessorPerformanceInformation, P->PrevPerf, P->PerfBufSize, &ret);

    P->ThermalCapIdx = IDX_TOP;
    P->ThermalFloorIdx = 0;
    P->TickCount = 0;
    P->IdxSinceUs = T550NowUs();
    P->HoldUntilUs = P->IdxSinceUs + 2000000;   /* stay at the boot speed for 2 s */

    s = T550WorkerStart(&P->Worker, GOV_PERIOD_US, FALSE, LOW_REALTIME_PRIORITY, GovTick, P);
    if (!NT_SUCCESS(s)) {
        GovStop(P);
        return s;
    }
    P->WorkerRunning = TRUE;
    return STATUS_SUCCESS;
}

VOID GovStop(PPLAT P)
{
    if (P->WorkerRunning) {
        T550WorkerStop(&P->Worker);
        P->WorkerRunning = FALSE;
    }
    if (P->PerfBuf != NULL) {
        ExFreePoolWithTag(P->PerfBuf, T550_POOL_TAG);
        P->PerfBuf = NULL;
    }
    if (P->PrevPerf != NULL) {
        ExFreePoolWithTag(P->PrevPerf, T550_POOL_TAG);
        P->PrevPerf = NULL;
    }
}

VOID GovStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *modes[] = { "auto (by load)", "battery saver (max 800 MHz)", "maximum", "fixed 800 MHz" };
    ULONG     mode = (ULONG)InterlockedCompareExchange(&P->Mode, 0, 0);
    ULONG     i;
    ULONGLONG total = 0;

    T550Text(T, "Mode           : %s, user cap %u MHz\r\n", mode < 4 ? modes[mode] : "?",
             (ULONG)InterlockedCompareExchange(&P->UserMaxKhz, 0, 0) / 1000);
    T550Text(T, "Load           : %u %% (CPU0-3: %u %u %u %u)\r\n", P->Load,
             P->LoadCpu[0], P->LoadCpu[1], P->LoadCpu[2], P->LoadCpu[3]);
    T550Text(T, "Thermal        : CPU %d C%s, cap %u MHz%s%s\r\n", P->CpuTemp,
             P->CpuTempValid ? "" : " (no reading)", g_Freq[P->ThermalCapIdx].Khz / 1000,
             P->Hot105 ? ", EMERGENCY 400 MHz" : "", P->ThermalFloorIdx ? ", cold: min 533 MHz" : "");
    T550Text(T, "Changes        : %u, failures %u\r\n", P->Transitions, P->Failures);
    for (i = 0; i < NFREQ; i++) {
        total += P->TimeInIdxUs[i];
    }
    T550Text(T, "Time at speed  :");
    for (i = 0; i < NFREQ; i++) {
        ULONG pct = total ? (ULONG)((P->TimeInIdxUs[i] * 100) / total) : 0;

        T550Text(T, " %u:%u%%", g_Freq[i].Khz / 1000, pct);
    }
    T550Text(T, "\r\n");
}
