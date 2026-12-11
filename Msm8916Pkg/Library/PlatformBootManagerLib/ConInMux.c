/** @file
  System console input = platform keypad + ConSplitter.

  The platform keypad (side buttons and the on-screen touch keyboard, which
  queues its keys there) is read directly, as before.  ConSplitter's input
  is read as well, so USB keyboards on the OTG port work too.  The keypad
  is also a ConSplitter child; a key is still delivered once, because each
  read removes it from the keypad's queue.

  Keys are fetched into a small queue from WaitForKey's notify function as
  well as from ReadKeyStroke, so a second queued key is never stranded
  behind an already consumed event signal.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

#include "ConInMux.h"

#define MUX_QUEUE_SIZE  16

typedef struct {
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL     TextIn;
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  TextInEx;
  EFI_HANDLE                         Handle;

  EFI_SIMPLE_TEXT_INPUT_PROTOCOL     *Keypad;
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *KeypadEx;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL     *Splitter;
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *SplitterEx;

  EFI_KEY_DATA                       Queue[MUX_QUEUE_SIZE];
  UINTN                              Head;
  UINTN                              Tail;
  BOOLEAN                            Fetching;
} CON_IN_MUX;

STATIC CON_IN_MUX  mMux;

STATIC
BOOLEAN
MuxQueueEmpty (
  VOID
  )
{
  return (BOOLEAN)(mMux.Head == mMux.Tail);
}

STATIC
VOID
MuxQueuePush (
  IN CONST EFI_KEY_DATA  *Key
  )
{
  UINTN  Next = (mMux.Tail + 1) % MUX_QUEUE_SIZE;

  if (Next == mMux.Head) {
    return;     // full: drop the new key
  }

  CopyMem (&mMux.Queue[mMux.Tail], Key, sizeof (*Key));
  mMux.Tail = Next;
}

STATIC
BOOLEAN
MuxReadSource (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL     *TextIn,
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *TextInEx,
  OUT EFI_KEY_DATA                       *Key
  )
{
  ZeroMem (Key, sizeof (*Key));

  if (TextInEx != NULL) {
    return (BOOLEAN)!EFI_ERROR (TextInEx->ReadKeyStrokeEx (TextInEx, Key));
  }

  if (TextIn != NULL) {
    return (BOOLEAN)!EFI_ERROR (TextIn->ReadKeyStroke (TextIn, &Key->Key));
  }

  return FALSE;
}

/**
  Move at most one key from each source into the queue.  Must run at
  TPL_NOTIFY (both callers raise to it).
**/
STATIC
VOID
MuxFetch (
  VOID
  )
{
  EFI_KEY_DATA  Key;

  if (mMux.Fetching) {
    return;
  }

  mMux.Fetching = TRUE;

  if (MuxReadSource (mMux.Keypad, mMux.KeypadEx, &Key)) {
    MuxQueuePush (&Key);
  }

  if (MuxReadSource (mMux.Splitter, mMux.SplitterEx, &Key)) {
    MuxQueuePush (&Key);
  }

  mMux.Fetching = FALSE;
}

STATIC
EFI_STATUS
MuxPop (
  OUT EFI_KEY_DATA  *Key
  )
{
  EFI_TPL     OldTpl;
  EFI_STATUS  Status = EFI_NOT_READY;

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (MuxQueueEmpty ()) {
    MuxFetch ();
  }

  if (!MuxQueueEmpty ()) {
    CopyMem (Key, &mMux.Queue[mMux.Head], sizeof (*Key));
    mMux.Head = (mMux.Head + 1) % MUX_QUEUE_SIZE;
    Status    = EFI_SUCCESS;
  }

  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
VOID
EFIAPI
MuxWaitForKeyNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // Runs at TPL_NOTIFY.
  if (MuxQueueEmpty ()) {
    MuxFetch ();
  }

  if (!MuxQueueEmpty ()) {
    gBS->SignalEvent (Event);
  }
}

STATIC
EFI_STATUS
EFIAPI
MuxReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  EFI_TPL  OldTpl;

  if (mMux.Keypad != NULL) {
    mMux.Keypad->Reset (mMux.Keypad, ExtendedVerification);
  }
  if (mMux.Splitter != NULL) {
    mMux.Splitter->Reset (mMux.Splitter, ExtendedVerification);
  }

  OldTpl    = gBS->RaiseTPL (TPL_NOTIFY);
  mMux.Head = 0;
  mMux.Tail = 0;
  gBS->RestoreTPL (OldTpl);

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MuxReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  EFI_KEY_DATA  KeyData;
  EFI_STATUS    Status;

  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = MuxPop (&KeyData);
  if (!EFI_ERROR (Status)) {
    CopyMem (Key, &KeyData.Key, sizeof (*Key));
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
MuxResetEx (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  return MuxReset (&mMux.TextIn, ExtendedVerification);
}

STATIC
EFI_STATUS
EFIAPI
MuxReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  if (KeyData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return MuxPop (KeyData);
}

STATIC
EFI_STATUS
EFIAPI
MuxSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN EFI_KEY_TOGGLE_STATE               *KeyToggleState
  )
{
  if (KeyToggleState == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (mMux.SplitterEx != NULL) {
    mMux.SplitterEx->SetState (mMux.SplitterEx, KeyToggleState);
  }

  return EFI_SUCCESS;
}

/**
  Key notifications go to ConSplitter, which forwards them to all of its
  children (keypad and USB keyboards).  Without ConSplitter, to the keypad.
**/
STATIC
EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *
MuxNotifyTarget (
  VOID
  )
{
  return (mMux.SplitterEx != NULL) ? mMux.SplitterEx : mMux.KeypadEx;
}

STATIC
EFI_STATUS
EFIAPI
MuxRegisterKeyNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *Target = MuxNotifyTarget ();

  if (Target == NULL) {
    return EFI_UNSUPPORTED;
  }

  return Target->RegisterKeyNotify (Target, KeyData, KeyNotificationFunction,
                                    NotifyHandle);
}

STATIC
EFI_STATUS
EFIAPI
MuxUnregisterKeyNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *Target = MuxNotifyTarget ();

  if (Target == NULL) {
    return EFI_UNSUPPORTED;
  }

  return Target->UnregisterKeyNotify (Target, NotificationHandle);
}

EFI_STATUS
PlatformInstallConInMux (
  IN EFI_HANDLE  KeypadHandle
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  OldHandle = gST->ConsoleInHandle;

  if (mMux.Handle != NULL) {
    return EFI_ALREADY_STARTED;
  }

  ZeroMem (&mMux, sizeof (mMux));

  Status = gBS->HandleProtocol (KeypadHandle, &gEfiSimpleTextInProtocolGuid,
                                (VOID **)&mMux.Keypad);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  gBS->HandleProtocol (KeypadHandle, &gEfiSimpleTextInputExProtocolGuid,
                       (VOID **)&mMux.KeypadEx);

  //
  // The current system console input is ConSplitter's virtual device.
  //
  if ((OldHandle != NULL) && (OldHandle != KeypadHandle) &&
      (gST->ConIn != NULL) && (gST->ConIn != mMux.Keypad)) {
    mMux.Splitter = gST->ConIn;
    gBS->HandleProtocol (OldHandle, &gEfiSimpleTextInputExProtocolGuid,
                         (VOID **)&mMux.SplitterEx);
  }

  mMux.TextIn.Reset                  = MuxReset;
  mMux.TextIn.ReadKeyStroke          = MuxReadKeyStroke;
  mMux.TextInEx.Reset                = MuxResetEx;
  mMux.TextInEx.ReadKeyStrokeEx      = MuxReadKeyStrokeEx;
  mMux.TextInEx.SetState             = MuxSetState;
  mMux.TextInEx.RegisterKeyNotify    = MuxRegisterKeyNotify;
  mMux.TextInEx.UnregisterKeyNotify  = MuxUnregisterKeyNotify;

  Status = gBS->CreateEvent (EVT_NOTIFY_WAIT, TPL_NOTIFY, MuxWaitForKeyNotify,
                             NULL, &mMux.TextIn.WaitForKey);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (EVT_NOTIFY_WAIT, TPL_NOTIFY, MuxWaitForKeyNotify,
                             NULL, &mMux.TextInEx.WaitForKeyEx);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mMux.TextIn.WaitForKey);
    return Status;
  }

  //
  // No device path and no gEfiConsoleInDeviceGuid: ConPlatform and
  // ConSplitter never bind to this handle, so there is no input loop.
  //
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mMux.Handle,
                  &gEfiSimpleTextInProtocolGuid, &mMux.TextIn,
                  &gEfiSimpleTextInputExProtocolGuid, &mMux.TextInEx,
                  NULL);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mMux.TextIn.WaitForKey);
    gBS->CloseEvent (mMux.TextInEx.WaitForKeyEx);
    mMux.Handle = NULL;
    return Status;
  }

  DEBUG ((DEBUG_ERROR, "PlatformBm: console input = keypad %p + splitter %p (ex %p)\n",
          mMux.Keypad, mMux.Splitter, mMux.SplitterEx));

  gST->ConsoleInHandle = mMux.Handle;
  gST->ConIn           = &mMux.TextIn;
  return EFI_SUCCESS;
}
