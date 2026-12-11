/** @file
  System console input multiplexer (platform keypad + ConSplitter).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef CON_IN_MUX_H_
#define CON_IN_MUX_H_

#include <Uefi.h>

/**
  Make gST->ConIn read the platform keypad (KeypadHandle) and the current
  console input (ConSplitter).  The caller updates the system table CRC.
**/
EFI_STATUS
PlatformInstallConInMux (
  IN EFI_HANDLE  KeypadHandle
  );

#endif
