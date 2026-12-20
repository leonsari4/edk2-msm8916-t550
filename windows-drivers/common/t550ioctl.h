/*
 * t550ioctl.h - interface shared by the SM-T550 Windows drivers and the
 * user-mode tools (t550info.exe, the installer).
 *
 * Every T550 driver registers one device interface.  IOCTL_T550_GET_STATUS
 * returns a NUL-terminated ASCII text report; IOCTL_T550_SET_VALUE changes
 * one driver setting (Key/Value pairs listed below).
 */
#ifndef T550IOCTL_H
#define T550IOCTL_H

/* {fa6a8732-895e-42f6-a4db-13899684eb46} CPU speed / platform */
DEFINE_GUID(GUID_T550_PLAT,  0xfa6a8732, 0x895e, 0x42f6, 0xa4, 0xdb, 0x13, 0x89, 0x96, 0x84, 0xeb, 0x46);
/* {7f7d444f-a409-4c4d-bcaf-2d31c62c9b76} touchscreen */
DEFINE_GUID(GUID_T550_TOUCH, 0x7f7d444f, 0xa409, 0x4c4d, 0xbc, 0xaf, 0x2d, 0x31, 0xc6, 0x2c, 0x9b, 0x76);
/* {75972729-4e93-4c04-9861-d191c70464c1} buttons */
DEFINE_GUID(GUID_T550_KEYS,  0x75972729, 0x4e93, 0x4c04, 0x98, 0x61, 0xd1, 0x91, 0xc7, 0x04, 0x64, 0xc1);
/* {4fa12429-adf8-4135-9ce6-50c918457bb0} battery, charger, USB OTG power */
DEFINE_GUID(GUID_T550_BATT,  0x4fa12429, 0xadf8, 0x4135, 0x9c, 0xe6, 0x50, 0xc9, 0x18, 0x45, 0x7b, 0xb0);
/* {fa562f4f-cb29-4c0f-81b7-3af19fdcf5d9} accelerometer (rotation) */
DEFINE_GUID(GUID_T550_ACCEL, 0xfa562f4f, 0xcb29, 0x4c0f, 0x81, 0xb7, 0x3a, 0xf1, 0x9f, 0xdc, 0xf5, 0xd9);

#define T550_DEVICE_TYPE        0x8550

#define IOCTL_T550_GET_STATUS   CTL_CODE(T550_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_T550_SET_VALUE    CTL_CODE(T550_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define T550_STATUS_MAX         16384   /* largest status text, bytes */

typedef struct _T550_SET_VALUE {
    unsigned long Key;
    long          Value;
} T550_SET_VALUE;

/* Keys for the platform driver (t550plat) */
#define T550_KEY_PLAT_MODE      1   /* 0 auto (by load), 1 battery saver (max 800 MHz),
                                       2 maximum (always top speed), 3 fixed 800 MHz */
#define T550_KEY_PLAT_MAXKHZ    2   /* user cap in kHz, 0 = no cap */

/* Keys for the buttons driver (t550keys) */
#define T550_KEY_KEYS_BRIGHTNESS 10 /* backlight level 1..255 */
#define T550_KEY_KEYS_SCREEN     11 /* 0 = screen off, 1 = on */
#define T550_KEY_KEYS_COVER      12 /* 1 = closing the cover turns the screen off */
#define T550_KEY_KEYS_POWERLOCK  13 /* 1 = lock Windows when the power key turns the screen off */

/* Keys for the battery driver (t550batt) */
#define T550_KEY_BATT_OTG        20 /* 0 = never power USB devices, 1 = automatic */
#define T550_KEY_BATT_CHARGE     21 /* 0 = leave the charger as it is (slow), 1 = by charger type, 2 = always fast */

/* Keys for the touchscreen driver (t550touch) */
#define T550_KEY_TOUCH_BACKKEY   40 /* what the Back touch key sends, T550_BACKKEY_* */
#define T550_BACKKEY_BACKSPACE   0  /* Backspace (the long left arrow key) - default */
#define T550_BACKKEY_ALT_LEFT    1  /* Alt + Left arrow: "back" in Explorer, browsers, Settings */
#define T550_BACKKEY_BROWSER     2  /* consumer AC Back (browser back key) */
#define T550_BACKKEY_ESCAPE      3  /* Escape */
#define T550_BACKKEY_NONE        4  /* nothing */
#define T550_BACKKEY_MAX         4

/* Keys for the accelerometer driver (t550accel) */
#define T550_KEY_ACCEL_MOUNT     30 /* 0..7: axis mapping variant (see t550info) */

#define T550_PLAT_MODE_AUTO     0
#define T550_PLAT_MODE_SAVER    1
#define T550_PLAT_MODE_MAX      2
#define T550_PLAT_MODE_FIXED    3

#endif /* T550IOCTL_H */
