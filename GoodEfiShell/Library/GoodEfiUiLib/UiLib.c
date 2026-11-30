/** @file
  GoodEfiUiLib - protocol connection, UiRun() bootstrap, convenience wrappers
  and the shared UI theme model.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <UiLib.h>

STATIC GOOD_EFI_UI_PROTOCOL  *mUi = NULL;

//
// UiRun() state: the window whose lifetime drives the callback event loop.
// One copy of this static per loaded application image (statically linked).
//
STATIC GOOD_EFI_UI_WINDOW  mRunWindow;

//
// Cached theme. Rebuilt whenever Dark/Accent change. The shell links this
// same library and uses UiThemeRebuild()/UiThemeRef() directly.
//
STATIC UI_THEME  mTheme;
STATIC BOOLEAN   mThemeValid  = FALSE;
STATIC BOOLEAN   mThemeDark   = TRUE;
STATIC UINT32    mThemeAccent = 0x4CC2FF;

// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UiConnect (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mUi != NULL) {
    return EFI_SUCCESS;
  }

  Status = gBS->LocateProtocol (
                  &gGoodEfiUiProtocolGuid,
                  NULL,
                  (VOID **)&mUi
                  );
  if (EFI_ERROR (Status)) {
    mUi = NULL;
  } else {
    //
    // Prime the cached theme from the shell right away so the very first
    // paint already matches the live Dark/Accent settings.
    //
    UiThemeRef ();
  }

  return Status;
}

GOOD_EFI_UI_PROTOCOL *
EFIAPI
Ui (
  VOID
  )
{
  return mUi;
}

// ---------------------------------------------------------------------------
// Theme
// ---------------------------------------------------------------------------

STATIC
UINT32
PickOnAccent (
  UINT32  Accent
  )
{
  //
  // Relative luminance (ITU-R BT.601): bright accents get black text.
  //
  UINT32  Lum;

  Lum = (UI_R (Accent) * 299 + UI_G (Accent) * 587 + UI_B (Accent) * 114) / 1000;
  return (Lum > 140) ? UI_RGB (0, 0, 0) : UI_RGB (255, 255, 255);
}

VOID
EFIAPI
UiThemeRebuild (
  IN BOOLEAN   Dark,
  IN UINT32    Accent
  )
{
  mThemeDark   = Dark;
  mThemeAccent = Accent;

  mTheme.Dark       = Dark;
  mTheme.Accent     = Accent;
  mTheme.AccentText = PickOnAccent (Accent);

  if (Dark) {
    mTheme.WindowBg         = UI_RGB (0x20, 0x20, 0x20);
    mTheme.WindowBgAlt      = UI_RGB (0x27, 0x27, 0x27);
    mTheme.WindowBorder     = UI_RGB (0x3D, 0x3D, 0x3D);
    mTheme.TextPrimary      = UI_RGB (0xF5, 0xF5, 0xF5);
    mTheme.TextSecondary    = UI_RGB (0xA0, 0xA0, 0xA0);
    mTheme.TextDisabled     = UI_RGB (0x6B, 0x6B, 0x6B);
    mTheme.ControlBg        = UI_RGB (0x2D, 0x2D, 0x2D);
    mTheme.ControlBgHover   = UI_RGB (0x38, 0x38, 0x38);
    mTheme.ControlBgPressed = UI_RGB (0x26, 0x26, 0x26);
    mTheme.ControlBorder    = UI_RGB (0x38, 0x38, 0x38);
    mTheme.CardBg           = UI_RGB (0x28, 0x28, 0x28);
    mTheme.Divider          = UI_RGB (0x35, 0x35, 0x35);
    mTheme.TooltipBg        = UI_RGB (0x2B, 0x2B, 0x2B);
  } else {
    mTheme.WindowBg         = UI_RGB (0xF3, 0xF3, 0xF3);
    mTheme.WindowBgAlt      = UI_RGB (0xEB, 0xEB, 0xEB);
    mTheme.WindowBorder     = UI_RGB (0xD9, 0xD9, 0xD9);
    mTheme.TextPrimary      = UI_RGB (0x1A, 0x1A, 0x1A);
    mTheme.TextSecondary    = UI_RGB (0x60, 0x60, 0x60);
    mTheme.TextDisabled     = UI_RGB (0xA0, 0xA0, 0xA0);
    mTheme.ControlBg        = UI_RGB (0xFD, 0xFD, 0xFD);
    mTheme.ControlBgHover   = UI_RGB (0xF0, 0xF0, 0xF0);
    mTheme.ControlBgPressed = UI_RGB (0xE6, 0xE6, 0xE6);
    mTheme.ControlBorder    = UI_RGB (0xD0, 0xD0, 0xD0);
    mTheme.CardBg           = UI_RGB (0xFF, 0xFF, 0xFF);
    mTheme.Divider          = UI_RGB (0xE5, 0xE5, 0xE5);
    mTheme.TooltipBg        = UI_RGB (0xF7, 0xF7, 0xF7);
  }

  mThemeValid = TRUE;
}

EFI_STATUS
EFIAPI
UiTheme (
  OUT UI_THEME  *Theme
  )
{
  GOOD_EFI_UI_SYSTEM_INFO  Info;

  if ((mUi != NULL) && !EFI_ERROR (mUi->GetSystemInfo (mUi, &Info))) {
    if (!mThemeValid || (Info.DarkTheme != mThemeDark) || (Info.AccentColor != mThemeAccent)) {
      UiThemeRebuild (Info.DarkTheme, Info.AccentColor);
    }
  } else if (!mThemeValid) {
    UiThemeRebuild (mThemeDark, mThemeAccent);
  }

  CopyMem (Theme, &mTheme, sizeof (mTheme));
  return EFI_SUCCESS;
}

CONST UI_THEME *
EFIAPI
UiThemeRef (
  VOID
  )
{
  GOOD_EFI_UI_SYSTEM_INFO  Info;

  //
  // This library instance exists once per image: an application's cached
  // copy is out of reach for the shell's UiThemeRebuild().  Re-query the
  // shell cheaply (GetSystemInfo reads a handful of fields) so an app that
  // only ever uses UiThemeRef() picks up a theme or accent change on its
  // next paint.  Without a connection the static cache rules.
  //
  if ((mUi != NULL) && !EFI_ERROR (mUi->GetSystemInfo (mUi, &Info))) {
    if (!mThemeValid || (Info.DarkTheme != mThemeDark) || (Info.AccentColor != mThemeAccent)) {
      UiThemeRebuild (Info.DarkTheme, Info.AccentColor);
    }
  } else if (!mThemeValid) {
    UiThemeRebuild (mThemeDark, mThemeAccent);
  }

  return &mTheme;
}

// ---------------------------------------------------------------------------
// UiRun / UiClose
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UiRun (
  IN EFI_HANDLE        ImageHandle,
  IN CONST CHAR16      *Title,
  IN UINT32            Width,
  IN UINT32            Height,
  IN UINT32            Style,
  IN GOOD_EFI_UI_WNDPROC  WndProc,
  IN VOID              *Context
  )
{
  EFI_STATUS       Status;
  GOOD_EFI_UI_WINDOW  Window;
  GOOD_EFI_UI_EVENT   Ev;

  Status = UiConnect ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = mUi->CreateWindow (mUi, Title, Width, Height, Style, WndProc, Context, &Window);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mRunWindow = Window;

  //
  // Callback-mode loop: the shell dispatches events into WndProc while this
  // call is blocked inside WaitForEvent. The loop ends when the window is
  // destroyed (UiClose from WndProc) - WaitForEvent then returns an error
  // (EFI_NOT_FOUND once the frame has no windows or pending events).
  //
  for ( ; ; ) {
    Status = mUi->WaitForEvent (mUi, &Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);
    if (Status == EFI_TIMEOUT) {
      continue;
    }

    if (EFI_ERROR (Status)) {
      break;                        // window gone -> application exits
    }

    //
    // WM_PAINT / PostMessage deliveries for callback windows are dispatched
    // by the shell into WndProc before returning here; nothing to do.
    //
  }

  mRunWindow = NULL;
  return EFI_SUCCESS;
}

VOID
EFIAPI
UiClose (
  VOID
  )
{
  if ((mUi != NULL) && (mRunWindow != NULL)) {
    GOOD_EFI_UI_WINDOW  W;

    W = mRunWindow;
    mRunWindow = NULL;
    mUi->DestroyWindow (mUi, W);
  }
}

// ---------------------------------------------------------------------------
// Wrappers
// ---------------------------------------------------------------------------

#define UI_CALL(expr)  do { if (mUi == NULL) return EFI_NOT_READY; \
                            return (expr); } while (FALSE)

EFI_STATUS EFIAPI UiGetInfo (OUT GOOD_EFI_UI_SYSTEM_INFO *Info)
{ UI_CALL (mUi->GetSystemInfo (mUi, Info)); }

EFI_STATUS EFIAPI UiSetTitle (IN GOOD_EFI_UI_WINDOW W, IN CONST CHAR16 *Title)
{ UI_CALL (mUi->SetWindowTitle (mUi, W, Title)); }

EFI_STATUS EFIAPI UiSetPos (IN GOOD_EFI_UI_WINDOW W, IN INT32 X, IN INT32 Y)
{ UI_CALL (mUi->SetWindowPos (mUi, W, X, Y)); }

EFI_STATUS EFIAPI UiSetSize (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Wd, IN UINT32 Ht)
{ UI_CALL (mUi->SetWindowSize (mUi, W, Wd, Ht)); }

EFI_STATUS EFIAPI UiGetGeometry (IN GOOD_EFI_UI_WINDOW W, OUT INT32 *X, OUT INT32 *Y,
                                 OUT UINT32 *Wd, OUT UINT32 *Ht, OUT UINT32 *State)
{ UI_CALL (mUi->GetWindowGeometry (mUi, W, X, Y, Wd, Ht, State)); }

EFI_STATUS EFIAPI UiGetBuffer (IN GOOD_EFI_UI_WINDOW W, OUT UINT32 **Px,
                               OUT UINT32 *Wd, OUT UINT32 *Ht)
{ UI_CALL (mUi->GetBackBuffer (mUi, W, Px, Wd, Ht)); }

EFI_STATUS EFIAPI UiInvalidate (IN GOOD_EFI_UI_WINDOW W, IN CONST GOOD_EFI_RECT *R)
{ UI_CALL (mUi->InvalidateRect (mUi, W, R)); }

EFI_STATUS EFIAPI UiInvalidateAll (IN GOOD_EFI_UI_WINDOW W)
{ UI_CALL (mUi->InvalidateRect (mUi, W, NULL)); }

EFI_STATUS EFIAPI UiWait (OUT GOOD_EFI_UI_EVENT *Ev, IN UINT64 TimeoutMs)
{ UI_CALL (mUi->WaitForEvent (mUi, Ev, TimeoutMs)); }

EFI_STATUS EFIAPI UiPoll (OUT GOOD_EFI_UI_EVENT *Ev)
{ UI_CALL (mUi->PollEvent (mUi, Ev)); }

EFI_STATUS EFIAPI UiSetTimer (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Id, IN UINT32 Ms, IN BOOLEAN Periodic)
{ UI_CALL (mUi->SetTimer (mUi, W, Id, Ms, Periodic)); }

EFI_STATUS EFIAPI UiKillTimer (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Id)
{ UI_CALL (mUi->KillTimer (mUi, W, Id)); }

EFI_STATUS EFIAPI UiPost (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Type, IN UINT64 Value)
{ UI_CALL (mUi->PostMessage (mUi, W, Type, Value)); }

EFI_STATUS EFIAPI UiLaunch (IN EFI_HANDLE Vol, IN CONST CHAR16 *Path)
{ UI_CALL (mUi->LaunchApp (mUi, Vol, Path, NULL)); }

EFI_STATUS EFIAPI UiLaunchEx (IN EFI_HANDLE Vol, IN CONST CHAR16 *Path, IN CONST CHAR16 *LoadOptions)
{ UI_CALL (mUi->LaunchAppEx (mUi, Vol, Path, LoadOptions, NULL)); }

EFI_STATUS EFIAPI UiMsgBox (IN GOOD_EFI_UI_WINDOW Parent, IN CONST CHAR16 *Title,
                            IN CONST CHAR16 *Text, IN UINT32 Style, OUT UINT32 *Button)
{
  UINT32  Result;

  if (mUi == NULL) {
    return EFI_NOT_READY;
  }

  return mUi->MessageBox (mUi, Parent, Title, Text, Style, Button != NULL ? Button : &Result);
}

EFI_STATUS EFIAPI UiSetOption (IN UINT32 Opt, IN UINT32 Value)
{ UI_CALL (mUi->SetSystemOption (mUi, Opt, Value)); }

EFI_STATUS EFIAPI UiPointer (OUT INT32 *X, OUT INT32 *Y, OUT UINT32 *Btns)
{ UI_CALL (mUi->GetPointer (mUi, X, Y, Btns)); }

EFI_STATUS EFIAPI UiRegisterHotKey (IN GOOD_EFI_UI_WINDOW W, IN CHAR16 Char, IN UINT32 Scan,
                                    IN UINT32 ShiftMask, OUT UINT32 *HotkeyId)
{
  UINT32  Id;

  if (mUi == NULL) {
    return EFI_NOT_READY;
  }

  return mUi->RegisterHotKey (mUi, W, Char, Scan, ShiftMask,
                              HotkeyId != NULL ? HotkeyId : &Id);
}

EFI_STATUS EFIAPI UiUnregisterHotKey (IN UINT32 HotkeyId)
{ UI_CALL (mUi->UnregisterHotKey (mUi, HotkeyId)); }
