#include "MMCHS.h"
#include <Library/DebugLib.h>

STATIC UINT32 mReadTraceCount;

/*
 * Identify the filesystem in a partition.  FatPkg only mounts FAT12/16/32,
 * so an exFAT or NTFS Windows card is visible as a BlockIo partition but
 * never gets a SimpleFileSystem handle (and therefore no boot entry).
 */
STATIC VOID
DumpFilesystemSignature (
  IN BIO_INSTANCE  *Instance,
  IN UINT64        Lba
  )
{
  EFI_STATUS  Status;
  UINTN       BlockSize = Instance->BlockMedia.BlockSize;
  UINT8       *Sec;
  CHAR8       Sig[9];

  if (Lba > Instance->BlockMedia.LastBlock) {
    return;
  }

  Sec = AllocatePool(BlockSize);
  if (Sec == NULL) {
    return;
  }

  Status = Instance->BlockIo.ReadBlocks(
                          &Instance->BlockIo,
                          Instance->BlockMedia.MediaId,
                          Lba,
                          BlockSize,
                          Sec
                          );
  if (EFI_ERROR(Status)) {
    DEBUG((DEBUG_ERROR, "MMCHS: fs signature read at %lu failed: %r\n",
           Lba, Status));
    FreePool(Sec);
    return;
  }

  CopyMem(Sig, Sec + 3, 8);
  Sig[8] = '\0';
  DEBUG((DEBUG_ERROR, "MMCHS: volume at LBA %lu fs sig '%a' boot %02x%02x\n",
         Lba, Sig, Sec[510], Sec[511]));
  FreePool(Sec);
}

/*
 * Read the first two sectors and report what the partition driver will see.
 * This distinguishes "card not detected" from "GPT present but not parsed"
 * when a Windows-formatted SD card does not appear in the boot menu.
 */
STATIC VOID
DumpPartitionTable (
  IN BIO_INSTANCE  *Instance
  )
{
  EFI_STATUS            Status;
  UINTN                 BlockSize = Instance->BlockMedia.BlockSize;
  UINT8                 *Buf;
  UINT8                 *Gpt;
  UINT64                *Gpt64;
  EFI_PARTITION_ENTRY   *Entry;
  UINT32                EntryCount;
  UINT32                EntrySize;
  UINT32                Index;
  UINT64                EntryLba;

  Buf = AllocatePool(BlockSize * 2);
  if (Buf == NULL) {
    return;
  }

  Status = Instance->BlockIo.ReadBlocks(
                          &Instance->BlockIo,
                          Instance->BlockMedia.MediaId,
                          0,
                          BlockSize * 2,
                          Buf
                          );
  if (EFI_ERROR(Status)) {
    DEBUG((DEBUG_ERROR, "MMCHS: partition table read failed: %r\n", Status));
    FreePool(Buf);
    return;
  }

  DEBUG((DEBUG_ERROR,
         "MMCHS: block size %u, MBR sig %02x%02x type %02x start LBA %u\n",
         (UINT32)BlockSize, Buf[511], Buf[510], Buf[446 + 4],
         (UINT32)(Buf[446 + 8] | (Buf[446 + 9] << 8) |
                  (Buf[446 + 10] << 16) | (Buf[446 + 11] << 24))));

  if (Buf[446 + 4] == 0) {
    DEBUG((DEBUG_ERROR,
           "MMCHS: no MBR partition entry; volume is a superfloppy "
           "(Windows bootmgr needs a real partition table)\n"));
  } else if (Buf[446 + 4] != 0xEE) {
    DumpFilesystemSignature(
        Instance,
        (UINT64)(Buf[446 + 8] | (Buf[446 + 9] << 8) |
                 (Buf[446 + 10] << 16) | (Buf[446 + 11] << 24)));
  }

  Gpt = Buf + BlockSize;
  if (CompareMem(Gpt, "EFI PART", 8) != 0) {
    DEBUG((DEBUG_ERROR, "MMCHS: no GPT signature at LBA 1\n"));
    FreePool(Buf);
    return;
  }

  Gpt64     = (UINT64 *)(Gpt + 0x18);
  EntryLba  = Gpt64[6];
  EntryCount = *(UINT32 *)(Gpt + 0x50);
  EntrySize  = *(UINT32 *)(Gpt + 0x54);
  DEBUG((DEBUG_ERROR,
         "MMCHS: GPT rev %08x size %u myLBA %lu altLBA %lu first %lu last %lu entriesLBA %lu count %u entrySize %u\n",
         *(UINT32 *)(Gpt + 0x08),
         *(UINT32 *)(Gpt + 0x0C),
         Gpt64[0], Gpt64[1], Gpt64[2], Gpt64[3], EntryLba,
         EntryCount, EntrySize));

  /*
   * Print the first few entries.  A Windows install USB normally has one
   * FAT32 basic-data partition; an exFAT/NTFS card shows the same type GUID
   * here but FatPkg will not mount it, so the type and size are the useful
   * bits when the card does not appear in the boot menu.
   */
  if ((EntrySize >= sizeof(EFI_PARTITION_ENTRY)) &&
      (EntryCount > 0) && (EntryLba <= Instance->BlockMedia.LastBlock)) {
    UINT32 MaxEntries = 4;
    UINTN  ReadSize;
    if (EntryCount < MaxEntries) {
      MaxEntries = EntryCount;
    }
    ReadSize = EntrySize * MaxEntries;
    ReadSize = (ReadSize + BlockSize - 1) / BlockSize * BlockSize;
    Entry = AllocatePool(ReadSize);
    if (Entry != NULL) {
      Status = Instance->BlockIo.ReadBlocks(
                              &Instance->BlockIo,
                              Instance->BlockMedia.MediaId,
                              EntryLba,
                              ReadSize,
                              Entry
                              );
      if (!EFI_ERROR(Status)) {
        for (Index = 0; Index < MaxEntries; Index++) {
          EFI_PARTITION_ENTRY *E =
              (EFI_PARTITION_ENTRY *)((UINT8 *)Entry + Index * EntrySize);
          if (IsZeroGuid(&E->PartitionTypeGUID)) {
            continue;
          }
          DEBUG((DEBUG_ERROR,
                 "MMCHS: GPT part %u type %g start %lu end %lu name %s\n",
                 Index + 1, &E->PartitionTypeGUID,
                 E->StartingLBA, E->EndingLBA, E->PartitionName));
          DumpFilesystemSignature(Instance, E->StartingLBA);
        }
      } else {
        DEBUG((DEBUG_ERROR, "MMCHS: GPT entry read failed: %r\n", Status));
      }
      FreePool(Entry);
    }
  }
  FreePool(Buf);
}

#define MMC_SELFTEST_BLOCKS 16

STATIC UINT32
mmc_read(BIO_INSTANCE *Instance, UINT64 data_addr, UINT32 *out, UINT32 data_len);

/*
 * v0.44 forced one block per transfer on the SD slot because CMD18 failed
 * with an auto-CMD error.  That was most likely caused by the SCR (read by
 * DMA without cache maintenance before v0.45) claiming CMD23 support the
 * card does not have.  Reading a large file such as boot.wim one block at a
 * time takes many minutes, so check multi-block reads once per card and
 * only fall back to single blocks if they really fail or return different
 * data.
 */
STATIC VOID
MmcMultiBlockSelfTest (
  IN BIO_INSTANCE  *Instance
  )
{
  UINT32  BlockSize = Instance->BlockMedia.BlockSize;
  UINTN   Size;
  UINTN   Pages;
  UINT8   *Multi;
  UINT8   *Single;
  UINT32  Ret;
  UINT32  Index;
  BOOLEAN Ok = FALSE;

  Instance->SingleBlockOnly = FALSE;
  if ((BlockSize == 0) ||
      (Instance->BlockMedia.LastBlock + 1 < MMC_SELFTEST_BLOCKS)) {
    return;
  }

  Size   = (UINTN)BlockSize * MMC_SELFTEST_BLOCKS;
  Pages  = EFI_SIZE_TO_PAGES(Size);
  Multi  = AllocatePages(Pages);
  Single = AllocatePages(Pages);
  if ((Multi == NULL) || (Single == NULL)) {
    DEBUG((DEBUG_ERROR, "MMCHS: self-test: out of memory, using single blocks\n"));
    Instance->SingleBlockOnly = TRUE;
    goto Done;
  }

  SetMem(Multi, Size, 0x5A);
  SetMem(Single, Size, 0xA5);

  /* Reference data, one block per command */
  Instance->SingleBlockOnly = TRUE;
  Ret = 0;
  for (Index = 0; (Index < MMC_SELFTEST_BLOCKS) && (Ret == 0); Index++) {
    Ret = mmc_read(Instance, (UINT64)Index * BlockSize,
                   (UINT32 *)(Single + (UINTN)Index * BlockSize), BlockSize);
  }
  if (Ret != 0) {
    DEBUG((DEBUG_ERROR, "MMCHS: self-test: single-block read failed (%u)\n", Ret));
    goto Done;
  }

  /* Same blocks with one CMD18 */
  Instance->SingleBlockOnly = FALSE;
  Ret = mmc_read(Instance, 0, (UINT32 *)Multi, (UINT32)Size);
  if (Ret != 0) {
    DEBUG((DEBUG_ERROR, "MMCHS: self-test: CMD18 read failed (%u)\n", Ret));
  } else if (CompareMem(Multi, Single, Size) != 0) {
    DEBUG((DEBUG_ERROR, "MMCHS: self-test: CMD18 data differs from CMD17 data\n"));
  } else {
    Ok = TRUE;
  }

Done:
  Instance->SingleBlockOnly = !Ok;
  DEBUG((DEBUG_ERROR,
         "MMCHS: slot %u: SCR bus widths %x cmd23 %u -> %a-block reads\n",
         (UINT32)Instance->DevicePath.Mmc.Guid.Data4[7],
         (UINT32)Instance->MmcDev->card.scr.bus_widths,
         Instance->MmcDev->card.scr.cmd23_support ? 1 : 0,
         Ok ? "multi" : "single"));
  if (Multi != NULL) {
    FreePages(Multi, Pages);
  }
  if (Single != NULL) {
    FreePages(Single, Pages);
  }
}

STATIC struct mmc_device *
PlatformCallbackInitSlot(struct mmc_config_data *config)
{
  EFI_STATUS    Status;
  BIO_INSTANCE *Instance;

  // Initialize MMC device
  struct mmc_device *dev = mmc_init(config);
  if (dev == NULL) {
    DEBUG((DEBUG_ERROR, "MMCHS: slot %u init failed\n", config->slot));
    return NULL;
  }

  DEBUG((DEBUG_ERROR, "MMCHS: slot %u ready: %u blocks of %u bytes\n",
         config->slot,
         (UINT32)(dev->card.capacity / dev->card.block_size),
         (UINT32)dev->card.block_size));

  // Allocate instance
  Status = BioInstanceContructor(&Instance);
  if (EFI_ERROR(Status)) {
    return dev;
  }

  // Set data
  Instance->MmcDev               = dev;
  Instance->BlockMedia.BlockSize = dev->card.block_size;
  Instance->BlockMedia.LastBlock =
      dev->card.capacity / Instance->BlockMedia.BlockSize - 1;
  //
  // The SDHCI DMA path does cache maintenance on whole lines; ask callers
  // (DiskIo, FAT, Windows bootmgr) for line-aligned buffers.
  //
  Instance->BlockMedia.IoAlign = (UINT32)CACHE_LINE;

  // Give every device a slighty different GUID
  Instance->DevicePath.Mmc.Guid.Data4[7] = config->slot;

  // The eMMC always worked with CMD18; test the SD card.
  if (config->slot == 2) {
    MmcMultiBlockSelfTest(Instance);
  }
  Instance->NextReportBytes = 32ULL * 1024 * 1024;

  // Register for ExitBS event
  Status = gBS->CreateEventEx(
      EVT_NOTIFY_SIGNAL, TPL_NOTIFY, MMCHSExitBsUninit, (VOID *)Instance,
      &gEfiEventExitBootServicesGuid, &Instance->ExitBsEvent);
  ASSERT_EFI_ERROR(Status);

  // Publish BlockIO
  Status = gBS->InstallMultipleProtocolInterfaces(
      &Instance->Handle, &gEfiBlockIoProtocolGuid, &Instance->BlockIo,
      &gEfiDevicePathProtocolGuid, &Instance->DevicePath, NULL);
  ASSERT_EFI_ERROR(Status);

  DumpPartitionTable(Instance);

  return dev;
}

STATIC BIO_INSTANCE mBioTemplate = {
    BIO_INSTANCE_SIGNATURE,
    NULL, // Handle
    {
        // BlockIo
        EFI_BLOCK_IO_INTERFACE_REVISION, // Revision
        NULL,                            // *Media
        MMCHSReset,                      // Reset
        MMCHSReadBlocks,                 // ReadBlocks
        MMCHSWriteBlocks,                // WriteBlocks
        MMCHSFlushBlocks                 // FlushBlocks
    },
    {
        // BlockMedia
        BIO_INSTANCE_SIGNATURE, // MediaId
        FALSE,                  // RemovableMedia
        TRUE,                   // MediaPresent
        FALSE,                  // LogicalPartition
        FALSE,                  // ReadOnly
        FALSE,                  // WriteCaching
        0,                      // BlockSize
        4,                      // IoAlign
        0,                      // Pad
        0                       // LastBlock
    },
    {
        // DevicePath
        {
            {
                HARDWARE_DEVICE_PATH,
                HW_VENDOR_DP,
                {(UINT8)(sizeof(VENDOR_DEVICE_PATH)),
                 (UINT8)((sizeof(VENDOR_DEVICE_PATH)) >> 8)},
            },
            // Hardware Device Path for Bio
            EFI_CALLER_ID_GUID // Use the driver's GUID
        },

        {
            END_DEVICE_PATH_TYPE,
            END_ENTIRE_DEVICE_PATH_SUBTYPE,
            {sizeof(EFI_DEVICE_PATH_PROTOCOL), 0},
        },
    },
    NULL, // MMCDev
    NULL, // ExitBS Event
};

/*
 * Function: mmc_write
 * Arg     : Data address on card, data length, i/p buffer
 * Return  : 0 on Success, non zero on failure
 * Flow    : Write the data from in to the card
 */
STATIC UINT32
mmc_write(BIO_INSTANCE *Instance, UINT64 data_addr, UINT32 data_len, VOID *in)
{
  UINT32 val        = 0;
  UINT32 block_size = 0;
  UINT32 write_size = SDHCI_ADMA_MAX_TRANS_SZ;
  UINT8 *sptr       = (UINT8 *)in;

  block_size = Instance->BlockMedia.BlockSize;

  ASSERT(!(data_addr % block_size));

  if (data_len % block_size)
    data_len = ROUNDUP(data_len, block_size);

  /*
   * Flush the cache before handing over the data to
   * storage driver
   */
  arch_clean_invalidate_cache_range((addr_t)in, data_len);

  /* TODO: This function is aware of max data that can be
   * tranferred using sdhci adma mode, need to have a cleaner
   * implementation to keep this function independent of sdhci
   * limitations
   */
  while (data_len > write_size) {
    val = mmc_sdhci_write(
        Instance->MmcDev, (VOID *)sptr, (data_addr / block_size),
        (write_size / block_size));
    if (val) {
      DEBUG(
          (EFI_D_ERROR, "Failed Writing block @ %x\n",
           (UINTN)(data_addr / block_size)));
      return val;
    }
    sptr += write_size;
    data_addr += write_size;
    data_len -= write_size;
  }

  if (data_len)
    val = mmc_sdhci_write(
        Instance->MmcDev, (VOID *)sptr, (data_addr / block_size),
        (data_len / block_size));

  if (val)
    DEBUG(
        (EFI_D_ERROR, "Failed Writing block @ %x\n",
         (UINTN)(data_addr / block_size)));

  return val;
}

/*
 * Function: mmc_read
 * Arg     : Data address on card, o/p buffer & data length
 * Return  : 0 on Success, non zero on failure
 * Flow    : Read data from the card to out
 */
STATIC UINT32
mmc_read(BIO_INSTANCE *Instance, UINT64 data_addr, UINT32 *out, UINT32 data_len)
{
  UINT32 ret = 0;
  UINT32 block_size;
  UINT32 read_size = SDHCI_ADMA_MAX_TRANS_SZ;
  UINT8 *sptr      = (UINT8 *)out;

  block_size = Instance->BlockMedia.BlockSize;

  /*
   * Single-block (CMD17) transfers only if CMD18 failed the self-test run
   * when the slot was initialised (see MmcMultiBlockSelfTest()).
   */
  if (Instance->SingleBlockOnly) {
    read_size = block_size;
  }

  ASSERT(!(data_addr % block_size));
  ASSERT(!(data_len % block_size));

  /*
   * dma onto write back memory is unsafe/nonportable,
   * but callers to this routine normally provide
   * write back buffers. Invalidate cache
   * before read data from mmc.
   */
  arch_clean_invalidate_cache_range((addr_t)(out), data_len);

  /* TODO: This function is aware of max data that can be
   * tranferred using sdhci adma mode, need to have a cleaner
   * implementation to keep this function independent of sdhci
   * limitations
   */
  while (data_len > read_size) {
    ret = mmc_sdhci_read(
        Instance->MmcDev, (VOID *)sptr, (data_addr / block_size),
        (read_size / block_size));
    if (ret) {
      DEBUG(
          (EFI_D_ERROR, "Failed Reading block @ %x\n",
           (UINTN)(data_addr / block_size)));
      return ret;
    }
    sptr += read_size;
    data_addr += read_size;
    data_len -= read_size;
  }

  if (data_len)
    ret = mmc_sdhci_read(
        Instance->MmcDev, (VOID *)sptr, (data_addr / block_size),
        (data_len / block_size));

  if (ret)
    DEBUG(
        (EFI_D_ERROR, "Failed Reading block @ %x\n",
         (UINTN)(data_addr / block_size)));

  return ret;
}

EFI_STATUS
EFIAPI
MMCHSReset(IN EFI_BLOCK_IO_PROTOCOL *This, IN BOOLEAN ExtendedVerification)
{
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MMCHSReadBlocks(
    IN EFI_BLOCK_IO_PROTOCOL *This, IN UINT32 MediaId, IN EFI_LBA Lba,
    IN UINTN BufferSize, OUT VOID *Buffer)
{
  BIO_INSTANCE *      Instance;
  EFI_BLOCK_IO_MEDIA *Media;
  EFI_TPL             OldTpl;
  UINTN               BlockSize;
  UINTN               RC;

  Instance  = BIO_INSTANCE_FROM_BLOCKIO_THIS(This);
  Media     = &Instance->BlockMedia;
  BlockSize = Media->BlockSize;

  if (MediaId != Media->MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if (Lba > Media->LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Lba + (BufferSize / BlockSize) - 1) > Media->LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  if (BufferSize % BlockSize != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  if (IS_CACHE_LINE_ALIGNED(Buffer)) {
    OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    RC     = mmc_read(Instance, (UINT64)Lba * BlockSize, Buffer, BufferSize);
    gBS->RestoreTPL(OldTpl);
  } else {
    //
    // Caller ignored IoAlign. DMA into a bounce buffer so cache maintenance
    // on partial lines cannot corrupt data next to the caller's buffer.
    //
    VOID *Bounce = AllocatePages(EFI_SIZE_TO_PAGES(BufferSize));
    if (Bounce == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    RC     = mmc_read(Instance, (UINT64)Lba * BlockSize, Bounce, BufferSize);
    gBS->RestoreTPL(OldTpl);
    if (RC == 0) {
      CopyMem(Buffer, Bounce, BufferSize);
    }
    FreePages(Bounce, EFI_SIZE_TO_PAGES(BufferSize));
  }

  /*
   * Trace SD (slot 2) reads so a Windows bootmgr failure can be correlated
   * with the exact LBA where its FAT/BCD access stops.  Only the first reads
   * and every failure are logged: each console line costs ~50 ms.
   */
  /*
   * Progress: winload reads all of boot.wim into a RAM disk while only the
   * Windows logo is on screen.  A line every 32 MiB shows that it is still
   * loading instead of hung.
   */
  if (RC == 0) {
    Instance->ReadBytes += BufferSize;
    if (Instance->ReadBytes >= Instance->NextReportBytes) {
      DEBUG((DEBUG_ERROR, "MMCHS: slot %u: %lu MiB read\n",
             (UINT32)Instance->DevicePath.Mmc.Guid.Data4[7],
             Instance->ReadBytes >> 20));
      Instance->NextReportBytes = Instance->ReadBytes + 32ULL * 1024 * 1024;
    }
  }

  if ((Instance->DevicePath.Mmc.Guid.Data4[7] == 2) &&
      ((mReadTraceCount < 64) || (RC != 0))) {
    mReadTraceCount++;
    DEBUG((DEBUG_ERROR,
           "MMCHS: sd read lba %lu blocks %u -> %r\n",
           (UINT64)Lba, (UINT32)(BufferSize / BlockSize),
           RC == 0 ? EFI_SUCCESS : EFI_DEVICE_ERROR));
  }

  if (RC == 0)
    return EFI_SUCCESS;
  else
    return EFI_DEVICE_ERROR;
}

EFI_STATUS
EFIAPI
MMCHSWriteBlocks(
    IN EFI_BLOCK_IO_PROTOCOL *This, IN UINT32 MediaId, IN EFI_LBA Lba,
    IN UINTN BufferSize, IN VOID *Buffer)
{
  BIO_INSTANCE *      Instance;
  EFI_BLOCK_IO_MEDIA *Media;
  UINTN               BlockSize;
  UINTN               RC;
  EFI_TPL             OldTpl;

  Instance  = BIO_INSTANCE_FROM_BLOCKIO_THIS(This);
  Media     = &Instance->BlockMedia;
  BlockSize = Media->BlockSize;

  if (MediaId != Media->MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if (Lba > Media->LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Lba + (BufferSize / BlockSize) - 1) > Media->LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  if (BufferSize % BlockSize != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  // eMMC write protection removed: allow full read/write access to eMMC.
  (VOID)Instance;
  (VOID)Lba;

  OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
  RC     = mmc_write(Instance, (UINT64)Lba * BlockSize, BufferSize, Buffer);
  gBS->RestoreTPL(OldTpl);

  if (RC == 0)
    return EFI_SUCCESS;
  else
    return EFI_DEVICE_ERROR;
}

EFI_STATUS
EFIAPI
MMCHSFlushBlocks(IN EFI_BLOCK_IO_PROTOCOL *This)
{
  // Nothing required
  return EFI_SUCCESS;
}

VOID EFIAPI MMCHSExitBsUninit(IN EFI_EVENT Event, IN VOID *Context)
{
  EFI_TPL OldTpl;

  BIO_INSTANCE *Instance = (BIO_INSTANCE *)Context;
  ASSERT(Instance != NULL);

  OldTpl = gBS->RaiseTPL(TPL_NOTIFY);

  // Put card into sleep
  //mmc_put_card_to_sleep(Instance->MmcDev);

  gBS->RestoreTPL(OldTpl);
}

EFI_STATUS
BioInstanceContructor(OUT BIO_INSTANCE **NewInstance)
{
  BIO_INSTANCE *Instance;

  Instance = AllocateCopyPool(sizeof(BIO_INSTANCE), &mBioTemplate);
  if (Instance == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Instance->BlockIo.Media = &Instance->BlockMedia;

  *NewInstance = Instance;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MMCHSInitialize(IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  DEBUG((DEBUG_ERROR, "MMCHSInitialize: entering\n"));
  // let the target register MMC devices
  LibQcomTargetMmcSdhciInit(PlatformCallbackInitSlot);
  DEBUG((DEBUG_ERROR, "MMCHSInitialize: done\n"));

  return EFI_SUCCESS;
}
