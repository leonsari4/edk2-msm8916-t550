SM-T550 Windows drivers
=======================

Drivers for Windows 10 ARM64 on the Samsung Galaxy Tab A 9.7 (SM-T550),
booted through lk2nd and the T550 UEFI firmware.

Needs: T550 UEFI firmware v0.57 or newer (it adds the five driver devices).
The drivers, the T550 Drivers app and the installer always have the same
version number (shown in the app and in Settings > Apps).


What the drivers do
-------------------
t550plat   CPU speed follows the load like Android: 200 MHz up to 1.2 GHz
           (1190 MHz - the stock top speed that Samsung calls 1.2 GHz),
           with the stock Samsung voltages for this chip; temperature
           protection (slows down at 80 C, 800 MHz at 85 C, 400 MHz at
           105 C). Also switches on the rotation sensor's power supply.
           "Shut down" turns the tablet off ("Restart" restarts it).
           Task Manager cannot show the changing speed (it only knows
           Windows' own power management); the T550 Drivers app shows it.
t550touch  Touchscreen (10 fingers). The Back key sends Backspace (the
           arrow key above Enter): it deletes in text fields and goes back
           in Explorer. In T550 Drivers > Settings > "Back touch key" it
           can be Alt + Left arrow instead (Back in Edge, Explorer,
           Settings and most apps), the browser Back key, Escape, or
           nothing. The Recent key opens Task View (Win+Tab).
t550keys   Volume Up / Down, Home = Windows key. The power key and closing
           the cover turn the screen (backlight) off and on again. The
           screen also follows Windows' "turn off the screen after" setting.
           While you turned the screen off, touches are ignored.
t550batt   Battery percent, charging state and time left in the taskbar.
           Charging like on Android: up to 4.30 V, as fast as on Android
           with a Samsung or other wall charger, slowly (about 0.5 A) from
           a PC's USB port. Like Samsung's own software it charges only up
           to 4.10 V while the battery is hotter than 41 C or colder than
           15 C, and stops charging when it is hotter than 60 C or colder
           than -5 C. USB devices on an OTG adapter get power when the
           adapter is plugged in, also after Windows has started
           (hot-plug), and the power goes off when it is unplugged. If a
           USB device draws too much current, its power is switched off
           and on once; after a second overload it stays off until the
           adapter is unplugged.
t550accel  Rotation sensor for automatic screen rotation.


The T550 Drivers app
--------------------
Start menu or desktop > "T550 Drivers" (t550info.exe, asks for
administrator rights).
  Overview   CPU speed and load graph, battery, USB, rotation, screen,
             system information and the state of every driver.
  Settings   CPU speed mode and limit, brightness, screen off, cover and
             power key, Back touch key, charging, OTG power, rotation fix.
  Report     everything as text: "Copy" or "Save on the desktop" for a
             bug report.

If the screen rotates the wrong way, pick another "Rotation fix" entry
(try "1: upside down" first).


If something goes wrong
-----------------------
Hold Volume Up while Windows starts - from the moment the Windows logo
appears until the desktop. Then none of the five drivers loads for that
start. (Volume Up held earlier, before the Windows logo, opens the
firmware's boot menu instead.) Without the drivers, "Shut down" restarts
the tablet, as before.

Every driver can also be switched off permanently with the registry value
HKLM\SYSTEM\CurrentControlSet\Services\<driver>\Parameters\Disable = 1.

Remove everything: Settings > Apps > "SM-T550 Drivers" > Uninstall
(or run T550-Drivers-Setup.exe /uninstall).


Test mode
---------
The drivers are signed with a self-made test certificate, so Windows has
to run in test signing mode ("Test Mode" in the corner of the desktop).
The installer turns it on; it works after a restart. The tablet's date
must be right (the installer checks it): Windows does not install drivers
whose certificate is not valid on the current date.


Not included yet
----------------
Wi-Fi, Bluetooth, sound, real display driver (smooth brightness, auto
brightness), faster SD card, GPU. Cameras and hardware video decoding are
not possible.
