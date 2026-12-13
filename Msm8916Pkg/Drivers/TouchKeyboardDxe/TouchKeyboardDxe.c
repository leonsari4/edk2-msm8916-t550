/** @file
  On-screen touch keyboard for the UEFI Shell, boot menu and setup.

  The keyboard is drawn in a strip at the bottom of the panel
  (PcdTouchKeyboardHeight).  SimpleFbDxe starts in a GOP mode that leaves
  this strip out, so console text never covers the keys.  Touches come from
  the maXTouch driver (EFI_ABSOLUTE_POINTER_PROTOCOL, coordinates in screen
  pixels) and keys are queued into the platform keypad, which is the
  system console input (PlatformBootManagerLib).

  Before an OS loader is started (ReadyToBoot for any boot option other
  than the UEFI Shell or UiApp) the keyboard stops and the GOP is switched
  back to the full-panel mode, so Windows gets the whole screen.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PlatformKeypadLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include <Guid/EventGroup.h>
#include <Guid/GlobalVariable.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleTextInEx.h>
#include <Protocol/SimpleTextOut.h>

//
// The header defines a global font table; FrameBufferSerialPortLib (linked
// in through DebugLib) defines the same symbol.  Rename this module's copy.
//
#define font5x12  mTouchKbdFont5x12
#include <Resources/font5x12.h>
#undef font5x12

#define KBD_ROWS              5
#define KBD_UNITS_PER_ROW     15
#define KBD_POLL_100NS        (25 * 10000)    /* 25 ms */
#define KBD_REPEAT_DELAY      20              /* polls: 500 ms */
#define KBD_REPEAT_RATE       3               /* polls: 75 ms */
#define KBD_REFRESH_POLLS     80              /* full redraw every 2 s */
#define KBD_GLYPH_SCALE       2

#define COLOR_BACKGROUND      0x00181818
#define COLOR_KEY             0x00404040
#define COLOR_KEY_SPECIAL     0x00303848
#define COLOR_KEY_PRESSED     0x002080FF
#define COLOR_KEY_LATCHED     0x00A06000
#define COLOR_LABEL           0x00FFFFFF

typedef enum {
  KeyChar,       // printable, Normal/Shifted characters
  KeyScan,       // EFI scan code
  KeyEnter,
  KeyBackspace,
  KeyTab,
  KeyShift,
  KeyCaps,
  KeyCtrl,
  KeyFn
} KEY_KIND;

typedef struct {
  UINT8         Units;
  KEY_KIND      Kind;
  CHAR16        Normal;      // KeyChar: character; KeyScan: scan code
  CHAR16        Shifted;     // KeyChar: shifted character
  CHAR16        FnScan;      // scan code with Fn latched (0: none)
  CONST CHAR8   *Label;      // NULL: draw the character itself
} KEY_DEF;

//
// Every row adds up to KBD_UNITS_PER_ROW units.
//
STATIC CONST KEY_DEF  mRow0[] = {
  { 1, KeyScan,      SCAN_ESC, 0,   0,         "Esc" },
  { 1, KeyChar,      L'1', L'!', SCAN_F1,  NULL },
  { 1, KeyChar,      L'2', L'@', SCAN_F2,  NULL },
  { 1, KeyChar,      L'3', L'#', SCAN_F3,  NULL },
  { 1, KeyChar,      L'4', L'$', SCAN_F4,  NULL },
  { 1, KeyChar,      L'5', L'%', SCAN_F5,  NULL },
  { 1, KeyChar,      L'6', L'^', SCAN_F6,  NULL },
  { 1, KeyChar,      L'7', L'&', SCAN_F7,  NULL },
  { 1, KeyChar,      L'8', L'*', SCAN_F8,  NULL },
  { 1, KeyChar,      L'9', L'(', SCAN_F9,  NULL },
  { 1, KeyChar,      L'0', L')', SCAN_F10, NULL },
  { 1, KeyChar,      L'-', L'_', SCAN_F11, NULL },
  { 1, KeyChar,      L'=', L'+', SCAN_F12, NULL },
  { 2, KeyBackspace, 0,    0,    0,        "Bksp" },
};

STATIC CONST KEY_DEF  mRow1[] = {
  { 1, KeyTab,  0,    0,    0, "Tab" },
  { 1, KeyChar, L'q', L'Q', 0, NULL },
  { 1, KeyChar, L'w', L'W', 0, NULL },
  { 1, KeyChar, L'e', L'E', 0, NULL },
  { 1, KeyChar, L'r', L'R', 0, NULL },
  { 1, KeyChar, L't', L'T', 0, NULL },
  { 1, KeyChar, L'y', L'Y', 0, NULL },
  { 1, KeyChar, L'u', L'U', 0, NULL },
  { 1, KeyChar, L'i', L'I', 0, NULL },
  { 1, KeyChar, L'o', L'O', 0, NULL },
  { 1, KeyChar, L'p', L'P', 0, NULL },
  { 1, KeyChar, L'[', L'{', 0, NULL },
  { 1, KeyChar, L']', L'}', 0, NULL },
  { 1, KeyChar, L'\\', L'|', 0, NULL },
  { 1, KeyScan, SCAN_DELETE, 0, SCAN_INSERT, "Del" },
};

STATIC CONST KEY_DEF  mRow2[] = {
  { 2, KeyCaps,  0,    0,    0, "Caps" },
  { 1, KeyChar,  L'a', L'A', 0, NULL },
  { 1, KeyChar,  L's', L'S', 0, NULL },
  { 1, KeyChar,  L'd', L'D', 0, NULL },
  { 1, KeyChar,  L'f', L'F', 0, NULL },
  { 1, KeyChar,  L'g', L'G', 0, NULL },
  { 1, KeyChar,  L'h', L'H', 0, NULL },
  { 1, KeyChar,  L'j', L'J', 0, NULL },
  { 1, KeyChar,  L'k', L'K', 0, NULL },
  { 1, KeyChar,  L'l', L'L', 0, NULL },
  { 1, KeyChar,  L';', L':', 0, NULL },
  { 1, KeyChar,  L'\'', L'"', 0, NULL },
  { 2, KeyEnter, 0,    0,    0, "Enter" },
};

STATIC CONST KEY_DEF  mRow3[] = {
  { 2, KeyShift, 0,    0,    0, "Shift" },
  { 1, KeyChar,  L'z', L'Z', 0, NULL },
  { 1, KeyChar,  L'x', L'X', 0, NULL },
  { 1, KeyChar,  L'c', L'C', 0, NULL },
  { 1, KeyChar,  L'v', L'V', 0, NULL },
  { 1, KeyChar,  L'b', L'B', 0, NULL },
  { 1, KeyChar,  L'n', L'N', 0, NULL },
  { 1, KeyChar,  L'm', L'M', 0, NULL },
  { 1, KeyChar,  L',', L'<', 0, NULL },
  { 1, KeyChar,  L'.', L'>', 0, NULL },
  { 1, KeyChar,  L'/', L'?', 0, NULL },
  { 1, KeyScan,  SCAN_PAGE_UP,   0, 0, "PgU" },
  { 1, KeyScan,  SCAN_UP,        0, 0, "Up" },
  { 1, KeyScan,  SCAN_PAGE_DOWN, 0, 0, "PgD" },
};

STATIC CONST KEY_DEF  mRow4[] = {
  { 2, KeyCtrl, 0,     0,    0, "Ctrl" },
  { 2, KeyFn,   0,     0,    0, "Fn" },
  { 1, KeyChar, L'`',  L'~', 0, NULL },
  { 5, KeyChar, L' ',  L' ', 0, "Space" },
  { 1, KeyScan, SCAN_HOME,  0, 0, "Hom" },
  { 1, KeyScan, SCAN_LEFT,  0, 0, "<" },
  { 1, KeyScan, SCAN_DOWN,  0, 0, "Dn" },
  { 1, KeyScan, SCAN_RIGHT, 0, 0, ">" },
  { 1, KeyScan, SCAN_END,   0, 0, "End" },
};

typedef struct {
  CONST KEY_DEF  *Keys;
  UINTN          Count;
} KEY_ROW;

STATIC CONST KEY_ROW  mRows[KBD_ROWS] = {
  { mRow0, ARRAY_SIZE (mRow0) },
  { mRow1, ARRAY_SIZE (mRow1) },
  { mRow2, ARRAY_SIZE (mRow2) },
  { mRow3, ARRAY_SIZE (mRow3) },
  { mRow4, ARRAY_SIZE (mRow4) },
};

STATIC CONST EFI_GUID  mUiAppFileGuid = {
  0x462CAA21, 0x7614, 0x4503, { 0x83, 0x6E, 0x8A, 0xB6, 0xF4, 0x66, 0x23, 0x31 }
};

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL    *mGop;
STATIC EFI_ABSOLUTE_POINTER_PROTOCOL   *mPointer;
STATIC PLATFORM_KEYPAD_POLL_PROTOCOL   *mKeypad;
STATIC EFI_EVENT                       mPollEvent;
STATIC EFI_EVENT                       mReadyToBootEvent;
STATIC EFI_EVENT                       mExitBootServicesEvent;

STATIC UINT32   *mFrameBuffer;     // whole panel
STATIC UINT32   *mBackBuffer;      // keyboard strip
STATIC UINT32   mWidth;
STATIC UINT32   mStride;           // pixels per scan line
STATIC UINT32   mTop;              // first scan line of the strip
STATIC UINT32   mHeight;           // strip height
STATIC UINT32   mFullHeight;       // whole panel height
STATIC BOOLEAN  mActive;
//
// TRUE until the boot manager starts something (ReadyToBoot or a firmware
// UI image load).  While set, a tap above the keyboard (the boot countdown
// screen) sends Down, one of the boot-menu hot keys.
//
STATIC BOOLEAN  mPreBoot = TRUE;
STATIC EFI_EVENT  mImageLoadEvent;
STATIC VOID       *mImageLoadRegistration;

STATIC BOOLEAN  mShift;
STATIC BOOLEAN  mCaps;
STATIC BOOLEAN  mCtrl;
STATIC BOOLEAN  mFn;

STATIC BOOLEAN  mTouching;
STATIC INTN     mPressedRow = -1;
STATIC INTN     mPressedCol = -1;
STATIC UINTN    mHoldPolls;
STATIC UINTN    mRefreshPolls;
STATIC UINTN    mTapLogs;

//
// Tap to select in the setup menu (UiApp / display engine).
//
// The display engine draws the selected item with the highlight attribute
// (PcdBrowserField*HighlightColor, white on cyan on this platform; pick
// lists use white on cyan too).  The console output is hooked to keep a
// shadow of the attribute of every text cell, so a tap can be compared with
// the highlighted row: a tap on it sends Enter, a tap on another row sends
// Up/Down one at a time until the highlight arrives there.
//
#define SHADOW_COLS           128
#define SHADOW_ROWS           64
#define NAV_MAX_STEPS         48
#define NAV_IDLE_POLLS        20              /* 500 ms without a redraw */
#define NAV_SETTLE_POLLS      2               /* 50 ms without a new highlight */

STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mConOut;
STATIC EFI_TEXT_STRING                  mOrgOutputString;
STATIC EFI_TEXT_CLEAR_SCREEN            mOrgClearScreen;
STATIC EFI_TEXT_SET_MODE                mOrgSetMode;
STATIC UINT8                            mShadow[SHADOW_ROWS][SHADOW_COLS];
STATIC UINTN                            mShadowCols;
STATIC UINTN                            mShadowRows;
STATIC UINT8                            mHlAttr;
STATIC volatile UINTN                   mHlSeq;      // highlight writes so far
STATIC volatile UINTN                   mLastHlRow;  // row of the latest one

STATIC INTN     mNavTarget = -1;
STATIC UINT16   mNavScan;
STATIC UINTN    mNavSentSeq;
STATIC UINTN    mNavSeenSeq;
STATIC UINTN    mNavSettle;
STATIC UINTN    mNavIdle;
STATIC UINTN    mNavSteps;
STATIC UINTN    mNavLastTop;

STATIC
VOID
KeyRect (
  IN  UINTN   Row,
  IN  UINTN   Col,
  OUT UINT32  *X0,
  OUT UINT32  *Y0,
  OUT UINT32  *X1,
  OUT UINT32  *Y1
  )
{
  UINTN  Unit = 0;
  UINTN  Index;

  for (Index = 0; Index < Col; Index++) {
    Unit += mRows[Row].Keys[Index].Units;
  }

  *X0 = (UINT32)((Unit * mWidth) / KBD_UNITS_PER_ROW);
  *X1 = (UINT32)(((Unit + mRows[Row].Keys[Col].Units) * mWidth) / KBD_UNITS_PER_ROW);
  *Y0 = (UINT32)((Row * mHeight) / KBD_ROWS);
  *Y1 = (UINT32)(((Row + 1) * mHeight) / KBD_ROWS);
}

STATIC
VOID
FillRect (
  IN UINT32  X0,
  IN UINT32  Y0,
  IN UINT32  X1,
  IN UINT32  Y1,
  IN UINT32  Color
  )
{
  UINT32  X;
  UINT32  Y;

  for (Y = Y0; (Y < Y1) && (Y < mHeight); Y++) {
    for (X = X0; (X < X1) && (X < mWidth); X++) {
      mBackBuffer[Y * mWidth + X] = Color;
    }
  }
}

STATIC
VOID
DrawGlyph (
  IN UINT32  X,
  IN UINT32  Y,
  IN CHAR8   Char
  )
{
  CONST unsigned  *Glyph;
  UINT32          Row;
  UINT32          Col;
  UINT32          Bits;
  UINT32          Sx;
  UINT32          Sy;
  UINT8           Code = (UINT8)Char;

  if ((Code < 32) || (Code > 127)) {
    Code = '?';
  }

  Glyph = &mTouchKbdFont5x12[(Code - 32) * 2];
  for (Row = 0; Row < FONT_HEIGHT; Row++) {
    Bits = (Row < FONT_HEIGHT / 2) ? (Glyph[0] >> (Row * FONT_WIDTH))
                                   : (Glyph[1] >> ((Row - FONT_HEIGHT / 2) * FONT_WIDTH));
    for (Col = 0; Col < FONT_WIDTH; Col++) {
      if ((Bits & (1U << Col)) == 0) {
        continue;
      }
      for (Sy = 0; Sy < KBD_GLYPH_SCALE; Sy++) {
        for (Sx = 0; Sx < KBD_GLYPH_SCALE; Sx++) {
          UINT32  Px = X + Col * KBD_GLYPH_SCALE + Sx;
          UINT32  Py = Y + Row * KBD_GLYPH_SCALE + Sy;

          if ((Px < mWidth) && (Py < mHeight)) {
            mBackBuffer[Py * mWidth + Px] = COLOR_LABEL;
          }
        }
      }
    }
  }
}

STATIC
VOID
DrawLabel (
  IN UINT32       X0,
  IN UINT32       Y0,
  IN UINT32       X1,
  IN UINT32       Y1,
  IN CONST CHAR8  *Text
  )
{
  UINT32  Len    = (UINT32)AsciiStrLen (Text);
  UINT32  CharW  = (FONT_WIDTH + 1) * KBD_GLYPH_SCALE;
  UINT32  TextW  = Len * CharW;
  UINT32  TextH  = FONT_HEIGHT * KBD_GLYPH_SCALE;
  UINT32  X;
  UINT32  Y;
  UINT32  Index;

  X = (X1 - X0 > TextW) ? X0 + (X1 - X0 - TextW) / 2 : X0;
  Y = (Y1 - Y0 > TextH) ? Y0 + (Y1 - Y0 - TextH) / 2 : Y0;
  for (Index = 0; Index < Len; Index++) {
    DrawGlyph (X + Index * CharW, Y, Text[Index]);
  }
}

STATIC
BOOLEAN
UpperCaseActive (
  IN CONST KEY_DEF  *Key
  )
{
  BOOLEAN  Letter = (Key->Normal >= L'a') && (Key->Normal <= L'z');

  return (BOOLEAN)(Letter ? (mShift != mCaps) : mShift);
}

STATIC
VOID
DrawKey (
  IN UINTN    Row,
  IN UINTN    Col
  )
{
  CONST KEY_DEF  *Key = &mRows[Row].Keys[Col];
  UINT32         X0, Y0, X1, Y1;
  UINT32         Color;
  CHAR8          Text[8];

  KeyRect (Row, Col, &X0, &Y0, &X1, &Y1);

  Color = (Key->Kind == KeyChar) ? COLOR_KEY : COLOR_KEY_SPECIAL;
  if (((Key->Kind == KeyShift) && mShift) || ((Key->Kind == KeyCaps) && mCaps) ||
      ((Key->Kind == KeyCtrl) && mCtrl) || ((Key->Kind == KeyFn) && mFn)) {
    Color = COLOR_KEY_LATCHED;
  }
  if (((INTN)Row == mPressedRow) && ((INTN)Col == mPressedCol)) {
    Color = COLOR_KEY_PRESSED;
  }

  FillRect (X0, Y0, X1, Y1, COLOR_BACKGROUND);
  FillRect (X0 + 3, Y0 + 3, X1 - 3, Y1 - 3, Color);

  if (mFn && (Key->FnScan >= SCAN_F1) && (Key->FnScan <= SCAN_F10)) {
    AsciiSPrint (Text, sizeof (Text), "F%u", (UINT32)(Key->FnScan - SCAN_F1 + 1));
  } else if (mFn && (Key->FnScan == SCAN_F11)) {
    AsciiStrCpyS (Text, sizeof (Text), "F11");
  } else if (mFn && (Key->FnScan == SCAN_F12)) {
    AsciiStrCpyS (Text, sizeof (Text), "F12");
  } else if (mFn && (Key->FnScan == SCAN_INSERT)) {
    AsciiStrCpyS (Text, sizeof (Text), "Ins");
  } else if (Key->Label != NULL) {
    AsciiStrCpyS (Text, sizeof (Text), Key->Label);
  } else {
    Text[0] = (CHAR8)(UpperCaseActive (Key) ? Key->Shifted : Key->Normal);
    Text[1] = '\0';
  }

  DrawLabel (X0, Y0, X1, Y1, Text);
}

/**
  Copy the strip to the framebuffer.  The strip is outside the GOP mode the
  console uses, so this is the only writer there.
**/
STATIC
VOID
Present (
  VOID
  )
{
  UINT32  Y;

  for (Y = 0; Y < mHeight; Y++) {
    CopyMem (&mFrameBuffer[(mTop + Y) * mStride], &mBackBuffer[Y * mWidth],
             mWidth * sizeof (UINT32));
  }

  WriteBackInvalidateDataCacheRange (&mFrameBuffer[mTop * mStride],
                                     (UINTN)mHeight * mStride * sizeof (UINT32));
}

STATIC
VOID
DrawKeyboard (
  VOID
  )
{
  UINTN  Row;
  UINTN  Col;

  FillRect (0, 0, mWidth, mHeight, COLOR_BACKGROUND);
  for (Row = 0; Row < KBD_ROWS; Row++) {
    for (Col = 0; Col < mRows[Row].Count; Col++) {
      DrawKey (Row, Col);
    }
  }

  Present ();
}

STATIC
BOOLEAN
HitTest (
  IN  UINT64  X,
  IN  UINT64  Y,
  OUT INTN    *Row,
  OUT INTN    *Col
  )
{
  UINTN   R;
  UINTN   C;
  UINT32  X0, Y0, X1, Y1;
  UINT64  LocalY;

  if ((Y < mTop) || (Y >= (UINT64)mTop + mHeight) || (X >= mWidth)) {
    return FALSE;
  }

  LocalY = Y - mTop;
  for (R = 0; R < KBD_ROWS; R++) {
    for (C = 0; C < mRows[R].Count; C++) {
      KeyRect (R, C, &X0, &Y0, &X1, &Y1);
      if ((X >= X0) && (X < X1) && (LocalY >= Y0) && (LocalY < Y1)) {
        *Row = (INTN)R;
        *Col = (INTN)C;
        return TRUE;
      }
    }
  }

  return FALSE;
}

STATIC
VOID
SendKey (
  IN UINT16  ScanCode,
  IN CHAR16  Char,
  IN UINT32  ShiftState
  )
{
  EFI_KEY_DATA  KeyData;

  if ((mKeypad == NULL) || (mKeypad->InjectKey == NULL)) {
    return;
  }

  ZeroMem (&KeyData, sizeof (KeyData));
  KeyData.Key.ScanCode           = ScanCode;
  KeyData.Key.UnicodeChar        = Char;
  KeyData.KeyState.KeyShiftState = ShiftState;
  mKeypad->InjectKey (&KeyData);
}

/**
  Act on a key press.  Returns TRUE if the key auto-repeats while held.
**/
STATIC
BOOLEAN
PressKey (
  IN UINTN  Row,
  IN UINTN  Col
  )
{
  CONST KEY_DEF  *Key        = &mRows[Row].Keys[Col];
  UINT32         ShiftState  = EFI_SHIFT_STATE_VALID;
  BOOLEAN        Repeat      = TRUE;
  BOOLEAN        Redraw      = FALSE;
  CHAR16         Char;

  if (mCtrl) {
    ShiftState = EFI_SHIFT_STATE_VALID | EFI_LEFT_CONTROL_PRESSED;
  }

  switch (Key->Kind) {
    case KeyShift:
      mShift = !mShift;
      DrawKeyboard ();
      return FALSE;
    case KeyCaps:
      mCaps = !mCaps;
      DrawKeyboard ();
      return FALSE;
    case KeyCtrl:
      mCtrl = !mCtrl;
      DrawKey (Row, Col);
      Present ();
      return FALSE;
    case KeyFn:
      mFn = !mFn;
      DrawKeyboard ();
      return FALSE;

    case KeyEnter:
      SendKey (SCAN_NULL, CHAR_CARRIAGE_RETURN, ShiftState);
      Repeat = FALSE;
      break;
    case KeyBackspace:
      SendKey (SCAN_NULL, CHAR_BACKSPACE, ShiftState);
      break;
    case KeyTab:
      SendKey (SCAN_NULL, CHAR_TAB, ShiftState);
      Repeat = FALSE;
      break;
    case KeyScan:
      if (mFn && (Key->FnScan != 0)) {
        SendKey (Key->FnScan, CHAR_NULL, ShiftState);
      } else {
        SendKey (Key->Normal, CHAR_NULL, ShiftState);
      }
      Repeat = (BOOLEAN)(Key->Normal != SCAN_ESC);
      break;
    case KeyChar:
    default:
      if (mFn && (Key->FnScan != 0)) {
        SendKey (Key->FnScan, CHAR_NULL, ShiftState);
        Repeat = FALSE;
        break;
      }
      Char = UpperCaseActive (Key) ? Key->Shifted : Key->Normal;
      if (mCtrl && (((Char >= L'a') && (Char <= L'z')) || ((Char >= L'A') && (Char <= L'Z')))) {
        //
        // Ctrl+letter: control character, as UsbKbDxe reports it (the
        // Shell's Ctrl-C notify is registered for 0x03 with Ctrl state).
        //
        Char  &= 0x1F;
        Repeat = FALSE;
      }
      SendKey (SCAN_NULL, Char, ShiftState);
      break;
  }

  //
  // Shift, Ctrl and Fn apply to one key.
  //
  if (mShift || mCtrl || mFn) {
    mShift = FALSE;
    mCtrl  = FALSE;
    mFn    = FALSE;
    Redraw = TRUE;
  }

  if (Redraw) {
    DrawKeyboard ();
  }

  return Repeat;
}

/**
  Console geometry of the current text mode, clamped to the shadow size.
**/
STATIC
VOID
ShadowReset (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This
  )
{
  UINTN  Cols = 0;
  UINTN  Rows = 0;

  if (EFI_ERROR (This->QueryMode (This, (UINTN)This->Mode->Mode, &Cols, &Rows)) ||
      (Cols > SHADOW_COLS) || (Rows > SHADOW_ROWS))
  {
    Cols = 0;
    Rows = 0;
  }

  mShadowCols = Cols;
  mShadowRows = Rows;
  SetMem (mShadow, sizeof (mShadow), (UINT8)(This->Mode->Attribute & 0x7F));
}

STATIC
VOID
ShadowScroll (
  IN UINT8  Attr
  )
{
  if (mShadowRows < 2) {
    return;
  }

  CopyMem (&mShadow[0][0], &mShadow[1][0], (mShadowRows - 1) * SHADOW_COLS);
  SetMem (&mShadow[mShadowRows - 1][0], SHADOW_COLS, Attr);
  if (mLastHlRow > 0) {
    mLastHlRow--;
  }
}

/**
  Record the attribute of the cells String is about to cover, following the
  cursor the way the text console moves it.
**/
STATIC
VOID
ShadowWrite (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CONST CHAR16                     *String
  )
{
  INTN     Row  = This->Mode->CursorRow;
  INTN     Col  = This->Mode->CursorColumn;
  UINT8    Attr = (UINT8)(This->Mode->Attribute & 0x7F);
  BOOLEAN  Hl   = (BOOLEAN)(Attr == mHlAttr);
  INTN     HlRow = -1;

  if ((mShadowCols == 0) || (Row < 0) || (Col < 0)) {
    return;
  }

  for ( ; *String != CHAR_NULL; String++) {
    switch (*String) {
      case CHAR_CARRIAGE_RETURN:
        Col = 0;
        break;
      case CHAR_LINEFEED:
        if ((UINTN)Row + 1 < mShadowRows) {
          Row++;
        } else {
          ShadowScroll (Attr);
        }
        break;
      case CHAR_BACKSPACE:
        if (Col > 0) {
          Col--;
        }
        break;
      case 0xFFF0:    // NARROW_CHAR (glyph width marker, no cell)
      case 0xFFF1:    // WIDE_CHAR
        break;
      default:
        if ((UINTN)Col >= mShadowCols) {
          Col = 0;
          if ((UINTN)Row + 1 < mShadowRows) {
            Row++;
          } else {
            ShadowScroll (Attr);
          }
        }
        if ((UINTN)Row < mShadowRows) {
          mShadow[Row][Col] = Attr;
          if (Hl && (HlRow < 0)) {
            HlRow = Row;
          }
        }
        Col++;
        break;
    }
  }

  if (HlRow >= 0) {
    mLastHlRow = (UINTN)HlRow;
    mHlSeq++;
  }
}

STATIC
EFI_STATUS
EFIAPI
HookOutputString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  if ((This == mConOut) && (String != NULL)) {
    ShadowWrite (This, String);
  }

  return mOrgOutputString (This, String);
}

STATIC
EFI_STATUS
EFIAPI
HookClearScreen (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This
  )
{
  EFI_STATUS  Status;

  Status = mOrgClearScreen (This);
  if (This == mConOut) {
    SetMem (mShadow, sizeof (mShadow), (UINT8)(This->Mode->Attribute & 0x7F));
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
HookSetMode (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            ModeNumber
  )
{
  EFI_STATUS  Status;

  Status = mOrgSetMode (This, ModeNumber);
  if (This == mConOut) {
    ShadowReset (This);
  }

  return Status;
}

/**
  Hook the system console output once (when firmware UI starts).
**/
STATIC
VOID
HookConsoleOut (
  VOID
  )
{
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *ConOut = gST->ConOut;
  EFI_TPL                          OldTpl;

  if ((ConOut == NULL) || (ConOut == mConOut) || (ConOut->Mode == NULL)) {
    return;
  }

  if (mConOut != NULL) {
    //
    // The console changed: put the old one back before hooking the new one.
    //
    OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
    mConOut->OutputString = mOrgOutputString;
    mConOut->ClearScreen  = mOrgClearScreen;
    mConOut->SetMode      = mOrgSetMode;
    gBS->RestoreTPL (OldTpl);
  }

  mHlAttr = (UINT8)((PcdGet8 (PcdBrowserFieldTextHighlightColor) |
                     PcdGet8 (PcdBrowserFieldBackgroundHighlightColor)) & 0x7F);

  OldTpl           = gBS->RaiseTPL (TPL_NOTIFY);
  mConOut          = ConOut;
  mOrgOutputString = ConOut->OutputString;
  mOrgClearScreen  = ConOut->ClearScreen;
  mOrgSetMode      = ConOut->SetMode;
  mHlSeq           = 0;
  mLastHlRow       = 0;
  ShadowReset (ConOut);
  ConOut->OutputString = HookOutputString;
  ConOut->ClearScreen  = HookClearScreen;
  ConOut->SetMode      = HookSetMode;
  gBS->RestoreTPL (OldTpl);

  DEBUG ((DEBUG_ERROR, "TouchKbd: menu tap support on (%ux%u text, highlight attr %02x)\n",
          (UINT32)mShadowCols, (UINT32)mShadowRows, mHlAttr));
}

STATIC
BOOLEAN
ShadowRowHighlighted (
  IN UINTN  Row
  )
{
  UINTN  Col;

  if (Row >= mShadowRows) {
    return FALSE;
  }

  for (Col = 0; Col < mShadowCols; Col++) {
    if (mShadow[Row][Col] == mHlAttr) {
      return TRUE;
    }
  }

  return FALSE;
}

/**
  Rows of the highlighted item: the run of highlighted rows around the row
  written last with the highlight attribute.
**/
STATIC
BOOLEAN
HighlightBlock (
  OUT UINTN  *Top,
  OUT UINTN  *Bottom
  )
{
  UINTN  Row;
  UINTN  Best;
  UINTN  BestDistance;
  UINTN  Distance;

  if ((mShadowRows == 0) || (mHlSeq == 0)) {
    return FALSE;
  }

  Row = mLastHlRow;
  if (!ShadowRowHighlighted (Row)) {
    //
    // The latest highlight was overwritten: take the nearest row that
    // still has one.
    //
    Best         = MAX_UINTN;
    BestDistance = MAX_UINTN;
    for (Row = 0; Row < mShadowRows; Row++) {
      if (!ShadowRowHighlighted (Row)) {
        continue;
      }
      Distance = (Row > mLastHlRow) ? Row - mLastHlRow : mLastHlRow - Row;
      if (Distance < BestDistance) {
        Best         = Row;
        BestDistance = Distance;
      }
    }
    if (Best == MAX_UINTN) {
      return FALSE;
    }
    Row = Best;
  }

  *Top = Row;
  while ((*Top > 0) && ShadowRowHighlighted (*Top - 1)) {
    (*Top)--;
  }
  *Bottom = Row;
  while (ShadowRowHighlighted (*Bottom + 1)) {
    (*Bottom)++;
  }

  return TRUE;
}

STATIC
VOID
NavStop (
  IN CONST CHAR8  *Why
  )
{
  if (mTapLogs < 40) {
    mTapLogs++;
    DEBUG ((DEBUG_ERROR, "TouchKbd: menu nav to row %d %a after %u keys\n",
            mNavTarget, Why, (UINT32)mNavSteps));
  }
  mNavTarget = -1;
}

STATIC
VOID
NavSendStep (
  VOID
  )
{
  mNavSteps++;
  mNavSentSeq = mHlSeq;
  mNavSeenSeq = mHlSeq;
  mNavSettle  = 0;
  mNavIdle    = 0;
  SendKey (mNavScan, CHAR_NULL, EFI_SHIFT_STATE_VALID);
}

/**
  A tap on the text area while firmware UI runs.
**/
STATIC
VOID
MenuTap (
  IN UINT64  X,
  IN UINT64  Y
  )
{
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info = mGop->Mode->Info;
  UINT64                                DeltaX;
  UINT64                                DeltaY;
  UINT64                                Col;
  UINT64                                Row;
  UINTN                                 Top;
  UINTN                                 Bottom;
  BOOLEAN                               Found;

  if ((mConOut == NULL) || (gST->ConOut != mConOut) || (mShadowCols == 0)) {
    return;
  }

  //
  // GraphicsConsole centres the text grid (DeltaX/DeltaY) and uses
  // EFI_GLYPH_WIDTH x EFI_GLYPH_HEIGHT cells.
  //
  if ((Info->HorizontalResolution < mShadowCols * EFI_GLYPH_WIDTH) ||
      (Info->VerticalResolution < mShadowRows * EFI_GLYPH_HEIGHT))
  {
    return;
  }

  DeltaX = (Info->HorizontalResolution - mShadowCols * EFI_GLYPH_WIDTH) / 2;
  DeltaY = (Info->VerticalResolution - mShadowRows * EFI_GLYPH_HEIGHT) / 2;
  if ((X < DeltaX) || (Y < DeltaY)) {
    return;
  }

  Col = (X - DeltaX) / EFI_GLYPH_WIDTH;
  Row = (Y - DeltaY) / EFI_GLYPH_HEIGHT;
  if ((Col >= mShadowCols) || (Row >= mShadowRows)) {
    return;
  }

  Found = HighlightBlock (&Top, &Bottom);
  if (mTapLogs < 40) {
    mTapLogs++;
    DEBUG ((DEBUG_ERROR, "TouchKbd: tap %u,%u -> text row %u col %u, highlight %d-%d\n",
            (UINT32)X, (UINT32)Y, (UINT32)Row, (UINT32)Col,
            Found ? (INT32)Top : -1, Found ? (INT32)Bottom : -1));
  }

  mNavTarget = -1;
  if (!Found) {
    return;
  }

  if ((Row >= Top) && (Row <= Bottom)) {
    //
    // The selected item itself: open/activate it.
    //
    SendKey (SCAN_NULL, CHAR_CARRIAGE_RETURN, EFI_SHIFT_STATE_VALID);
    return;
  }

  mNavTarget  = (INTN)Row;
  mNavScan    = (Row > Bottom) ? SCAN_DOWN : SCAN_UP;
  mNavSteps   = 0;
  mNavLastTop = Top;
  NavSendStep ();
}

/**
  Move the highlight one item per redraw until it reaches the tapped row.
**/
STATIC
VOID
MenuNavPoll (
  VOID
  )
{
  UINTN  Seq = mHlSeq;
  UINTN  Top;
  UINTN  Bottom;

  if (mNavTarget < 0) {
    return;
  }

  if (Seq == mNavSentSeq) {
    if (++mNavIdle >= NAV_IDLE_POLLS) {
      NavStop ("stopped (no redraw)");
    }
    return;
  }

  //
  // The display engine runs below this timer's TPL and may be in the
  // middle of a redraw: wait until no new highlight was written for a bit.
  //
  if (Seq != mNavSeenSeq) {
    mNavSeenSeq = Seq;
    mNavSettle  = 0;
    return;
  }
  if (++mNavSettle < NAV_SETTLE_POLLS) {
    return;
  }

  if (!HighlightBlock (&Top, &Bottom)) {
    NavStop ("stopped (highlight gone)");
    return;
  }

  if (((UINTN)mNavTarget >= Top) && ((UINTN)mNavTarget <= Bottom)) {
    NavStop ("reached");
    return;
  }

  //
  // Stop when the highlight jumped past the row (it is not selectable),
  // did not move further (first/last item, scrolling) or wrapped around.
  //
  if (mNavScan == SCAN_DOWN) {
    if ((Top > (UINTN)mNavTarget) || (Top <= mNavLastTop)) {
      NavStop ("stopped (not selectable)");
      return;
    }
  } else {
    if ((Bottom < (UINTN)mNavTarget) || (Top >= mNavLastTop)) {
      NavStop ("stopped (not selectable)");
      return;
    }
  }

  if (mNavSteps >= NAV_MAX_STEPS) {
    NavStop ("stopped (too far)");
    return;
  }

  mNavLastTop = Top;
  NavSendStep ();
}

/**
  Pointer coordinates to panel pixels.  The maXTouch driver reports pixels
  (Mode = panel size), ConSplitter's virtual pointer 0..0x10000; scale by
  the protocol's own range so either works.
**/
STATIC
VOID
PointerToPixels (
  IN  UINT64  X,
  IN  UINT64  Y,
  OUT UINT64  *Px,
  OUT UINT64  *Py
  )
{
  EFI_ABSOLUTE_POINTER_MODE  *Mode = mPointer->Mode;

  if ((Mode != NULL) && (Mode->AbsoluteMaxX > Mode->AbsoluteMinX)) {
    X   = (X > Mode->AbsoluteMinX) ? X - Mode->AbsoluteMinX : 0;
    *Px = DivU64x64Remainder (MultU64x64 (X, mWidth),
                              Mode->AbsoluteMaxX - Mode->AbsoluteMinX, NULL);
  } else {
    *Px = X;
  }

  if ((Mode != NULL) && (Mode->AbsoluteMaxY > Mode->AbsoluteMinY)) {
    Y   = (Y > Mode->AbsoluteMinY) ? Y - Mode->AbsoluteMinY : 0;
    *Py = DivU64x64Remainder (MultU64x64 (Y, mFullHeight),
                              Mode->AbsoluteMaxY - Mode->AbsoluteMinY, NULL);
  } else {
    *Py = Y;
  }

  if (*Px >= mWidth) {
    *Px = mWidth - 1;
  }
  if (*Py >= mFullHeight) {
    *Py = mFullHeight - 1;
  }
}

STATIC
VOID
EFIAPI
PollTouch (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_ABSOLUTE_POINTER_STATE  State;
  BOOLEAN                     Touching = mTouching;
  INTN                        Row;
  INTN                        Col;
  UINT64                      Px;
  UINT64                      Py;
  STATIC BOOLEAN              Repeat;

  if (!mActive) {
    return;
  }

  if (!EFI_ERROR (mPointer->GetState (mPointer, &State))) {
    Touching = (BOOLEAN)((State.ActiveButtons & EFI_ABSP_TouchActive) != 0);

    if (Touching && !mTouching) {
      PointerToPixels (State.CurrentX, State.CurrentY, &Px, &Py);
      if (HitTest (Px, Py, &Row, &Col)) {
        if (mTapLogs < 40) {
          mTapLogs++;
          DEBUG ((DEBUG_ERROR, "TouchKbd: key tap %u,%u -> row %d key %d\n",
                  (UINT32)Px, (UINT32)Py, (INT32)Row, (INT32)Col));
        }
        mPressedRow = Row;
        mPressedCol = Col;
        mHoldPolls  = 0;
        DrawKey ((UINTN)Row, (UINTN)Col);
        Present ();
        Repeat = PressKey ((UINTN)Row, (UINTN)Col);
      } else if (mPreBoot) {
        //
        // Boot countdown: a tap on the screen opens the boot menu (one Down
        // per new touch; the boot manager ignores it until its hot keys are
        // registered).
        //
        DEBUG ((DEBUG_ERROR, "TouchKbd: screen tap %u,%u -> boot menu\n",
                (UINT32)Px, (UINT32)Py));
        SendKey (SCAN_DOWN, CHAR_NULL, EFI_SHIFT_STATE_VALID);
      } else if (Py < mTop) {
        MenuTap (Px, Py);
      }
    }
  }

  MenuNavPoll ();

  if (!Touching && mTouching && (mPressedRow >= 0)) {
    Row         = mPressedRow;
    Col         = mPressedCol;
    mPressedRow = -1;
    mPressedCol = -1;
    DrawKey ((UINTN)Row, (UINTN)Col);
    Present ();
  } else if (Touching && (mPressedRow >= 0) && Repeat) {
    mHoldPolls++;
    if ((mHoldPolls >= KBD_REPEAT_DELAY) &&
        (((mHoldPolls - KBD_REPEAT_DELAY) % KBD_REPEAT_RATE) == 0)) {
      PressKey ((UINTN)mPressedRow, (UINTN)mPressedCol);
    }
  }

  mTouching = Touching;

  //
  // Early firmware log lines may still be written over the strip; redraw
  // it now and then while idle.
  //
  if (!mTouching && (++mRefreshPolls >= KBD_REFRESH_POLLS)) {
    mRefreshPolls = 0;
    DrawKeyboard ();
  }
}

STATIC
VOID
Activate (
  VOID
  )
{
  if (mActive) {
    return;
  }

  if (mGop->Mode->Mode != 1) {
    mGop->SetMode (mGop, 1);
  }

  mShift      = FALSE;
  mCtrl       = FALSE;
  mFn         = FALSE;
  mTouching   = FALSE;
  mPressedRow = -1;
  mPressedCol = -1;
  mActive     = TRUE;
  DrawKeyboard ();
  gBS->SetTimer (mPollEvent, TimerPeriodic, KBD_POLL_100NS);
}

STATIC
VOID
Deactivate (
  IN BOOLEAN  FullScreen
  )
{
  if (!mActive) {
    return;
  }

  mActive = FALSE;
  gBS->SetTimer (mPollEvent, TimerCancel, 0);

  if (FullScreen) {
    // Mode 0 is the whole panel; SetMode also clears it.
    mGop->SetMode (mGop, 0);
  }
}

/**
  TRUE if the boot option being started (BootCurrent) is the UEFI Shell or
  UiApp, i.e. firmware UI that keeps using the keyboard.
**/
STATIC
BOOLEAN
BootingFirmwareUi (
  VOID
  )
{
  UINT16                    Current;
  UINTN                     Size;
  CHAR16                    Name[16];
  UINT8                     *Option = NULL;
  UINTN                     OptionSize;
  UINTN                     Offset;
  UINT16                    FilePathLength;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  UINT8                     *End;
  BOOLEAN                   Result = FALSE;
  EFI_STATUS                Status;

  Size   = sizeof (Current);
  Status = gRT->GetVariable (L"BootCurrent", &gEfiGlobalVariableGuid, NULL,
                             &Size, &Current);
  if (EFI_ERROR (Status) || (Size != sizeof (Current))) {
    return FALSE;
  }

  UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Current);
  Status = GetEfiGlobalVariable2 (Name, (VOID **)&Option, &OptionSize);
  if (EFI_ERROR (Status) || (Option == NULL)) {
    return FALSE;
  }

  //
  // EFI_LOAD_OPTION: UINT32 Attributes, UINT16 FilePathListLength,
  // CHAR16 Description[], EFI_DEVICE_PATH_PROTOCOL FilePathList[].
  //
  if (OptionSize < sizeof (UINT32) + sizeof (UINT16) + sizeof (CHAR16)) {
    goto Done;
  }

  FilePathLength = ReadUnaligned16 ((UINT16 *)(Option + sizeof (UINT32)));
  Offset         = sizeof (UINT32) + sizeof (UINT16);
  while ((Offset + sizeof (CHAR16) <= OptionSize) &&
         (ReadUnaligned16 ((UINT16 *)(Option + Offset)) != 0)) {
    Offset += sizeof (CHAR16);
  }
  Offset += sizeof (CHAR16);
  if (Offset + FilePathLength > OptionSize) {
    goto Done;
  }

  Node = (EFI_DEVICE_PATH_PROTOCOL *)(Option + Offset);
  End  = Option + Offset + FilePathLength;
  while (((UINT8 *)Node + sizeof (EFI_DEVICE_PATH_PROTOCOL) <= End) &&
         !IsDevicePathEnd (Node)) {
    UINTN  NodeLength = DevicePathNodeLength (Node);

    if ((NodeLength < sizeof (EFI_DEVICE_PATH_PROTOCOL)) ||
        ((UINT8 *)Node + NodeLength > End)) {
      break;
    }

    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Node) == MEDIA_PIWG_FW_FILE_DP) &&
        (NodeLength >= sizeof (MEDIA_FW_VOL_FILEPATH_DEVICE_PATH))) {
      EFI_GUID  FileName;

      CopyMem (&FileName,
               &((MEDIA_FW_VOL_FILEPATH_DEVICE_PATH *)Node)->FvFileName,
               sizeof (FileName));
      if (CompareGuid (&FileName, &gUefiShellFileGuid) ||
          CompareGuid (&FileName, &mUiAppFileGuid)) {
        Result = TRUE;
        break;
      }
    }

    Node = NextDevicePathNode (Node);
  }

Done:
  FreePool (Option);
  return Result;
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mPreBoot = FALSE;
  if (BootingFirmwareUi ()) {
    DEBUG ((DEBUG_INFO, "TouchKbd: firmware UI boot, keyboard stays\n"));
    HookConsoleOut ();
    Activate ();
  } else {
    DEBUG ((DEBUG_ERROR, "TouchKbd: OS loader boot, full screen\n"));
    Deactivate (TRUE);
  }
}

/**
  TRUE if Image was loaded from a firmware volume file that is the UEFI Shell
  or UiApp.
**/
STATIC
BOOLEAN
IsFirmwareUiImage (
  IN EFI_LOADED_IMAGE_PROTOCOL  *Image
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  UINTN                     Guard;

  if ((Image == NULL) || (Image->FilePath == NULL)) {
    return FALSE;
  }

  Node = Image->FilePath;
  for (Guard = 0; (Guard < 16) && !IsDevicePathEnd (Node); Guard++) {
    if (DevicePathNodeLength (Node) < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      break;
    }
    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Node) == MEDIA_PIWG_FW_FILE_DP) &&
        (DevicePathNodeLength (Node) >= sizeof (MEDIA_FW_VOL_FILEPATH_DEVICE_PATH))) {
      EFI_GUID  FileName;

      CopyMem (&FileName,
               &((MEDIA_FW_VOL_FILEPATH_DEVICE_PATH *)Node)->FvFileName,
               sizeof (FileName));
      return (BOOLEAN)(CompareGuid (&FileName, &gUefiShellFileGuid) ||
                       CompareGuid (&FileName, &mUiAppFileGuid));
    }
    Node = NextDevicePathNode (Node);
  }
  return FALSE;
}

//
// The boot manager starts UiApp as the boot menu (hot key) without
// signalling ReadyToBoot, so watch image loads as well: the keyboard is on
// whenever the Shell or UiApp is loaded.
//
STATIC
VOID
EFIAPI
OnImageLoad (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE                 Handle;
  UINTN                      Size;
  EFI_LOADED_IMAGE_PROTOCOL  *Image;

  for (;;) {
    Size = sizeof (Handle);
    if (EFI_ERROR (gBS->LocateHandle (ByRegisterNotify, NULL,
                                      mImageLoadRegistration, &Size, &Handle))) {
      break;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiLoadedImageProtocolGuid,
                                        (VOID **)&Image))) {
      continue;
    }
    if (IsFirmwareUiImage (Image)) {
      DEBUG ((DEBUG_ERROR, "TouchKbd: firmware UI loaded, keyboard on\n"));
      mPreBoot = FALSE;
      HookConsoleOut ();
      Activate ();
    }
  }
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  //
  // No boot services here: only stop drawing.  Timers no longer fire after
  // ExitBootServices, the flag also covers a notify that is already queued.
  //
  mActive = FALSE;
}

/**
  The touch screen's own pointer (the handle with a device path), not
  ConSplitter's virtual one.  Falls back to any pointer.
**/
STATIC
EFI_ABSOLUTE_POINTER_PROTOCOL *
FindTouchPointer (
  VOID
  )
{
  EFI_HANDLE                     *Handles = NULL;
  UINTN                          Count    = 0;
  UINTN                          Index;
  EFI_ABSOLUTE_POINTER_PROTOCOL  *Pointer = NULL;

  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiAbsolutePointerProtocolGuid,
                                           NULL, &Count, &Handles)))
  {
    for (Index = 0; Index < Count; Index++) {
      if (DevicePathFromHandle (Handles[Index]) == NULL) {
        continue;
      }
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiAbsolutePointerProtocolGuid,
                                           (VOID **)&Pointer)))
      {
        break;
      }
      Pointer = NULL;
    }
    FreePool (Handles);
  }

  if (Pointer == NULL) {
    gBS->LocateProtocol (&gEfiAbsolutePointerProtocolGuid, NULL, (VOID **)&Pointer);
  }

  return Pointer;
}

STATIC
EFI_GRAPHICS_OUTPUT_PROTOCOL *
FindPanelGop (
  VOID
  )
{
  EFI_HANDLE                    *Handles = NULL;
  UINTN                         Count    = 0;
  UINTN                         Index;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop     = NULL;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid,
                                          NULL, &Count, &Handles))) {
    return NULL;
  }

  //
  // The panel GOP (SimpleFbDxe) has a device path; ConSplitter's virtual
  // GOP does not.
  //
  for (Index = 0; Index < Count; Index++) {
    if (DevicePathFromHandle (Handles[Index]) == NULL) {
      continue;
    }
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiGraphicsOutputProtocolGuid,
                                         (VOID **)&Gop))) {
      break;
    }
    Gop = NULL;
  }

  FreePool (Handles);
  return Gop;
}

EFI_STATUS
EFIAPI
TouchKeyboardDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                            Status;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info;
  UINTN                                 InfoSize;
  UINT32                                FullHeight;

  mGop = FindPanelGop ();
  if ((mGop == NULL) || (mGop->Mode->MaxMode < 2)) {
    DEBUG ((DEBUG_ERROR, "TouchKbd: no keyboard GOP mode, disabled\n"));
    return EFI_UNSUPPORTED;
  }

  mPointer = FindTouchPointer ();
  if (mPointer == NULL) {
    DEBUG ((DEBUG_ERROR, "TouchKbd: no touch screen\n"));
    return EFI_NOT_FOUND;
  }

  Status = gBS->LocateProtocol (&gPlatformKeypadPollProtocolGuid, NULL, (VOID **)&mKeypad);
  if (EFI_ERROR (Status) || (mKeypad->InjectKey == NULL)) {
    DEBUG ((DEBUG_ERROR, "TouchKbd: no keypad input queue: %r\n", Status));
    return EFI_UNSUPPORTED;
  }

  Status = mGop->QueryMode (mGop, 0, &InfoSize, &Info);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  FullHeight = Info->VerticalResolution;
  mWidth     = Info->HorizontalResolution;
  mStride    = Info->PixelsPerScanLine;
  FreePool (Info);

  Status = mGop->QueryMode (mGop, 1, &InfoSize, &Info);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mTop = Info->VerticalResolution;
  FreePool (Info);

  if ((mTop >= FullHeight) || (mWidth == 0) || (mStride < mWidth)) {
    return EFI_UNSUPPORTED;
  }

  mHeight      = FullHeight - mTop;
  mFullHeight  = FullHeight;
  mFrameBuffer = (UINT32 *)(UINTN)mGop->Mode->FrameBufferBase;
  mBackBuffer  = AllocatePool ((UINTN)mWidth * mHeight * sizeof (UINT32));
  if (mBackBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK,
                             PollTouch, NULL, &mPollEvent);
  if (EFI_ERROR (Status)) {
    FreePool (mBackBuffer);
    return Status;
  }

  gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnReadyToBoot, NULL,
                      &gEfiEventReadyToBootGuid, &mReadyToBootEvent);
  gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, OnExitBootServices, NULL,
                      &gEfiEventExitBootServicesGuid, &mExitBootServicesEvent);

  Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnImageLoad, NULL,
                             &mImageLoadEvent);
  if (!EFI_ERROR (Status)) {
    gBS->RegisterProtocolNotify (&gEfiLoadedImageProtocolGuid, mImageLoadEvent,
                                 &mImageLoadRegistration);
  }

  DEBUG ((DEBUG_ERROR, "TouchKbd: %ux%u keyboard at line %u, pointer range %lu x %lu\n",
          mWidth, mHeight, mTop,
          (mPointer->Mode != NULL) ? mPointer->Mode->AbsoluteMaxX : 0,
          (mPointer->Mode != NULL) ? mPointer->Mode->AbsoluteMaxY : 0));
  Activate ();

  return EFI_SUCCESS;
}
