/** @file
  Hello - a minimal GoodEfiShell demo application. Uses the callback-style
  UiRun() bootstrap and the UiLayout flow API: the header row, text lines,
  divider and the button row are placed by the HTML-like box model (margins,
  padding, UI_AUTO content sizing, UI_FILL spacer, alignment/justification),
  so the window resizes gracefully without a single hard-coded pixel
  position. The same HelloLayout() feeds painting and hit-testing.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <UiLib.h>
#include <Generated/GoodEfiAssets.h>

#define HELLO_BTN_COUNT  3
#define HELLO_BTN_H      34
#define HELLO_TIMER_ID   1

STATIC CONST CHAR16  *mBtnText[HELLO_BTN_COUNT] = {
  L"Click me", L"Say hello", L"About"
};
STATIC CONST CHAR16  *mTitle = L"Hello, Windows 11 Shell!";
STATIC CONST CHAR16  *mSub   = L"A tiny EFI application driven by GoodEfiUiProtocol.";

typedef struct {
  GOOD_EFI_UI_WINDOW  Window;
  UINTN   Clicks;
  INT32   PressBtn;                 // button held down, -1 = none
  INT32   HoverBtn;                 // button under the pointer, -1 = none
  INT32   FocusBtn;                 // keyboard focus, -1 = pointer only
  UINT64  UptimeMs;
  BOOLEAN TimerOn;

  // Layout cache, recomputed by HelloLayout() before paint and hit-testing.
  UI_RECTI  CardR;
  UI_RECTI  IconR;
  UI_RECTI  TitleR;
  UI_RECTI  SubR;
  UI_RECTI  DividerR;
  UI_RECTI  CounterR;
  UI_RECTI  UptimeR;
  UI_RECTI  BtnR[HELLO_BTN_COUNT];
} HELLO_CTX;

// ---------------------------------------------------------------------------
// Layout (one declarative pass, see UiLib.h "Flow layout")
//
//   card    = client minus a 14 px margin
//   content = card minus padding (22 left/right, 18 top, 16 bottom)
//     header row : [icon 48] [gap 16] [title/subtitle column, fills rest]
//     divider    : 1 px line across the content box
//     column     : counter line
//                  uptime line
//                  UI_FILL spacer        -> pins the buttons to the bottom
//                  button strip (34 px, stretched across)
//                     row flow, auto width = text + 2*18 padding, centered
// ---------------------------------------------------------------------------
STATIC
VOID
HelloLayout (
  IN  INT32       W,
  IN  INT32       H,
  OUT HELLO_CTX   *Ctx
  )
{
  UI_RECTI  Client  = { 0, 0, W, H };
  UI_RECTI  Card    = UiInner (&Client, 14, 14, 14, 14 + UI_STATUS_H);
  UI_RECTI  Content = UiInner (&Card, 22, 18, 22, 16);
  UI_RECTI  Head;
  UI_RECTI  Body;
  UI_RECTI  BtnStrip;
  UI_RECTI  HeadR[2];
  UI_RECTI  ColR[2];
  UI_RECTI  MainR[4];
  UI_ELEM   El[4];
  INT32     ColH;
  INT32     I;

  Ctx->CardR = Card;

  //
  // Header row: icon + text column (title over subtitle).
  //
  ColH = (INT32)gFontUiMd.LineHeight + (INT32)gFontUiSm.LineHeight + 2;

  ZeroMem (El, sizeof (El));
  El[0].W = (INT32)gIconHello.W;
  El[0].H = (INT32)gIconHello.H;
  El[1].W = UI_FILL;                    // the column takes the rest of the row
  El[1].H = ColH;

  Head = Content;
  Head.H = MAX ((INT32)gIconHello.H, ColH);
  UiLayoutFlow (&Head, UI_FLOW_H, 16, UiAlignCenter, UiJustifyStart, El, 2, HeadR);
  Ctx->IconR = HeadR[0];

  ZeroMem (El, sizeof (El));
  El[0].Text = mTitle;
  El[0].Font = &gFontUiMd;
  El[1].Text = mSub;
  El[1].Font = &gFontUiSm;
  El[1].Margin.Top = 2;
  UiLayoutFlow (&HeadR[1], UI_FLOW_V, 0, UiAlignStart, UiJustifyStart, El, 2, ColR);
  Ctx->TitleR = ColR[0];
  Ctx->SubR   = ColR[1];

  //
  // Divider across the content box.
  //
  Ctx->DividerR.X = Content.X;
  Ctx->DividerR.Y = Content.Y + Head.H + 8;
  Ctx->DividerR.W = Content.W;
  Ctx->DividerR.H = 1;

  //
  // Main column: two info lines, a UI_FILL spacer, then the button strip.
  //
  Body   = Content;
  Body.Y = Ctx->DividerR.Y + 8;
  Body.H = MAX (Content.Y + Content.H - Body.Y, 0);

  ZeroMem (El, sizeof (El));
  El[0].Text = L"Button clicks: 888";       // placeholder for measurement
  El[0].Font = &gFontUi;
  El[1].Text = L"Shell uptime: 88:88";      // placeholder for measurement
  El[1].Font = &gFontUiSm;
  El[1].Margin.Top = 2;
  El[2].H = UI_FILL;                        // eats the slack
  El[3].H = HELLO_BTN_H;
  El[3].AlignSelf = UiAlignStretch;         // full content width
  El[3].Margin.Top = 10;
  UiLayoutFlow (&Body, UI_FLOW_V, 0, UiAlignStart, UiJustifyStart, El, 4, MainR);
  Ctx->CounterR = MainR[0];
  Ctx->UptimeR  = MainR[1];
  BtnStrip      = MainR[3];

  //
  // Button row: UI_AUTO widths (text + padding), centered in the strip.
  //
  ZeroMem (El, sizeof (El));

  for (I = 0; I < HELLO_BTN_COUNT; I++) {
    El[I].Text = mBtnText[I];
    El[I].H    = HELLO_BTN_H;
    El[I].PadL = 18;                        // UI_AUTO width = text + 2*18
    El[I].PadR = 18;
    El[I].MinW = 84;
  }

  UiLayoutFlow (&BtnStrip, UI_FLOW_H, 12, UiAlignCenter, UiJustifyCenter, El,
                HELLO_BTN_COUNT, Ctx->BtnR);
}

// ---------------------------------------------------------------------------

STATIC
INT32
HelloBtnHit (
  IN  HELLO_CTX     *Ctx,
  IN  INT32         X,
  IN  INT32         Y
  )
{
  UINT32    W;
  UINT32    H;
  INT32     I;

  if (EFI_ERROR (UiGetGeometry (Ctx->Window, NULL, NULL, &W, &H, NULL))) {
    return -1;
  }

  HelloLayout ((INT32)W, (INT32)H, Ctx);    // cheap pure math

  for (I = 0; I < HELLO_BTN_COUNT; I++) {
    if (UiPtInRect (X, Y, Ctx->BtnR[I].X, Ctx->BtnR[I].Y, Ctx->BtnR[I].W, Ctx->BtnR[I].H)) {
      return I;
    }
  }

  return -1;
}

STATIC
VOID
HelloInvalidateButtons (
  IN HELLO_CTX  *Ctx
  )
{
  UINT32      W;
  UINT32      H;
  GOOD_EFI_RECT  R;
  INT32       X0;
  INT32       Y0;
  INT32       X1;
  INT32       Y1;
  INT32       I;

  if (EFI_ERROR (UiGetGeometry (Ctx->Window, NULL, NULL, &W, &H, NULL))) {
    return;
  }

  HelloLayout ((INT32)W, (INT32)H, Ctx);

  X0 = Ctx->BtnR[0].X;
  Y0 = Ctx->BtnR[0].Y;
  X1 = Ctx->BtnR[0].X;
  Y1 = Ctx->BtnR[0].Y;

  for (I = 1; I < HELLO_BTN_COUNT; I++) {
    X0 = MIN (X0, Ctx->BtnR[I].X);
    Y0 = MIN (Y0, Ctx->BtnR[I].Y);
    X1 = MAX (X1, Ctx->BtnR[I].X + Ctx->BtnR[I].W);
    Y1 = MAX (Y1, Ctx->BtnR[I].Y + Ctx->BtnR[I].H);
  }

  R.X = X0 - 4;
  R.Y = Y0 - 4;
  R.W = (UINT32)(X1 - X0 + 8);
  R.H = (UINT32)(Y1 - Y0 + 8);
  UiInvalidate (Ctx->Window, &R);
}

STATIC
VOID
HelloDoButton (
  IN HELLO_CTX  *Ctx,
  IN INT32      Index
  )
{
  if (Index < 0) {
    return;
  }

  switch (Index) {
    case 0:
      Ctx->Clicks++;
      break;

    case 1:
      UiMsgBox (
        Ctx->Window,
        L"Hello",
        L"Hi there! I am a real EFI application running on the\n"
        L"GoodEfiShell desktop. Drop more .efi files on the disk\n"
        L"and launch them from the Start menu.",
        GOOD_EFI_MB_OK,
        NULL
        );
      return;                                 // msgbox already repainted

    case 2:
      UiMsgBox (
        Ctx->Window,
        L"About Hello",
        L"Hello 1.0 - GoodEfiShell sample app.\n"
        L"Built on the GoodEfiUiProtocol GUI API.\n"
        L"Flow layout (UiLayoutFlow) + callback window procedure.",
        GOOD_EFI_MB_OK,
        NULL
        );
      return;

    default:
      return;
  }

  UiInvalidate (Ctx->Window, NULL);
}

// ---------------------------------------------------------------------------

//
// High-contrast keyboard focus ring (white inner + dark outer edge) so it
// shows up on both themes.
//
STATIC
VOID
HelloFocusRing (
  IN OUT UINT32         *Px,
  IN     UINT32          W,
  IN     UINT32          H,
  IN     CONST UI_RECTI *R
  )
{
  UiStrokeRound (Px, W, H, R->X - 1, R->Y - 1, R->W + 2, R->H + 2, 7, UI_RGB (0xFF, 0xFF, 0xFF), 255);
  UiStrokeRound (Px, W, H, R->X - 3, R->Y - 3, R->W + 6, R->H + 6, 9, UI_RGB (0, 0, 0), 220);
}

STATIC
VOID
HelloPaint (
  IN HELLO_CTX  *Ctx
  )
{
  UINT32             *Px;
  UINT32             W;
  UINT32             H;
  CONST UI_THEME     *T;
  CHAR16             Buf[96];
  GOOD_EFI_UI_SYSTEM_INFO  Info;
  INT32              I;

  if (EFI_ERROR (UiGetBuffer (Ctx->Window, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();

  if (!Ctx->TimerOn) {
    UiSetTimer (Ctx->Window, HELLO_TIMER_ID, 500, TRUE);
    Ctx->TimerOn = TRUE;
  }

  if (!EFI_ERROR (UiGetInfo (&Info))) {
    Ctx->UptimeMs = Info.ShellUptimeMs;
  }

  HelloLayout ((INT32)W, (INT32)H, Ctx);

  // card
  UiFillRound (Px, W, H, Ctx->CardR.X, Ctx->CardR.Y, Ctx->CardR.W, Ctx->CardR.H, 8, T->CardBg, 255);
  UiStrokeRound (Px, W, H, Ctx->CardR.X, Ctx->CardR.Y, Ctx->CardR.W, Ctx->CardR.H, 8, T->ControlBorder, 255);

  // header: icon + title + subtitle
  UiDrawSprite (Px, W, H, Ctx->IconR.X, Ctx->IconR.Y, gIconHello.Px, gIconHello.W, gIconHello.H);
  UiTextOut (
    Px, W, H, Ctx->TitleR.X, UiBaselineY (&Ctx->TitleR, &gFontUiMd),
    mTitle, &gFontUiMd, T->TextPrimary
    );
  UiTextOut (
    Px, W, H, Ctx->SubR.X, UiBaselineY (&Ctx->SubR, &gFontUiSm),
    mSub, &gFontUiSm, T->TextSecondary
    );

  UiLine (
    Px, W, H,
    Ctx->DividerR.X, Ctx->DividerR.Y,
    Ctx->DividerR.X + Ctx->DividerR.W, Ctx->DividerR.Y,
    T->Divider, 1
    );

  // body: counter + shell uptime
  UnicodeSPrint (Buf, sizeof (Buf), L"Button clicks: %u", (UINT32)Ctx->Clicks);
  UiTextOut (
    Px, W, H, Ctx->CounterR.X, UiBaselineY (&Ctx->CounterR, &gFontUi),
    Buf, &gFontUi, T->TextPrimary
    );

  UnicodeSPrint (
    Buf, sizeof (Buf),
    L"Shell uptime: %u:%02u",
    (UINT32)(Ctx->UptimeMs / 60000ULL),
    (UINT32)((Ctx->UptimeMs / 1000ULL) % 60ULL)
    );
  UiTextOut (
    Px, W, H, Ctx->UptimeR.X, UiBaselineY (&Ctx->UptimeR, &gFontUiSm),
    Buf, &gFontUiSm, T->TextSecondary
    );

  // buttons
  for (I = 0; I < HELLO_BTN_COUNT; I++) {
    UINT32  Bg;
    UINT32  Border;

    if (Ctx->PressBtn == I) {
      Bg = T->ControlBgPressed;
    } else if (Ctx->HoverBtn == I) {
      Bg = T->ControlBgHover;
    } else {
      Bg = T->ControlBg;
    }

    Border = (Ctx->HoverBtn == I) ? T->Accent : T->ControlBorder;

    UiFillRound (Px, W, H, Ctx->BtnR[I].X, Ctx->BtnR[I].Y, Ctx->BtnR[I].W, Ctx->BtnR[I].H, 6, Bg, 255);
    UiStrokeRound (Px, W, H, Ctx->BtnR[I].X, Ctx->BtnR[I].Y, Ctx->BtnR[I].W, Ctx->BtnR[I].H, 6, Border, 255);

    UiTextOut (
      Px, W, H,
      UiTextCX (&Ctx->BtnR[I], &gFontUi, mBtnText[I]),
      UiBaselineY (&Ctx->BtnR[I], &gFontUi),
      mBtnText[I], &gFontUi, T->TextPrimary
      );

    if (Ctx->FocusBtn == I) {
      HelloFocusRing (Px, W, H, &Ctx->BtnR[I]);
    }
  }

  UiStatusBar (
    Px, W, H, T,
    L"GoodEfiShell demo app",
    L"Tab/Arrows move  \x2022  Enter click  \x2022  F10 exit"
    );
}

// ---------------------------------------------------------------------------

//
// Demo of the shell's global hotkeys (GoodEfiUiProtocol ABI 1.1): Ctrl+Alt+I
// anywhere on the desktop delivers WM_HOTKEY to this window even when it
// does not have focus. Registered once, lazily, from the first event.
//
STATIC UINT32  mHelloHotkeyId = 0;

STATIC
EFI_STATUS
EFIAPI
HelloWndProc (
  IN     GOOD_EFI_UI_WINDOW  Window,
  IN     VOID             *Context,
  IN OUT GOOD_EFI_UI_EVENT   *Event
  )
{
  HELLO_CTX  *Ctx = (HELLO_CTX *)Context;
  INT32      Hit;

  Ctx->Window = Window;

  if (mHelloHotkeyId == 0) {
    UiRegisterHotKey (Window, L'I', 0, GOOD_EFI_KS_CTRL | GOOD_EFI_KS_ALT, &mHelloHotkeyId);
  }

  switch (Event->Type) {
    case WM_PAINT:
      HelloPaint (Ctx);
      break;

    case WM_SIZE:
      UiInvalidateAll (Window);               // layout recomputed on paint
      break;

    case WM_MOUSE_MOVE:
      Hit = HelloBtnHit (Ctx, Event->X, Event->Y);
      if (Hit != Ctx->HoverBtn) {
        Ctx->HoverBtn = Hit;
        HelloInvalidateButtons (Ctx);
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Event->Buttons & GOOD_EFI_MB_LEFT) != 0) {
        Hit = HelloBtnHit (Ctx, Event->X, Event->Y);
        if (Hit != Ctx->PressBtn) {
          Ctx->PressBtn = Hit;
          if (Hit >= 0) {
            Ctx->FocusBtn = Hit;
          }

          HelloInvalidateButtons (Ctx);
        }
      }

      break;

    case WM_MOUSE_UP:
      if (Ctx->PressBtn >= 0) {
        Hit = HelloBtnHit (Ctx, Event->X, Event->Y);
        if (Hit == Ctx->PressBtn) {
          HelloDoButton (Ctx, Hit);           // repaints when it matters
        }

        Ctx->PressBtn = -1;
        HelloInvalidateButtons (Ctx);
      }

      break;

    case WM_KEY_DOWN:
      if (Event->Scan == SCAN_F10) {
        UiClose ();
        break;
      }

      if ((Event->Char == CHAR_CARRIAGE_RETURN) || (Event->Char == L' ')) {
        HelloDoButton (Ctx, Ctx->FocusBtn);
        HelloInvalidateButtons (Ctx);
        break;
      }

      if ((Event->Char == CHAR_TAB) || (Event->Scan == SCAN_RIGHT) ||
          (Event->Scan == SCAN_DOWN) || (Event->Scan == SCAN_LEFT) ||
          (Event->Scan == SCAN_UP) || (Event->Scan == SCAN_HOME) ||
          (Event->Scan == SCAN_END))
      {
        BOOLEAN  Back = ((Event->ShiftState & GOOD_EFI_KS_SHIFT) != 0) ||
                        (Event->Scan == SCAN_LEFT) || (Event->Scan == SCAN_UP);

        if (Event->Scan == SCAN_HOME) {
          Ctx->FocusBtn = 0;
        } else if (Event->Scan == SCAN_END) {
          Ctx->FocusBtn = HELLO_BTN_COUNT - 1;
        } else if (Ctx->FocusBtn < 0) {
          Ctx->FocusBtn = Back ? HELLO_BTN_COUNT - 1 : 0;
        } else {
          Ctx->FocusBtn = Back
                            ? (Ctx->FocusBtn + HELLO_BTN_COUNT - 1) % HELLO_BTN_COUNT
                            : (Ctx->FocusBtn + 1) % HELLO_BTN_COUNT;
        }

        HelloInvalidateButtons (Ctx);
      }

      break;

    case WM_TIMER:
      if (Event->TimerId == HELLO_TIMER_ID) {
        UINT32      Wd;
        UINT32      Ht;
        GOOD_EFI_RECT  R;

        if (!EFI_ERROR (UiGetGeometry (Window, NULL, NULL, &Wd, &Ht, NULL))) {
          HelloLayout ((INT32)Wd, (INT32)Ht, Ctx);
          R.X = Ctx->CounterR.X - 2;
          R.Y = Ctx->CounterR.Y - 2;
          R.W = Wd - (UINT32)R.X;
          R.H = (UINT32)(Ctx->UptimeR.Y + Ctx->UptimeR.H - Ctx->CounterR.Y + 4);
          UiInvalidate (Window, &R);
        }
      }

      break;

    case WM_THEME_CHANGED:
      UiInvalidateAll (Window);
      break;

    case WM_HOTKEY:
      UiMsgBox (Window, L"Hello", L"Global hotkey Ctrl+Alt+I received (WM_HOTKEY).",
                GOOD_EFI_MB_OK, NULL);
      break;

    case WM_CLOSE:
    case WM_SHUTDOWN:
      UiClose ();
      break;

    case WM_DESTROY:
    default:
      break;
  }

  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  HELLO_CTX  Ctx;

  ZeroMem (&Ctx, sizeof (Ctx));
  Ctx.PressBtn = -1;
  Ctx.HoverBtn = -1;
  Ctx.FocusBtn = -1;

  return UiRun (
           ImageHandle,
           L"Hello",
           440,
           280,
           GOOD_EFI_WS_RESIZABLE | GOOD_EFI_WS_NO_MAXIMIZE,
           HelloWndProc,
           &Ctx
           );
}
