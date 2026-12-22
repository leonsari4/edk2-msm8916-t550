DefinitionBlock("DSDT.AML", "DSDT", 0x02, "QCOMM ", "MSM8916 ", 10)
{
	/* CPU */
	Scope(\_SB_)
	{
		/* 8 CPU Cores */
		Device(CPU0) 
		{
			Name(_HID, "ACPI0007")
			Name(_UID, 0)
		}
		Device(CPU1) 
		{
			Name(_HID, "ACPI0007")
			Name(_UID, 1)
		}
		Device(CPU2) 
		{
			Name(_HID, "ACPI0007")
			Name(_UID, 2)
		}
		Device(CPU3)
		{
			Name(_HID, "ACPI0007")
			Name(_UID, 3)
		}

		/*
		 * USB 2.0 host: ChipIdea core + ULPI PHY (msm8916.dtsi usb@78d9000,
		 * GIC SPI 134).  Windows' inbox EHCI driver binds by PNP0D20.
		 * _HRV 1 = integrated TT, port speed in PORTSC bits 26/27 (ChipIdea).
		 * _DSM function 1 runs after every controller reset (Microsoft "USB
		 * Device-Specific Method", dual-role post-reset processing) and
		 * repeats the firmware's EhcChipIdeaPostReset: the reset puts the
		 * ChipIdea back into idle mode.  VBUS comes from the MAX77849 boost,
		 * which the firmware turns on at boot when an OTG adapter is plugged in.
		 */
		/*
		 * SM-T550 Windows drivers (T550-Drivers-Setup.exe).  The devices
		 * have no resources: the drivers program the SoC directly.
		 *
		 * Safety switch: Volume Up (TLMM GPIO 107, active low; pull-up
		 * set by the firmware keypad) held while Windows starts, i.e.
		 * from the Windows logo on, hides all these devices, so none of
		 * the T550 drivers loads.  The first _STA call samples the key
		 * five times 100 us apart and remembers the result for this boot.
		 */
		OperationRegion (VUPR, SystemMemory, 0x0106B004, 0x04)
		Field (VUPR, DWordAcc, NoLock, Preserve)
		{
			VUIN, 1,
		}

		Name (T5KS, 0xFF)	// 0xFF not sampled yet, 0 drivers allowed, 1 Volume Up held

		Method (T5ST, 0, Serialized)
		{
			If (T5KS == 0xFF)
			{
				Local0 = Zero
				Local1 = Zero
				While (Local1 < 5)
				{
					If (VUIN == Zero)
					{
						Local0++
					}

					Stall (100)
					Local1++
				}

				If (Local0 == 5)
				{
					T5KS = One
				}
				Else
				{
					T5KS = Zero
				}
			}

			If (T5KS == One)
			{
				Return (Zero)
			}

			Return (0x0F)
		}

		Device (CPUF)	// t550plat: CPU speed, temperature, sensor rail
		{
			Name (_HID, "T5500001")
			Name (_UID, Zero)
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (TSCR)	// t550touch: touchscreen + Back/Recent keys
		{
			Name (_HID, "T5500002")
			Name (_UID, Zero)
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (BTNS)	// t550keys: buttons, cover, backlight
		{
			Name (_HID, "T5500003")
			Name (_UID, Zero)
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (BATT)	// t550batt: battery, charger, USB-OTG power
		{
			Name (_HID, "T5500004")
			Name (_UID, Zero)
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (ACCL)	// t550accel: rotation sensor
		{
			Name (_HID, "T5500005")
			Name (_UID, Zero)
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		/*
		 * Built-in screen + Adreno 306 (t550disp).  Windows only auto-rotates
		 * a screen that a display driver reports as built in, and its basic
		 * display driver does not bind to ACPI devices.  The _CRS is required:
		 * dxgkrnl hands the boot screen only to a graphics device with
		 * resources.  Display controller (MDSS) and GPU registers, msm8916.dtsi;
		 * no interrupts yet, because the driver does not serve them.
		 */
		Device (GPU0)
		{
			Name (_HID, "T5500006")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 built-in screen and GPU (Adreno 306)"))
			Name (_CLS, Package (0x03) { 0x03, 0x00, 0x00 })
			Name (_CRS, ResourceTemplate ()
			{
				Memory32Fixed (ReadWrite, 0x01A00000, 0x00100000)
				Memory32Fixed (ReadWrite, 0x01C00000, 0x00020000)
				// GPU interrupt (GIC SPI 33): Windows needs one to schedule GPU work
				Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
				{
					65,
				}
			})
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}

			Method (_DOS, 1, NotSerialized)
			{
			}

			Method (_DOD, 0, NotSerialized)
			{
				Return (Package (0x01) { 0x80000400 })
			}

			Device (LCD0)
			{
				Name (_ADR, 0x80000400)	// built-in panel
				Method (_DCS, 0, NotSerialized)
				{
					Return (0x1F)
				}

				Method (_DGS, 0, NotSerialized)
				{
					Return (One)
				}

				Method (_DSS, 1, NotSerialized)
				{
				}
			}
		}

		/*
		 * Hardware without a Windows driver so far: visible in the Device
		 * Manager, no resources.  From Samsung's stock device tree and the
		 * mainline gt510 device tree.
		 */
		Device (WLAN)	// WCNSS/Pronto
		{
			Name (_HID, "T5500007")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 Wi-Fi (WCN3660B)"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (BLTH)	// WCNSS/Pronto
		{
			Name (_HID, "T5500008")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 Bluetooth (WCN3660B)"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (SND0)	// LPASS
		{
			Name (_HID, "T5500009")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 sound and speakers (MAX98357A)"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (HPJK)	// PM8916 codec + jack detection
		{
			Name (_HID, "T550000A")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 headphone jack (PM8916 codec)"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (CAMR)	// CCI, CSI
		{
			Name (_HID, "T550000B")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 rear camera"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (CAMF)	// CCI, CSI
		{
			Name (_HID, "T550000C")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 front camera"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (ALS0)	// I2C
		{
			Name (_HID, "T550000D")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 light sensor (CM3323)"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (VIBR)	// PWM
		{
			Name (_HID, "T550000E")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 vibration motor"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (VDEC)	// qcom,vidc@1d00000
		{
			Name (_HID, "T550000F")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 video decoder (Venus)"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (PEP0)	// t550pep: reports the CPU speed to Windows
		{
			Name (_HID, "T5500011")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 processor power plug-in"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (MIC0)	// PM8916 codec, LPASS
		{
			Name (_HID, "T5500010")
			Name (_UID, Zero)
			Name (_STR, Unicode ("SM-T550 microphone"))
			Method (_STA, 0, NotSerialized)
			{
				Return (T5ST ())
			}
		}

		Device (USB0)
		{
			Name (_HID, EISAID ("PNP0D20"))
			Name (_CID, EISAID ("PNP0D20"))
			Name (_UID, Zero)
			Name (_CCA, Zero)	// DMA is not cache coherent
			Name (_HRV, One)	// IntegratedTTSpeedInPortSc
			Name (_S0W, Zero)	// stays in D0 (as Microsoft's i.MX6 ChipIdea table)

			Name (_CRS, ResourceTemplate ()
			{
				// EHCI capability registers (vendor block + 0x100)
				Memory32Fixed (ReadWrite, 0x078D9100, 0x00000100)
				Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, , , )
				{
					166,
				}
			})

			OperationRegion (USBR, SystemMemory, 0x078D9000, 0x400)
			Field (USBR, DWordAcc, NoLock, Preserve)
			{
				Offset (0x90),
				SBUS, 32,	// SBUSCFG
				Offset (0x98),
				AHBM, 32,	// AHB_MODE
				Offset (0x9C),
				GCFG, 32,	// GENCONFIG
				Offset (0xA0),
				GCF2, 32,	// GENCONFIG_2
				Offset (0x140),
				UCMD, 32,	// USBCMD
				Offset (0x170),
				ULPV, 32,	// ULPI viewport
				Offset (0x184),
				PSC1, 32,	// PORTSC1
				Offset (0x1A8),
				UMOD, 32,	// USBMODE
				Offset (0x240),
				PHYC, 32,	// HS_PHY_CTRL
			}

			/* ULPI register write through the viewport: Arg0 = reg, Arg1 = value */
			Method (ULPW, 2, Serialized)
			{
				ULPV = 0x80000000	// ULPIWU: wake the ULPI interface
				Local0 = 10000
				While (((ULPV & 0x80000000) != Zero) && (Local0 > Zero))
				{
					Stall (1)
					Local0--
				}

				ULPV = (0x60000000 | (Arg0 << 16) | Arg1)	// ULPIRUN | ULPIRW
				Local0 = 10000
				While (((ULPV & 0x40000000) != Zero) && (Local0 > Zero))
				{
					Stall (1)
					Local0--
				}
			}

			/* ULPI register read: returns the value, or Ones on timeout */
			Method (ULPR, 1, Serialized)
			{
				ULPV = 0x80000000
				Local0 = 10000
				While (((ULPV & 0x80000000) != Zero) && (Local0 > Zero))
				{
					Stall (1)
					Local0--
				}

				ULPV = (0x40000000 | (Arg0 << 16))	// ULPIRUN, read
				Local0 = 10000
				While (Local0 > Zero)
				{
					Local1 = ULPV
					If ((Local1 & 0x40000000) == Zero)
					{
						Return ((Local1 >> 8) & 0xFF)
					}

					Stall (1)
					Local0--
				}

				Return (Ones)
			}

			/* PHY tuning: 44 63 24 13.  Samsung's 6F in 0x81 fails at high speed under Windows, 63 works */
			Method (PTUN, 0, Serialized)
			{
				ULPW (0x80, 0x44)
				ULPW (0x81, 0x63)
				ULPW (0x82, 0x24)
				ULPW (0x83, 0x13)
			}

			/*
			 * PHY power-on reset (HS_PHY_CTRL bit 0 for 12 us): the PHY takes
			 * the tuning only at POR.  Then wait up to 20 ms for ULPI.
			 */
			Method (PPOR, 0, Serialized)
			{
				PHYC |= One
				Stall (12)
				PHYC &= ~One

				Local0 = 20
				While (Local0 > Zero)
				{
					Sleep (1)
					If (ULPR (Zero) != Ones)
					{
						Break
					}

					Local0--
				}
			}

			/* Host-mode setup after a controller reset (EhcChipIdeaPostReset) */
			Method (HPST, 0, Serialized)
			{
				Sleep (10)	// the ULPI PHY needs a moment after the reset

				// PTS = ULPI; leave the write-1-to-clear bits (CSC/PEC/OCC) alone
				PSC1 = ((PSC1 & 0x3FFFFFD5) | 0x80000000)
				// host mode, streaming disabled (SDIS), as ehci-msm writes 0x13
				UMOD = ((UMOD & 0xFFFFFFFC) | 0x13)

				PTUN ()
				PPOR ()
				If ((ULPR (0x80) != 0x44) || (ULPR (0x81) != 0x63) ||
				    (ULPR (0x82) != 0x24) || (ULPR (0x83) != 0x13))
				{
					PTUN ()
				}

				// VBUS/session valid from software (lk2nd target_usb_init)
				ULPW (0x97, 0x03)			// MISC_A_SET: VBUSVLDEXTSEL | VBUSVLDEXT
				GCF2 = ((GCF2 & 0xFFF7FFFF) | 0x80)	// clear ULPI_TX_PKT_EN_CLR_FIX, set SESS_VLD_CTRL_EN
				UCMD |= 0x02000000			// USBCMD SESS_VLD_CTRL

				// host-side terminations, PHY kept awake
				ULPW (0x0B, 0x06)	// OTG_CTRL_SET: D+/D- pull-downs
				ULPW (0x06, 0x04)	// FUNC_CTRL_CLR: TermSelect
				ULPW (0x05, 0x40)	// FUNC_CTRL_SET: SuspendM

				// bus setup from the vendor init sequence
				SBUS = Zero
				AHBM = 0x08
				GCFG &= 0xFFFFFFEF	// TXFIFO_IDLE_FORCE_DIS cleared (rx buffer collision workaround)
			}

			/*
			 * Older post-reset hook of the Windows EHCI driver, used by
			 * Microsoft's own i.MX6 ChipIdea tables; same work as _DSM 1.
			 * Running both after a reset is harmless.
			 */
			Method (_UBF, 0, Serialized)
			{
				HPST ()
			}

			Method (_DSM, 4, Serialized)
			{
				If ((Arg0 == ToUUID ("ce2ee385-00e6-48cb-9f05-2edb927c4899")))
				{
					If ((Arg2 == Zero))
					{
						Return (Buffer (One) { 0x43 })	// functions 0, 1 and 6
					}

					If ((Arg2 == One))
					{
						HPST ()		// post-reset processing: host mode
						Return (Zero)
					}

					If ((Arg2 == 0x06))
					{
						Return (One)	// register access: 32-bit only, as Linux and the firmware use it
					}
				}

				Return (Buffer (One) { 0x00 })
			}
		}
	}

	/* EMMC */
	Device (SDC1)
	{
		Name (_HID, "QCOM2466")
		Name (_CID, "ACPIQCOM2466")	// same bytes as the old prebuilt AML (its source had a backslash after ACPI, dropped as an unknown escape)
		Name (_UID, Zero)  // _UID: Unique ID
		Name (_CCA, Zero)  // _CCA: Cache Coherency Attribute

		Method (_CRS, 0, NotSerialized)  // _CRS: Current Resource Settings
		{
			Name (RBUF, ResourceTemplate ()
			{
				Memory32Fixed (ReadWrite,
				0x07824900,	 // Address Base
				0x00000200,	 // Address Length
				)
				Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
				{
					155,
				}
			})
			Return (RBUF) /* \_SB_.SDC1._CRS.RBUF */
		}

		Device (EMMC)
		{
			Method (_ADR, 0, NotSerialized)  // _ADR: Address
			{
				Return (0x08)
			}

			Method (_RMV, 0, NotSerialized)  // _RMV: Removal Status
			{
				Return (Zero)
			}
		}

		Method (_DIS, 0, NotSerialized)  // _DIS: Disable Device
		{
		}

		Method (_STA, 0, NotSerialized)  // _STA: Status
		{
			Return (0x0F)
		}
	}

	Device (SDC2)
	{
		Name (_HID, "QCOM2466")
		Name (_CID, "ACPIQCOM2466")	// same bytes as the old prebuilt AML (its source had a backslash after ACPI, dropped as an unknown escape)
		Name (_UID, 1)  // _UID: Unique ID
		Name (_CCA, Zero)  // _CCA: Cache Coherency Attribute

		Method (_CRS, 0, NotSerialized)  // _CRS: Current Resource Settings
		{
			Name (RBUF, ResourceTemplate ()
			{
				Memory32Fixed (ReadWrite,
					0x07864900,	 // Address Base
					0x00000200,	 // Address Length
				)
				Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
				{
					157,
				}
			})
			Return (RBUF) /* \_SB_.SDC1._CRS.RBUF */
		}

		/*
		 * The SD card, described like the eMMC under SDC1: the memory
		 * device (_ADR 8) in slot 0, not removable.  The slot's card
		 * detect is TLMM GPIO 38, which Windows cannot read (no GPIO
		 * driver), and the controller's own card-detect input is not
		 * wired, so as a removable slot sdbus never sees the card.  As a
		 * fixed device it is set up at boot and shows up as a fixed disk,
		 * which Windows Setup can also install to.  The card is not
		 * hot-pluggable in Windows.
		 */
		Device (CARD)
		{
			Method (_ADR, 0, NotSerialized)  // _ADR: Address
			{
				Return (0x08)
			}

			Method (_RMV, 0, NotSerialized)  // _RMV: Removal Status
			{
				Return (Zero)
			}
		}

		Method (_DIS, 0, NotSerialized)  // _DIS: Disable Device
		{
		}

		/*
		 * GCC branch controls of the SDCC2 clocks (GCC base 0x01800000:
		 * APPS_CBCR 0x43018, AHB_CBCR 0x4301C); bit 31 is CLK_OFF.  The
		 * firmware only turns these on when it found a card and set the
		 * slot up.  Touching the controller with its clocks off hangs the
		 * bus, so without a card (Windows on the eMMC, SD slot empty) the
		 * device is not reported.
		 */
		OperationRegion (GCC2, SystemMemory, 0x01843018, 0x08)
		Field (GCC2, DWordAcc, NoLock, Preserve)
		{
			APPC, 32,
			AHBC, 32,
		}

		Method (_STA, 0, NotSerialized)  // _STA: Status
		{
			If (((APPC | AHBC) & 0x80000000) == Zero)
			{
				Return (0x0F)
			}

			Return (Zero)
		}
	}
}
