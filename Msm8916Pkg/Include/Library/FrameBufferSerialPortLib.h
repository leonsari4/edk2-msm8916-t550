#ifndef _FRAMEBUFFER_SERIALPORT_LIB_H_
#define _FRAMEBUFFER_SERIALPORT_LIB_H_

typedef struct _FBCON_POSITION {
  INTN x;
  INTN y;
} FBCON_POSITION, *PFBCON_POSITION;

typedef struct _FBCON_COLOR {
  UINTN Foreground;
  UINTN Background;
} FBCON_COLOR, *PFBCON_COLOR;

/*
 * Console cursor shared by every module that links this library (PrePi,
 * DxeCore and each driver have their own copy of the code and globals).
 * Without it each module starts printing at row 0 and overwrites the log.
 * Lives in the last page of the "Reser. Uncached0" boot-services region of
 * DeviceMemoryMap.h, mapped non-cacheable so all modules see the same data.
 * PrePi clears the magic after painting the screen.
 */
#define FBCON_SHARED_STATE_ADDR  0x803FF000
#define FBCON_SHARED_MAGIC       0x4E434246 /* 'FBCN' */

typedef struct _FBCON_SHARED_STATE {
  UINT32         Magic;
  UINT32         Reserved;
  FBCON_POSITION Position;
} FBCON_SHARED_STATE;

enum FbConMsgType {
  /* type for menu */
  FBCON_COMMON_MSG = 0,
  FBCON_UNLOCK_TITLE_MSG,
  FBCON_TITLE_MSG,
  FBCON_SUBTITLE_MSG,

  /* type for warning */
  FBCON_YELLOW_MSG,
  FBCON_ORANGE_MSG,
  FBCON_RED_MSG,
  FBCON_GREEN_MSG,

  /* and the select message's background */
  FBCON_SELECT_MSG_BG_COLOR,
};

void ResetFb(void);

UINTN
EFIAPI
SerialPortWriteCritical(IN UINT8 *Buffer, IN UINTN NumberOfBytes);

#endif
