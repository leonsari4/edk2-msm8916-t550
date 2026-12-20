/*
 * plat.h - T550 platform driver: CPU frequency/voltage scaling by load,
 * thermal limits, RPM (resource power manager) votes.
 *
 * All values below come from the stock SM-T550 kernel (LineageOS
 * android_kernel_samsung_msm8916, cm-14.1) and its device tree:
 *   clock-a53-8916   qcom,speed0-bin-v0, safe-freq 400 MHz
 *   cpr-regulator    fuse corners, ceilings/floors, CONFIG_APC_CPR_QUOT_BOOST
 *   mem-acc          corner-acc-map
 *   spm-regulator    PM8916 S2 (ULT HF buck, SID 1, base 0x1700)
 *   msm-thermal      limits 80/85/105 degC
 */
#ifndef PLAT_H
#define PLAT_H

#include "../common/t550hw.h"
#include <initguid.h>
#include "../common/t550ioctl.h"

/* ------------------------------------------------------------------ */
/* frequency table (stock speed0-bin-v0)                              */
/* ------------------------------------------------------------------ */
#define NFREQ           7

typedef struct _FREQ_ENTRY {
    ULONG Khz;
    ULONG Corner;      /* virtual corner 1..7 */
    ULONG Fuse;        /* fuse corner 1 SVS, 2 NOM, 3 TURBO (stock corner map 1 1 2 2 3 3 3) */
    ULONG Src;         /* APCS mux source: 4 = GPLL0 (800 MHz), 5 = A53 PLL */
    ULONG DivField;    /* APCS mux divider field = 2*div - 1 */
    ULONG PllL;        /* A53 PLL L value (19.2 MHz * L), 0 if GPLL0 */
} FREQ_ENTRY;

#define FUSE_SVS        1
#define FUSE_NOM        2
#define FUSE_TURBO      3

#define IDX_400         1   /* safe frequency */
#define IDX_533         2
#define IDX_800         3
#define IDX_998         4
#define IDX_TOP         (NFREQ - 1)

extern const FREQ_ENTRY g_Freq[NFREQ];

/* ------------------------------------------------------------------ */
/* RPM / SMD                                                          */
/* ------------------------------------------------------------------ */
typedef struct _RPM {
    BOOLEAN    Ready;
    BOOLEAN    Broken;          /* a request failed: no more RPM use */
    T550_MMIO  Smem;            /* 0x86300000, 1 MiB; IPC doorbell is PLAT.Apcs + 8 */
    T550_MMIO  MsgRam;          /* 0x00060000, 32 KiB: RPM message RAM (SMEM aux region) */
    PT550_MMIO InfoRgn;         /* &Smem or &MsgRam: where the port info is */
    PT550_MMIO FifoRgn;         /* &Smem or &MsgRam: where the FIFOs are */
    ULONG      InfoExt;         /* aux base of the info / FIFO items (0 = SMEM) */
    ULONG      FifoExt;
    ULONG      InfoOff;         /* port info (2 x 11 words), offset in InfoRgn */
    ULONG      TxOff;           /* TX FIFO, offset in FifoRgn */
    ULONG      RxOff;           /* RX FIFO, offset in FifoRgn */
    ULONG      FifoSize;        /* per direction */
    ULONG      Cid;
    ULONG      MsgId;
    ULONG      Requests;
    ULONG      Acks;
    ULONG      Errors;
    ULONG      LastAckUs;
    ULONG      SblVersion;
    ULONG      RemoteState;
    ULONG      Stale;           /* stale bytes found at open */
    CHAR       LastError[96];
} RPM, *PRPM;

/* RPM resource types and keys (little-endian ASCII) */
#define RPM_TYPE_SMPA   0x61706D73  /* "smpa" */
#define RPM_TYPE_LDOA   0x616F646C  /* "ldoa" */
#define RPM_KEY_SWEN    0x6E657773  /* "swen" */
#define RPM_KEY_UV      0x00007675  /* "uv"   */
#define RPM_KEY_CORN    0x6E726F63  /* "corn" */

/* corner values as sent to the RPM (rpm-smd-regulator: level - 1) */
#define RPM_CORNER_SVS_SOC      3
#define RPM_CORNER_NORMAL       4
#define RPM_CORNER_TURBO        5
#define RPM_CORNER_SUPER_TURBO  6

typedef struct _RPM_KVP {
    ULONG Key;
    ULONG Value;
} RPM_KVP;

/* ------------------------------------------------------------------ */
/* temperature (TSENS v0.1)                                           */
/* ------------------------------------------------------------------ */
#define TSENS_N         5

typedef struct _TSENS {
    BOOLEAN   Present;          /* hardware enabled by the boot firmware */
    T550_MMIO Srot;             /* 0x004A8000 */
    T550_MMIO Tm;               /* 0x004A9000 */
    ULONG     Mode;
    ULONG     CalWord[3];       /* QFPROM 0x5C0D0, 0x5C0D4, 0x5C0EC */
    LONG      Slope[TSENS_N];
    LONG      Offset[TSENS_N];
    LONG      DegC[TSENS_N];    /* last reading */
    BOOLEAN   Valid[TSENS_N];
    ULONG     Code[TSENS_N];
} TSENS, *PTSENS;

extern const ULONG g_TsensHwId[TSENS_N];

/* ------------------------------------------------------------------ */
/* voltage rails                                                      */
/* ------------------------------------------------------------------ */
#define APC_MIN_UV      1050000     /* stock S2 regulator-min-microvolt */
#define APC_MAX_UV      1350000     /* stock S2 regulator-max-microvolt */

/* ------------------------------------------------------------------ */
/* device context                                                     */
/* ------------------------------------------------------------------ */
typedef struct _PLAT {
    WDFDEVICE        Device;
    T550_LOG         Log;
    KGUARDED_MUTEX   Lock;          /* hardware access + state */

    /* registry settings */
    ULONG            CfgMaxKhz;     /* 0 = no cap */
    ULONG            CfgMinKhz;
    ULONG            CfgMode;
    ULONG            CfgDisableTurbo;

    /* mappings */
    T550_MMIO        Apcs;          /* 0x0B011000: IPC, mux */
    T550_MMIO        Pll;           /* 0x0B016000: A53 PLL */
    T550_MMIO        MemAcc;        /* 0x01946000 */
    T550_MMIO        Qfprom;        /* 0x00058000 */
    T550_MMIO        Qfprom2;       /* 0x0005C000 */
    T550_MMIO        Saw2;          /* 0x0B012000: L2 SAW2 (checked, never written) */
    T550_SPMI_PERIPH S1;            /* CX   0x11400 */
    T550_SPMI_PERIPH S2;            /* APC  0x11700 */
    T550_SPMI_PERIPH L3;            /* MX   0x14200 */
    T550_SPMI_PERIPH L7;            /* PLL 1.8 V 0x14600 */

    RPM              Rpm;
    TSENS            Tsens;

    /* state found at start */
    BOOLEAN          HwOk;          /* mappings ready, boot state understood */
    BOOLEAN          VoltOk;        /* APC voltage can be set and read back */
    BOOLEAN          TurboOk;       /* MX vote for TURBO confirmed */
    BOOLEAN          PllOk;         /* PLL supplies OK (L7 on, CX vote) */
    BOOLEAN          SensorRailOk;  /* L17 (accelerometer supply) voted on */
    BOOLEAN          PonShutdown;   /* PS_HOLD set to "shut down" for a power-off */
    T550_SPMI_PERIPH Pon;           /* PM8916 PON 0x00800 (PS_HOLD reset type) */
    T550_MMIO        Usb;           /* 0x078D9000: USB controller, status reads only */
    ULONG            BootCfg;       /* mux CFG at start */
    ULONG            BootApcUv;
    ULONG            BootCxUv;
    ULONG            BootMxUv;
    ULONG            BootMemAcc;
    ULONG            BootKhz;
    ULONG            BootIdx;
    UCHAR            ApcRange;      /* 0: 12.5 mV steps from 375 mV, 1: 25 mV steps from 750 mV */
    UCHAR            ApcType, ApcSubtype, ApcStepCtrl;
    ULONG            Saw2Version, Saw2Id, Saw2SpmCtl, Saw2AvsCtl, Saw2Vctl, Saw2PmicSts;
    CHAR             NoVoltReason[64];
    CHAR             NoTurboReason[64];
    ULONG            ApcStepRate;   /* uV per us (stock formula) */

    /* fuses */
    ULONG            FuseRow27Lo, FuseRow27Hi, FuseRow0Hi, FuseRow1Hi;
    LONG             FuseSteps[4];  /* signed open-loop steps per fuse corner */
    ULONG            SpeedBin;
    BOOLEAN          CprDisabledFuse;
    BOOLEAN          MemAccOverride;
    ULONG            CornerUv[4];   /* open-loop voltage per fuse corner (1..3) */
    ULONG            MemAccMap[4];  /* per fuse corner */

    /* current operating point */
    ULONG            CurIdx;
    ULONG            CurApcUv;
    ULONG            CurFuse;       /* fuse corner the voltage/mem-acc is set for */
    ULONG            MxVote;        /* current RPM corner vote for MX, 0 = none */
    ULONG            CxVote;
    ULONG            MxFloor;       /* lowest MX vote that keeps L3 >= boot level */
    ULONG            CxFloor;
    ULONGLONG        TurboLeftUs;   /* time the CPU left TURBO (for MX hysteresis) */
    ULONG            MaxIdxAllowed; /* hardware/fuse limit */

    /* governor */
    T550_WORKER      Worker;
    BOOLEAN          WorkerRunning;
    ULONG            NumCpu;
    PVOID            PerfBuf;
    ULONG            PerfBufSize;
    PVOID            PrevPerf;
    ULONGLONG        LastSampleUs;
    ULONG            Load;          /* max per-CPU load, percent */
    ULONG            LoadCpu[8];
    ULONGLONG        HoldUntilUs;   /* min_sample_time */
    ULONGLONG        HispeedSinceUs;
    ULONG            TickCount;
    ULONG            ThermalCapIdx;
    ULONG            ThermalFloorIdx;
    LONG             CpuTemp;
    BOOLEAN          CpuTempValid;
    BOOLEAN          Hot105;
    ULONG            Transitions;
    ULONG            Failures;
    ULONGLONG        TimeInIdxUs[NFREQ];
    ULONGLONG        IdxSinceUs;
    volatile LONG    Mode;          /* T550_PLAT_MODE_* */
    volatile LONG    UserMaxKhz;
} PLAT, *PPLAT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PLAT, PlatGet)

/* rpm.c */
NTSTATUS RpmOpen(_Inout_ PPLAT P);
VOID     RpmClose(_Inout_ PPLAT P);
NTSTATUS RpmVote(_Inout_ PPLAT P, ULONG Type, ULONG Id, _In_reads_(Count) const RPM_KVP *Kvp, ULONG Count);

/* dvfs.c */
NTSTATUS DvfsInit(_Inout_ PPLAT P);
VOID     DvfsDeinit(_Inout_ PPLAT P);
NTSTATUS DvfsSetIndex(_Inout_ PPLAT P, ULONG Idx);
NTSTATUS DvfsVoteMx(_Inout_ PPLAT P, ULONG Corner);
VOID     DvfsInitVotes(_Inout_ PPLAT P);
VOID     DvfsMaintenance(_Inout_ PPLAT P);
VOID     DvfsRestoreBoot(_Inout_ PPLAT P);
ULONG    DvfsReadApcUv(_Inout_ PPLAT P);
ULONG    PmicLdoUv(_In_ PT550_SPMI_PERIPH Ldo, _Out_opt_ BOOLEAN *Enabled);
ULONG    PmicSmpsUv(_In_ PT550_SPMI_PERIPH Smps, _Out_opt_ BOOLEAN *Enabled);
VOID     DvfsStatus(_In_ PPLAT P, _Inout_ T550_TEXT *T);

/* tsens.c */
NTSTATUS TsensInit(_Inout_ PPLAT P);
VOID     TsensDeinit(_Inout_ PPLAT P);
VOID     TsensRead(_Inout_ PPLAT P);
VOID     TsensStatus(_In_ PPLAT P, _Inout_ T550_TEXT *T);

/* gov.c */
NTSTATUS GovStart(_Inout_ PPLAT P);
VOID     GovStop(_Inout_ PPLAT P);
VOID     GovStatus(_In_ PPLAT P, _Inout_ T550_TEXT *T);

#endif /* PLAT_H */
