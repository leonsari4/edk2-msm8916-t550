SM-T550 Windows drivers
=======================

Drivers for Windows 10 ARM64 on the Samsung Galaxy Tab A 9.7 (SM-T550),
booted through lk2nd and the T550 UEFI firmware.

Needs: T550 UEFI firmware v0.57 or newer (it adds the five driver devices).


What the drivers do
-------------------
t550plat   CPU speed follows the load like Android (200 MHz - 1.19 GHz),
           with the stock Samsung voltages for this chip; temperature
           protection (slows down at 80 C, 800 MHz at 85 C, 400 MHz at
           105 C). Also switches on the rotation sensor's power supply.
t550touch  Touchscreen (10 fingers). The Back key works as "Back", the
           Recent key opens Task View (Win+Tab).
t550keys   Volume Up / Down, Home = Windows key. The power key and closing
           the cover turn the screen (backlight) off and on again. The
           screen also follows Windows' "turn off the screen after" setting.
           While you turned the screen off, touches are ignored.
t550batt   Battery percent, charging state and time left in the taskbar.
           Charging as fast as on Android with a Samsung or other wall
           charger. Charging stops if the battery is colder than -5 C or
           hotter than 60 C. USB devices on an OTG adapter get power when
           the adapter is plugged in, also after Windows has started
           (hot-plug), and the power goes off when it is unplugged.
t550accel  Rotation sensor for automatic screen rotation.


Settings and status
-------------------
Start menu > "T550 Drivers" (t550info.exe, asks for administrator rights).
It shows what every driver is doing and lets you change:
  CPU speed mode and limit, brightness, cover / power key behaviour,
  OTG power, fast charging, and the rotation direction.
"Copy report" copies everything for a bug report.

If the screen rotates the wrong way, pick another "Rotation fix" entry
(try "1: upside down" first).


If something goes wrong
-----------------------
Hold Volume Up while Windows starts - from the moment the Windows logo
appears until the desktop. Then none of the five drivers loads for that
start. (Volume Up held earlier, before the Windows logo, opens the
firmware's boot menu instead.)

Every driver can also be switched off permanently with the registry value
HKLM\SYSTEM\CurrentControlSet\Services\<driver>\Parameters\Disable = 1.

Remove everything: run T550-Drivers-Setup.exe /uninstall


Test mode
---------
The drivers are signed with a self-made test certificate, so Windows has
to run in test signing mode ("Test Mode" in the corner of the desktop).
The installer turns it on; it works after a restart.


Not included yet
----------------
Wi-Fi, Bluetooth, sound, real display driver (smooth brightness, auto
brightness), faster SD card, GPU. Cameras and hardware video decoding are
not possible.
