#include <PiDxe.h>
#include <Library/LKEnvLib.h>
#include <Library/QcomTargetMmcSdhciLib.h>
#include <Library/QcomGpioTlmmLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Chipset/mmc_sdhci.h>
#include <Platform/iomap.h>
#include <Platform/irqs.h>
#include <Device/pm8x41.h>
#include <Library/QcomPm8x41Lib.h>

#define MMC_SLOT_EMMC 1
#define MMC_SLOT_SD   2

#define GPIO_NONE 0xFFFFFFFF

#define PM8x41_LDO11 0x14A00

static uint32_t mmc_pwrctl_base[] =
	{ MSM_SDC1_BASE, MSM_SDC2_BASE };

static uint32_t mmc_sdhci_base[] =
	{ MSM_SDC1_SDHCI_BASE, MSM_SDC2_SDHCI_BASE };

static uint32_t  mmc_sdc_pwrctl_irq[] =
	{ SDCC1_PWRCTL_IRQ, SDCC2_PWRCTL_IRQ };

STATIC VOID FillSlotConfig(struct mmc_config_data *config, uint32_t slot)
{
  config->slot        = slot;
  config->sdhc_base   = mmc_sdhci_base[slot - 1];
  config->pwrctl_base = mmc_pwrctl_base[slot - 1];
  config->pwr_irq     = mmc_sdc_pwrctl_irq[slot - 1];
}

STATIC VOID ConfigureSdc1Pins(VOID)
{
  uint32_t reg = SDC1_HDRV_PULL_CTL;

  /* Drive strength configs for sdc pins */
  struct tlmm_cfgs sdc1_hdrv_cfg[] = {
      {SDC1_CLK_HDRV_CTL_OFF, TLMM_CUR_VAL_16MA, TLMM_HDRV_MASK, reg},
      {SDC1_CMD_HDRV_CTL_OFF, TLMM_CUR_VAL_10MA, TLMM_HDRV_MASK, reg},
      {SDC1_DATA_HDRV_CTL_OFF, TLMM_CUR_VAL_10MA, TLMM_HDRV_MASK, reg},
  };

  /* Pull configs for sdc pins */
  struct tlmm_cfgs sdc1_pull_cfg[] = {
      {SDC1_CLK_PULL_CTL_OFF, TLMM_NO_PULL, TLMM_PULL_MASK, reg},
      {SDC1_CMD_PULL_CTL_OFF, TLMM_PULL_UP, TLMM_PULL_MASK, reg},
      {SDC1_DATA_PULL_CTL_OFF, TLMM_PULL_UP, TLMM_PULL_MASK, reg},
  };

  struct tlmm_cfgs sdc1_rclk_cfg[] = {
      {SDC1_RCLK_PULL_CTL_OFF, TLMM_PULL_DOWN, TLMM_PULL_MASK, reg},
  };

  gGpioTlmm->tlmm_set_hdrive_ctrl(sdc1_hdrv_cfg, ARRAY_SIZE(sdc1_hdrv_cfg));
  gGpioTlmm->tlmm_set_pull_ctrl(sdc1_pull_cfg, ARRAY_SIZE(sdc1_pull_cfg));
  gGpioTlmm->tlmm_set_pull_ctrl(sdc1_rclk_cfg, ARRAY_SIZE(sdc1_rclk_cfg));
}

STATIC VOID ConfigureSdc2Pins(VOID)
{
  uint32_t reg = SDC2_HDRV_PULL_CTL;

  /* SDC2 has its own bit layout (clk pull is at bit 14, not 13) */
  struct tlmm_cfgs sdc2_hdrv_cfg[] = {
      {SDC2_CLK_HDRV_CTL_OFF, TLMM_CUR_VAL_16MA, TLMM_HDRV_MASK, reg},
      {SDC2_CMD_HDRV_CTL_OFF, TLMM_CUR_VAL_10MA, TLMM_HDRV_MASK, reg},
      {SDC2_DATA_HDRV_CTL_OFF, TLMM_CUR_VAL_10MA, TLMM_HDRV_MASK, reg},
  };

  struct tlmm_cfgs sdc2_pull_cfg[] = {
      {SDC2_CLK_PULL_CTL_OFF, TLMM_NO_PULL, TLMM_PULL_MASK, reg},
      {SDC2_CMD_PULL_CTL_OFF, TLMM_PULL_UP, TLMM_PULL_MASK, reg},
      {SDC2_DATA_PULL_CTL_OFF, TLMM_PULL_UP, TLMM_PULL_MASK, reg},
  };

  gGpioTlmm->tlmm_set_hdrive_ctrl(sdc2_hdrv_cfg, ARRAY_SIZE(sdc2_hdrv_cfg));
  gGpioTlmm->tlmm_set_pull_ctrl(sdc2_pull_cfg, ARRAY_SIZE(sdc2_pull_cfg));
}

STATIC BOOLEAN SdCardPresent(VOID)
{
  UINT32  Gpio      = FixedPcdGet32(PcdSdCardDetectGpio);
  BOOLEAN ActiveLow = FixedPcdGetBool(PcdSdCardDetectActiveLow);
  UINTN   Level;

  if (Gpio == GPIO_NONE) {
    /* No card detect line, just try to initialize the slot */
    return TRUE;
  }

  gGpioTlmm->SetFunction(Gpio, 0);
  gGpioTlmm->SetPull(Gpio, GPIO_PULL_UP);
  gGpioTlmm->SetDriveStrength(Gpio, 2);
  gGpioTlmm->DirectionInput(Gpio);
  MicroSecondDelay(100);

  Level = gGpioTlmm->Get(Gpio);
  DEBUG((EFI_D_ERROR, "SD card detect gpio%u = %u\n", Gpio, Level));

  return ActiveLow ? (Level == 0) : (Level != 0);
}

STATIC VOID InitEmmc(INIT_SLOT_CB InitSlot)
{
  struct mmc_config_data config = {0};

  DEBUG((EFI_D_ERROR, "Initializing eMMC (mmc slot %u)\n", MMC_SLOT_EMMC));

  ConfigureSdc1Pins();

  FillSlotConfig(&config, MMC_SLOT_EMMC);
  config.bus_width     = DATA_BUS_WIDTH_8BIT;
  config.max_clk_rate  = MMC_CLK_177MHZ;
  config.hs200_support = 1;
  config.hs400_support = 0;

  if (InitSlot(&config) != NULL) {
    return;
  }

  /* HS200 tuning is the most fragile part, fall back to HS52/DDR52 */
  DEBUG((EFI_D_ERROR, "eMMC init failed with HS200, retrying without it\n"));
  config.hs200_support = 0;

  if (InitSlot(&config) == NULL) {
    DEBUG((EFI_D_ERROR, "Can't initialize eMMC (mmc slot %u)\n", MMC_SLOT_EMMC));
  }
}


STATIC VOID EnableSdRegulators(VOID)
{
  /* Temporarily disabled: LDO writes were hanging the SD init path. */
  DEBUG((EFI_D_ERROR, "SD: regulator enable skipped (diagnostic)\n"));
  return;
}

/*
 * Windows drives this controller with its inbox sdbus (ACPI QCOM2466, "8974
 * Std" mode). sdbus knows nothing about the MSM power IRQ or the PMIC, so it
 * cannot move the SD pads and vqmmc (L12) to 1.8 V. If CAPABILITIES_1 offers
 * SDR50/SDR104/DDR50 it asks the card for UHS-I: the card switches its I/O
 * to 1.8 V (CMD11) while the pads stay at 2.95 V, and it stays that way until
 * a power cycle, which sdbus cannot do either (L11 stays on). So the card is
 * lost. Hide UHS-I so Windows uses 3 V signalling at up to 50 MHz, as this
 * driver does.
 *
 * VENDOR_SPEC_CAPABILITIES1 (SDHCI base + 0x120) drives CAPABILITIES_1 and
 * is kept across the SDHCI software reset Windows does (the MSM8916 vendor
 * kernel writes it before sdhci_add_host() for the same purpose). Its top
 * byte drives the spec version in HOST_VERSION, so that byte is carried
 * over (as the vendor kernel does). If the read-back is not as expected the
 * old capabilities are written back.
 */
#define SDHCI_CAPS1_REG                0x044
#define SDHCI_SLOT_INT_VERSION_REG     0x0FC  /* 15:0 SLOT_INT_STATUS, 31:16 HOST_VERSION */
#define SDCC_VENDOR_SPEC_CAPABILITIES1 0x120
#define SDHCI_CAPS1_UHS_MASK           0x7    /* SDR50 | SDR104 | DDR50 */

STATIC VOID HideSdUhsModes(VOID)
{
  UINTN  Base    = MSM_SDC2_SDHCI_BASE;
  UINT32 Caps1   = readl(Base + SDHCI_CAPS1_REG);
  UINT32 Version = readl(Base + SDHCI_SLOT_INT_VERSION_REG) >> 16;
  UINT32 Vendor  = readl(Base + SDCC_VENDOR_SPEC_CAPABILITIES1);
  UINT32 Keep    = (Caps1 & 0x00FFFFFF) | ((Version & 0xFF) << 24);
  UINT32 NewCaps1;
  UINT32 NewVersion;

  if ((Caps1 & SDHCI_CAPS1_UHS_MASK) == 0) {
    DEBUG((EFI_D_ERROR, "SD: caps1 %08x, no UHS-I to hide\n", Caps1));
    return;
  }

  writel(Keep & ~(UINT32)SDHCI_CAPS1_UHS_MASK, Base + SDCC_VENDOR_SPEC_CAPABILITIES1);

  NewCaps1   = readl(Base + SDHCI_CAPS1_REG);
  NewVersion = readl(Base + SDHCI_SLOT_INT_VERSION_REG) >> 16;

  if (((NewCaps1 & SDHCI_CAPS1_UHS_MASK) != 0) || (NewVersion != Version)) {
    writel(Keep, Base + SDCC_VENDOR_SPEC_CAPABILITIES1);
    DEBUG((EFI_D_ERROR,
           "SD: UHS-I hide failed (caps1 %08x->%08x, version %04x->%04x, vendor %08x), restored\n",
           Caps1, NewCaps1, Version, NewVersion, Vendor));
    return;
  }

  DEBUG((EFI_D_ERROR, "SD: UHS-I hidden for the OS, caps1 %08x->%08x, version %04x, vendor was %08x\n",
         Caps1, NewCaps1, Version, Vendor));
}

STATIC VOID InitSdCard(INIT_SLOT_CB InitSlot)
{
  struct mmc_config_data config = {0};

  if (!SdCardPresent()) {
    DEBUG((EFI_D_ERROR, "No SD card inserted, skipping mmc slot %u\n", MMC_SLOT_SD));
    return;
  }

  DEBUG((EFI_D_ERROR, "Initializing SD card (mmc slot %u)\n", MMC_SLOT_SD));

  EnableSdRegulators();

  ConfigureSdc2Pins();

  /* SD cards are at most 4 bit wide; no UHS-I so the SDHCI divider caps at 50MHz */
  FillSlotConfig(&config, MMC_SLOT_SD);
  config.bus_width     = DATA_BUS_WIDTH_4BIT;
  config.max_clk_rate  = MMC_CLK_200MHZ;
  config.hs200_support = 0;
  config.hs400_support = 0;

  if (InitSlot(&config) == NULL) {
    DEBUG((EFI_D_ERROR, "Can't initialize SD card (mmc slot %u)\n", MMC_SLOT_SD));
    return;
  }

  /* Only now: the slot's clocks are known to be on */
  HideSdUhsModes();
}

VOID LibQcomTargetMmcSdhciInit(INIT_SLOT_CB InitSlot)
{
  /* eMMC first so it always gets the first BlockIo handle */
  InitEmmc(InitSlot);
  InitSdCard(InitSlot);
}
