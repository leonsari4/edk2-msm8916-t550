/*
 * t550vhf.h - small helpers shared by the VHF (virtual HID) source drivers.
 */
#ifndef T550VHF_H
#define T550VHF_H

#include <hidclass.h>     /* HID_XFER_PACKET */
#include <vhf.h>

/*
 * Shared "touch allowed" flag, a named notification event.
 * Signalled = screen on (normal).  t550keys clears it while the user has
 * turned the screen off (power key / cover), so the touch driver ignores
 * the dark panel.  A newly created event starts signalled (= on), so touch
 * works even when the buttons driver is not running.
 */
#define T550_SCREEN_ON_EVENT    L"\\BaseNamedObjects\\T550ScreenOn"

/* HID usages */
#define HID_KBD_LEFT_ALT_BIT    0x04    /* modifier byte bit for Left Alt */
#define HID_KBD_LEFT_GUI_BIT    0x08    /* modifier byte bit for Left GUI (Windows key) */
#define HID_KBD_ESCAPE          0x29
#define HID_KBD_BACKSPACE       0x2A
#define HID_KBD_TAB             0x2B
#define HID_KBD_LEFT_ARROW      0x50
#define HID_KBD_L               0x0F
#define HID_CONS_VOL_UP         0x00E9
#define HID_CONS_VOL_DOWN       0x00EA
#define HID_CONS_AC_BACK        0x0224

#endif
