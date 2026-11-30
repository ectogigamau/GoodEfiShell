/** @file
  GoodEfiShell window objects: allocation, z-order, focus, geometry, hit
  testing and frame/titlebar painting into the screen mirror.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Shell.h"

#define SHADOW_EXT      14                  // visual extent of the drop shadow
#define CAP_BTN_W       46

STATIC CONST INT32  mCut8[8] = { 0, 1, 2, 3, 3, 4, 4, 4 };   // r=8 corner inset
STATIC CONST INT32  mCut4[4] = { 0, 1, 2, 2 };               // r=4 corner inset

// ---------------------------------------------------------------------------
// Allocation / lookup
// ---------------------------------------------------------------------------

SHELL_WINDOW *
ShellWindowAlloc (
  VOID
  )
{
  SHELL_WINDOW  *Win;
  EFI_STATUS    Status;

  if (gShell.WindowCount >= SHELL_MAX_WINDOWS) {
    return NULL;
  }

  Status = gBS->AllocatePool (EfiRuntimeServicesData, sizeof (SHELL_WINDOW), (VOID **)&Win);
  if (EFI_ERROR (Status)) {
    return NULL;
  }

  ZeroMem (Win, sizeof (SHELL_WINDOW));
  Win->Signature  = GOOD_EFI_SIG;
  Win->State      = WIN_STATE_NORMAL;
  Win->Visible    = TRUE;
  Win->OwnerFrame = ShellCurFrame ();

  InsertTailList (&gShell.Windows, &Win->Link);
  gShell.WindowCount++;
  return Win;
}

SHELL_WINDOW *
ShellWindowFind (
  IN GOOD_EFI_UI_WINDOW  Handle
  )
{
  SHELL_WINDOW  *Win = (SHELL_WINDOW *)Handle;

  if ((Win == NULL) || (Win->Signature != GOOD_EFI_SIG)) {
    return NULL;
  }

  return Win;
}

// ---------------------------------------------------------------------------
// Geometry helpers
// ---------------------------------------------------------------------------

VOID
ShellClientOrigin (
  IN  SHELL_WINDOW  *Win,
  OUT INT32         *Cx,
  OUT INT32         *Cy
  )
{
  if ((Win->Style & GOOD_EFI_WS_UTILITY) != 0) {
    *Cx = Win->X;
    *Cy = Win->Y;
  } else {
    *Cx = Win->X + SHELL_BORDER;
    *Cy = Win->Y + SHELL_BORDER + SHELL_TITLEBAR_H;
  }
}

VOID
ShellScreenToClient (
  IN  SHELL_WINDOW  *Win,
  IN  INT32         Sx,
  IN  INT32         Sy,
  OUT INT32         *Cx,
  OUT INT32         *Cy
  )
{
  INT32  Ox, Oy;

  ShellClientOrigin (Win, &Ox, &Oy);
  *Cx = Sx - Ox;
  *Cy = Sy - Oy;
}

VOID
ShellMaximizedBounds (
  OUT INT32   *X,
  OUT INT32   *Y,
  OUT UINT32  *W,
  OUT UINT32  *H
  )
{
  *X = 0;
  *Y = 0;
  *W = gShell.ScreenW;
  *H = gShell.ScreenH - SHELL_TASKBAR_H;
}

// ---------------------------------------------------------------------------
// Window state transitions (protocol SetWindowState + Win+Up/Down hotkeys)
// ---------------------------------------------------------------------------

EFI_STATUS
ShellWindowMinimize (
  IN SHELL_WINDOW  *Win
  )
{
  if (Win->Visible && (Win->State != WIN_STATE_MINIMIZED)) {
    ShellDirtyWindow (Win);
    Win->State = WIN_STATE_MINIMIZED;

    if (gShell.Focus == Win) {
      ShellActivate (NULL);
    }
  }

  return EFI_SUCCESS;
}

EFI_STATUS
ShellWindowMaximize (
  IN SHELL_WINDOW  *Win
  )
{
  INT32    Mx, My;
  UINT32   Mw, Mh;

  if ((Win->Style & GOOD_EFI_WS_NO_MAXIMIZE) != 0) {
    return EFI_UNSUPPORTED;             // the app opted out of maximizing
  }

  if (Win->State != WIN_STATE_MAXIMIZED) {
    if (Win->State == WIN_STATE_NORMAL) {
      Win->NormX = Win->X;
      Win->NormY = Win->Y;
      Win->NormW = Win->W;
      Win->NormH = Win->H;
    }

    Win->State   = WIN_STATE_MAXIMIZED;
    Win->Visible = TRUE;
    ShellMaximizedBounds (&Mx, &My, &Mw, &Mh);
    ShellApplyGeometry (Win, Mx, My, Mw, Mh);
    ShellWindowRaise (Win);
    ShellActivate (Win);
  }

  return EFI_SUCCESS;
}

EFI_STATUS
ShellWindowRestore (
  IN SHELL_WINDOW  *Win
  )
{
  if (Win->State == WIN_STATE_MINIMIZED) {
    GOOD_EFI_UI_EVENT  Ev;

    Win->State   = WIN_STATE_NORMAL;
    Win->Visible = TRUE;
    ShellApplyGeometry (Win, Win->NormX, Win->NormY, Win->NormW, Win->NormH);
    ShellDirtyWindow (Win);
    ShellWindowRaise (Win);
    ShellActivate (Win);

    if (Win->WndProc == NULL) {
      ZeroMem (&Ev, sizeof (Ev));
      Ev.Type = WM_PAINT;
      ShellQueueEvent (Win, &Ev);
    }
  } else if (Win->State == WIN_STATE_MAXIMIZED) {
    Win->State = WIN_STATE_NORMAL;
    ShellApplyGeometry (Win, Win->NormX, Win->NormY, Win->NormW, Win->NormH);
  } else {
    ShellWindowRaise (Win);
    ShellActivate (Win);
  }

  return EFI_SUCCESS;
}

VOID
ShellDirtyWindow (
  IN CONST SHELL_WINDOW  *Win
  )
{
  ShellDirty (
    Win->X - SHADOW_EXT,
    Win->Y - SHADOW_EXT,
    Win->W + 2 * SHADOW_EXT,
    Win->H + 2 * SHADOW_EXT
    );
}

// ---------------------------------------------------------------------------
// Geometry application
// ---------------------------------------------------------------------------

EFI_STATUS
ShellApplyGeometry (
  IN SHELL_WINDOW  *Win,
  IN INT32         X,
  IN INT32         Y,
  IN UINT32        FrameW,
  IN UINT32        FrameH
  )
{
  UINT32     Cw, Ch;
  BOOLEAN    SizeChanged;
  BOOLEAN    PosChanged;
  UINT32     ChromeW;
  UINT32     ChromeH;
  INT32      MaxY;

  if ((Win->Style & GOOD_EFI_WS_UTILITY) != 0) {
    ChromeW = 0;
    ChromeH = 0;
  } else {
    ChromeW = 2 * SHELL_BORDER;
    ChromeH = 2 * SHELL_BORDER + SHELL_TITLEBAR_H;
  }

  if (FrameW < ChromeW + 80) {
    FrameW = ChromeW + 80;
  }

  if (FrameH < ChromeH + 40) {
    FrameH = ChromeH + 40;
  }

  if (FrameW > 2 * gShell.ScreenW) {
    FrameW = 2 * gShell.ScreenW;
  }

  if (FrameH > 2 * gShell.ScreenH) {
    FrameH = 2 * gShell.ScreenH;
  }

  // keep the titlebar reachable on screen
  MaxY = (INT32)gShell.ScreenH - SHELL_TASKBAR_H - (INT32)SHELL_TITLEBAR_H;
  if (Y > MaxY) {
    Y = MaxY;
  }

  if (Y < 0) {
    Y = 0;
  }

  if (X > (INT32)gShell.ScreenW - 40) {
    X = (INT32)gShell.ScreenW - 40;
  }

  if (X < 40 - (INT32)FrameW) {
    X = 40 - (INT32)FrameW;
  }

  Cw = FrameW - ChromeW;
  Ch = FrameH - ChromeH;

  PosChanged   = (Win->X != X) || (Win->Y != Y);
  SizeChanged  = (Win->W != FrameW) || (Win->H != FrameH);

  if (!SizeChanged && !PosChanged) {
    return EFI_SUCCESS;
  }

  if (PosChanged && Win->Visible) {
    ShellDirtyWindow (Win);                  // old position (Win->X still old)
  }

  Win->X = X;
  Win->Y = Y;

  if (Win->State == WIN_STATE_NORMAL) {
    Win->NormX = X;
    Win->NormY = Y;
    Win->NormW = FrameW;
    Win->NormH = FrameH;
  }

  if (SizeChanged) {
    UINT32     *NewBuf = NULL;
    UINTN      BufSize = (UINTN)Cw * Ch * sizeof (UINT32);
    EFI_STATUS Status;

    Status = gBS->AllocatePool (EfiRuntimeServicesData, BufSize, (VOID **)&NewBuf);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if ((Win->Style & GOOD_EFI_WS_TRANSPARENT) != 0) {
      ZeroMem (NewBuf, BufSize);             // start fully transparent
    } else {
      UiFillRect (NewBuf, Cw, Ch, 0, 0, (INT32)Cw, (INT32)Ch, UiThemeRef ()->WindowBg);
    }

    if (Win->Buf != NULL) {
      // preserve the overlapping top-left area; apps repaint on WM_SIZE
      INT32  cw  = ((INT32)Win->Cw < (INT32)Cw) ? (INT32)Win->Cw : (INT32)Cw;
      INT32  chh = ((INT32)Win->Ch < (INT32)Ch) ? (INT32)Win->Ch : (INT32)Ch;

      if ((cw > 0) && (chh > 0)) {
        UiCopyRect (
          NewBuf, Cw, Ch, 0, 0,
          Win->Buf, Win->Cw, Win->Ch, 0, 0, cw, chh
          );
      }

      gBS->FreePool (Win->Buf);
    }

    Win->Buf = NewBuf;
    Win->W   = FrameW;
    Win->H   = FrameH;
    Win->Cw  = Cw;
    Win->Ch  = Ch;
  }

  if (Win->Visible) {
    ShellDirtyWindow (Win);
  }

  if (SizeChanged) {
    GOOD_EFI_UI_EVENT  Ev;

    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type   = WM_SIZE;
    Ev.Width  = Win->Cw;
    Ev.Height = Win->Ch;
    ShellScreenToClient (Win, Win->X, Win->Y, &Ev.X, &Ev.Y);
    ShellDispatchEvent (Win, &Ev);
  }

  if (PosChanged) {
    GOOD_EFI_UI_EVENT  Ev;

    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type = WM_MOVE;
    ShellScreenToClient (Win, Win->X, Win->Y, &Ev.X, &Ev.Y);
    ShellDispatchEvent (Win, &Ev);
  }

  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Z-order / focus
// ---------------------------------------------------------------------------

VOID
ShellWindowRaise (
  IN SHELL_WINDOW  *Win
  )
{
  if (Win->Link.BackLink == gShell.Windows.BackLink) {
    return;                                  // already topmost
  }

  ShellDirtyWindow (Win);
  RemoveEntryList (&Win->Link);
  InsertTailList (&gShell.Windows, &Win->Link);
  ShellDirtyWindow (Win);
}

STATIC
SHELL_WINDOW *
TopmostEligible (
  VOID
  )
{
  LIST_ENTRY      *Link;
  SHELL_WINDOW    *W;

  for (Link = gShell.Windows.BackLink; Link != &gShell.Windows; Link = Link->BackLink) {
    W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    if ((W == NULL) || !W->Visible || (W->State == WIN_STATE_MINIMIZED) ||
        ((W->Style & GOOD_EFI_WS_CLICK_THROUGH) != 0))
    {
      continue;
    }

    return W;
  }

  return NULL;
}

VOID
ShellActivate (
  IN SHELL_WINDOW  *Win
  )
{
  GOOD_EFI_UI_EVENT    Ev;
  SHELL_WINDOW      *Old;

  if ((Win != NULL) && ((!Win->Visible) || (Win->State == WIN_STATE_MINIMIZED))) {
    Win = NULL;
  }

  if (Win == gShell.Focus) {
    return;
  }

  Old = gShell.Focus;

  if ((Old != NULL) && (Old->Signature == GOOD_EFI_SIG)) {
    gShell.Focus = NULL;                     // before dispatch (re-entrancy)

    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type  = WM_KILL_FOCUS;
    ShellDispatchEvent (Old, &Ev);

    Ev.Type  = WM_ACTIVATE;
    Ev.Value = 0;
    if (Old->Signature == GOOD_EFI_SIG) {
      ShellDispatchEvent (Old, &Ev);
      ShellDirtyWindow (Old);                // repaint inactive border
    }
  }

  if (Win != NULL) {
    gShell.Focus = Win;

    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type  = WM_SET_FOCUS;
    Ev.Value = 1;
    ShellDispatchEvent (Win, &Ev);

    if (Win->Signature == GOOD_EFI_SIG) {
      Ev.Type  = WM_ACTIVATE;
      Ev.Value = 1;
      ShellDispatchEvent (Win, &Ev);
      ShellDirtyWindow (Win);                // repaint active border
    }
  }
}

// ---------------------------------------------------------------------------
// Show / close / destroy
// ---------------------------------------------------------------------------

STATIC
VOID
RefixTaskbarAfterDestroy (
  IN SHELL_WINDOW  *Win
  )
{
  UINTN        I;
  LIST_ENTRY   *Link;
  SHELL_WINDOW *Other;

  for (I = 0; I < gShell.TaskbarCount; I++) {
    if (gShell.Taskbar[I].Win != Win) {
      continue;
    }

    // find another window of the same application frame
    Other = NULL;
    for (Link = gShell.Windows.ForwardLink; Link != &gShell.Windows; Link = Link->ForwardLink) {
      SHELL_WINDOW  *W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);

      if ((W != NULL) && (W != Win) && (W->OwnerFrame == Win->OwnerFrame) && !W->DlgModal) {
        Other = W;
        break;
      }
    }

    if (Other != NULL) {
      gShell.Taskbar[I].Win = Other;
    } else {
      UINTN  J;

      for (J = I + 1; J < gShell.TaskbarCount; J++) {
        gShell.Taskbar[J - 1] = gShell.Taskbar[J];
      }

      gShell.TaskbarCount--;
      gShell.Taskbar[gShell.TaskbarCount].Win = NULL;
    }

    ShellUiInvalidateTaskbar ();
    ShellDirty (0, (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), gShell.ScreenW, SHELL_TASKBAR_H);
    return;
  }
}

VOID
ShellDestroyWindowInt (
  IN SHELL_WINDOW  *Win
  )
{
  GOOD_EFI_UI_EVENT  Ev;

  if ((Win == NULL) || (Win->Signature != GOOD_EFI_SIG)) {
    return;
  }

  Win->Signature = 0;                        // invalidate handles first
  RemoveEntryList (&Win->Link);              // unlink before anything walks
  gShell.WindowCount--;                      // gShell.Windows again: CR() hands
                                             // back NULL for an unsigned node,
                                             // and re-activation below must not
                                             // trip over the still-signed corpse

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type = WM_DESTROY;
  if (Win->DlgProc != NULL) {
    Win->DlgProc (Win, Win->DlgCtx, &Ev);
  } else if (Win->WndProc != NULL) {
    Win->WndProc (Win, Win->Context, &Ev);
  }

  ShellDirtyWindow (Win);

  if (gShell.HoverWin == Win) {
    gShell.HoverWin = NULL;
  }

  ShellHotkeysForgetWindow (Win);            // hotkeys die with their window

  if (gShell.DragWin == Win) {
    gShell.DragWin  = NULL;
    gShell.DragMode = DRAG_NONE;
  }

  if (gShell.LastUpWin == Win) {
    gShell.LastUpWin  = NULL;
    gShell.LastUpTick = 0;
  }

  if (gShell.Modal == Win) {
    gShell.Modal     = NULL;
    gShell.ModalDone = TRUE;                 // release ShellMessageBox loops
  }

  if (gShell.Focus == Win) {
    gShell.Focus = NULL;
    ShellActivate (TopmostEligible ());
  }

  RefixTaskbarAfterDestroy (Win);

  if ((Win->WndProc == NULL) && (Win->DlgProc == NULL)) {
    //
    // Polling app: its queue dies with the window - hand the events plus a
    // WM_DESTROY to the ghost list so a blocked WaitForEvent unwinds.
    //
    ShellProtocolNoteDestroy (Win);
  }

  if (Win->Buf != NULL) {
    gBS->FreePool (Win->Buf);
  }

  gBS->FreePool (Win);
}

VOID
ShellCloseRequest (
  IN SHELL_WINDOW  *Win
  )
{
  GOOD_EFI_UI_EVENT  Ev;

  if ((Win == NULL) || (Win->Signature != GOOD_EFI_SIG)) {
    return;
  }

  if (Win->DlgProc != NULL) {
    gShell.Proto.DestroyWindow (&gShell.Proto, Win);
    return;
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type = WM_CLOSE;

  if (Win->WndProc != NULL) {
    //
    // Callback apps: UiClose() inside the handler destroys the window. If
    // the handler returns without closing, the window stays alive.
    //
    Win->WndProc (Win, Win->Context, &Ev);
  } else {
    ShellQueueEvent (Win, &Ev);
    Win->CloseNagCount++;

    //
    // Polling apps normally unwind their loop on WM_CLOSE. If an app ignores
    // several close requests (or stopped servicing its window), force it
    // closed so the user always wins.
    //
    if ((Win->CloseNagCount >= 4) || (Win->QCount >= (SHELL_EVENT_Q - 2))) {
      ShellDestroyWindowInt (Win);
    }
  }
}

// ---------------------------------------------------------------------------
// Hit testing
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Caption buttons
//
// Three fixed slots (min, max/restore, close) sit at the right edge of the
// titlebar, each CAP_BTN_W wide. A slot whose button is suppressed by the
// window style stays empty: painting skips it and hit-testing must fall
// through to HT_TITLEBAR, otherwise a click in the hole would still reach the
// missing button (e.g. maximizing a NO_MAXIMIZE window).
// ---------------------------------------------------------------------------

BOOLEAN
ShellCaptionBtnVisible (
  IN CONST SHELL_WINDOW  *Win,
  IN INT32               Index              // 0 min, 1 max/restore, 2 close
  )
{
  switch (Index) {
    case 0:
      return (Win->Style & GOOD_EFI_WS_NO_MINIMIZE) == 0;

    case 1:
      //
      // The maximize glyph only exists for resizable windows that did not opt
      // out. A window that is already maximized still gets its restore glyph
      // so it can never be trapped in that state.
      //
      if ((Win->Style & GOOD_EFI_WS_NO_MAXIMIZE) != 0) {
        return (Win->State == WIN_STATE_MAXIMIZED);
      }

      return (Win->Style & GOOD_EFI_WS_RESIZABLE) != 0;

    default:
      return TRUE;                          // close is always present
  }
}

INT32
ShellTitlebarHit (
  IN CONST SHELL_WINDOW  *Win,
  IN INT32               ScreenX,
  IN INT32               ScreenY
  )
{
  INT32  rx, ry;

  if ((ScreenX < Win->X) || (ScreenY < Win->Y) ||
      (ScreenX >= Win->X + (INT32)Win->W) || (ScreenY >= Win->Y + (INT32)Win->H))
  {
    return HT_NONE;
  }

  rx = ScreenX - Win->X;
  ry = ScreenY - Win->Y;

  if ((Win->Style & GOOD_EFI_WS_UTILITY) != 0) {
    return HT_CLIENT;
  }

  if (Win->State == WIN_STATE_MAXIMIZED) {
    if (ry < SHELL_TITLEBAR_H) {
      INT32  rel = rx - ((INT32)Win->W - 3 * CAP_BTN_W);

      if (rel < 0) {
        return HT_TITLEBAR;
      }

      if (rel < CAP_BTN_W) {
        return ShellCaptionBtnVisible (Win, 0) ? HT_MINIMIZE : HT_TITLEBAR;
      }

      if (rel < 2 * CAP_BTN_W) {
        return ShellCaptionBtnVisible (Win, 1) ? HT_MAXIMIZE : HT_TITLEBAR;
      }

      return HT_CLOSE;
    }

    return HT_CLIENT;
  }

  if (ry < SHELL_BORDER) {
    if (rx < SHELL_BORDER) {
      return HT_EDGE | EDGE_TOP | EDGE_LEFT;
    }

    if (rx >= (INT32)Win->W - SHELL_BORDER) {
      return HT_EDGE | EDGE_TOP | EDGE_RIGHT;
    }

    return HT_EDGE | EDGE_TOP;
  }

  if (ry >= (INT32)Win->H - SHELL_BORDER) {
    if (rx < SHELL_BORDER) {
      return HT_EDGE | EDGE_BOTTOM | EDGE_LEFT;
    }

    if (rx >= (INT32)Win->W - SHELL_BORDER) {
      return HT_EDGE | EDGE_BOTTOM | EDGE_RIGHT;
    }

    return HT_EDGE | EDGE_BOTTOM;
  }

  if (rx < SHELL_BORDER) {
    return HT_EDGE | EDGE_LEFT;
  }

  if (rx >= (INT32)Win->W - SHELL_BORDER) {
    return HT_EDGE | EDGE_RIGHT;
  }

  if (ry < SHELL_BORDER + SHELL_TITLEBAR_H) {
    INT32  rel = rx - ((INT32)Win->W - 3 * CAP_BTN_W);

    if (rel >= 0) {
      if (rel < CAP_BTN_W) {
        return ShellCaptionBtnVisible (Win, 0) ? HT_MINIMIZE : HT_TITLEBAR;
      }

      if (rel < 2 * CAP_BTN_W) {
        return ShellCaptionBtnVisible (Win, 1) ? HT_MAXIMIZE : HT_TITLEBAR;
      }

      return HT_CLOSE;
    }

    return HT_TITLEBAR;
  }

  return HT_CLIENT;
}

SHELL_WINDOW *
ShellWindowAt (
  IN  INT32   ScreenX,
  IN  INT32   ScreenY,
  OUT INT32   *Hit,
  OUT INT32   *Slot
  )
{
  LIST_ENTRY      *Link;
  SHELL_WINDOW    *W;

  *Hit  = HT_NONE;
  *Slot = -1;

  // 1. the start menu panel owns everything it covers
  if (gShell.StartMenuOpen) {
    INT32  px, py;
    UINT32 pw, ph;

    if (ShellUiPanelRect (&px, &py, &pw, &ph) &&
        UiPtInRect (ScreenX, ScreenY, px, py, (INT32)pw, (INT32)ph))
    {
      *Hit = ShellUiHitTestPanel (ScreenX, ScreenY, Slot);
      return NULL;
    }
  }

  // 2. taskbar strip
  if (ScreenY >= (INT32)(gShell.ScreenH - SHELL_TASKBAR_H)) {
    *Hit = ShellUiHitTestTaskbar (ScreenX, ScreenY, Slot);
    return NULL;
  }

  // 3. windows, front -> back
  for (Link = gShell.Windows.BackLink; Link != &gShell.Windows; Link = Link->BackLink) {
    W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);

    if ((W == NULL) || !W->Visible || (W->State == WIN_STATE_MINIMIZED)) {
      continue;
    }

    if (((W->Style & GOOD_EFI_WS_CLICK_THROUGH) != 0) && ((W->Style & GOOD_EFI_WS_UTILITY) != 0)) {
      continue;
    }

    *Hit = ShellTitlebarHit (W, ScreenX, ScreenY);
    if (*Hit != HT_NONE) {
      return W;
    }
  }

  return NULL;
}

// ---------------------------------------------------------------------------
// Painting one window into the mirror
// ---------------------------------------------------------------------------

STATIC
VOID
DrawCaptionGlyph (
  IN CONST SHELL_WINDOW  *Win,
  IN INT32               BtnIndex,          // 0 min, 1 max/restore, 2 close
  IN INT32               Cx,
  IN INT32               Cy,
  IN BOOLEAN             Hovered
  )
{
  CONST UI_THEME  *T   = UiThemeRef ();
  UINT32          *S   = gShell.Screen;
  UINT32          SW   = gShell.ScreenW;
  UINT32          SH   = gShell.ScreenH;
  UINT32          Ink;

  //
  // The close glyph turns white only over the red hover fill; everywhere
  // else it follows the theme ink so it stays visible on light titlebars.
  //
  Ink = ((BtnIndex == 2) && Hovered) ? UI_RGB (0xF0, 0xF0, 0xF0) : T->TextPrimary;

  switch (BtnIndex) {
    case 0:                                  // minimize: one horizontal bar
      UiFillRect (S, SW, SH, Cx - 5, Cy, 11, 1, Ink);
      break;

    case 1:
      if (Win->State == WIN_STATE_MAXIMIZED) {
        UiStrokeRound (S, SW, SH, Cx - 3, Cy - 6, 10, 8, 2, Ink, 255);
        UiFillRect (S, SW, SH, Cx - 6, Cy - 4, 4, 1, Ink);
        UiFillRect (S, SW, SH, Cx - 6, Cy - 4, 1, 4, Ink);
        UiStrokeRound (S, SW, SH, Cx - 6, Cy - 3, 10, 8, 2, Ink, 255);
      } else {
        UiStrokeRound (S, SW, SH, Cx - 5, Cy - 5, 11, 10, 2, Ink, 255);
      }

      break;

    case 2:                                  // close: X
      UiLine (S, SW, SH, Cx - 5, Cy - 5, Cx + 5, Cy + 5, Ink, 1);
      UiLine (S, SW, SH, Cx + 5, Cy - 5, Cx - 5, Cy + 5, Ink, 1);
      break;

    default:
      break;
  }
}

STATIC
VOID
PaintTitlebar (
  IN CONST SHELL_WINDOW  *Win
  )
{
  CONST UI_THEME  *T = UiThemeRef ();
  UINT32          *S = gShell.Screen;
  UINT32          SW = gShell.ScreenW;
  UINT32          SH = gShell.ScreenH;
  INT32           tbX, tbY, tbW;
  INT32           i;
  BOOLEAN         Active;
  CONST CHAR16    *Title;
  INT32           TitleMaxW;
  INT32           bx;

  Active = (gShell.Focus == (SHELL_WINDOW *)Win);

  tbX = Win->X;
  tbY = Win->Y;
  tbW = (INT32)Win->W;
  if ((Win->Style & GOOD_EFI_WS_UTILITY) == 0) {
    tbY += SHELL_BORDER;
    tbX += SHELL_BORDER;
    tbW -= 2 * SHELL_BORDER;
  }

  UiFillRect (S, SW, SH, tbX, tbY, tbW, SHELL_TITLEBAR_H,
              T->Dark ? UI_RGB (0x2B, 0x2B, 0x2B) : UI_RGB (0xEA, 0xEA, 0xEA));

  bx = Win->X + (INT32)Win->W - 3 * CAP_BTN_W;

  for (i = 0; i < 3; i++) {
    INT32     x = bx + i * CAP_BTN_W;
    INT32     y = tbY;
    INT32     hoverCode = (i == 0) ? HT_MINIMIZE : ((i == 1) ? HT_MAXIMIZE : HT_CLOSE);
    BOOLEAN   hovered = (gShell.HoverWin == (SHELL_WINDOW *)Win) && (gShell.HoverHit == hoverCode);
    BOOLEAN   visibleBtn = ShellCaptionBtnVisible (Win, i);

    if (!visibleBtn) {
      continue;
    }

    if (hovered) {
      UiFillRect (
        S, SW, SH, x, y, CAP_BTN_W, SHELL_TITLEBAR_H,
        (i == 2)
          ? UI_RGB (0xC4, 0x2B, 0x1C)
          : (T->Dark ? UI_RGB (0x3C, 0x3C, 0x3C) : UI_RGB (0xDD, 0xDD, 0xDD))
        );
    }

    DrawCaptionGlyph (Win, i, x + CAP_BTN_W / 2, y + SHELL_TITLEBAR_H / 2, hovered);
  }

  Title = (Win->Title[0] != L'\0') ? Win->Title : L"Window";

  TitleMaxW = tbW - 3 * CAP_BTN_W - 24;
  if (TitleMaxW < 40) {
    TitleMaxW = 40;
  }

  UiTextOutClipped (
    S, SW, SH,
    tbX + 12, tbY, TitleMaxW, Title, &gFontUiSm,
    Active ? T->TextPrimary : T->TextSecondary,
    TRUE, SHELL_TITLEBAR_H
    );
}

VOID
ShellPaintWindow (
  IN SHELL_WINDOW      *Win,
  IN CONST DIRTY_RECT  *Region
  )
{
  CONST UI_THEME  *T = UiThemeRef ();
  UINT32          *S = gShell.Screen;
  UINT32          SW = gShell.ScreenW;
  UINT32          SH = gShell.ScreenH;
  INT32           cx, cy;
  INT32           bx, by, bw, bh;
  BOOLEAN         Maxed;
  BOOLEAN         Transp;
  INT32           r;

  Maxed  = (Win->State == WIN_STATE_MAXIMIZED);
  Transp = (Win->Style & GOOD_EFI_WS_TRANSPARENT) != 0;
  r      = (Win->Style & GOOD_EFI_WS_UTILITY) ? 4 : SHELL_CORNER;

  //
  // The dirty region often misses this window entirely (cursor footprints
  // elsewhere on the desktop). What this paint can touch is the frame plus
  // the shadow halo around it.
  //
  bx = Win->X - SHADOW_EXT;
  by = Win->Y - SHADOW_EXT;
  bw = (INT32)Win->W + 2 * SHADOW_EXT;
  bh = (INT32)Win->H + 2 * SHADOW_EXT;
  if ((bx >= Region->X + (INT32)Region->W) || (Region->X >= bx + bw) ||
      (by >= Region->Y + (INT32)Region->H) || (Region->Y >= by + bh)) {
    return;
  }

  //
  // Repaint inside the region only: every Ui* primitive honours this clip
  // (see UiSetClip), so the shadow/border/text blends never touch pixels
  // outside the damage. Without it a cursor move over a window repainted
  // the whole window (6 shadow rings over its full area) several times per
  // present, which crawled the pointer.
  //
  UiSetClip (Region->X, Region->Y, (INT32)Region->W, (INT32)Region->H);

  // 1. drop shadow (its pixels inside the body are overpainted below)
  if (!Maxed && !Transp && ((Win->Style & GOOD_EFI_WS_UTILITY) == 0)) {
    UiDropShadow (S, SW, SH, Win->X, Win->Y, (INT32)Win->W, (INT32)Win->H, r, 12,
                  (gShell.Focus == Win) ? 96 : 64);
  }

  if (Transp) {
    // per-pixel alpha client sprite; rounded look is the app's business
    UiDrawSprite (S, SW, SH, Win->X, Win->Y, Win->Buf, Win->Cw, Win->Ch);
    UiSetClip (0, 0, 0, 0);
    return;
  }

  // 2. body
  UiFillRound (S, SW, SH, Win->X, Win->Y, (INT32)Win->W, (INT32)Win->H,
               Maxed ? 0 : r, T->WindowBg, 255);

  // 3. titlebar band + caption buttons
  if ((Win->Style & GOOD_EFI_WS_UTILITY) == 0) {
    PaintTitlebar (Win);
  }

  // 4. client buffer, masked against the rounded bottom corners
  ShellClientOrigin (Win, &cx, &cy);
  if (!Maxed && (r > 0)) {
    CONST INT32  *Cut = (r == 8) ? mCut8 : mCut4;
    INT32        rr   = (r == 8) ? 8 : 4;
    INT32        yy;

    for (yy = 0; yy < (INT32)Win->Ch; yy++) {
      INT32  screenRow = cy + yy;
      INT32  g     = (Win->Y + (INT32)Win->H) - screenRow - 1;   // from bottom edge
      INT32  inX   = 0;
      INT32  inW   = (INT32)Win->Cw;

      if ((screenRow < Region->Y) || (screenRow >= Region->Y + (INT32)Region->H)) {
        continue;                                       // row outside the damage
      }

      if ((g >= 0) && (g < rr)) {
        inX = Cut[g];
        inW = (INT32)Win->Cw - 2 * inX;
      }

      if (inW > 0) {
        UiCopyRect (
          S, SW, SH, cx + inX, screenRow,
          Win->Buf, Win->Cw, Win->Ch, inX, yy, inW, 1
          );
      }
    }
  } else {
    UiCopyRect (
      S, SW, SH, cx, cy,
      Win->Buf, Win->Cw, Win->Ch, 0, 0, (INT32)Win->Cw, (INT32)Win->Ch
      );
  }

  // 5. window border
  UiStrokeRound (
    S, SW, SH, Win->X, Win->Y, (INT32)Win->W, (INT32)Win->H,
    Maxed ? 0 : r,
    (gShell.Focus == Win) ? T->Accent : T->WindowBorder,
    (gShell.Focus == Win) ? 220 : 255
    );

  UiSetClip (0, 0, 0, 0);
}
