/** @file
  GoodEfiUiProtocol implementation: window management facade, the cooperative
  WaitForEvent pump (desktop keeps servicing while an app blocks), timers,
  shell control messages and the ghost queue that lets a force-destroyed
  polling window's thread unwind.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Shell.h"

// gGoodEfiUiProtocolGuid itself is emitted by AutoGen from the INF [Guids]
// section; do not define it here.

// ---------------------------------------------------------------------------
// Ghost events: WM_DESTROY + leftovers for polling windows torn down while
// their (single-threaded) app is parked in WaitForEvent.
// ---------------------------------------------------------------------------

#define GHOST_Q  64

typedef struct {
  BOOLEAN         Used;
  UINTN           Frame;
  GOOD_EFI_UI_EVENT  Ev;
} GHOST_EVENT;

STATIC GHOST_EVENT  mGhosts[GHOST_Q];
STATIC UINTN        mGhostCur = 0;

STATIC
BOOLEAN
FrameHasActivity (
  IN UINTN  Frame
  );

STATIC
VOID
GhostPush (
  IN UINTN                 Frame,
  IN CONST GOOD_EFI_UI_EVENT  *Ev
  )
{
  mGhosts[mGhostCur].Used  = TRUE;
  mGhosts[mGhostCur].Frame = Frame;
  mGhosts[mGhostCur].Ev    = *Ev;
  mGhostCur                = (mGhostCur + 1) % GHOST_Q;
}

VOID
ShellProtocolNoteDestroy (
  IN SHELL_WINDOW  *Win
  )
{
  UINTN           I;
  UINTN           Q;
  GOOD_EFI_UI_EVENT  Ev;

  if ((Win->WndProc != NULL) || (Win->DlgProc != NULL)) {
    return;                                  // got WM_DESTROY directly
  }

  //
  // A sibling window still alive on this launch frame (e.g. an app that
  // started a child image through gBS->StartImage: the child's windows
  // inherit the parent's frame) must NOT inherit this window's death or
  // leftover input as its own - only unwind a parked app when the frame
  // has nothing else left to wait for.
  //
  if (FrameHasActivity (Win->OwnerFrame)) {
    return;
  }

  // remaining queued events first, WM_DESTROY last (chronological order)
  for (I = 0; I < Win->QCount; I++) {
    Q = (Win->QHead + I) % SHELL_EVENT_Q;
    if (Win->Queue[Q].Type == WM_PAINT) {
      continue;                              // meaningless after death
    }

    Ev = Win->Queue[Q];
    Ev.Window = NULL;
    GhostPush (Win->OwnerFrame, &Ev);
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type = WM_DESTROY;
  GhostPush (Win->OwnerFrame, &Ev);
}

VOID
ShellProtocolPurgeFrame (
  IN UINTN  FrameId
  )
{
  UINTN  I;

  for (I = 0; I < GHOST_Q; I++) {
    if (mGhosts[I].Used && (mGhosts[I].Frame == FrameId)) {
      mGhosts[I].Used = FALSE;
    }
  }
}

// ---------------------------------------------------------------------------
// Event pickup for the calling app's window set (its launch frame)
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
TakeFrameEvent (
  IN  UINTN            Frame,
  OUT GOOD_EFI_UI_EVENT   *Ev
  )
{
  LIST_ENTRY     *Link;
  SHELL_WINDOW   *W;
  UINTN          I;
  UINTN          Q;

  //
  // Live windows of this launch frame first (they may hold fresh events);
  // a pending WM_DESTROY ghost goes last so the app drains real input.
  //
  Link = gShell.Windows.ForwardLink;
  while (Link != &gShell.Windows) {
    W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    Link = Link->ForwardLink;

    if ((W == NULL) || (W->OwnerFrame != Frame) || (W->QCount == 0)) {
      continue;
    }

    Q        = W->QHead;
    *Ev      = W->Queue[Q];
    W->QHead = (Q + 1) % SHELL_EVENT_Q;
    W->QCount--;

    if (Ev->Type == WM_PAINT) {
      INT32  Cx, Cy;

      W->PaintPending = FALSE;

      //
      // The app is about to repaint its buffer. Dirty the client area now so
      // the compositor picks the new pixels up at the next present even when
      // the repaint was not driven by UiInvalidateRect (a polling window
      // answering WM_THEME_CHANGED paints without invalidating). The paint
      // happens after this return and before the next ShellPresent, so the
      // dirty mark always covers the finished pixels.
      //
      ShellClientOrigin (W, &Cx, &Cy);
      ShellDirty (Cx, Cy, W->Cw, W->Ch);
    } else if (Ev->Type == WM_THEME_CHANGED) {
      //
      // Delivery time (not broadcast time) for the base re-tint: a polling
      // window may sit in a queue below a nested app for a long time, and
      // blanking its buffer early would show an empty window instead of the
      // still-valid old content. Here the app repaints right after this
      // return, so wiping to the new WindowBg is safe.
      //
      if (W->Buf != NULL) {
        UiFillRect (W->Buf, W->Cw, W->Ch, 0, 0, (INT32)W->Cw, (INT32)W->Ch,
                    UiThemeRef ()->WindowBg);
      }
    }

    return TRUE;
  }

  for (I = 0; I < GHOST_Q; I++) {
    if (mGhosts[I].Used && (mGhosts[I].Frame == Frame)) {
      mGhosts[I].Used = FALSE;
      *Ev = mGhosts[I].Ev;
      return TRUE;
    }
  }

  return FALSE;
}

// ---------------------------------------------------------------------------
// Does this frame still have any window (or ghost events) to wait for?
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
FrameHasActivity (
  IN UINTN  Frame
  )
{
  LIST_ENTRY     *Link;
  SHELL_WINDOW   *W;
  UINTN          I;

  Link = gShell.Windows.ForwardLink;
  while (Link != &gShell.Windows) {
    W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    Link = Link->ForwardLink;

    if ((W != NULL) && (W->OwnerFrame == Frame)) {
      return TRUE;
    }
  }

  for (I = 0; I < GHOST_Q; I++) {
    if (mGhosts[I].Used && (mGhosts[I].Frame == Frame)) {
      return TRUE;
    }
  }

  return FALSE;
}

// ---------------------------------------------------------------------------
// Protocol members
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
ProtoGetSystemInfo (
  IN  GOOD_EFI_UI_PROTOCOL     *This,
  OUT GOOD_EFI_UI_SYSTEM_INFO  *Info
  )
{
  if ((This != &gShell.Proto) || (Info == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Info->AbiVersion    = GOOD_EFI_UI_ABI_VERSION;
  Info->ShellVersion  = SHELL_VERSION;
  Info->ScreenWidth   = gShell.ScreenW;
  Info->ScreenHeight  = gShell.ScreenH;
  Info->AccentColor   = gShell.Accent;
  Info->DarkTheme     = gShell.DarkTheme;
  Info->ShellUptimeMs = (UINT64)MS_FROM_TICK (gShell.Tick);
  Info->TaskbarHeight = SHELL_TASKBAR_H;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoCreateWindow (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  CONST CHAR16       *Title,
  IN  UINT32             Width,
  IN  UINT32             Height,
  IN  UINT32             Style,
  IN  GOOD_EFI_UI_WNDPROC   WndProc,           // OPTIONAL
  IN  VOID               *Context,          // OPTIONAL
  OUT GOOD_EFI_UI_WINDOW    *Window
  )
{
  SHELL_WINDOW     *Win;
  EFI_STATUS       Status;
  UINT32           ChromeW;
  UINT32           ChromeH;
  UINT32           N;
  INT32            X;
  INT32            Y;
  INT32            WorkH;
  UINT32           FrameW;
  UINT32           FrameH;
  UINTN            Frame;
  CHAR16           AppName[48];
  CONST UI_SPRITE  *Icon;
  GOOD_EFI_UI_EVENT   Ev;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Width == 0) || (Height == 0) || (Width > 8192) || (Height > 8192)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowAlloc ();
  if (Win == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Win->Style    = Style;
  Win->WndProc  = WndProc;
  Win->Context  = Context;

  if (Title != NULL) {
    UINTN  Len = StrLen (Title);

    if (Len > GOOD_EFI_UI_MAX_TITLE - 1) {
      Len = GOOD_EFI_UI_MAX_TITLE - 1;
    }

    CopyMem (Win->Title, Title, Len * sizeof (CHAR16));
    Win->Title[Len] = L'\0';
  }

  if ((Style & GOOD_EFI_WS_UTILITY) != 0) {
    ChromeW = 0;
    ChromeH = 0;
  } else {
    ChromeW = 2 * SHELL_BORDER;
    ChromeH = 2 * SHELL_BORDER + SHELL_TITLEBAR_H;
  }

  // cascade new windows from the upper-left field
  N = (UINT32)gShell.WindowCount;
  X = 56 + (INT32)((N * 26) % MAX (16, (gShell.ScreenW / 2)));
  Y = 36 + (INT32)((N * 26) % MAX (16, (gShell.ScreenH / 3)));

  //
  // Never let the cascade push a big window off screen: pull the frame back
  // inside the desktop (top-left wins when the window is larger than the
  // screen itself). Vertically the frame must also stay above the taskbar,
  // otherwise a window sized close to the screen buries its bottom status
  // strip under the taskbar and the app's hints become unreadable.
  //
  FrameW = Width + ChromeW;
  FrameH = Height + ChromeH;

  if ((gShell.ScreenW > FrameW) && ((UINT32)(X + FrameW) > (gShell.ScreenW - 8))) {
    X = (INT32)(gShell.ScreenW - FrameW - 8);
  }

  WorkH = (INT32)gShell.ScreenH - SHELL_TASKBAR_H;
  if ((WorkH > (INT32)FrameH) && ((INT32)(Y + FrameH) > (WorkH - 4))) {
    Y = WorkH - (INT32)FrameH - 4;
  } else if ((WorkH <= (INT32)FrameH) && ((UINT32)(Y + FrameH) > (gShell.ScreenH - 8))) {
    Y = (INT32)(gShell.ScreenH - FrameH - 8);
  }

  if (X < 4) {
    X = 4;
  }

  if (Y < 4) {
    Y = 4;
  }

  Status = ShellApplyGeometry (Win, X, Y, FrameW, FrameH);
  if (EFI_ERROR (Status)) {
    RemoveEntryList (&Win->Link);
    gShell.WindowCount--;
    gBS->FreePool (Win);
    return Status;
  }

  ShellWindowRaise (Win);
  ShellActivate (Win);

  if ((Style & (GOOD_EFI_WS_NO_TASKBAR | GOOD_EFI_WS_UTILITY)) == 0) {
    Frame = Win->OwnerFrame;
    Icon  = NULL;

    if (!ShellLauncherInfoForFrame (Frame, AppName, ARRAY_COUNT (AppName), &Icon) ||
        (Icon == NULL))
    {
      UINTN  Len = StrLen (Win->Title);

      if (Len > ARRAY_COUNT (AppName) - 1) {
        Len = ARRAY_COUNT (AppName) - 1;
      }

      CopyMem (AppName, Win->Title, Len * sizeof (CHAR16));
      AppName[Len] = L'\0';
      Icon         = &gIconExe;
    }

    ShellUiRegisterApp (Win, AppName, Icon);
  }

  if (WndProc == NULL) {
    // polling window: an initial paint request joins the queue after WM_SIZE
    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type = WM_PAINT;
    ShellQueueEvent (Win, &Ev);
  }

  *Window = Win;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoDestroyWindow (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window
  )
{
  SHELL_WINDOW  *Win;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ShellDestroyWindowInt (Win);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoShowWindow (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  UINT32             ShowCommand
  )
{
  SHELL_WINDOW    *Win;
  GOOD_EFI_UI_EVENT  Ev;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  switch (ShowCommand) {
    case GOOD_EFI_SW_HIDE:
      if (Win->Visible) {
        ShellDirtyWindow (Win);
        Win->Visible = FALSE;
      }

      if (gShell.Focus == Win) {
        ShellActivate (NULL);
      }

      if (gShell.HoverWin == Win) {
        gShell.HoverWin = NULL;
      }

      break;

    case GOOD_EFI_SW_SHOW:
      if (!Win->Visible || (Win->State == WIN_STATE_MINIMIZED)) {
        Win->Visible = TRUE;
        Win->State   = WIN_STATE_NORMAL;
        ShellDirtyWindow (Win);
      }

      ShellWindowRaise (Win);
      ShellActivate (Win);

      if (Win->WndProc == NULL) {
        ZeroMem (&Ev, sizeof (Ev));
        Ev.Type = WM_PAINT;
        ShellQueueEvent (Win, &Ev);
      }

      break;

    case GOOD_EFI_SW_MINIMIZE:
      return ShellWindowMinimize (Win);

    case GOOD_EFI_SW_MAXIMIZE:
      return ShellWindowMaximize (Win);

    case GOOD_EFI_SW_RESTORE:
      return ShellWindowRestore (Win);

    default:
      return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoSetWindowPos (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  INT32              X,                 // client origin
  IN  INT32              Y
  )
{
  SHELL_WINDOW  *Win;
  INT32         Fx;
  INT32         Fy;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Fx = X;
  Fy = Y;

  if ((Win->Style & GOOD_EFI_WS_UTILITY) == 0) {
    Fx -= SHELL_BORDER;
    Fy -= SHELL_BORDER + SHELL_TITLEBAR_H;
  }

  if (Win->State == WIN_STATE_MAXIMIZED) {
    Win->State = WIN_STATE_NORMAL;           // moving un-maximizes
  }

  return ShellApplyGeometry (Win, Fx, Fy, Win->W, Win->H);
}

STATIC
EFI_STATUS
EFIAPI
ProtoSetWindowSize (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  UINT32             ClientWidth,
  IN  UINT32             ClientHeight
  )
{
  SHELL_WINDOW  *Win;
  UINT32        ChromeW;
  UINT32        ChromeH;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if ((ClientWidth == 0) || (ClientHeight == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Win->Style & GOOD_EFI_WS_UTILITY) != 0) {
    ChromeW = 0;
    ChromeH = 0;
  } else {
    ChromeW = 2 * SHELL_BORDER;
    ChromeH = 2 * SHELL_BORDER + SHELL_TITLEBAR_H;
  }

  if (Win->State == WIN_STATE_MAXIMIZED) {
    Win->State = WIN_STATE_NORMAL;
  }

  return ShellApplyGeometry (Win, Win->X, Win->Y, ClientWidth + ChromeW, ClientHeight + ChromeH);
}

STATIC
EFI_STATUS
EFIAPI
ProtoGetWindowGeometry (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  OUT INT32              *X,                // OPTIONAL client origin
  OUT INT32              *Y,                // OPTIONAL
  OUT UINT32             *Width,            // OPTIONAL client size
  OUT UINT32             *Height,           // OPTIONAL
  OUT UINT32             *State             // OPTIONAL WIN_STATE_*
  )
{
  SHELL_WINDOW  *Win;
  INT32         Cx, Cy;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ShellClientOrigin (Win, &Cx, &Cy);

  if (X      != NULL) {
    *X = Cx;
  }

  if (Y      != NULL) {
    *Y = Cy;
  }

  if (Width  != NULL) {
    *Width = Win->Cw;
  }

  if (Height != NULL) {
    *Height = Win->Ch;
  }

  if (State  != NULL) {
    *State = Win->State;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoSetWindowTitle (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  CONST CHAR16       *Title
  )
{
  SHELL_WINDOW  *Win;
  UINTN         Len;

  if ((This != &gShell.Proto) || (Window == NULL) || (Title == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Len = StrLen (Title);
  if (Len > GOOD_EFI_UI_MAX_TITLE - 1) {
    Len = GOOD_EFI_UI_MAX_TITLE - 1;
  }

  CopyMem (Win->Title, Title, Len * sizeof (CHAR16));
  Win->Title[Len] = L'\0';
  ShellDirtyWindow (Win);                    // repaint the caption

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoGetBackBuffer (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  OUT UINT32             **Pixels,
  OUT UINT32             *Width,
  OUT UINT32             *Height
  )
{
  SHELL_WINDOW  *Win;

  if ((This != &gShell.Proto) || (Window == NULL) || (Pixels == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (Win->Buf == NULL) {
    return EFI_NOT_READY;
  }

  *Pixels = Win->Buf;

  if (Width  != NULL) {
    *Width = Win->Cw;
  }

  if (Height != NULL) {
    *Height = Win->Ch;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoInvalidateRect (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  CONST GOOD_EFI_RECT   *Rect              // OPTIONAL
  )
{
  SHELL_WINDOW    *Win;
  INT32           Cx, Cy;
  INT32           Rx, Ry;
  UINT32          Rw, Rh;
  GOOD_EFI_UI_EVENT  Ev;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ShellClientOrigin (Win, &Cx, &Cy);

  if (Rect == NULL) {
    Rx = 0;
    Ry = 0;
    Rw = Win->Cw;
    Rh = Win->Ch;
  } else {
    INT32  X0 = Rect->X;
    INT32  Y0 = Rect->Y;
    INT32  X1 = Rect->X + (INT32)Rect->W;
    INT32  Y1 = Rect->Y + (INT32)Rect->H;

    if (X0 < 0) {
      X0 = 0;
    }

    if (Y0 < 0) {
      Y0 = 0;
    }

    if (X1 > (INT32)Win->Cw) {
      X1 = (INT32)Win->Cw;
    }

    if (Y1 > (INT32)Win->Ch) {
      Y1 = (INT32)Win->Ch;
    }

    if ((X1 <= X0) || (Y1 <= Y0)) {
      return EFI_SUCCESS;                    // empty rect
    }

    Rx = X0;
    Ry = Y0;
    Rw = (UINT32)(X1 - X0);
    Rh = (UINT32)(Y1 - Y0);
  }

  if ((Rw != 0) && (Rh != 0)) {
    ShellDirty (Cx + Rx, Cy + Ry, Rw, Rh);
  }

  if (Win->WndProc == NULL) {
    // polling window: coalesced WM_PAINT in its queue
    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type = WM_PAINT;
    ShellQueueEvent (Win, &Ev);
  } else if (!Win->PaintPending) {
    // callback window: WM_PAINT now, re-entrancy guarded
    Win->PaintPending = TRUE;
    ZeroMem (&Ev, sizeof (Ev));
    Ev.Type = WM_PAINT;
    ShellDispatchEvent (Win, &Ev);
    Win->PaintPending = FALSE;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoWaitEvent (
  IN     GOOD_EFI_UI_PROTOCOL  *This,
  OUT    GOOD_EFI_UI_EVENT     *Event,
  IN     UINT64             TimeoutMs
  )
{
  UINTN   Frame;
  UINT64  StartMs;
  BOOLEAN Work;
  UINT32  IdleRun;

  if ((This != &gShell.Proto) || (Event == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Frame   = ShellCurFrame ();
  StartMs = ShellNowMs ();
  IdleRun = 0;

  for ( ; ; ) {
    if (TakeFrameEvent (Frame, Event)) {
      return EFI_SUCCESS;
    }

    if (gShell.ExitRequested) {
      // the shell is going away: unwind polling apps that have nothing left
      ZeroMem (Event, sizeof (*Event));
      Event->Type = WM_SHUTDOWN;
      return EFI_SUCCESS;
    }

    Work = ShellPump ();

    //
    // Launches requested while this app was parked (the root pump is stuck
    // inside our own StartImage stack): process them at a safe nesting depth.
    //
    if (gShell.FrameTop < (SHELL_MAX_FRAMES - 1)) {
      UINTN  I;
      BOOLEAN  Pending = FALSE;

      for (I = 0; I < ARRAY_COUNT (gShell.LaunchQueue); I++) {
        if (gShell.LaunchQueue[I].Used) {
          Pending = TRUE;
          break;
        }
      }

      if (Pending) {
        ShellProcessLaunchQueue ();
      }
    }

    //
    // Nothing of this app's is left to wait for (its last window was closed
    // or destroyed): end the wait so UiRun()/app main loops return and the
    // application exits cleanly.
    //
    if (!FrameHasActivity (Frame)) {
      return EFI_NOT_FOUND;
    }

    if (TimeoutMs != GOOD_EFI_UI_TIMEOUT_INFINITE) {
      if ((ShellNowMs () - StartMs) >= TimeoutMs) {
        ZeroMem (Event, sizeof (*Event));
        Event->Type = WM_NULL;
        return EFI_TIMEOUT;
      }
    }

    //
    // Pacing shared with the root pump loop (see ShellPace): short waits keep
    // a pointer stream tracking while this app is parked, the full tick sleep
    // keeps the idle cost low. Timeouts above are wall-clock, so they are
    // unaffected by the finer granularity.
    //
    ShellPace (Work, &IdleRun);
  }
}

STATIC
EFI_STATUS
EFIAPI
ProtoPollEvent (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  OUT GOOD_EFI_UI_EVENT     *Event
  )
{
  if ((This != &gShell.Proto) || (Event == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (TakeFrameEvent (ShellCurFrame (), Event)) {
    return EFI_SUCCESS;
  }

  return EFI_NOT_READY;
}

STATIC
EFI_STATUS
EFIAPI
ProtoSetTimer (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  UINT32             TimerId,
  IN  UINT32             PeriodMs,
  IN  BOOLEAN            Periodic
  )
{
  SHELL_WINDOW  *Win;
  SHELL_TIMER   *T;
  UINTN         I;
  UINTN         Free = SHELL_MAX_TIMERS;

  if ((This != &gShell.Proto) || (Window == NULL) || (PeriodMs == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  for (I = 0; I < SHELL_MAX_TIMERS; I++) {
    if (Win->Timers[I].Used && (Win->Timers[I].Id == TimerId)) {
      Free = I;                              // re-arm in place
      break;
    }

    if (!Win->Timers[I].Used && (Free == SHELL_MAX_TIMERS)) {
      Free = I;
    }
  }

  if (Free == SHELL_MAX_TIMERS) {
    return EFI_OUT_OF_RESOURCES;
  }

  T           = &Win->Timers[Free];
  T->Used     = TRUE;
  T->Id       = TimerId;
  T->PeriodMs = PeriodMs;
  T->Periodic = Periodic;

  if (PeriodMs < SHELL_TICK_MS) {
    PeriodMs = SHELL_TICK_MS;
  }

  T->DueTick = gShell.Tick + (PeriodMs / SHELL_TICK_MS);

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoKillTimer (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  UINT32             TimerId
  )
{
  SHELL_WINDOW  *Win;
  UINTN         I;

  if ((This != &gShell.Proto) || (Window == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  for (I = 0; I < SHELL_MAX_TIMERS; I++) {
    if (Win->Timers[I].Used && (Win->Timers[I].Id == TimerId)) {
      Win->Timers[I].Used = FALSE;
    }
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoPostMessage (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,            // OPTIONAL (NULL = shell)
  IN  UINT32             Type,
  IN  UINT64             Value
  )
{
  SHELL_WINDOW    *Win;
  GOOD_EFI_UI_EVENT  Ev;
  LIST_ENTRY      *Link;

  if (This != &gShell.Proto) {
    return EFI_INVALID_PARAMETER;
  }

  if (Window == NULL) {
    switch (Type) {
      case GOOD_EFI_UI_MSG_OPEN_START:
        ShellStartMenu (TRUE);
        break;

      case GOOD_EFI_UI_MSG_EXIT_SHELL:
        gShell.ExitRequested = TRUE;
        break;

      case GOOD_EFI_UI_MSG_MINIMIZE_ALL:
        Link = gShell.Windows.ForwardLink;
        while (Link != &gShell.Windows) {
          Win = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
          Link = Link->ForwardLink;

          if ((Win != NULL) &&
              (Win->Visible) &&
              (Win->State == WIN_STATE_NORMAL) &&
              ((Win->Style & GOOD_EFI_WS_UTILITY) == 0))
          {
            ShellDirtyWindow (Win);
            Win->State = WIN_STATE_MINIMIZED;
          }
        }

        ShellActivate (NULL);
        break;

      case GOOD_EFI_UI_MSG_REFRESH:
        ShellScanApps ();
        ShellUiInvalidateTaskbar ();
        ShellDirtyAll ();
        break;

      default:
        break;                              // custom shell messages: ignored
    }

    return EFI_SUCCESS;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (&Ev, sizeof (Ev));
  Ev.Type  = Type;
  Ev.Value = Value;
  ShellDispatchEvent (Win, &Ev);
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Live theme recolour of parked windows.
//
// A polling window only repaints from its own WaitForEvent loop, so an app
// parked under a nested launch cannot answer WM_THEME_CHANGED until the app
// on top of it closes.  Re-tint its backing buffer here instead: each pixel
// is matched against the old palette - exact palette colours and blends that
// lie between two palette colours (anti-aliased text, accent tints) - and is
// rewritten with the matching new-palette colour.  The window keeps showing
// readable content in the new look while the queued theme event waits for
// the app to run its loop again.
// ---------------------------------------------------------------------------

#define THEME_BASES  12

STATIC
VOID
ThemeRemapBuffer (
  IN OUT UINT32          *Px,
  IN     UINTN           Count,
  IN     CONST UI_THEME  *Old,
  IN     CONST UI_THEME  *New
  )
{
  UINT32  Oc[THEME_BASES];
  UINT32  Nc[THEME_BASES];
  UINTN   I;
  UINTN   Idx;
  UINTN   Idx2;
  INTN    Best;
  INTN    Second;

  Oc[0]  = Old->WindowBg         & 0xFFFFFF;  Nc[0]  = New->WindowBg         & 0xFFFFFF;
  Oc[1]  = Old->WindowBgAlt      & 0xFFFFFF;  Nc[1]  = New->WindowBgAlt      & 0xFFFFFF;
  Oc[2]  = Old->WindowBorder     & 0xFFFFFF;  Nc[2]  = New->WindowBorder     & 0xFFFFFF;
  Oc[3]  = Old->TextPrimary      & 0xFFFFFF;  Nc[3]  = New->TextPrimary      & 0xFFFFFF;
  Oc[4]  = Old->TextSecondary    & 0xFFFFFF;  Nc[4]  = New->TextSecondary    & 0xFFFFFF;
  Oc[5]  = Old->TextDisabled     & 0xFFFFFF;  Nc[5]  = New->TextDisabled     & 0xFFFFFF;
  Oc[6]  = Old->ControlBg        & 0xFFFFFF;  Nc[6]  = New->ControlBg        & 0xFFFFFF;
  Oc[7]  = Old->ControlBgHover   & 0xFFFFFF;  Nc[7]  = New->ControlBgHover   & 0xFFFFFF;
  Oc[8]  = Old->ControlBgPressed & 0xFFFFFF;  Nc[8]  = New->ControlBgPressed & 0xFFFFFF;
  Oc[9]  = Old->ControlBorder    & 0xFFFFFF;  Nc[9]  = New->ControlBorder    & 0xFFFFFF;
  Oc[10] = Old->CardBg           & 0xFFFFFF;  Nc[10] = New->CardBg           & 0xFFFFFF;
  Oc[11] = Old->TooltipBg        & 0xFFFFFF;  Nc[11] = New->TooltipBg        & 0xFFFFFF;

  for ( ; Count > 0; Count--, Px++) {
    UINT32  A = *Px & 0xFF000000;           // app buffers keep no alpha
    UINT32  C = *Px & 0x00FFFFFF;           // (UiFillRect strips it)
    INTN    Nr;
    INTN    Ng;
    INTN    Nb;
    INTN    T;
    INTN    R;
    INTN    G;
    INTN    B;

    Best   = 0x7FFFFFFF;
    Second = 0x7FFFFFFF;
    Idx    = 0;
    Idx2   = 0;

    for (I = 0; I < THEME_BASES; I++) {
      INTN  D;

      D = ABS ((INTN)((C >> 16) & 0xFF) - (INTN)((Oc[I] >> 16) & 0xFF)) +
          ABS ((INTN)((C >> 8) & 0xFF)  - (INTN)((Oc[I] >> 8) & 0xFF)) +
          ABS ((INTN)(C & 0xFF)         - (INTN)(Oc[I] & 0xFF));
      if (D < Best) {
        Second = Best;
        Idx2   = Idx;
        Best   = D;
        Idx    = I;
      } else if (D < Second) {
        Second = D;
        Idx2   = I;
      }
    }

    if (Best > 110) {
      continue;                                  // accent fills, shadows, art
    }

    Nr = (INTN)((Oc[Idx] >> 16) & 0xFF);
    Ng = (INTN)((Oc[Idx] >> 8) & 0xFF);
    Nb = (INTN)(Oc[Idx] & 0xFF);

    if ((Best <= 10) || (Second > 110)) {
      INTN  Dr = (INTN)((C >> 16) & 0xFF) - Nr;
      INTN  Dg = (INTN)((C >> 8) & 0xFF)  - Ng;
      INTN  Db = (INTN)(C & 0xFF)         - Nb;
      INTN  Lo;
      INTN  Hi;

      //
      // A palette colour (or a tint hanging off one, e.g. an accent wash):
      // move the offset to the new base.  A chromatic offset comes from an
      // accent blend, and the accent is identical in both palettes, so the
      // pixel is left alone.
      //
      Lo = Dr;
      if (Dg < Lo) {
        Lo = Dg;
      }

      if (Db < Lo) {
        Lo = Db;
      }

      Hi = Dr;
      if (Dg > Hi) {
        Hi = Dg;
      }

      if (Db > Hi) {
        Hi = Db;
      }

      if ((Hi - Lo) > 16) {
        continue;
      }

      R = (INTN)((Nc[Idx] >> 16) & 0xFF) + Dr;
      G = (INTN)((Nc[Idx] >> 8) & 0xFF)  + Dg;
      B = (INTN)(Nc[Idx] & 0xFF)         + Db;
    } else {
      //
      // Between two palette colours: anti-aliased text and 50% blends.
      // Project onto the old pair, re-blend the same fraction in the new.
      //
      INTN  Dr = (INTN)((Oc[Idx2] >> 16) & 0xFF) - Nr;
      INTN  Dg = (INTN)((Oc[Idx2] >> 8) & 0xFF)  - Ng;
      INTN  Db = (INTN)(Oc[Idx2] & 0xFF)         - Nb;
      INTN  Tr = Dr != 0 ? (((INTN)((C >> 16) & 0xFF) - Nr) * 256) / Dr : 0;
      INTN  Tg = Dg != 0 ? (((INTN)((C >> 8) & 0xFF)  - Ng) * 256) / Dg : 0;
      INTN  Tb = Db != 0 ? (((INTN)(C & 0xFF)         - Nb) * 256) / Db : 0;

      T = (Tr + Tg + Tb) / 3;
      if ((T < -24) || (T > 280)) {
        continue;                                // not a straight blend
      }

      if (T < 0) {
        T = 0;
      } else if (T > 256) {
        T = 256;
      }

      R = (INTN)((Nc[Idx] >> 16) & 0xFF) +
          (((INTN)((Nc[Idx2] >> 16) & 0xFF) - (INTN)((Nc[Idx] >> 16) & 0xFF)) * T) / 256;
      G = (INTN)((Nc[Idx] >> 8) & 0xFF) +
          (((INTN)((Nc[Idx2] >> 8) & 0xFF) - (INTN)((Nc[Idx] >> 8) & 0xFF)) * T) / 256;
      B = (INTN)(Nc[Idx] & 0xFF) +
          (((INTN)(Nc[Idx2] & 0xFF) - (INTN)(Nc[Idx] & 0xFF)) * T) / 256;
    }

    *Px = A
          | ((UINT32)((R < 0) ? 0 : ((R > 255) ? 255 : R)) << 16)
          | ((UINT32)((G < 0) ? 0 : ((G > 255) ? 255 : G)) << 8)
          |  (UINT32)((B < 0) ? 0 : ((B > 255) ? 255 : B));
  }
}

STATIC
EFI_STATUS
EFIAPI
ProtoSetSystemOption (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  UINT32             Option,
  IN  UINT32             Value
  )
{
  LIST_ENTRY    *Link;
  UI_THEME      OldTheme;
  CONST UI_THEME  *NewTheme;

  if (This != &gShell.Proto) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Snapshot the look before the rebuild: parked polling windows get their
  // buffers recoloured from this old palette to the new one below.
  //
  CopyMem (&OldTheme, UiThemeRef (), sizeof (OldTheme));

  switch (Option) {
    case GOOD_EFI_OPT_THEME:
      gShell.DarkTheme = (Value == 0);       // 0 dark, 1 light
      UiThemeRebuild (gShell.DarkTheme, gShell.Accent);
      ShellUiInvalidateTaskbar ();
      break;

    case GOOD_EFI_OPT_ACCENT:
      gShell.Accent = Value & 0x00FFFFFF;
      UiThemeRebuild (gShell.DarkTheme, gShell.Accent);
      ShellUiInvalidateTaskbar ();
      break;

    case GOOD_EFI_OPT_WALLPAPER:
      if (Value > 3) {
        return EFI_INVALID_PARAMETER;
      }

      gShell.WallpaperPreset = Value;
      ShellRenderWallpaper (Value);
      break;

    case GOOD_EFI_OPT_TASKBAR:
      return EFI_SUCCESS;                    // reserved: bottom is the only mode

    default:
      return EFI_INVALID_PARAMETER;
  }

  // every window should repaint with the new look
  NewTheme = UiThemeRef ();
  Link     = gShell.Windows.ForwardLink;
  while (Link != &gShell.Windows) {
    SHELL_WINDOW    *W  = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    LIST_ENTRY      *Nx = Link->ForwardLink;
    GOOD_EFI_UI_EVENT  Ev;

    if (W != NULL) {
      ZeroMem (&Ev, sizeof (Ev));
      Ev.Type = WM_THEME_CHANGED;

      if ((W->WndProc != NULL) || (W->DlgProc != NULL)) {
        //
        // Callback windows repaint synchronously from the dispatch below;
        // pre-fill their client with the new base first so apps that only
        // partly repaint still show the new look.
        //
        if (W->Buf != NULL) {
          UiFillRect (W->Buf, W->Cw, W->Ch, 0, 0, (INT32)W->Cw, (INT32)W->Ch,
                      UiThemeRef ()->WindowBg);
        }

        ShellDispatchEvent (W, &Ev);
      } else {
        //
        // Polling windows paint lazily: queue the theme event plus a
        // coalesced WM_PAINT so the repaint they do on wake reaches the
        // compositor (TakeFrameEvent dirties on the paint pickup, and
        // re-tints the base on the theme pickup).  The loop of an app parked
        // under a nested launch does not run at all until that app closes,
        // so recolour its buffer now: the window shows the new theme right
        // away and the app's own paint replaces it when it wakes.
        //
        if ((W->Buf != NULL) && (W->Cw > 0) && (W->Ch > 0)) {
          ThemeRemapBuffer (W->Buf, (UINTN)W->Cw * (UINTN)W->Ch, &OldTheme, NewTheme);
        }

        ShellQueueEvent (W, &Ev);
        ZeroMem (&Ev, sizeof (Ev));
        Ev.Type = WM_PAINT;
        ShellQueueEvent (W, &Ev);
      }
    }

    Link = Nx;
  }

  ShellDirtyAll ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoLaunchApp (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  EFI_HANDLE         VolumeHandle,      // OPTIONAL
  IN  CONST CHAR16       *Path,
  OUT GOOD_EFI_UI_WINDOW    *AppWindow         // OPTIONAL
  )
{
  if ((This != &gShell.Proto) || (Path == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  return ShellDoLaunch (VolumeHandle, Path, NULL, AppWindow);
}

STATIC
EFI_STATUS
EFIAPI
ProtoLaunchAppEx (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  EFI_HANDLE         VolumeHandle,      // OPTIONAL
  IN  CONST CHAR16       *Path,
  IN  CONST CHAR16       *LoadOptions,      // OPTIONAL
  OUT GOOD_EFI_UI_WINDOW    *AppWindow         // OPTIONAL
  )
{
  if ((This != &gShell.Proto) || (Path == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  return ShellDoLaunch (VolumeHandle, Path, LoadOptions, AppWindow);
}

STATIC
EFI_STATUS
EFIAPI
ProtoMessageBox (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Parent,            // OPTIONAL
  IN  CONST CHAR16       *Title,
  IN  CONST CHAR16       *Text,
  IN  UINT32             Style,
  OUT UINT32             *Button            // OPTIONAL
  )
{
  SHELL_WINDOW  *P = NULL;

  if ((This != &gShell.Proto) || (Title == NULL) || (Text == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (Parent != NULL) {
    P = ShellWindowFind (Parent);
    if (P == NULL) {
      return EFI_INVALID_PARAMETER;
    }
  }

  if (Style > GOOD_EFI_MB_YESNO) {
    return EFI_INVALID_PARAMETER;
  }

  return ShellMessageBox (P, Title, Text, Style, Button);
}

STATIC
EFI_STATUS
EFIAPI
ProtoGetPointer (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  OUT INT32              *X,                // OPTIONAL screen position
  OUT INT32              *Y,                // OPTIONAL
  OUT UINT32             *Buttons           // OPTIONAL GOOD_EFI_MB_*
  )
{
  if (This != &gShell.Proto) {
    return EFI_INVALID_PARAMETER;
  }

  if (X       != NULL) {
    *X = gShell.PtrX;
  }

  if (Y       != NULL) {
    *Y = gShell.PtrY;
  }

  if (Buttons != NULL) {
    *Buttons = gShell.Buttons;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoExitToShell (
  IN  GOOD_EFI_UI_PROTOCOL  *This
  )
{
  if (This != &gShell.Proto) {
    return EFI_INVALID_PARAMETER;
  }

  gShell.ExitRequested = TRUE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ProtoRegisterHotKey (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  GOOD_EFI_UI_WINDOW    Window,
  IN  CHAR16             Char,
  IN  UINT32             Scan,
  IN  UINT32             ShiftMask,
  OUT UINT32             *HotkeyId
  )
{
  SHELL_WINDOW  *Win;

  if ((This != &gShell.Proto) || (HotkeyId == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Win = ShellWindowFind (Window);
  if (Win == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return ShellHotkeyRegister (Win, Char, Scan, ShiftMask, HotkeyId);
}

STATIC
EFI_STATUS
EFIAPI
ProtoUnregisterHotKey (
  IN  GOOD_EFI_UI_PROTOCOL  *This,
  IN  UINT32             HotkeyId
  )
{
  if (This != &gShell.Proto) {
    return EFI_INVALID_PARAMETER;
  }

  return ShellHotkeyUnregister (HotkeyId);
}

// ---------------------------------------------------------------------------
// Install / uninstall
// ---------------------------------------------------------------------------

STATIC GOOD_EFI_UI_PROTOCOL  mProto = {
  GOOD_EFI_UI_ABI_VERSION,
  ProtoGetSystemInfo,
  ProtoCreateWindow,
  ProtoDestroyWindow,
  ProtoShowWindow,
  ProtoSetWindowPos,
  ProtoSetWindowSize,
  ProtoGetWindowGeometry,
  ProtoSetWindowTitle,
  ProtoGetBackBuffer,
  ProtoInvalidateRect,
  ProtoWaitEvent,
  ProtoPollEvent,
  ProtoSetTimer,
  ProtoKillTimer,
  ProtoPostMessage,
  ProtoSetSystemOption,
  ProtoLaunchApp,
  ProtoMessageBox,
  ProtoGetPointer,
  ProtoExitToShell,
  ProtoRegisterHotKey,
  ProtoUnregisterHotKey,
  ProtoLaunchAppEx
};

EFI_STATUS
ShellProtocolInstall (
  VOID
  )
{
  gShell.Proto = mProto;

  return gBS->InstallProtocolInterface (
                &gShell.Handle,
                &gGoodEfiUiProtocolGuid,
                EFI_NATIVE_INTERFACE,
                &gShell.Proto
                );
}

VOID
ShellProtocolUninstall (
  VOID
  )
{
  if (gShell.Handle != NULL) {
    gBS->UninstallProtocolInterface (
           gShell.Handle,
           &gGoodEfiUiProtocolGuid,
           &gShell.Proto
           );
  }
}
