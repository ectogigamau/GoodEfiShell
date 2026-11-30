/** @file
  GoodEfiShell core: startup, GOP/pointer/keyboard setup, the cooperative pump,
  pointer + keyboard routing, focus and app-launch frames.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Shell.h"
#include "EmbeddedFs.h"
#include <Library/UefiLib.h>
#include <Library/DebugLib.h>

extern EFI_STATUS
ShellProtocolInstall (
  VOID
  );

extern VOID
ShellProtocolUninstall (
  VOID
  );

SHELL_GLOBAL  gShell;

STATIC EFI_HANDLE  mGopHandle    = NULL;
STATIC UINTN       mOrigGopMode  = 0;
STATIC UINT64      mLastLogoMs   = 0;
STATIC UINT64      mLastShotMs   = 0;

STATIC
VOID
DiagAscii (
  IN CONST CHAR8  *Txt
  );

// ---------------------------------------------------------------------------
// Tick timer
// ---------------------------------------------------------------------------

STATIC
VOID
EFIAPI
TickNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // kept only to wake a WaitForEvent; the authoritative tick comes from the
  // wall clock in ShellPump (host periodic timers are not always available)
}

//
// Tick pacing: derive the tick counter from the wall clock and wait with a
// stall. Some hosts (WinHost) cannot start the architectural timer thread,
// so the periodic TickEvent never signals and a WaitForEvent-based wait would
// degenerate into a hot spin. GetTime/Stall work on every host.
//
STATIC UINT64   mBootMs      = 0;
STATIC BOOLEAN  mBootMsKnown = FALSE;

STATIC
UINT64
ElapsedMs (
  VOID
  )
{
  EFI_TIME  T;
  UINT64    Ms;

  if (EFI_ERROR (gRT->GetTime (&T, NULL))) {
    return mBootMs;
  }

  Ms = ((((UINT64)T.Year * 366 + (UINT64)T.Month * 31 + (UINT64)T.Day) * 24 +
         (UINT64)T.Hour) * 3600 + (UINT64)T.Minute) * 60000ULL +
       (UINT64)T.Second * 1000ULL + (UINT64)T.Nanosecond / 1000000ULL;

  if (!mBootMsKnown) {
    mBootMs      = Ms;
    mBootMsKnown = TRUE;
  }

  if (Ms < mBootMs) {
    // clock went backwards: resync instead of rewinding the animation clock
    mBootMs = Ms;
  }

  return Ms - mBootMs;
}

//
// Set when Enter launched an app from the Start menu, so ShellRouteKey can
// eat the WM_CHAR half of that very keypress before it reaches the new app.
//
STATIC UINT64  mLaunchEnterMs = 0;

VOID
ShellMarkLaunchEnter (
  VOID
  )
{
  mLaunchEnterMs = ElapsedMs ();
}

//
// Pacing for the shell's idle wait loops. A full 30 ms tick sleep between
// pumps is fine when the desktop is quiet, but it coalesces a continuous
// input stream (mouse motion arrives every 8-16 ms at 125-60 Hz): the stall
// swallows several events into one rendered frame and the pointer visibly
// lags at ~33 Hz. After servicing something, wait in short bursts instead so
// motion tracks at display rate. The fast window must be LONGER than one
// input period (a 125 Hz mouse leaves 8 ms gaps): with only a few ms of
// coverage the loop still parks in the tick stall between two consecutive
// events and the cursor tracks no better than an unconditional tick sleep.
// After the window empties out, fall back to the full tick so a truly idle
// shell keeps its (interpreter-bound) CPU cost.
// IdleRun is a per-loop counter owned by each caller.
//
#define PACE_FAST_MS   2
#define PACE_FAST_RUNS 12

VOID
ShellPace (
  IN     BOOLEAN  Work,
  IN OUT UINT32   *IdleRun
  )
{
  if (Work) {
    *IdleRun = 0;
    return;
  }

  if (gShell.PtrDevCount != 0) {
    //
    // Sleep on the pointing devices' WaitForInput events instead of a blind
    // stall: the pump wakes the moment any device has a sample pending. This
    // matters most for absolute devices (the driver keeps only the newest
    // sample, so a fast click's press can be overwritten by its release
    // between two polls), but every pointing device benefits. The periodic
    // TickEvent bounds the wait (and serves keyboard/timers on the usual
    // tick). Duplicate events (one handle exposing both pointer protocols)
    // would make WaitForEvent fail with INVALID_PARAMETER, so filter them.
    //
    EFI_EVENT  F[SHELL_MAX_PTR_DEVS + 1];
    UINTN      N;
    UINTN      i;
    UINTN      j;
    BOOLEAN    Dup;
    UINTN      Idx;

    N = 0;
    for (i = 0; i < gShell.PtrDevCount; i++) {
      if (gShell.PtrDevs[i].Wait == NULL) {
        continue;
      }

      Dup = FALSE;
      for (j = 0; j < N; j++) {
        if (F[j] == gShell.PtrDevs[i].Wait) {
          Dup = TRUE;
          break;
        }
      }

      if (!Dup) {
        F[N++] = gShell.PtrDevs[i].Wait;
      }
    }

    if ((gShell.TickEvent != NULL) && (N < ARRAY_SIZE (F))) {
      F[N++] = gShell.TickEvent;
    }

    if ((N > 0) && !EFI_ERROR (gBS->WaitForEvent (N, F, &Idx))) {
      return;
    }

    gBS->Stall (PACE_FAST_MS * 1000);
    return;
  }

  if (*IdleRun < PACE_FAST_RUNS) {
    (*IdleRun)++;
    gBS->Stall (PACE_FAST_MS * 1000);
    return;
  }

  gBS->Stall (SHELL_TICK_MS * 1000);
}

/// Wall-clock milliseconds since boot (same clock that drives gShell.Tick).
/// For wait loops that must pace themselves without trusting stall counts.
UINT64
ShellNowMs (
  VOID
  )
{
  return ElapsedMs ();
}

// ---------------------------------------------------------------------------
// GOP setup: prefer 1024x768, accept anything >= 800x600, else keep current
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
GopFormatOk (
  EFI_GRAPHICS_PIXEL_FORMAT  Fmt
  )
{
  // EmulatorPkg GOP reports PixelBltOnly (frame buffer lives on the host side;
  // EmuGopDxe/GopScreen.c). We never map the frame buffer directly: the
  // compositor renders into gShell.Screen and presents with
  // Gop->Blt (EfiBltBufferToVideo), so BltOnly is fully supported.
  return (Fmt == PixelBlueGreenRedReserved8BitPerColor) ||
         (Fmt == PixelRedGreenBlueReserved8BitPerColor) ||
         (Fmt == PixelBltOnly);
}

STATIC
EFI_STATUS
GopSetup (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       N, Best, BestScore;
  UINTN       Cnt;

  Status = gBS->LocateProtocol (
                  &gEfiGraphicsOutputProtocolGuid,
                  NULL,
                  (VOID **)&gShell.Gop
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // remember which handle carries GOP (for the SimplePointer lookup later)
  Cnt = 1;
  Status = gBS->LocateHandle (
                  ByProtocol,
                  &gEfiGraphicsOutputProtocolGuid,
                  NULL,
                  &Cnt,
                  &mGopHandle
                  );
  if (EFI_ERROR (Status) || (Cnt < 1)) {
    mGopHandle = NULL;
  }

  mOrigGopMode = gShell.Gop->Mode->Mode;
  Best         = mOrigGopMode;
  BestScore    = 0;

  for (N = 0; N < gShell.Gop->Mode->MaxMode; N++) {
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info;
    UINTN                                 Size;
    UINT32                                Score;

    Info   = NULL;
    Size   = 0;
    Status = gShell.Gop->QueryMode (gShell.Gop, (UINT32)N, &Size, &Info);
    if (EFI_ERROR (Status) || (Info == NULL)) {
      continue;
    }

    if (GopFormatOk (Info->PixelFormat)) {
      Score = Info->HorizontalResolution * 2 + Info->VerticalResolution;
      if ((Info->HorizontalResolution >= 800) && (Info->VerticalResolution >= 600)) {
        Score += 1u << 20;
        if ((Info->HorizontalResolution == 1024) && (Info->VerticalResolution == 768)) {
          Score += 1u << 22;
        }
      }

      if (Score > BestScore) {
        BestScore = Score;
        Best      = N;
      }
    }

    gBS->FreePool (Info);
  }

  if (Best != (UINTN)mOrigGopMode) {
    Status = gShell.Gop->SetMode (gShell.Gop, (UINT32)Best);
    if (EFI_ERROR (Status)) {
      Best = (UINTN)mOrigGopMode;
    }
  }

  if (GopFormatOk (gShell.Gop->Mode->Info->PixelFormat)) {
    gShell.GopMode = gShell.Gop->Mode->Mode;
    gShell.ScreenW = gShell.Gop->Mode->Info->HorizontalResolution;
    gShell.ScreenH = gShell.Gop->Mode->Info->VerticalResolution;
    return EFI_SUCCESS;
  }

  return EFI_UNSUPPORTED;
}

// ---------------------------------------------------------------------------
// Event queue + dispatch
// ---------------------------------------------------------------------------

VOID
ShellQueueEvent (
  IN SHELL_WINDOW    *Win,
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32  Tail;
  UINT32  I;

  if (Ev->Type == WM_PAINT) {
    if (Win->PaintPending) {
      return;
    }

    Win->PaintPending = TRUE;
  }

  if (Ev->Type == WM_TIMER) {
    for (I = 0; I < Win->QCount; I++) {
      UINT32  q = (Win->QHead + I) % SHELL_EVENT_Q;
      if ((Win->Queue[q].Type == WM_TIMER) && (Win->Queue[q].TimerId == Ev->TimerId)) {
        return;
      }
    }
  }

  if ((Ev->Type == WM_MOUSE_MOVE) && (Win->QCount > 0)) {
    Tail = (Win->QHead + Win->QCount - 1) % SHELL_EVENT_Q;
    if (Win->Queue[Tail].Type == WM_MOUSE_MOVE) {
      Win->Queue[Tail].X       = Ev->X;
      Win->Queue[Tail].Y       = Ev->Y;
      Win->Queue[Tail].Buttons = Ev->Buttons;
      return;
    }
  }

  if (Win->QCount >= SHELL_EVENT_Q) {
    //
    // Queue overflow: drop the new low-priority event, otherwise make room
    // by discarding the oldest queued event.
    //
    if ((Ev->Type == WM_MOUSE_MOVE) || (Ev->Type == WM_PAINT)) {
      return;
    }

    if (Win->Queue[Win->QHead].Type == WM_PAINT) {
      Win->PaintPending = FALSE;
    }

    Win->QHead = (Win->QHead + 1) % SHELL_EVENT_Q;
    Win->QCount--;
  }

  Tail = (Win->QHead + Win->QCount) % SHELL_EVENT_Q;
  Win->Queue[Tail] = *Ev;
  Win->Queue[Tail].Window = Win;
  Win->QCount++;
}

VOID
ShellDispatchEvent (
  IN SHELL_WINDOW    *Win,
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  Ev->Window = Win;

  if (Win->DlgProc != NULL) {
    Win->DlgProc (Win, Win->DlgCtx, Ev);
    return;
  }

  if ((Win->WndProc != NULL) && (gShell.PumpDepth < SHELL_MAX_PUMPS)) {
    Win->WndProc (Win, Win->Context, Ev);
    return;
  }

  ShellQueueEvent (Win, Ev);
}

// ---------------------------------------------------------------------------
// Launch frames
// ---------------------------------------------------------------------------

VOID
ShellPushFrame (
  IN UINTN  FrameId
  )
{
  if (gShell.FrameTop < SHELL_MAX_FRAMES) {
    gShell.FrameStack[gShell.FrameTop++] = FrameId;
  }
}

VOID
ShellPopFrame (
  VOID
  )
{
  UINTN           Id;
  LIST_ENTRY      *Link;
  LIST_ENTRY      *Next;
  SHELL_WINDOW    *W;

  if (gShell.FrameTop == 0) {
    return;
  }

  Id = gShell.FrameStack[--gShell.FrameTop];

  //
  // The app finished: any window it still owns is a zombie - remove it.
  //
  Link = gShell.Windows.ForwardLink;
  while (Link != &gShell.Windows) {
    Next = Link->ForwardLink;
    W    = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    if ((W != NULL) && (W->OwnerFrame == Id)) {
      ShellDestroyWindowInt (W);
    }

    Link = Next;
  }
}

UINTN
ShellCurFrame (
  VOID
  )
{
  return (gShell.FrameTop > 0) ? gShell.FrameStack[gShell.FrameTop - 1] : 0;
}

// ---------------------------------------------------------------------------
// Pointer input
// ---------------------------------------------------------------------------

//
// Cursor shape following the hit code under the pointer.
//
STATIC
CONST UI_CURSOR *
CursorForHit (
  IN INT32  Hit
  )
{
  if ((Hit >= HT_TASKBAR) || (Hit == HT_TITLEBAR)) {
    return &gCursorArrow;
  }

  if (((UINT32)Hit & (UINT32)~EDGE_MASK) == HT_EDGE) {
    UINT32  E = (UINT32)Hit & EDGE_MASK;

    if ((E & (EDGE_LEFT | EDGE_RIGHT)) != 0) {
      if ((E & (EDGE_TOP | EDGE_BOTTOM)) != 0) {
        if (((E == (EDGE_LEFT | EDGE_TOP)) || (E == (EDGE_RIGHT | EDGE_BOTTOM)))) {
          return &gCursorSizeNWSE;
        }

        return &gCursorSizeNESW;
      }

      return &gCursorSizeWE;
    }

    return &gCursorSizeNS;
  }

  switch (Hit) {
    case HT_TB_START:
    case HT_TB_APP:
    case HT_TB_CLOCK:
    case HT_SM_TILE:
    case HT_SM_POWER:
      return &gCursorHand;

    case HT_SM_SEARCH:
      return &gCursorIBeam;

    default:
      return &gCursorArrow;
  }
}

STATIC
VOID
UpdateHover (
  VOID
  )
{
  INT32         Hit = HT_NONE, Slot = -1;
  SHELL_WINDOW  *W;
  SHELL_WINDOW  *PrevHover;

  W = ShellWindowAt (gShell.PtrX, gShell.PtrY, &Hit, &Slot);

  if (gShell.DragWin != NULL) {
    W   = gShell.DragWin;
    Hit = HT_CLIENT;
  }

  PrevHover = gShell.HoverWin;

  if (W != gShell.HoverWin) {
    GOOD_EFI_UI_EVENT  Ev;

    if (gShell.HoverWin != NULL) {
      ZeroMem (&Ev, sizeof (Ev));
      Ev.Type    = WM_MOUSE_LEAVE;
      Ev.Buttons = gShell.Buttons;
      ShellScreenToClient (gShell.HoverWin, gShell.PtrX, gShell.PtrY, &Ev.X, &Ev.Y);
      ShellDispatchEvent (gShell.HoverWin, &Ev);
    }

    gShell.HoverWin = W;

    if (W != NULL) {
      ZeroMem (&Ev, sizeof (Ev));
      Ev.Type    = WM_MOUSE_ENTER;
      Ev.Buttons = gShell.Buttons;
      ShellScreenToClient (W, gShell.PtrX, gShell.PtrY, &Ev.X, &Ev.Y);
      ShellDispatchEvent (W, &Ev);
    }
  }

  {
    INT32  PrevHit  = gShell.HoverHit;
    INT32  PrevTB   = gShell.HoverTB;
    INT32  PrevTile = gShell.HoverTile;

    gShell.HoverHit  = Hit;
    gShell.HoverTB   = (Hit == HT_TB_APP) ? Slot : ((Hit == HT_TB_START) ? -2 : -1);
    gShell.HoverTile = (Hit == HT_SM_TILE) ? Slot : ((Hit == HT_SM_POWER) ? -2 : -1);

    //
    // Caption hot zones are painted from gShell.HoverWin / HoverHit: repaint
    // both sides of a hover transition (the old window may be gone already).
    //
    if ((PrevHover != NULL) && (PrevHover != W) &&
        (ShellWindowFind (PrevHover) == PrevHover))
    {
      ShellDirtyWindow (PrevHover);
    }

    if ((W != NULL) && ((W != PrevHover) || (Hit != PrevHit))) {
      ShellDirtyWindow (W);
    }

    // taskbar button hover lives in the cached strip
    if (gShell.HoverTB != PrevTB) {
      ShellDirty (0, (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), gShell.ScreenW, SHELL_TASKBAR_H);
    }

    // start panel hover lives in the cached panel sprite
    if (gShell.StartMenuOpen && ((gShell.HoverTile != PrevTile) || (Hit != PrevHit))) {
      INT32   px, py;
      UINT32  pw, ph;

      if (ShellUiPanelRect (&px, &py, &pw, &ph)) {
        ShellDirty (px, py, pw, ph);
      }
    }

    gShell.Cursor = CursorForHit (Hit);
  }
}

STATIC
VOID
SendMove (
  VOID
  )
{
  SHELL_WINDOW    *W = gShell.HoverWin;
  GOOD_EFI_UI_EVENT  Ev;

  if (W == NULL) {
    return;
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type    = WM_MOUSE_MOVE;
  Ev.Buttons = gShell.Buttons;
  ShellScreenToClient (W, gShell.PtrX, gShell.PtrY, &Ev.X, &Ev.Y);
  ShellDispatchEvent (W, &Ev);
}

STATIC
VOID
SendWheel (
  IN INT32  Delta
  )
{
  SHELL_WINDOW    *W;
  GOOD_EFI_UI_EVENT  Ev;

  //
  // While the start panel is open the wheel belongs to it, not to whatever
  // window happens to sit behind.
  //
  if (gShell.StartMenuOpen && (gShell.Modal == NULL)) {
    ShellUiSmWheel (Delta);
    return;
  }

  W = gShell.Modal;
  if (W == NULL) {
    W = gShell.HoverWin;
  }

  if (W == NULL) {
    return;
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type    = WM_MOUSE_WHEEL;
  Ev.Buttons = gShell.Buttons;
  Ev.Wheel   = Delta;
  ShellScreenToClient (W, gShell.PtrX, gShell.PtrY, &Ev.X, &Ev.Y);
  ShellDispatchEvent (W, &Ev);
}

STATIC
VOID
ApplyDrag (
  VOID
  )
{
  SHELL_WINDOW  *W = gShell.DragWin;
  INT32         nx, ny;
  UINT32        nw, nh;

  if (W == NULL) {
    return;
  }

  if (gShell.DragMode == DRAG_MOVE) {
    if (W->State == WIN_STATE_MAXIMIZED) {
      //
      // Dragging a maximized title restores it, centred under the cursor.
      //
      W->State = WIN_STATE_NORMAL;
      nx = gShell.PtrX - (INT32)(gShell.DragNW / 2);
      ny = gShell.PtrY - SHELL_TITLEBAR_H / 2;
      if (nx < 0) {
        nx = 0;
      }

      if (ny < 0) {
        ny = 0;
      }

      ShellApplyGeometry (W, nx, ny, gShell.DragNW, gShell.DragNH);
    } else {
      ShellApplyGeometry (
        W,
        gShell.PtrX - gShell.DragOffX,
        gShell.PtrY - gShell.DragOffY,
        W->W,
        W->H
        );
    }
  } else if (gShell.DragMode == DRAG_SIZE) {
    INT32  dx = gShell.PtrX - gShell.DragStartX;
    INT32  dy = gShell.PtrY - gShell.DragStartY;

    nx = gShell.DragNX;
    ny = gShell.DragNY;
    nw = gShell.DragNW;
    nh = gShell.DragNH;

    if (gShell.DragEdges & EDGE_LEFT) {
      if ((INT32)nw - dx >= 160) {
        nx += dx;
        nw -= dx;
      }
    }

    if (gShell.DragEdges & EDGE_RIGHT) {
      if ((INT32)nw + dx >= 160) {
        nw += dx;
      }
    }

    if (gShell.DragEdges & EDGE_TOP) {
      if ((INT32)nh - dy >= 60 + (INT32)SHELL_TITLEBAR_H) {
        ny += dy;
        nh -= dy;
      }
    }

    if (gShell.DragEdges & EDGE_BOTTOM) {
      if ((INT32)nh + dy >= 60 + (INT32)SHELL_TITLEBAR_H) {
        nh += dy;
      }
    }

    ShellApplyGeometry (W, nx, ny, nw, nh);
  }
}

STATIC
VOID
PointerDown (
  VOID
  )
{
  INT32           Hit = HT_NONE, Slot = -1;
  SHELL_WINDOW    *W;
  GOOD_EFI_UI_EVENT  Ev;

  W = ShellWindowAt (gShell.PtrX, gShell.PtrY, &Hit, &Slot);

  {
    STATIC UINTN  N = 0;

    N++;
    if (N <= 60) {
      CHAR8  Dbg[96];

      AsciiSPrint (
        Dbg, sizeof (Dbg), "PD %d,%d hit=%d slot=%d sm=%d\n",
        gShell.PtrX, gShell.PtrY, Hit, Slot, gShell.StartMenuOpen ? 1 : 0
        );
      DiagAscii (Dbg);
    }
  }

  //
  // A modal dialog grabs every click outside itself.
  //
  if ((gShell.Modal != NULL) && (W != gShell.Modal)) {
    if (gShell.StartMenuOpen) {
      ShellStartMenu (FALSE);
    }

    return;
  }

  //
  // Shell chrome (start panel, taskbar) owns its area; it reacts on press.
  //
  if ((Hit >= HT_TASKBAR) && (Hit <= HT_SM_POWER)) {
    if (!ShellUiMouseDown (gShell.PtrX, gShell.PtrY, Hit, Slot) &&
        gShell.StartMenuOpen)
    {
      ShellStartMenu (FALSE);                // click in the scrim closes it
    }

    return;
  }

  if (W == NULL) {
    if (gShell.StartMenuOpen) {
      ShellStartMenu (FALSE);
    }

    ShellActivate (NULL);
    return;
  }

  //
  // Clicking a window pulls the focus to it, so the Start menu steps aside.
  //
  if (gShell.StartMenuOpen) {
    ShellStartMenu (FALSE);
  }

  ShellActivate (W);
  ShellWindowRaise (W);

  if (Hit == HT_TITLEBAR) {
    gShell.DragWin    = W;
    gShell.DragMode   = DRAG_MOVE;
    gShell.DragOffX   = gShell.PtrX - W->X;
    gShell.DragOffY   = gShell.PtrY - W->Y;
    gShell.DragStartX = gShell.PtrX;
    gShell.DragStartY = gShell.PtrY;
    if (W->State == WIN_STATE_MAXIMIZED) {
      gShell.DragNW = W->NormW;
      gShell.DragNH = W->NormH;
    }

    return;
  }

  if (((UINT32)Hit & (UINT32)~EDGE_MASK) == HT_EDGE) {
    if (!(W->Style & GOOD_EFI_WS_RESIZABLE) || (W->State != WIN_STATE_NORMAL)) {
      return;
    }

    gShell.DragWin    = W;
    gShell.DragMode   = DRAG_SIZE;
    gShell.DragEdges  = (UINT32)Hit & EDGE_MASK;
    gShell.DragStartX = gShell.PtrX;
    gShell.DragStartY = gShell.PtrY;
    gShell.DragNX     = W->X;
    gShell.DragNY     = W->Y;
    gShell.DragNW     = W->W;
    gShell.DragNH     = W->H;
    return;
  }

  if ((Hit == HT_MINIMIZE) || (Hit == HT_MAXIMIZE) || (Hit == HT_CLOSE)) {
    return;                                  // handled on button up
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type    = WM_MOUSE_DOWN;
  Ev.Buttons = gShell.Buttons;
  ShellScreenToClient (W, gShell.PtrX, gShell.PtrY, &Ev.X, &Ev.Y);
  ShellDispatchEvent (W, &Ev);
}

STATIC
VOID
PointerUp (
  VOID
  )
{
  INT32           Hit = HT_NONE, Slot = -1;
  SHELL_WINDOW    *W;
  GOOD_EFI_UI_EVENT  Ev;
  UINT32          Now = gShell.Tick * SHELL_TICK_MS;

  if (gShell.DragWin != NULL) {
    gShell.DragWin  = NULL;
    gShell.DragMode = DRAG_NONE;
    UpdateHover ();
    return;
  }

  W = ShellWindowAt (gShell.PtrX, gShell.PtrY, &Hit, &Slot);

  {
    STATIC UINTN  N = 0;

    N++;
    if (N <= 60) {
      CHAR8  Dbg[96];

      AsciiSPrint (
        Dbg, sizeof (Dbg), "PU %d,%d hit=%d slot=%d sm=%d\n",
        gShell.PtrX, gShell.PtrY, Hit, Slot, gShell.StartMenuOpen ? 1 : 0
        );
      DiagAscii (Dbg);
    }
  }

  if ((Hit != HT_NONE) && (Hit != HT_CLIENT)) {
    if (ShellUiMouseUp (gShell.PtrX, gShell.PtrY, Hit, Slot)) {
      return;
    }
  }

  if (W == NULL) {
    return;
  }

  if ((gShell.Modal != NULL) && (W != gShell.Modal)) {
    return;
  }

  // titlebar buttons (only when released over the same spot they grabbed)
  switch (Hit) {
    case HT_MINIMIZE:
      gShell.Proto.ShowWindow (&gShell.Proto, W, GOOD_EFI_SW_MINIMIZE);
      return;
    case HT_MAXIMIZE:
      gShell.Proto.ShowWindow (
        &gShell.Proto,
        W,
        (W->State == WIN_STATE_MAXIMIZED) ? GOOD_EFI_SW_RESTORE : GOOD_EFI_SW_MAXIMIZE
        );
      return;
    case HT_CLOSE:
      ShellCloseRequest (W);
      return;
    default:
      break;
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type    = WM_MOUSE_UP;
  Ev.Buttons = gShell.Buttons;
  ShellScreenToClient (W, gShell.PtrX, gShell.PtrY, &Ev.X, &Ev.Y);
  ShellDispatchEvent (W, &Ev);

  // double click: left, same window, small movement, < 500 ms
  if ((gShell.LastUpTick != 0) &&
      (gShell.LastUpWin == W) &&
      ((Now - gShell.LastUpTick) < SHELL_DBLCLICK_MS) &&
      ((gShell.PtrX - gShell.LastUpX) < 6) && ((gShell.PtrX - gShell.LastUpX) > -6) &&
      ((gShell.PtrY - gShell.LastUpY) < 6) && ((gShell.PtrY - gShell.LastUpY) > -6))
  {
    Ev.Type = WM_MOUSE_DBLCLICK;
    ShellDispatchEvent (W, &Ev);
    gShell.LastUpTick = 0;               // triple click = no second double
  } else {
    gShell.LastUpTick = Now;
    gShell.LastUpX    = gShell.PtrX;
    gShell.LastUpY    = gShell.PtrY;
    gShell.LastUpWin  = W;
  }
}

/**
  Pointer input: EVERY pointing device on the platform is polled on every
  pump and merged into one cursor. Absolute devices (QEMU virtio tablet via
  VirtioInputDxe) report exact screen coordinates, buttons arriving as
  TouchActive (left) / AltActive (right); relative devices (UsbMouseDxe, the
  EmulatorPkg GOP window) contribute deltas in their mode's resolution
  units. An absolute sample places the cursor and relative deltas then
  shift it; the button level is the OR across devices, so pressing either
  mouse presses the button. ConSplitter always publishes a virtual aggregate
  SimplePointer/AbsolutePointer handle that never receives events on
  platforms like QEMU/OVMF; enumeration prefers instances with a real
  device path and keeps the aggregate only when nothing real exists.
**/
typedef struct {
  INT64     RelX, RelY, RelZ;    // merged pixel/wheel deltas (relative)
  INT32     AbsX, AbsY;          // newest absolute sample
  BOOLEAN   AbsHit;              // an absolute sample arrived this cycle
  BOOLEAN   Moved;               // any device reported state this cycle
  BOOLEAN   SawDownL, SawDownR;  // a device pressed since the last cycle
  BOOLEAN   SawUpL, SawUpR;      // a device released since the last cycle
} PTR_MERGE;

STATIC
VOID
ReadPointerAbsOne (
  IN OUT SHELL_PTR_DEV  *D,
  IN OUT PTR_MERGE      *M
  )
{
  EFI_ABSOLUTE_POINTER_STATE  As;
  EFI_ABSOLUTE_POINTER_MODE   *Md;
  UINT64                      MinX, MaxX, MinY, MaxY, V;
  INT32                       NewX, NewY;
  BOOLEAN                     LvlL, LvlR;

  Md = D->Prot.Abs->Mode;
  if ((Md == NULL) || (D->Prot.Abs->GetState == NULL)) {
    return;
  }

  MinX = Md->AbsoluteMinX;
  MaxX = Md->AbsoluteMaxX;
  MinY = Md->AbsoluteMinY;
  MaxY = Md->AbsoluteMaxY;

  NewX = gShell.PtrX;
  NewY = gShell.PtrY;

  while (!EFI_ERROR (D->Prot.Abs->GetState (D->Prot.Abs, &As))) {
    M->Moved = TRUE;

    if (MaxX > MinX) {
      V = As.CurrentX;
      if (V < MinX) {
        V = MinX;
      }

      if (V > MaxX) {
        V = MaxX;
      }

      NewX = (INT32)(((V - MinX) * (UINT64)(gShell.ScreenW - 1)) / (MaxX - MinX + 1));
    }

    if (MaxY > MinY) {
      V = As.CurrentY;
      if (V < MinY) {
        V = MinY;
      }

      if (V > MaxY) {
        V = MaxY;
      }

      NewY = (INT32)(((V - MinY) * (UINT64)(gShell.ScreenH - 1)) / (MaxY - MinY + 1));
    }

    LvlL = (As.ActiveButtons & EFI_ABSP_TouchActive) != 0;
    LvlR = (As.ActiveButtons & EFI_ABS_AltActive) != 0;

    //
    // The device's own previous level is the transition basis: with several
    // mice the merged level alone cannot say which one changed.
    //
    if (LvlL && !D->PrevL) {
      M->SawDownL = TRUE;
    }

    if (!LvlL && D->PrevL) {
      M->SawUpL = TRUE;
    }

    if (LvlR && !D->PrevR) {
      M->SawDownR = TRUE;
    }

    if (!LvlR && D->PrevR) {
      M->SawUpR = TRUE;
    }

    D->PrevL = LvlL;
    D->PrevR = LvlR;
  }

  if (M->Moved) {
    M->AbsX   = NewX;
    M->AbsY   = NewY;
    M->AbsHit = TRUE;
  }
}

STATIC
VOID
ReadPointerRelOne (
  IN OUT SHELL_PTR_DEV  *D,
  IN OUT PTR_MERGE      *M
  )
{
  EFI_SIMPLE_POINTER_STATE  St;
  EFI_STATUS                Status;
  BOOLEAN                   LvlL, LvlR;
  INT64                     AccX, AccY, AccZ;
  UINT64                    ResX, ResY, ResZ;
  INT64                     WholeX, WholeY;

  AccX  = 0;
  AccY  = 0;
  AccZ  = 0;

  for ( ; ; ) {
    Status = D->Prot.Rel->GetState (D->Prot.Rel, &St);
    if (EFI_ERROR (Status)) {
      break;
    }

    AccX += St.RelativeMovementX;
    AccY += St.RelativeMovementY;
    AccZ += St.RelativeMovementZ;

    LvlL = St.LeftButton ? TRUE : FALSE;
    LvlR = St.RightButton ? TRUE : FALSE;

    if (LvlL && !D->PrevL) {
      M->SawDownL = TRUE;
    }

    if (!LvlL && D->PrevL) {
      M->SawUpL = TRUE;
    }

    if (LvlR && !D->PrevR) {
      M->SawDownR = TRUE;
    }

    if (!LvlR && D->PrevR) {
      M->SawUpR = TRUE;
    }

    D->PrevL = LvlL;
    D->PrevR = LvlR;
    M->Moved = TRUE;
  }

  //
  // RelativeMovementX/Y are expressed in the pointer's EFI_SIMPLE_POINTER_MODE
  // resolution units, NOT screen pixels. When the platform routes the device
  // through ConSplitter (gST->ConIn), its aggregated mode reports
  // ResolutionX/Y = 0x10000 and every device delta is rescaled into that
  // scale (raw * AggregateResolution / DeviceResolution), so a raw delta can
  // be many times larger than a pixel. Divide by the device resolution to
  // recover true on-screen movement; a bare device reporting ResolutionX == 1
  // passes straight through. The per-device fractional carry keeps slow
  // sub-unit moves from being lost to truncation.
  //
  ResX = 1;
  ResY = 1;
  ResZ = 1;
  if ((D->Prot.Rel->Mode != NULL) && (D->Prot.Rel->Mode->ResolutionX != 0)) {
    ResX = D->Prot.Rel->Mode->ResolutionX;
  }

  if ((D->Prot.Rel->Mode != NULL) && (D->Prot.Rel->Mode->ResolutionY != 0)) {
    ResY = D->Prot.Rel->Mode->ResolutionY;
  }

  if ((D->Prot.Rel->Mode != NULL) && (D->Prot.Rel->Mode->ResolutionZ != 0)) {
    ResZ = D->Prot.Rel->Mode->ResolutionZ;
  }

  D->FracX += AccX;
  D->FracY += AccY;
  WholeX = D->FracX / (INT64)ResX;
  WholeY = D->FracY / (INT64)ResY;
  D->FracX -= WholeX * (INT64)ResX;
  D->FracY -= WholeY * (INT64)ResY;

  M->RelX += WholeX;
  M->RelY += WholeY;
  M->RelZ += AccZ / (INT64)ResZ;
}

STATIC
BOOLEAN
ReadPointer (
  VOID
  )
{
  PTR_MERGE       M;
  BOOLEAN         FinalL, FinalR;
  BOOLEAN         RepL, RepR;
  BOOLEAN         DownEdge, UpEdge;
  UINT32          NewBtns;
  UINT32          i;
  STATIC BOOLEAN  PendUpL = FALSE, PendUpR = FALSE;
  STATIC BOOLEAN  PendDownL = FALSE, PendDownR = FALSE;

  if (gShell.PtrDevCount == 0) {
    return FALSE;
  }

  ZeroMem (&M, sizeof (M));
  M.AbsX = gShell.PtrX;
  M.AbsY = gShell.PtrY;

  for (i = 0; i < gShell.PtrDevCount; i++) {
    if (gShell.PtrDevs[i].IsAbs) {
      ReadPointerAbsOne (&gShell.PtrDevs[i], &M);
    } else {
      ReadPointerRelOne (&gShell.PtrDevs[i], &M);
    }
  }

  // merged raw button level: the button is down while any device holds it
  FinalL = FALSE;
  FinalR = FALSE;
  for (i = 0; i < gShell.PtrDevCount; i++) {
    if (gShell.PtrDevs[i].PrevL) {
      FinalL = TRUE;
    }

    if (gShell.PtrDevs[i].PrevR) {
      FinalR = TRUE;
    }
  }

  if (!M.Moved && !(PendUpL || PendUpR || PendDownL || PendDownR)) {
    return FALSE;
  }

  if (M.Moved) {
    STATIC UINTN  DbgEv = 0;

    DbgEv++;
    if (DbgEv <= 24) {
      CHAR8  Dbg[96];

      AsciiSPrint (
        Dbg, sizeof (Dbg), "PTR ev#%u dx=%Ld dy=%Ld dz=%Ld L=%d R=%d\n",
        (UINT32)DbgEv, M.RelX, M.RelY, M.RelZ, (INTN)FinalL, (INTN)FinalR
        );
      DiagAscii (Dbg);
    }
  }

  // Deliver at most one level change per button per cycle so the caller's
  // edge detector sees press and release as separate events, in order.
  //  - a release deferred from the previous cycle goes out first;
  //  - a press seen mid-drain reports down now, its release is deferred;
  //  - a full click while the button was already reported down: release, then
  //    the new press next cycle.
  if (PendUpL) {
    RepL = FALSE;
    PendUpL = FALSE;
    if (M.SawDownL) {
      PendDownL = TRUE;
    }
  } else if (PendDownL) {
    RepL = TRUE;
    PendDownL = FALSE;
    if (!FinalL) {
      PendUpL = TRUE;
    }
  } else if (!(gShell.Buttons & GOOD_EFI_MB_LEFT)) {
    RepL = M.SawDownL;
    if (RepL && M.SawUpL && !FinalL) {
      PendUpL = TRUE;
    }
  } else if (M.SawUpL && FinalL) {
    RepL = FALSE;
    PendDownL = TRUE;
  } else {
    RepL = FinalL;
  }

  if (PendUpR) {
    RepR = FALSE;
    PendUpR = FALSE;
    if (M.SawDownR) {
      PendDownR = TRUE;
    }
  } else if (PendDownR) {
    RepR = TRUE;
    PendDownR = FALSE;
    if (!FinalR) {
      PendUpR = TRUE;
    }
  } else if (!(gShell.Buttons & GOOD_EFI_MB_RIGHT)) {
    RepR = M.SawDownR;
    if (RepR && M.SawUpR && !FinalR) {
      PendUpR = TRUE;
    }
  } else if (M.SawUpR && FinalR) {
    RepR = FALSE;
    PendDownR = TRUE;
  } else {
    RepR = FinalR;
  }

  NewBtns = 0;
  if (RepL) {
    NewBtns |= GOOD_EFI_MB_LEFT;
  }

  if (RepR) {
    NewBtns |= GOOD_EFI_MB_RIGHT;
  }

  // absolute sample places the cursor, relative deltas move it; both apply
  // when devices move within the same poll interval
  if (M.AbsHit) {
    gShell.PtrX = M.AbsX;
    gShell.PtrY = M.AbsY;
  }

  gShell.PtrX += (INT32)M.RelX;
  gShell.PtrY += (INT32)M.RelY;

  if (gShell.PtrX < 0) {
    gShell.PtrX = 0;
  }

  if (gShell.PtrY < 0) {
    gShell.PtrY = 0;
  }

  if (gShell.PtrX > (INT32)gShell.ScreenW - 1) {
    gShell.PtrX = (INT32)gShell.ScreenW - 1;
  }

  if (gShell.PtrY > (INT32)gShell.ScreenH - 1) {
    gShell.PtrY = (INT32)gShell.ScreenH - 1;
  }

  DownEdge = (NewBtns & ~gShell.Buttons) != 0;
  UpEdge   = (gShell.Buttons & ~NewBtns) != 0;
  gShell.Buttons = NewBtns;

  UpdateHover ();

  if (gShell.DragMode != DRAG_NONE) {
    ApplyDrag ();
  } else {
    SendMove ();
  }

  if (M.RelZ != 0) {
    SendWheel ((INT32)M.RelZ);
  }

  if (DownEdge) {
    PointerDown ();
  }

  if (UpEdge) {
    PointerUp ();
  }

  return TRUE;
}

// ---------------------------------------------------------------------------
// Pointing device registration helpers (used by UefiMain's enumeration)
// ---------------------------------------------------------------------------

STATIC
VOID
PtrDevPathDiag (
  IN EFI_HANDLE  Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Dp;
  CHAR16                    *Txt;
  CHAR8                     Line[176];

  Dp = NULL;
  if (!EFI_ERROR (gBS->HandleProtocol (
                         Handle,
                         &gEfiDevicePathProtocolGuid,
                         (VOID **)&Dp
                         )) && (Dp != NULL))
  {
    Txt = ConvertDevicePathToText (Dp, TRUE, FALSE);
    if (Txt != NULL) {
      UnicodeStrToAsciiStrS (Txt, Line, sizeof (Line));
      DiagAscii (Line);
      DiagAscii ("\n");
    }
  }
}

STATIC
VOID
AddPtrDevRel (
  IN EFI_SIMPLE_POINTER_PROTOCOL  *Rel,
  IN EFI_HANDLE                   Handle
  )
{
  SHELL_PTR_DEV  *D;
  UINT32         i;
  CHAR8          Line[128];

  if ((Rel == NULL) || (Rel->GetState == NULL) ||
      (gShell.PtrDevCount >= SHELL_MAX_PTR_DEVS))
  {
    return;
  }

  for (i = 0; i < gShell.PtrDevCount; i++) {
    if (!gShell.PtrDevs[i].IsAbs &&
        ((VOID *)gShell.PtrDevs[i].Prot.Rel == (VOID *)Rel))
    {
      return;
    }
  }

  D = &gShell.PtrDevs[gShell.PtrDevCount];
  D->IsAbs = FALSE;
  D->Prot.Rel = Rel;
  D->Wait  = Rel->WaitForInput;
  //
  // Never seed the button level from Mode: drivers may publish a pressed
  // snapshot at boot (UsbMouseDxe reports LeftButton/RightButton = 1 on
  // QEMU), which seeds a phantom held button, swallows the first real
  // press edge and leaves the merged level stuck down. The first sampled
  // state defines the level.
  //
  D->PrevL = FALSE;
  D->PrevR = FALSE;
  D->FracX = 0;
  D->FracY = 0;
  gShell.PtrDevCount++;

  AsciiSPrint (
    Line, sizeof (Line), "PTR rel%u res=%Lu,%Lu,%Lu\n",
    gShell.PtrDevCount,
    (Rel->Mode != NULL) ? (UINT64)Rel->Mode->ResolutionX : (UINT64)0,
    (Rel->Mode != NULL) ? (UINT64)Rel->Mode->ResolutionY : (UINT64)0,
    (Rel->Mode != NULL) ? (UINT64)Rel->Mode->ResolutionZ : (UINT64)0
    );
  DiagAscii (Line);
  PtrDevPathDiag (Handle);
}

STATIC
VOID
AddPtrDevAbs (
  IN EFI_ABSOLUTE_POINTER_PROTOCOL  *Abs,
  IN EFI_HANDLE                     Handle
  )
{
  SHELL_PTR_DEV              *D;
  UINT32                     i;
  EFI_ABSOLUTE_POINTER_MODE  *Md;
  CHAR8                      Line[160];

  if ((Abs == NULL) || (Abs->GetState == NULL) ||
      (gShell.PtrDevCount >= SHELL_MAX_PTR_DEVS))
  {
    return;
  }

  for (i = 0; i < gShell.PtrDevCount; i++) {
    if (gShell.PtrDevs[i].IsAbs &&
        ((VOID *)gShell.PtrDevs[i].Prot.Abs == (VOID *)Abs))
    {
      return;
    }
  }

  D = &gShell.PtrDevs[gShell.PtrDevCount];
  D->IsAbs = TRUE;
  D->Prot.Abs = Abs;
  D->Wait  = Abs->WaitForInput;
  D->PrevL = FALSE;
  D->PrevR = FALSE;
  D->FracX = 0;
  D->FracY = 0;
  gShell.PtrDevCount++;

  Md = Abs->Mode;
  if (Md != NULL) {
    AsciiSPrint (
      Line, sizeof (Line), "PTR abs%u x=%Lu..%Lu y=%Lu..%Lu\n",
      gShell.PtrDevCount,
      Md->AbsoluteMinX, Md->AbsoluteMaxX, Md->AbsoluteMinY, Md->AbsoluteMaxY
      );
  } else {
    AsciiSPrint (Line, sizeof (Line), "PTR abs%u mode null\n", gShell.PtrDevCount);
  }

  DiagAscii (Line);
  PtrDevPathDiag (Handle);
}


// ---------------------------------------------------------------------------
// Keyboard input
// ---------------------------------------------------------------------------

STATIC
UINT32
MapShiftState (
  UINT32  EfiState
  )
{
  UINT32  S = 0;

  if ((EfiState & EFI_RIGHT_SHIFT_PRESSED) != 0)   {
    S |= GOOD_EFI_KS_SHIFT_R;
  }

  if ((EfiState & EFI_LEFT_SHIFT_PRESSED) != 0)    {
    S |= GOOD_EFI_KS_SHIFT_L;
  }

  if ((EfiState & EFI_RIGHT_CONTROL_PRESSED) != 0) {
    S |= GOOD_EFI_KS_CTRL_R;
  }

  if ((EfiState & EFI_LEFT_CONTROL_PRESSED) != 0)  {
    S |= GOOD_EFI_KS_CTRL_L;
  }

  if ((EfiState & EFI_RIGHT_ALT_PRESSED) != 0)     {
    S |= GOOD_EFI_KS_ALT_R;
  }

  if ((EfiState & EFI_LEFT_ALT_PRESSED) != 0)      {
    S |= GOOD_EFI_KS_ALT_L;
  }

  if ((EfiState & EFI_LEFT_LOGO_PRESSED) != 0)     {
    S |= GOOD_EFI_KS_LOGO;
  }

  if ((EfiState & EFI_RIGHT_LOGO_PRESSED) != 0)    {
    S |= GOOD_EFI_KS_LOGO;
  }

  return S;
}

STATIC
VOID
AltTab (
  VOID
  )
{
  LIST_ENTRY      *Link;
  SHELL_WINDOW    *W;
  SHELL_WINDOW    *Pick    = NULL;
  BOOLEAN         FoundFocus = FALSE;

  // top -> bottom, take the first visible window below the focused one
  for (Link = gShell.Windows.BackLink; Link != &gShell.Windows; Link = Link->BackLink) {
    W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    if ((W == NULL) || !W->Visible || (W->State == WIN_STATE_MINIMIZED) || W->DlgModal) {
      continue;
    }

    if (W == gShell.Focus) {
      FoundFocus = TRUE;
      continue;
    }

    if (FoundFocus) {
      Pick = W;
      break;
    }
  }

  if (Pick == NULL) {
    // wrap around to the top-most eligible window
    for (Link = gShell.Windows.BackLink; Link != &gShell.Windows; Link = Link->BackLink) {
      W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
      if ((W != NULL) && W->Visible && (W->State != WIN_STATE_MINIMIZED) && !W->DlgModal && (W != gShell.Focus)) {
        Pick = W;
        break;
      }
    }
  }

  if (Pick != NULL) {
    ShellActivate (Pick);
    ShellWindowRaise (Pick);
  }
}

// ---------------------------------------------------------------------------
// Debug diagnostics: append ASCII lines to goodefidiag.txt on the first file
// system. Complements the DEBUG()/serial channel (see GoodEfiShellPkg.dsc):
// the file survives even when no stderr console is attached.
// ---------------------------------------------------------------------------

STATIC EFI_FILE_PROTOCOL  *mDiagRoot = NULL;
STATIC EFI_FILE_PROTOCOL  *mDiagFile = NULL;
STATIC UINT64             mDiagSize  = 0;

STATIC
BOOLEAN
DiagInit (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            I;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiSimpleFileSystemProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  for (I = 0; I < Count; I++) {
    Status = gBS->HandleProtocol (
                    Handles[I],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&Fs
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = Fs->OpenVolume (Fs, &mDiagRoot);
    if (EFI_ERROR (Status)) {
      continue;
    }

    // open (create if needed); writes start at 0 and overwrite last boot's
    Status          = mDiagRoot->Open (
                                 mDiagRoot,
                                 &mDiagFile,
                                 L"goodefidiag.txt",
                                 EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                                 0
                                 );
    gBS->FreePool (Handles);
    if (EFI_ERROR (Status)) {
      mDiagFile = NULL;
      return FALSE;
    }

    mDiagSize = 0;
    return TRUE;
  }

  gBS->FreePool (Handles);
  return FALSE;
}

STATIC
VOID
DiagAscii (
  IN CONST CHAR8  *Txt
  )
{
  UINTN  Len;

  if ((mDiagFile == NULL) && !DiagInit ()) {
    return;
  }

  Len = AsciiStrLen (Txt);
  if (EFI_ERROR (mDiagFile->SetPosition (mDiagFile, mDiagSize)) ||
      EFI_ERROR (mDiagFile->Write (mDiagFile, &Len, (VOID *)Txt)))
  {
    mDiagFile = NULL;                      // force re-init next time
    return;
  }

  mDiagSize += Len;
  mDiagFile->Flush (mDiagFile);
}

// ---------------------------------------------------------------------------
// Debug autorun: after the desktop comes up, launch every app listed in
// goodefiautorun.txt (first volume, one ASCII path per line, '#' starts a
// comment). Lets a single app be tested on every boot without driving the
// Start menu. Missing file = feature silently off; same debug family as
// goodefidiag.txt.
// ---------------------------------------------------------------------------

STATIC
VOID
ShellDebugAutoRun (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            I;
  UINTN                            N;
  UINTN                            Start;
  UINTN                            End;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  CHAR8                            Buf[512];
  CHAR16                           Name[64];

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiSimpleFileSystemProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    return;
  }

  for (I = 0; I < Count; I++) {
    Status = gBS->HandleProtocol (
                    Handles[I],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&Fs
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = Root->Open (
                    Root,
                    &File,
                    L"goodefiautorun.txt",
                    EFI_FILE_MODE_READ,
                    0
                    );
    Root->Close (Root);
    if (EFI_ERROR (Status)) {
      continue;
    }

    gBS->FreePool (Handles);
    Handles = NULL;

    N = sizeof (Buf) - 1;
    Status = File->Read (File, &N, Buf);
    File->Close (File);
    if (EFI_ERROR (Status)) {
      return;
    }

    Buf[N] = '\0';

    for (Start = 0; Buf[Start] != '\0'; Start = End + 1) {
      for (End = Start; (Buf[End] != '\0') && (Buf[End] != '\n'); End++) {
      }

      Name[0] = L'\0';
      {
        UINTN  W = 0;

        //
        // Skip stray CR/TAB outright and trim trailing blanks: writing at
        // the raw index left an uninitialized byte behind for CRLF files.
        //
        for (N = Start; (N < End) && (W < ARRAY_COUNT (Name) - 1); N++) {
          if ((Buf[N] == '\r') || (Buf[N] == '\t')) {
            continue;
          }

          Name[W++] = (CHAR16)(UINT8)Buf[N];
        }

        while ((W > 0) && (Name[W - 1] == L' ')) {
          W--;
        }

        Name[W] = L'\0';
      }

      if ((Name[0] != L'\0') && (Name[0] != L'#')) {
        DEBUG ((DEBUG_ERROR, "GES: autorun %s\n", Name));
        ShellQueueLaunch (NULL, Name);
      }

      if (Buf[End] == '\0') {
        break;
      }
    }

    return;
  }

  if (Handles != NULL) {
    gBS->FreePool (Handles);
  }
}

// ---------------------------------------------------------------------------
// Global hotkeys (WM_HOTKEY table, GoodEfiUiProtocol RegisterHotKey)
// ---------------------------------------------------------------------------

//
// Collapse left/right modifier bits into the composite GOOD_EFI_KS_SHIFT/CTRL/
// ALT/LOGO set: a hotkey is a chord, not a physical key combination.
//
STATIC
UINT32
NormalizeHotkeyShift (
  IN UINT32  S
  )
{
  UINT32  R = 0;

  if ((S & GOOD_EFI_KS_SHIFT) != 0) {
    R |= GOOD_EFI_KS_SHIFT;
  }

  if ((S & GOOD_EFI_KS_CTRL) != 0) {
    R |= GOOD_EFI_KS_CTRL;
  }

  if ((S & GOOD_EFI_KS_ALT) != 0) {
    R |= GOOD_EFI_KS_ALT;
  }

  if ((S & GOOD_EFI_KS_LOGO) != 0) {
    R |= GOOD_EFI_KS_LOGO;
  }

  return R;
}

STATIC
CHAR16
HotkeyUpper (
  IN CHAR16  C
  )
{
  if ((C >= L'a') && (C <= L'z')) {
    C = (CHAR16)(C - 32);
  }

  return C;
}

EFI_STATUS
ShellHotkeyRegister (
  IN  SHELL_WINDOW  *Win,
  IN  CHAR16        Char,
  IN  UINT32        Scan,
  IN  UINT32        ShiftMask,
  OUT UINT32        *HotkeyId
  )
{
  UINTN         I;
  UINTN         Free    = SHELL_MAX_HOTKEYS;
  UINT32        Mask;
  CHAR8         Dbg[96];

  if ((Win == NULL) || (Win->Signature != GOOD_EFI_SIG) || (HotkeyId == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // The chord must carry Ctrl or Alt: bare keys belong to the focused
  // window's text input and to the Start menu search box.
  //
  Mask = NormalizeHotkeyShift (ShiftMask);
  if (((Mask & (GOOD_EFI_KS_CTRL | GOOD_EFI_KS_ALT)) == 0) ||
      ((Char == 0) && (Scan == 0)))
  {
    return EFI_INVALID_PARAMETER;
  }

  Char = HotkeyUpper (Char);

  for (I = 0; I < SHELL_MAX_HOTKEYS; I++) {
    SHELL_HOTKEY  *Hk = &gShell.HotKeys[I];

    if (Hk->Used && (Hk->Win == Win) && (Hk->Char == Char) &&
        (Hk->Scan == Scan) && (Hk->ShiftMask == Mask))
    {
      *HotkeyId = Hk->Id;                   // already registered: same id
      return EFI_SUCCESS;
    }

    if (!Hk->Used && (Free == SHELL_MAX_HOTKEYS)) {
      Free = I;
    }
  }

  if (Free == SHELL_MAX_HOTKEYS) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (gShell.NextHotkeyId == 0) {
    gShell.NextHotkeyId = 1;                // id 0 is never handed out
  }

  gShell.HotKeys[Free].Used      = TRUE;
  gShell.HotKeys[Free].Id        = gShell.NextHotkeyId++;
  gShell.HotKeys[Free].Win       = Win;
  gShell.HotKeys[Free].Char      = Char;
  gShell.HotKeys[Free].Scan      = Scan;
  gShell.HotKeys[Free].ShiftMask = Mask;

  AsciiSPrint (Dbg, sizeof (Dbg), "hotkey REG id=%u c=%x scan=%x mask=%x\n", gShell.HotKeys[Free].Id, Char, Scan, Mask);
  DiagAscii (Dbg);

  *HotkeyId = gShell.HotKeys[Free].Id;
  return EFI_SUCCESS;
}

EFI_STATUS
ShellHotkeyUnregister (
  IN UINT32  HotkeyId
  )
{
  UINTN  I;

  for (I = 0; I < SHELL_MAX_HOTKEYS; I++) {
    if (gShell.HotKeys[I].Used && (gShell.HotKeys[I].Id == HotkeyId)) {
      gShell.HotKeys[I].Used = FALSE;
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

VOID
ShellHotkeysForgetWindow (
  IN SHELL_WINDOW  *Win
  )
{
  UINTN  I;

  for (I = 0; I < SHELL_MAX_HOTKEYS; I++) {
    if (gShell.HotKeys[I].Used && (gShell.HotKeys[I].Win == Win)) {
      gShell.HotKeys[I].Used = FALSE;
    }
  }
}

BOOLEAN
ShellHotkeyDispatch (
  IN UINT32  Char,
  IN UINT32  Scan,
  IN UINT32  Shift
  )
{
  UINTN   I;
  UINT32  Mask = NormalizeHotkeyShift (Shift);
  CHAR16  Up   = HotkeyUpper ((CHAR16)Char);

  for (I = 0; I < SHELL_MAX_HOTKEYS; I++) {
    SHELL_HOTKEY    *Hk = &gShell.HotKeys[I];
    GOOD_EFI_UI_EVENT  Ev;

    if (!Hk->Used) {
      continue;
    }

    if ((Hk->Win == NULL) || (Hk->Win->Signature != GOOD_EFI_SIG)) {
      CHAR8  Rd[80];
      AsciiSPrint (Rd, sizeof (Rd), "HK reap id=%u w=%p\n", Hk->Id, Hk->Win);
      DiagAscii (Rd);
      Hk->Used = FALSE;                     // owner died: reap the entry
      continue;
    }

    if (Hk->ShiftMask != Mask) {
      continue;                             // exact chord: no extra mods
    }

    if (Hk->Char != 0) {
      if (Hk->Char != Up) {
        continue;
      }
    } else if ((Hk->Scan != Scan) || (Char != 0)) {
      continue;                             // scan-only match, plain specials
    }

    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type       = WM_HOTKEY;
    Ev.Char       = Char;
    Ev.Scan       = Scan;
    Ev.ShiftState = Shift;
    Ev.Value      = Hk->Id;
    DiagAscii ("  hotkey HIT\n");
    ShellDispatchEvent (Hk->Win, &Ev);
    return TRUE;
  }

  if ((Char != 0) && (Shift != 0)) {
    CHAR8  Md[64];
    AsciiSPrint (Md, sizeof (Md), "HK miss u=%x m=%x\n", Up, Mask);
    DiagAscii (Md);
  }

  return FALSE;
}

VOID
ShellRouteKey (
  IN EFI_KEY_DATA  *Key
  )
{
  UINT32          Shift = MapShiftState (Key->KeyState.KeyShiftState);
  GOOD_EFI_UI_EVENT  Ev;
  CHAR8           Dbg[96];

  AsciiSPrint (Dbg, sizeof (Dbg), "K u=%x s=%x sh=%x\n", Key->Key.UnicodeChar, Key->Key.ScanCode, Shift);
  DiagAscii (Dbg);

  //
  // Ctrl+Alt+S -> save the screen to a BMP file on the first volume
  // (Screenshot.efi). Handled ahead of modals and the Start menu so any
  // surface can be captured. A physical Ctrl+S arrives as the control code
  // 0x13; EmulatorPkg maps Ctrl+[1-26] back onto [A-Z] for us.
  // Check "any Ctrl AND any Alt", not the combined mask: the composite
  // GOOD_EFI_KS_CTRL|GOOD_EFI_KS_ALT covers left+right of both, which a real
  // two-key press can never satisfy.
  //
  if (((Shift & GOOD_EFI_KS_CTRL) != 0) && ((Shift & GOOD_EFI_KS_ALT) != 0) &&
      ((Key->Key.UnicodeChar == L'S') || (Key->Key.UnicodeChar == L's') ||
       (Key->Key.UnicodeChar == 0x13)))
  {
    UINT64  Now = ElapsedMs ();

    if ((Now - mLastShotMs) >= 700) {            // swallow the key auto-repeat
      mLastShotMs = Now;
      DiagAscii ("  ctrl-alt-s -> launch Screenshot.efi\n");
      ShellQueueLaunch (NULL, L"Screenshot.efi");
    }

    return;
  }

  //
  // Logo+Up maximizes the active window, Logo+Down restores it (and
  // minimizes a plain window on the second press), like Windows. Needs a
  // focused window; without one the plain-logo branch below keeps toggling
  // the Start menu. There are no key-release events, so the arrow auto
  // repeat is debounced - one tap cannot walk maximized -> normal ->
  // minimized in a single hold.
  //
  if ((gShell.Modal == NULL) && (gShell.Focus != NULL) &&
      ((Shift & GOOD_EFI_KS_LOGO) != 0) &&
      ((Key->Key.ScanCode == SCAN_UP) || (Key->Key.ScanCode == SCAN_DOWN)))
  {
    STATIC UINT64  mLastSnapMs = 0;
    UINT64         Now         = ElapsedMs ();

    if ((Now - mLastSnapMs) >= 400) {
      mLastSnapMs = Now;
      DiagAscii ("  logo-snap\n");

      if (Key->Key.ScanCode == SCAN_UP) {
        ShellWindowMaximize (gShell.Focus);
      } else if (gShell.Focus->State == WIN_STATE_MAXIMIZED) {
        ShellWindowRestore (gShell.Focus);
      } else {
        ShellWindowMinimize (gShell.Focus);
      }
    }

    return;
  }

  //
  // Logo key -> toggle the Start menu. GOP never reports key releases, so
  // an edge flag built from the shift state would latch forever and swallow
  // every later press; debounce on the wall clock instead (the logo key
  // does not auto-repeat, so this only eats genuine quick double taps).
  //
  if (gShell.Modal == NULL) {
    if ((Shift & GOOD_EFI_KS_LOGO) != 0) {
      UINT64  Now = ElapsedMs ();

      if ((Now - mLastLogoMs) >= 400) {
        mLastLogoMs = Now;
        AsciiSPrint (Dbg, sizeof (Dbg), "  logo toggle -> %d\n", !gShell.StartMenuOpen);
        DiagAscii (Dbg);
        ShellStartMenu (!gShell.StartMenuOpen);
        ShellActivate (NULL);
      } else {
        AsciiSPrint (Dbg, sizeof (Dbg), "  logo debounce %Lu\n", Now - mLastLogoMs);
        DiagAscii (Dbg);
      }

      return;
    }
  }

  //
  // Registered global hotkeys (WM_HOTKEY): like Windows they fire over any
  // surface - Start menu, modal dialog, focused app alike - and the chord
  // is consumed here so it never leaks into a text filter.
  //
  if (ShellHotkeyDispatch (Key->Key.UnicodeChar, Key->Key.ScanCode, Shift)) {
    return;
  }

  //
  // A modal dialog grabs the keyboard.
  //
  if (gShell.Modal != NULL) {
    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type       = WM_KEY_DOWN;
    Ev.Char       = Key->Key.UnicodeChar;
    Ev.Scan       = Key->Key.ScanCode;
    Ev.ShiftState = Shift;
    ShellDispatchEvent (gShell.Modal, &Ev);
    return;
  }

  if (gShell.StartMenuOpen) {
    if (ShellUiStartKey (Key)) {
      return;
    }
  }

  //
  // A physical Enter reaches the guest twice (WM_KEYDOWN already carries
  // 0x0D, WM_CHAR follows). The first half launched the app and closed the
  // menu; without this filter the second half would hit the just-started
  // app and activate something behind the user's back.
  //
  if (mLaunchEnterMs != 0) {
    if (((Key->Key.UnicodeChar == CHAR_CARRIAGE_RETURN) ||
         (Key->Key.UnicodeChar == CHAR_LINEFEED)) &&
        ((ElapsedMs () - mLaunchEnterMs) <= 600))
    {
      mLaunchEnterMs = 0;            // the WM_CHAR half: eaten here
      return;
    }
  }

  if ((Shift & GOOD_EFI_KS_ALT) != 0) {
    // no SCAN_TAB exists: tab arrives as the unicode char (0x09; some
    // firmware turns Alt+Tab into 0x15)
    if ((Key->Key.UnicodeChar == CHAR_TAB) || (Key->Key.UnicodeChar == 0x15)) {
      AltTab ();
      return;
    }

    if (Key->Key.ScanCode == SCAN_F4) {
      if (gShell.Focus != NULL) {
        ShellCloseRequest (gShell.Focus);
      }

      return;
    }
  }

  if (gShell.Focus == NULL) {
    return;
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type       = WM_KEY_DOWN;
  Ev.Char       = Key->Key.UnicodeChar;
  Ev.Scan       = Key->Key.ScanCode;
  Ev.ShiftState = Shift;
  ShellDispatchEvent (gShell.Focus, &Ev);
}

STATIC
BOOLEAN
ReadKeys (
  VOID
  )
{
  EFI_KEY_DATA  KeyData;
  EFI_INPUT_KEY Ik;
  EFI_STATUS    St;
  BOOLEAN       Any = FALSE;

  if (gShell.KeyIn != NULL) {
    while (TRUE) {
      St = gShell.KeyIn->ReadKeyStrokeEx (gShell.KeyIn, &KeyData);
      if (EFI_ERROR (St)) {
        break;
      }

      ShellRouteKey (&KeyData);
      Any = TRUE;
    }

    // one status sample every 2 s (st=0 means a key was read before the
    // loop ended; NOT_READY is the normal idle code)
    {
      STATIC UINT64  mRkLogMs = 0;
      UINT64         Now      = ElapsedMs ();
      CHAR8          Dbg[48];

      if ((Now - mRkLogMs) >= 2000) {
        mRkLogMs = Now;
        AsciiSPrint (Dbg, sizeof (Dbg), "RK st=%Lu ki=%p\n", (UINT64)(INTN)St, gShell.KeyIn);
        DiagAscii (Dbg);
      }
    }

    return Any;
  }

  // fallback: plain ConIn without modifier states
  while (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Ik))) {
    ZeroMem (&KeyData, sizeof (KeyData));
    KeyData.Key = Ik;
    ShellRouteKey (&KeyData);
    Any = TRUE;
  }

  return Any;
}

// ---------------------------------------------------------------------------
// Timers
// ---------------------------------------------------------------------------

VOID
ShellRunTimers (
  VOID
  )
{
  LIST_ENTRY      *Link;
  LIST_ENTRY      *Next;
  SHELL_WINDOW    *W;
  UINTN           I;

  Link = gShell.Windows.ForwardLink;
  while (Link != &gShell.Windows) {
    Next = Link->ForwardLink;
    W    = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    if (W == NULL) {
      Link = Next;
      continue;
    }

    for (I = 0; I < SHELL_MAX_TIMERS; I++) {
      SHELL_TIMER  *T = &W->Timers[I];

      if (T->Used && (gShell.Tick >= T->DueTick)) {
        GOOD_EFI_UI_EVENT  Ev;

        ZeroMem (&Ev, sizeof (Ev));
        Ev.Type    = WM_TIMER;
        Ev.TimerId = T->Id;

        if (T->Periodic) {
          T->DueTick = gShell.Tick + (T->PeriodMs / SHELL_TICK_MS);
          if (T->DueTick <= gShell.Tick) {
            T->DueTick = gShell.Tick + 1;
          }
        } else {
          T->Used = FALSE;
        }

        ShellDispatchEvent (W, &Ev);
      }
    }

    Link = Next;
  }
}

// ---------------------------------------------------------------------------
// Launch queue
// ---------------------------------------------------------------------------

VOID
ShellProcessLaunchQueue (
  VOID
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_COUNT (gShell.LaunchQueue); I++) {
    if (gShell.LaunchQueue[I].Used) {
      EFI_HANDLE  Vol;
      CHAR16      Path[256];

      Vol  = gShell.LaunchQueue[I].Vol;
      CopyMem (Path, gShell.LaunchQueue[I].Path, sizeof (Path));
      gShell.LaunchQueue[I].Used = FALSE;

      {
        CHAR8  Dbg[96];

        AsciiSPrint (Dbg, sizeof (Dbg), "LAUNCH %s\n", Path);
        DiagAscii (Dbg);
      }

      ShellDoLaunch (Vol, Path, NULL, NULL);
    }
  }
}

// ---------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------

STATIC
VOID
SendShutdownToAll (
  VOID
  )
{
  LIST_ENTRY      *Link;
  LIST_ENTRY      *Next;
  SHELL_WINDOW    *W;

  Link = gShell.Windows.ForwardLink;
  while (Link != &gShell.Windows) {
    Next = Link->ForwardLink;
    W    = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);

    if ((W != NULL) && !W->DlgModal) {
      GOOD_EFI_UI_EVENT  Ev;

      ZeroMem (&Ev, sizeof (Ev));
      Ev.Type = WM_SHUTDOWN;
      ShellDispatchEvent (W, &Ev);
    }

    Link = Next;
  }
}

// ---------------------------------------------------------------------------
// The pump
// ---------------------------------------------------------------------------

BOOLEAN
ShellPump (
  VOID
  )
{
  BOOLEAN  Work = FALSE;

  if (gShell.PumpDepth >= SHELL_MAX_PUMPS) {
    return FALSE;
  }

  gShell.PumpDepth++;

  // keep the animation clock on the wall clock (see ElapsedMs comment)
  gShell.Tick = (UINT32)(ElapsedMs () / SHELL_TICK_MS);

  if (!gShell.ExitRequested) {
    // 1. input
    if (ReadPointer ()) {
      Work = TRUE;
    }

    if (ReadKeys ()) {
      Work = TRUE;
    }
  } else if (!gShell.ShutdownSent) {
    gShell.ShutdownSent = TRUE;
    SendShutdownToAll ();
  }

  // 2. timers
  ShellRunTimers ();

  // 3. pending launches (only near the top of the pump stack)
  if ((gShell.PumpDepth <= 1) && !gShell.ExitRequested) {
    UINTN  I;

    for (I = 0; I < ARRAY_COUNT (gShell.LaunchQueue); I++) {
      if (gShell.LaunchQueue[I].Used) {
        ShellProcessLaunchQueue ();
        Work = TRUE;
        break;
      }
    }
  }

  // 3b. taskbar clock: dirty the clock area only when HH:MM really changes
  if (ShellUiClockPulse ()) {
    ShellDirty (
      (INT32)(gShell.ScreenW - 80),
      (INT32)(gShell.ScreenH - SHELL_TASKBAR_H),
      80,
      SHELL_TASKBAR_H
      );
  }

  // 4. present
  ShellPresent ();

  gShell.PumpDepth--;
  return Work;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       BufSize;

  gBS->SetWatchdogTimer (0, 0, 0, NULL);

  ZeroMem (&gShell, sizeof (gShell));
  InitializeListHead (&gShell.Windows);
  gShell.DarkTheme       = TRUE;
  gShell.Accent          = 0x4CC2FF;
  gShell.WallpaperPreset = 0;
  gShell.NextFrameId     = 1;

  Print (L"GES: start\n");
  DiagAscii ("boot\n");
  DEBUG ((DEBUG_ERROR, "GES: debug channel alive\n"));

  Status = GopSetup ();
  if (EFI_ERROR (Status)) {
    Print (L"GoodEfiShell: no usable graphics output (%r)\n", Status);
    return Status;
  }

  Print (L"GES: GOP ok %ux%u\n", gShell.ScreenW, gShell.ScreenH);

  //
  // Pointing device acquisition: every real SimplePointer (relative) and
  // AbsolutePointer instance is registered so several mice work at once.
  // ConSplitter always publishes a virtual aggregate handle (no device
  // path) whose GetState never yields states on platforms like QEMU/OVMF;
  // such handles are skipped whenever at least one real (device-path
  // backed) device exists, and kept only as a last-resort fallback.
  //
  gShell.PtrDevCount = 0;
  {
    EFI_HANDLE  *Ph;
    EFI_HANDLE  *Ah;
    UINTN       Pcnt;
    UINTN       Acnt;
    UINTN       i;

    Ph   = NULL;
    Pcnt = 0;
    Ah   = NULL;
    Acnt = 0;

    // the pointer device lives on the GOP handle in EmulatorPkg
    if (mGopHandle != NULL) {
      EFI_SIMPLE_POINTER_PROTOCOL  *Rel;

      Rel = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (
                            mGopHandle,
                            &gEfiSimplePointerProtocolGuid,
                            (VOID **)&Rel
                            )))
      {
        AddPtrDevRel (Rel, mGopHandle);
      }
    }

    if (!EFI_ERROR (gBS->LocateHandleBuffer (
                          ByProtocol,
                          &gEfiSimplePointerProtocolGuid,
                          NULL,
                          &Pcnt,
                          &Ph
                          )))
    {
      for (i = 0; i < Pcnt; i++) {
        EFI_SIMPLE_POINTER_PROTOCOL  *Rel;
        EFI_DEVICE_PATH_PROTOCOL     *Dp;

        Rel = NULL;
        Dp  = NULL;
        if (!EFI_ERROR (gBS->HandleProtocol (
                             Ph[i],
                             &gEfiSimplePointerProtocolGuid,
                             (VOID **)&Rel
                             )) &&
            !EFI_ERROR (gBS->HandleProtocol (
                             Ph[i],
                             &gEfiDevicePathProtocolGuid,
                             (VOID **)&Dp
                             )) && (Dp != NULL))
        {
          AddPtrDevRel (Rel, Ph[i]);
        }
      }
    }

    if (!EFI_ERROR (gBS->LocateHandleBuffer (
                          ByProtocol,
                          &gEfiAbsolutePointerProtocolGuid,
                          NULL,
                          &Acnt,
                          &Ah
                          )))
    {
      for (i = 0; i < Acnt; i++) {
        EFI_ABSOLUTE_POINTER_PROTOCOL  *Abs;
        EFI_DEVICE_PATH_PROTOCOL       *Dp;

        Abs = NULL;
        Dp  = NULL;
        if (!EFI_ERROR (gBS->HandleProtocol (
                             Ah[i],
                             &gEfiAbsolutePointerProtocolGuid,
                             (VOID **)&Abs
                             )) &&
            !EFI_ERROR (gBS->HandleProtocol (
                             Ah[i],
                             &gEfiDevicePathProtocolGuid,
                             (VOID **)&Dp
                             )) && (Dp != NULL))
        {
          AddPtrDevAbs (Abs, Ah[i]);
        }
      }
    }

    if (gShell.PtrDevCount == 0) {
      //
      // Nothing carries a device path: fall back to the first instance of
      // each protocol. On plain console-only platforms ConSplitter's
      // aggregate is the only pointer and it does deliver events there.
      //
      for (i = 0; (i < Pcnt) && (gShell.PtrDevCount < SHELL_MAX_PTR_DEVS); i++) {
        EFI_SIMPLE_POINTER_PROTOCOL  *Rel;

        Rel = NULL;
        if (!EFI_ERROR (gBS->HandleProtocol (
                             Ph[i],
                             &gEfiSimplePointerProtocolGuid,
                             (VOID **)&Rel
                             )))
        {
          AddPtrDevRel (Rel, Ph[i]);
          break;
        }
      }

      for (i = 0; (i < Acnt) && (gShell.PtrDevCount < SHELL_MAX_PTR_DEVS); i++) {
        EFI_ABSOLUTE_POINTER_PROTOCOL  *Abs;

        Abs = NULL;
        if (!EFI_ERROR (gBS->HandleProtocol (
                             Ah[i],
                             &gEfiAbsolutePointerProtocolGuid,
                             (VOID **)&Abs
                             )))
        {
          AddPtrDevAbs (Abs, Ah[i]);
          break;
        }
      }
    }

    if (Ph != NULL) {
      gBS->FreePool (Ph);
    }

    if (Ah != NULL) {
      gBS->FreePool (Ah);
    }
  }

  Print (L"GES: pointer %u dev\n", gShell.PtrDevCount);

  // keyboard: prefer the real TextInputEx producer (lives on the GOP handle);
  // the console-in (ConSplitter) Ex path may be an aggregator or absent.
  gShell.KeyIn = NULL;
  if (mGopHandle != NULL) {
    gBS->HandleProtocol (
           mGopHandle,
           &gEfiSimpleTextInputExProtocolGuid,
           (VOID **)&gShell.KeyIn
           );
  }

  {
    CHAR8  Dbg[64];

    if (gShell.KeyIn != NULL) {
      AsciiSPrint (Dbg, sizeof (Dbg), "KeyIn=%p src=gop\n", gShell.KeyIn);
      DiagAscii (Dbg);
    } else {
      gBS->HandleProtocol (
             gST->ConsoleInHandle,
             &gEfiSimpleTextInputExProtocolGuid,
             (VOID **)&gShell.KeyIn
             );
      AsciiSPrint (Dbg, sizeof (Dbg), "KeyIn=%p src=con\n", gShell.KeyIn);
      DiagAscii (Dbg);
    }
  }

  gShell.PtrX = (INT32)(gShell.ScreenW / 2);
  gShell.PtrY = (INT32)(gShell.ScreenH / 2);

  // frame buffers
  BufSize = (UINTN)gShell.ScreenW * gShell.ScreenH * sizeof (UINT32);
  Status = gBS->AllocatePool (EfiRuntimeServicesData, BufSize, (VOID **)&gShell.Screen);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->AllocatePool (EfiRuntimeServicesData, BufSize, (VOID **)&gShell.Wallpaper);
  if (EFI_ERROR (Status)) {
    gBS->FreePool (gShell.Screen);
    return Status;
  }

  Print (L"GES: fb ok\n");

  UiThemeRebuild (gShell.DarkTheme, gShell.Accent);
  ShellCompositorInit ();
  ShellRenderWallpaper (gShell.WallpaperPreset);
  Print (L"GES: wallpaper ok\n");

  // the volume with the apps built into this binary; does nothing unless the
  // package was built with -Embed (Tools\GenEmbedded.py manifest)
  (VOID)ShellEmbeddedFsInit ();

  ShellScanVolumes ();
  ShellScanApps ();
  Print (L"GES: apps ok (%u)\n", gShell.AppCount);

  // tick timer: notify keeps the tick counter, the event wakes the root loop
  Status = gBS->CreateEvent (
                  EVT_TIMER,
                  TPL_NOTIFY,
                  TickNotify,
                  NULL,
                  &gShell.TickEvent
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  gBS->SetTimer (
          gShell.TickEvent,
          TimerPeriodic,
          (UINT64)SHELL_TICK_MS * 10000ULL
          );

  Status = ShellProtocolInstall ();
  if (EFI_ERROR (Status)) {
    Print (L"GoodEfiShell: protocol install failed (%r)\n", Status);
    return Status;
  }

  Print (L"GES: protocol ok, first present\n");

  gShell.ScreenValid = FALSE;
  ShellDirtyAll ();
  ShellPresent ();

  //
  // Harness marker: the desktop is on screen and the pump loop starts on
  // return. Test scripts poll stderr for this line instead of blind waits.
  //
  DEBUG ((DEBUG_ERROR, "GES: desktop ready\n"));

  //
  // Debug knob: launch goodefiautorun.txt apps straight into the fresh desktop
  // (queue is drained by the very first ShellPump iteration).
  //
  ShellDebugAutoRun ();

  //
  // Root pump loop: service, then pace to the next tick. Exits when the
  // user requested shutdown and every application frame has unwound.
  //
  {
    UINT32  IdleRun = 0;

    for ( ; ; ) {
      BOOLEAN  Work;

      Work = ShellPump ();

      if (gShell.ExitRequested && (gShell.FrameTop == 0)) {
        break;
      }

      ShellPace (Work, &IdleRun);
    }
  }

  // teardown: destroy remaining windows, restore the text console
  while (!IsListEmpty (&gShell.Windows)) {
    SHELL_WINDOW  *W = CR (gShell.Windows.ForwardLink, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    if (W == NULL) {
      break;                              // unsigned node: never spin here
    }

    ShellDestroyWindowInt (W);
  }

  ShellProtocolUninstall ();
  ShellEmbeddedFsShutdown ();   // the volume is bytes inside this image

  gBS->SetTimer (gShell.TickEvent, TimerCancel, 0);
  gBS->CloseEvent (gShell.TickEvent);

  ShellCompositorShutdown ();

  if (gShell.Gop != NULL) {
    gShell.Gop->SetMode (gShell.Gop, (UINT32)mOrigGopMode);
  }

  gST->ConOut->Reset (gST->ConOut, FALSE);
  gST->ConOut->EnableCursor (gST->ConOut, TRUE);
  Print (L"GoodEfiShell exited.\n");

  return EFI_SUCCESS;
}
