/*
 * rpm.c - requests to the RPM (resource power manager) over SMD.
 *
 * Port of Linux qcom_smd.c (word-sized channel info) + qcom_smd_rpm.c, with
 * the channel lookup of lk2nd smd.c/smem.c.  The channel table is in SMEM
 * (0x86300000, reserved by the T550 UEFI); on MSM8916 the rpm_requests port
 * info and FIFOs are SMEM items whose "aux base" is 0x60000: they live in
 * the RPM message RAM, not in SMEM (Linux msm8916.dtsi rpm_msg_ram =
 * qcom_smem region 1; lk2nd smem_get_alloc_entry: base_ext + offset).
 * We poll for the acknowledgement instead of using the IPC interrupt.
 *
 * Only aligned 32-bit accesses are made (both areas are mapped uncached).
 */
#include "plat.h"

#define SMEM_PHYS               0x86300000ULL
#define SMEM_SIZE               0x00100000
#define SMEM_VERSION_INFO       0x40        /* after 4 proc_comm entries */
#define SMEM_SBL_VERSION_INDEX  7
#define SMEM_GLOBAL_HEAP_VER    11
#define SMEM_ALLOC_INFO         0xD0        /* + item * 16: allocated, offset, size, base_ext */
#define SMEM_ITEM_COUNT         512
#define SMEM_AUX_MASK           0xFFFFFFFCu /* base_ext bits 1:0 are reserved */
#define RPM_MSG_RAM_PHYS        0x00060000ULL
#define RPM_MSG_RAM_SIZE        0x00008000

#define SMEM_CHANNEL_ALLOC_TBL  13
#define SMEM_SMD_BASE_ID        14
#define SMEM_SMD_FIFO_BASE_ID   338
#define SMD_ALLOC_ENTRY_SIZE    32          /* name[20], cid, flags, ref_count */
#define SMD_EDGE_APPS_RPM       0x0F
#define SMD_FLAG_PACKET         (1u << 9)

/* stream states */
#define SMD_CLOSED      0
#define SMD_OPENING     1
#define SMD_OPENED      2
#define SMD_FLUSHING    3

/* struct smd_channel_info_word: 11 words; TX at +0, RX at +44 */
#define CH_TX           0
#define CH_RX           44
#define F_STATE         0
#define F_DSR           4
#define F_CTS           8
#define F_CD            12
#define F_RI            16
#define F_FHEAD         20
#define F_FTAIL         24
#define F_FSTATE        28
#define F_FBLOCKREAD    32
#define F_TAIL          36
#define F_HEAD          40
#define INFO_SIZE       88

#define SMD_PKT_HDR     20
#define RPM_SERVICE_REQ 0x00716572  /* "req" */
#define RPM_MSG_ID      0x2367736D  /* "msg#" */
#define RPM_MSG_ERR     0x00727265  /* "err" */
#define RPM_ACK_TIMEOUT_US  500000

#define APCS_IPC        0x8         /* APCS_ALIAS0_IPC_INTERRUPT, bit 0 = RPM */

static ULONG InfoRd(PRPM R, ULONG Ch, ULONG F)
{
    return T550Rd(R->InfoRgn, R->InfoOff + Ch + F);
}

static VOID InfoWr(PRPM R, ULONG Ch, ULONG F, ULONG V)
{
    T550Wr(R->InfoRgn, R->InfoOff + Ch + F, V);
}

static VOID RpmNotify(PPLAT P)
{
    KeMemoryBarrier();
    T550Wr(&P->Apcs, APCS_IPC, 1);
}

static VOID RpmFail(PPLAT P, const CHAR *Why)
{
    PRPM R = &P->Rpm;

    R->Broken = TRUE;
    R->Ready = FALSE;
    R->Errors++;
    (VOID)RtlStringCbCopyA(R->LastError, sizeof(R->LastError), Why);
    T550Log(&P->Log, "RPM: %s", Why);
}

/*
 * Look up an SMEM item of the global heap (Linux qcom_smem_get_global).
 * The item is either in SMEM itself (aux base 0) or in the RPM message RAM
 * (aux base 0x60000).  Returns FALSE if absent or out of bounds; *Ext gets
 * the aux base in every case where the item is allocated.
 */
static BOOLEAN SmemItem(PRPM R, ULONG Item, PT550_MMIO *Rgn, ULONG *Off, ULONG *Size, ULONG *Ext)
{
    ULONG      a = SMEM_ALLOC_INFO + Item * 16;
    ULONG      allocated, offset, size, ext, limit;
    PT550_MMIO rgn;

    *Ext = 0;
    if (Item >= SMEM_ITEM_COUNT) {
        return FALSE;
    }
    allocated = T550Rd(&R->Smem, a + 0);
    offset    = T550Rd(&R->Smem, a + 4);
    size      = T550Rd(&R->Smem, a + 8);
    ext       = T550Rd(&R->Smem, a + 12) & SMEM_AUX_MASK;
    if (allocated == 0) {
        return FALSE;
    }
    *Ext = ext;
    if (ext == 0) {
        rgn = &R->Smem;
        limit = SMEM_SIZE;
    } else if (ext == (ULONG)RPM_MSG_RAM_PHYS && R->MsgRam.Va != NULL) {
        rgn = &R->MsgRam;
        limit = RPM_MSG_RAM_SIZE;
    } else {
        return FALSE;
    }
    if (offset >= limit || size > limit - offset || (offset & 3) != 0) {
        return FALSE;
    }
    *Rgn = rgn;
    *Off = offset;
    *Size = size;
    return TRUE;
}

static VOID SmdSetState(PPLAT P, ULONG State)
{
    PRPM  R = &P->Rpm;
    ULONG open = (State == SMD_OPENED) ? 1 : 0;

    InfoWr(R, CH_TX, F_DSR, open);
    InfoWr(R, CH_TX, F_CTS, open);
    InfoWr(R, CH_TX, F_CD, open);
    InfoWr(R, CH_TX, F_STATE, State);
    InfoWr(R, CH_TX, F_FSTATE, 1);
    RpmNotify(P);
}

static VOID SmdReset(PPLAT P)
{
    PRPM R = &P->Rpm;

    InfoWr(R, CH_TX, F_STATE, SMD_CLOSED);
    InfoWr(R, CH_TX, F_DSR, 0);
    InfoWr(R, CH_TX, F_CTS, 0);
    InfoWr(R, CH_TX, F_CD, 0);
    InfoWr(R, CH_TX, F_RI, 0);
    InfoWr(R, CH_TX, F_FHEAD, 0);
    InfoWr(R, CH_TX, F_FTAIL, 0);
    InfoWr(R, CH_TX, F_FSTATE, 1);
    InfoWr(R, CH_TX, F_FBLOCKREAD, 1);
    InfoWr(R, CH_TX, F_HEAD, 0);
    InfoWr(R, CH_RX, F_TAIL, 0);
    RpmNotify(P);
}

static BOOLEAN SmdWaitRemote(PPLAT P, ULONG A, ULONG B, ULONG TimeoutMs)
{
    PRPM      R = &P->Rpm;
    ULONGLONG end = T550NowUs() + (ULONGLONG)TimeoutMs * 1000;

    for (;;) {
        ULONG st = InfoRd(R, CH_RX, F_STATE);

        R->RemoteState = st;
        if (st == A || st == B) {
            return TRUE;
        }
        if (T550NowUs() > end) {
            return FALSE;
        }
        T550SleepMs(1);
    }
}

static BOOLEAN NameIsRpmRequests(PRPM R, ULONG Off)
{
    /* "rpm_requests\0" as little-endian words */
    static const ULONG want[4] = { 0x5F6D7072, 0x75716572, 0x73747365, 0x00000000 };
    ULONG i;

    for (i = 0; i < 3; i++) {
        if (T550Rd(&R->Smem, Off + 4 * i) != want[i]) {
            return FALSE;
        }
    }
    /* the 13th byte must be the terminator */
    return (T550Rd(&R->Smem, Off + 12) & 0xFF) == 0;
}

NTSTATUS RpmOpen(PPLAT P)
{
    PRPM     R = &P->Rpm;
    NTSTATUS   s;
    ULONG      tblOff, tblSize, n, i, ext;
    ULONG      infoSize, fifoOff, fifoSize;
    PT550_MMIO rgn = NULL;
    BOOLEAN    found = FALSE;
    ULONG      head, tail;

    RtlZeroMemory(R, sizeof(*R));
    R->MsgId = 1;

    s = T550MmioMap(&R->Smem, SMEM_PHYS, SMEM_SIZE);
    if (!NT_SUCCESS(s)) {
        RpmFail(P, "cannot map SMEM");
        return s;
    }
    s = T550MmioMap(&R->MsgRam, RPM_MSG_RAM_PHYS, RPM_MSG_RAM_SIZE);
    if (!NT_SUCCESS(s)) {
        RtlZeroMemory(&R->MsgRam, sizeof(R->MsgRam));   /* SMEM-only items still work */
        T550Log(&P->Log, "RPM: cannot map the RPM message RAM (0x%08x)", s);
    }

    R->SblVersion = T550Rd(&R->Smem, SMEM_VERSION_INFO + 4 * SMEM_SBL_VERSION_INDEX);
    if ((R->SblVersion >> 16) != SMEM_GLOBAL_HEAP_VER) {
        RpmFail(P, "unexpected SMEM version");
        T550Log(&P->Log, "RPM: SMEM SBL version 0x%08x", R->SblVersion);
        return STATUS_NOT_SUPPORTED;
    }

    if (!SmemItem(R, SMEM_CHANNEL_ALLOC_TBL, &rgn, &tblOff, &tblSize, &ext) || rgn != &R->Smem) {
        RpmFail(P, "no SMD channel table");
        T550Log(&P->Log, "RPM: channel table item 13: aux base 0x%08x", ext);
        return STATUS_NOT_FOUND;
    }
    n = tblSize / SMD_ALLOC_ENTRY_SIZE;
    if (n > 64) {
        n = 64;
    }
    for (i = 0; i < n; i++) {
        ULONG e = tblOff + i * SMD_ALLOC_ENTRY_SIZE;
        ULONG cid = T550Rd(&R->Smem, e + 20);
        ULONG flags = T550Rd(&R->Smem, e + 24);
        ULONG ref = T550Rd(&R->Smem, e + 28);

        if (ref == 0 || (flags & 0xFF) != SMD_EDGE_APPS_RPM || !(flags & SMD_FLAG_PACKET)) {
            continue;
        }
        if (!NameIsRpmRequests(R, e)) {
            continue;
        }
        if (cid >= 64) {
            continue;
        }
        R->Cid = cid;
        found = TRUE;
        break;
    }
    if (!found) {
        RpmFail(P, "rpm_requests channel not found");
        return STATUS_NOT_FOUND;
    }

    infoSize = 0;
    if (!SmemItem(R, SMEM_SMD_BASE_ID + R->Cid, &rgn, &R->InfoOff, &infoSize, &R->InfoExt) ||
        infoSize != INFO_SIZE) {
        RpmFail(P, "bad channel info item");
        T550Log(&P->Log, "RPM: info item %u: aux base 0x%08x, size %u", SMEM_SMD_BASE_ID + R->Cid,
                R->InfoExt, infoSize);
        return STATUS_NOT_SUPPORTED;
    }
    R->InfoRgn = rgn;
    if (!SmemItem(R, SMEM_SMD_FIFO_BASE_ID + R->Cid, &rgn, &fifoOff, &fifoSize, &R->FifoExt)) {
        R->InfoRgn = NULL;
        RpmFail(P, "no channel FIFO item");
        T550Log(&P->Log, "RPM: FIFO item %u: aux base 0x%08x", SMEM_SMD_FIFO_BASE_ID + R->Cid, R->FifoExt);
        return STATUS_NOT_FOUND;
    }
    R->FifoSize = fifoSize / 2;
    if (R->FifoSize < 256 || (R->FifoSize & (R->FifoSize - 1)) != 0) {
        R->InfoRgn = NULL;
        RpmFail(P, "FIFO size not a power of two");
        return STATUS_NOT_SUPPORTED;
    }
    R->FifoRgn = rgn;
    R->TxOff = fifoOff;
    R->RxOff = fifoOff + R->FifoSize;
    T550Log(&P->Log, "RPM: channel cid %u, info at %s+0x%x, FIFO 2x%u bytes at %s+0x%x, remote state %u, "
            "local state %u", R->Cid, R->InfoExt ? "msgram" : "smem", R->InfoOff, R->FifoSize,
            R->FifoExt ? "msgram" : "smem", fifoOff, InfoRd(R, CH_RX, F_STATE), InfoRd(R, CH_TX, F_STATE));

    /* Linux: reset at channel creation, then OPENING -> OPENED handshake */
    SmdReset(P);
    T550SleepMs(20);
    SmdSetState(P, SMD_OPENING);
    if (!SmdWaitRemote(P, SMD_OPENING, SMD_OPENED, 1000)) {
        SmdSetState(P, SMD_CLOSED);
        RpmFail(P, "RPM did not enter opening state");
        return STATUS_IO_TIMEOUT;
    }
    SmdSetState(P, SMD_OPENED);
    if (!SmdWaitRemote(P, SMD_OPENED, SMD_OPENED, 1000)) {
        SmdSetState(P, SMD_CLOSED);
        RpmFail(P, "RPM did not enter opened state");
        return STATUS_IO_TIMEOUT;
    }

    /*
     * Start from where the RPM is: nothing pending in either direction.
     * (Normally both are already 0 after the reset.)
     */
    tail = InfoRd(R, CH_TX, F_TAIL);
    head = InfoRd(R, CH_TX, F_HEAD);
    if (tail != head) {
        if (tail >= R->FifoSize || (tail & 3) != 0) {
            SmdSetState(P, SMD_CLOSED);
            RpmFail(P, "RPM read index invalid");
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        InfoWr(R, CH_TX, F_HEAD, tail);
        R->Stale += (head - tail) & (R->FifoSize - 1);
    }
    head = InfoRd(R, CH_RX, F_HEAD);
    tail = InfoRd(R, CH_RX, F_TAIL);
    if (head != tail) {
        if (head >= R->FifoSize) {
            SmdSetState(P, SMD_CLOSED);
            RpmFail(P, "RPM write index invalid");
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        InfoWr(R, CH_RX, F_TAIL, head);
        R->Stale += (head - tail) & (R->FifoSize - 1);
    }
    if (R->Stale != 0) {
        T550Log(&P->Log, "RPM: skipped %u stale bytes", R->Stale);
    }
    R->Ready = TRUE;
    T550Log(&P->Log, "RPM: channel open");
    return STATUS_SUCCESS;
}

VOID RpmClose(PPLAT P)
{
    PRPM R = &P->Rpm;

    if (R->InfoRgn != NULL && R->InfoRgn->Va != NULL) {
        SmdSetState(P, SMD_CLOSED);
        SmdReset(P);
    }
    R->Ready = FALSE;
    R->InfoRgn = NULL;
    R->FifoRgn = NULL;
    T550MmioUnmap(&R->MsgRam);
    T550MmioUnmap(&R->Smem);
}

static ULONG TxAvail(PRPM R)
{
    ULONG head = InfoRd(R, CH_TX, F_HEAD);
    ULONG tail = InfoRd(R, CH_TX, F_TAIL);
    ULONG mask = R->FifoSize - 1;

    return mask - ((head - tail) & mask);
}

static BOOLEAN FifoWriteWords(PRPM R, const ULONG *W, ULONG Words)
{
    ULONG head = InfoRd(R, CH_TX, F_HEAD);
    ULONG i;

    if (head >= R->FifoSize || (head & 3) != 0) {
        return FALSE;
    }
    for (i = 0; i < Words; i++) {
        T550Wr(R->FifoRgn, R->TxOff + head, W[i]);
        head = (head + 4) & (R->FifoSize - 1);
    }
    KeMemoryBarrier();
    InfoWr(R, CH_TX, F_HEAD, head);
    return TRUE;
}

static UCHAR FifoRxByte(PRPM R, ULONG Off)
{
    ULONG w = T550Rd(R->FifoRgn, R->RxOff + (Off & ~3u));

    return (UCHAR)(w >> ((Off & 3) * 8));
}

static ULONG RxAvail(PRPM R)
{
    return (InfoRd(R, CH_RX, F_HEAD) - InfoRd(R, CH_RX, F_TAIL)) & (R->FifoSize - 1);
}

/*
 * Receive one packet if complete.  Returns TRUE and the payload when a whole
 * packet was consumed; *Len = 0 if the packet was too large and skipped.
 */
static BOOLEAN RxPacket(PPLAT P, UCHAR *Buf, ULONG BufSize, ULONG *Len)
{
    PRPM  R = &P->Rpm;
    ULONG mask = R->FifoSize - 1;
    ULONG tail, avail, pkt, i;

    InfoWr(R, CH_RX, F_FSTATE, 0);
    InfoWr(R, CH_RX, F_FHEAD, 0);

    avail = RxAvail(R);
    if (avail < SMD_PKT_HDR) {
        return FALSE;
    }
    tail = InfoRd(R, CH_RX, F_TAIL);
    if (tail >= R->FifoSize) {
        return FALSE;
    }
    pkt = 0;
    for (i = 0; i < 4; i++) {
        pkt |= (ULONG)FifoRxByte(R, (tail + i) & mask) << (8 * i);
    }
    if (pkt > R->FifoSize - SMD_PKT_HDR) {
        /* corrupt header: drop everything that is there */
        InfoWr(R, CH_RX, F_TAIL, InfoRd(R, CH_RX, F_HEAD));
        *Len = 0;
        return TRUE;
    }
    if (avail < SMD_PKT_HDR + pkt) {
        return FALSE;   /* wait for the rest */
    }
    tail = (tail + SMD_PKT_HDR) & mask;
    for (i = 0; i < pkt && i < BufSize; i++) {
        Buf[i] = FifoRxByte(R, (tail + i) & mask);
    }
    tail = (tail + pkt) & mask;
    KeMemoryBarrier();
    InfoWr(R, CH_RX, F_TAIL, tail);
    InfoWr(R, CH_RX, F_FTAIL, 1);
    if (InfoRd(R, CH_RX, F_FBLOCKREAD) == 0) {
        RpmNotify(P);
    }
    *Len = (pkt <= BufSize) ? pkt : 0;
    return TRUE;
}

static ULONG Le32(const UCHAR *b)
{
    return (ULONG)b[0] | ((ULONG)b[1] << 8) | ((ULONG)b[2] << 16) | ((ULONG)b[3] << 24);
}

/* Parse an RPM acknowledgement: 1 = ours and OK, -1 = ours with error, 0 = not ours */
static int ParseAck(PPLAT P, const UCHAR *B, ULONG Len, ULONG MsgId)
{
    ULONG   hlen, pos, end;
    BOOLEAN ours = FALSE, err = FALSE;

    if (Len < 8 || Le32(B) != RPM_SERVICE_REQ) {
        return 0;
    }
    hlen = Le32(B + 4);
    end = 8 + hlen;
    if (end > Len) {
        end = Len;
    }
    pos = 8;
    while (pos + 8 <= end) {
        ULONG type = Le32(B + pos);
        ULONG mlen = Le32(B + pos + 4);

        if (mlen > end - pos - 8) {
            break;
        }
        if (type == RPM_MSG_ID && mlen >= 4 && Le32(B + pos + 8) == MsgId) {
            ours = TRUE;
        } else if (type == RPM_MSG_ERR) {
            CHAR  msg[48];
            ULONG k;

            for (k = 0; k < mlen && k < sizeof(msg) - 1; k++) {
                CHAR c = (CHAR)B[pos + 8 + k];
                msg[k] = (c >= 0x20 && c < 0x7F) ? c : 0;
                if (msg[k] == 0) {
                    break;
                }
            }
            msg[k] = 0;
            T550Log(&P->Log, "RPM: error reply \"%s\"", msg);
            err = TRUE;
        }
        pos += 8 + ((mlen + 3) & ~3u);
    }
    if (!ours) {
        return 0;
    }
    return err ? -1 : 1;
}

NTSTATUS RpmVote(PPLAT P, ULONG Type, ULONG Id, const RPM_KVP *Kvp, ULONG Count)
{
    PRPM      R = &P->Rpm;
    ULONG     w[5 + 2 + 5 + 3 * 4];
    ULONG     nw = 0, i, dataLen, msgLen, msgId;
    ULONGLONG start, end;
    UCHAR     rx[256];

    if (!R->Ready || R->Broken) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Count == 0 || Count > 4) {
        return STATUS_INVALID_PARAMETER;
    }
    if (InfoRd(R, CH_TX, F_STATE) != SMD_OPENED ||
        (InfoRd(R, CH_RX, F_STATE) != SMD_OPENED && InfoRd(R, CH_RX, F_STATE) != SMD_FLUSHING)) {
        RpmFail(P, "channel no longer open");
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    dataLen = 12 * Count;
    msgLen = 8 + 20 + dataLen;
    msgId = R->MsgId++;

    /* SMD packet header */
    w[nw++] = msgLen; w[nw++] = 0; w[nw++] = 0; w[nw++] = 0; w[nw++] = 0;
    /* RPM header */
    w[nw++] = RPM_SERVICE_REQ;
    w[nw++] = 20 + dataLen;
    /* request: msg id, set (0 = active), resource type, resource id, data length */
    w[nw++] = msgId;
    w[nw++] = 0;
    w[nw++] = Type;
    w[nw++] = Id;
    w[nw++] = dataLen;
    for (i = 0; i < Count; i++) {
        w[nw++] = Kvp[i].Key;
        w[nw++] = 4;
        w[nw++] = Kvp[i].Value;
    }

    start = T550NowUs();
    while (TxAvail(R) < nw * 4) {
        if (T550NowUs() - start > 20000) {
            RpmFail(P, "TX FIFO full");
            return STATUS_IO_TIMEOUT;
        }
        T550SleepMs(1);
    }

    InfoWr(R, CH_TX, F_FTAIL, 0);
    if (!FifoWriteWords(R, w, nw)) {
        RpmFail(P, "TX index invalid");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    InfoWr(R, CH_TX, F_FHEAD, 1);
    RpmNotify(P);
    R->Requests++;

    start = T550NowUs();
    end = start + RPM_ACK_TIMEOUT_US;
    for (;;) {
        ULONG len = 0;

        while (RxPacket(P, rx, sizeof(rx), &len)) {
            int r = (len != 0) ? ParseAck(P, rx, len, msgId) : 0;

            if (r != 0) {
                R->LastAckUs = (ULONG)(T550NowUs() - start);
                if (r < 0) {
                    R->Errors++;
                    (VOID)RtlStringCbPrintfA(R->LastError, sizeof(R->LastError),
                                             "request %08x/%u rejected", Type, Id);
                    return STATUS_DEVICE_PROTOCOL_ERROR;
                }
                R->Acks++;
                return STATUS_SUCCESS;
            }
        }
        if (T550NowUs() > end) {
            RpmFail(P, "no acknowledgement from RPM");
            return STATUS_IO_TIMEOUT;
        }
        if (T550NowUs() - start < 2000) {
            KeStallExecutionProcessor(20);
        } else {
            T550SleepMs(1);
        }
    }
}
