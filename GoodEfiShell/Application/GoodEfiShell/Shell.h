/** @file
  GoodEfiShell internal definitions: window objects, globals, module interfaces.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef __SHELL_INTERNAL_H__
#define __SHELL_INTERNAL_H__

#include <Uefi.h>
#include <Library/DebugLib.h>              // CR()
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimplePointer.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextInEx.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/GoodEfiUiProtocol.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/DevicePathLib.h>
#include <UiLib.h>
#include <Generated/GoodEfiAssets.h>

//
// Key defines dropped from this edk2 tree's SimpleTextIn.h.
//
#ifndef SCAN_CR
#define SCAN_CR            CHAR_CARRIAGE_RETURN      // 0x000D
#endif
#ifndef SCAN_BACK_SPACE
#define SCAN_BACK_SPACE    CHAR_BACKSPACE            // 0x0008
#endif
#ifndef CHAR_ESCAPE
#define CHAR_ESCAPE        0x001B
#endif

#define SHELL_VERSION            0x00010000      // 1.00

#define SHELL_TITLEBAR_H         32
#define SHELL_BORDER             1
#define SHELL_CORNER             8
#define SHELL_GRAB               6               // invisible resize border
#define SHELL_TASKBAR_H          48
#define SHELL_TICK_MS            30
#define SHELL_MAX_WINDOWS        32
#define SHELL_EVENT_Q            96
#define SHELL_MAX_TIMERS         8
#define SHELL_MAX_VOLS           8
#define SHELL_DBLCLICK_MS        500
#define SHELL_MAX_PUMPS          8               // re-entrancy guard
#define SHELL_MAX_FRAMES         8               // nested app launches

#define GOOD_EFI_SIG                SIGNATURE_32('W','I','1','S')

#ifndef ARRAY_COUNT
#define ARRAY_COUNT(Array)       (sizeof (Array) / sizeof ((Array)[0]))
#endif

//
// Window state
//
#define WIN_STATE_NORMAL         0
#define WIN_STATE_MAXIMIZED      1
#define WIN_STATE_MINIMIZED      2

//
// Hit-test codes (mouse routing + drag modes)
//
#define HT_NONE                  0
#define HT_CLIENT                1
#define HT_TITLEBAR              2
#define HT_MINIMIZE              3
#define HT_MAXIMIZE              4
#define HT_CLOSE                 5
#define EDGE_LEFT                BIT0
#define EDGE_RIGHT               BIT1
#define EDGE_TOP                 BIT2
#define EDGE_BOTTOM              BIT3
#define EDGE_MASK                (EDGE_LEFT | EDGE_RIGHT | EDGE_TOP | EDGE_BOTTOM)
#define HT_EDGE                  0x10            // | EDGE_* bits: 0x10..0x1F
//
// Shell chrome hit codes (kept clear of the HT_EDGE 0x10..0x1F range).
//
#define HT_TASKBAR               64
#define HT_TB_START              65
#define HT_TB_APP                66              // Slot = taskbar slot index
#define HT_TB_CLOCK              67
#define HT_STARTMENU             68
#define HT_SM_TILE               69              // Slot = filtered tile index
#define HT_SM_SEARCH             70
#define HT_SM_POWER              71

//
// Drag modes (gShell.DragMode)
//
#define DRAG_NONE                0
#define DRAG_MOVE                1
#define DRAG_SIZE                2

#define SHELL_MAX_SEARCH         64
#define SHELL_MAX_HOTKEYS        32              // app-registered WM_HOTKEY chords

typedef struct _SHELL_WINDOW  SHELL_WINDOW;

typedef struct {
  UINT32   Id;
  UINT32   PeriodMs;
  UINT32   DueTick;          // absolute tick number
  BOOLEAN  Periodic;
  BOOLEAN  Used;
} SHELL_TIMER;

typedef struct {
  BOOLEAN        Used;
  UINT32         Id;
  SHELL_WINDOW   *Win;       // owner; hotkey dies with the window
  CHAR16         Char;       // uppercased UTF-16 char, 0 = match on Scan only
  UINT32         Scan;       // EFI scan code (0 = match on Char)
  UINT32         ShiftMask;  // normalized GOOD_EFI_KS_SHIFT/CTRL/ALT/LOGO chord
} SHELL_HOTKEY;

typedef struct {
  EFI_HANDLE  Vol;
  CHAR16      Label[16];     // "FS0"
  BOOLEAN     Embedded;      // GoodEfiShell's own read-only RAM volume
} SHELL_VOLUME;

typedef struct {
  CHAR16      Name[48];      // display name "File Explorer"
  CHAR16      FileName[48];  // "FileExplorer.efi"
  UINTN       VolIndex;
  CONST UI_SPRITE  *Icon;
} SHELL_APP_ENTRY;

typedef struct {
  INT32   X;
  INT32   Y;
  UINT32  W;
  UINT32  H;
} DIRTY_RECT;

struct _SHELL_WINDOW {
  UINTN        Signature;
  LIST_ENTRY   Link;                    // back -> front (z-order)
  CHAR16       Title[GOOD_EFI_UI_MAX_TITLE];
  UINT32       Style;                   // GOOD_EFI_WS_*
  GOOD_EFI_UI_WNDPROC  WndProc;            // NULL = polling window
  VOID         *Context;

  // geometry: frame (border + titlebar + client) in screen pixels
  INT32        X, Y;
  UINT32       W, H;                    // frame size
  UINT32       Cw, Ch;                  // client size
  INT32        NormX, NormY;            // restore geometry
  UINT32       NormW, NormH;
  UINT32       State;                   // WIN_STATE_*
  BOOLEAN      Visible;
  BOOLEAN      HasGeom;                 // geometry already applied once

  UINT32       *Buf;                    // client backing buffer Cw*Ch

  // polling event queue (ring buffer)
  GOOD_EFI_UI_EVENT  Queue[SHELL_EVENT_Q];
  UINT32       QHead;
  UINT32       QCount;
  BOOLEAN      PaintPending;
  UINT32       CloseNagCount;

  SHELL_TIMER  Timers[SHELL_MAX_TIMERS];

  UINTN        OwnerFrame;              // launch frame that created this
  BOOLEAN      DlgModal;                // shell-owned modal dialog
  GOOD_EFI_UI_WNDPROC  DlgProc;            // dialog proc (shell internal)
  VOID         *DlgCtx;
};

//
// One polled pointing device. Every SimplePointer (relative) and
// AbsolutePointer (absolute) instance found on the platform is tracked;
// the shell polls them all each pump and merges into a single cursor:
// absolute samples set the position, relative deltas move it, and the
// button level is the OR across devices.
//
#define SHELL_MAX_PTR_DEVS  8

typedef struct {
  BOOLEAN   IsAbs;
  union {
    EFI_SIMPLE_POINTER_PROTOCOL     *Rel;
    EFI_ABSOLUTE_POINTER_PROTOCOL   *Abs;
  } Prot;
  EFI_EVENT Wait;              // Mode->WaitForInput (may be NULL)
  BOOLEAN   PrevL, PrevR;      // last raw button level (edge detection)
  INT64     FracX, FracY;      // resolution->pixel fractional carry (rel)
} SHELL_PTR_DEV;

typedef struct {
  EFI_HANDLE             Handle;         // handle carrying GoodEfiUiProtocol
  GOOD_EFI_UI_PROTOCOL      Proto;

  EFI_GRAPHICS_OUTPUT_PROTOCOL   *Gop;
  SHELL_PTR_DEV            PtrDevs[SHELL_MAX_PTR_DEVS];
  UINT32                   PtrDevCount;
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *KeyIn;
  UINT32                 ScreenW;
  UINT32                 ScreenH;
  UINTN                  GopMode;

  UINT32                 *Screen;        // mirror of what GOP shows
  UINT32                 *Wallpaper;     // cached wallpaper ScreenW*ScreenH
  DIRTY_RECT             Dirty[64];
  UINTN                  DirtyCount;     // 0 = nothing; 0xFFFFFFFF = full
  BOOLEAN                ScreenValid;

  BOOLEAN                DarkTheme;
  UINT32                 Accent;
  UINT32                 WallpaperPreset;

  LIST_ENTRY             Windows;        // back -> front
  UINTN                  WindowCount;
  SHELL_WINDOW           *Focus;

  // pointer
  INT32                  PtrX, PtrY;
  UINT32                 Buttons;        // GOOD_EFI_MB_*
  CONST UI_CURSOR        *Cursor;
  INT32                  HoverHit;       // HT_* under pointer (desktop-level)
  SHELL_WINDOW           *HoverWin;
  INT32                  HoverTB;        // taskbar app slot under pointer
  INT32                  HoverTile;      // start-menu tile under pointer

  // double click tracking
  UINT32                 LastUpTick;
  INT32                  LastUpX, LastUpY;
  SHELL_WINDOW           *LastUpWin;

  // drag
  INT32                  DragMode;       // DRAG_*
  UINT32                 DragEdges;
  SHELL_WINDOW           *DragWin;
  INT32                  DragOffX, DragOffY;    // pointer - window origin
  INT32                  DragStartX, DragStartY;
  INT32                  DragNX, DragNY;        // geometry snapshot
  UINT32                 DragNW, DragNH;

  // pump / scheduling
  EFI_EVENT              TickEvent;      // periodic EVT_TIMER
  UINT32                 Tick;           // ms/30 counter (from notify fn)
  UINTN                  PumpDepth;
  BOOLEAN                ExitRequested;
  BOOLEAN                ShutdownSent;

  // app launch frames (nested LaunchApp / StartImage stacks)
  UINTN                  FrameStack[SHELL_MAX_FRAMES];
  UINTN                  FrameTop;       // index of innermost frame, 0 = none
  UINTN                  NextFrameId;

  // start menu / shell UI state
  BOOLEAN                StartMenuOpen;
  UINT32                 StartSel;       // highlighted tile index
  CHAR16                 SearchText[SHELL_MAX_SEARCH];
  UINT32                 SearchCount;    // filtered tiles
  INT32                  SearchIdx[48];  // indices into gShell.Apps

  BOOLEAN                ClockValid;
  EFI_TIME               Clock;

  // modal input grab
  SHELL_WINDOW           *Modal;
  UINT32                 ModalResult;
  BOOLEAN                ModalDone;

  // pending launches (deep enough for the debug autorun list plus a few
  // Start-menu taps fired before the queue drains)
  struct {
    BOOLEAN    Used;
    EFI_HANDLE  Vol;
    CHAR16      Path[256];
  } LaunchQueue[SHELL_MAX_FRAMES];

  // app-registered global hotkeys (WM_HOTKEY)
  SHELL_HOTKEY           HotKeys[SHELL_MAX_HOTKEYS];
  UINT32                 NextHotkeyId;

  // volumes + app list
  SHELL_VOLUME           Vols[SHELL_MAX_VOLS];
  UINTN                  VolCount;
  SHELL_APP_ENTRY        Apps[48];
  UINTN                  AppCount;

  // taskbar slots (running apps, in launch order)
  struct {
    SHELL_WINDOW  *Win;                  // first window of the app (group)
    CHAR16        Name[48];
    CONST UI_SPRITE *Icon;
  } Taskbar[16];
  UINTN                  TaskbarCount;
} SHELL_GLOBAL;

extern SHELL_GLOBAL  gShell;

// ---------------------------------------------------------------------------
// ShellMain.c
// ---------------------------------------------------------------------------

/// One full servicing pass: input -> dispatch -> timers -> launch queue ->
/// present. Safe to call from protocol WaitForEvent (re-entrant, depth-guarded).
/// Returns TRUE when something was serviced (input/timer/launch/repaint).
BOOLEAN
ShellPump (
  VOID
  );

/// Idle wait pacing: after a pump pass. Short stalls keep a continuous
/// input stream (pointer motion) tracking at display rate; a few empty
/// rounds fall back to the full ~30ms tick sleep. IdleRun is per-loop.
VOID
ShellPace (
  IN     BOOLEAN  Work,
  IN OUT UINT32   *IdleRun
  );

/// Wall-clock milliseconds since boot (drives gShell.Tick).
UINT64
ShellNowMs (
  VOID
  );

/// Dispatch one UI event to a window (WndProc direct or queue). Handles
/// coalescing, focus, enter/leave, dblclick generation at call sites.
VOID
ShellDispatchEvent (
  IN SHELL_WINDOW    *Win,
  IN GOOD_EFI_UI_EVENT  *Ev
  );

/// Route a pointer event to the window under (sx,sy) (screen coords).
VOID
ShellRouteMouse (
  IN UINT32  Type,
  IN INT32   ScreenX,
  IN INT32   ScreenY,
  IN UINT32  Buttons
  );

/// Handle one key press globally (Win/Alt shortcuts), then route to focus.
VOID
ShellRouteKey (
  IN EFI_KEY_DATA  *Key
  );

/// Note that Enter just launched an app from the Start menu; the WM_CHAR
/// half of that same keypress is then dropped before it hits the new app.
VOID
ShellMarkLaunchEnter (
  VOID
  );

/// Register a global hotkey chord for a window (GoodEfiUiProtocol hotkeys).
/// The chord must include Ctrl or Alt; Char is matched case-insensitively,
/// Char == 0 matches on the EFI scan code. Returns the hotkey id.
EFI_STATUS
ShellHotkeyRegister (
  IN  SHELL_WINDOW  *Win,
  IN  CHAR16        Char,
  IN  UINT32        Scan,
  IN  UINT32        ShiftMask,
  OUT UINT32        *HotkeyId
  );

EFI_STATUS
ShellHotkeyUnregister (
  IN UINT32  HotkeyId
  );

/// Drop every hotkey owned by a window (called on window destroy).
VOID
ShellHotkeysForgetWindow (
  IN SHELL_WINDOW  *Win
  );

/// Match one key press against the hotkey table; dispatches WM_HOTKEY to
/// the owning window and returns TRUE when the key was consumed.
BOOLEAN
ShellHotkeyDispatch (
  IN UINT32  Char,
  IN UINT32  Scan,
  IN UINT32  Shift
  );

/// Enqueue an event into a polling window's ring (coalesced).
VOID
ShellQueueEvent (
  IN SHELL_WINDOW    *Win,
  IN GOOD_EFI_UI_EVENT  *Ev
  );

/// Fire due timers of all windows; posts WM_TIMER.
VOID
ShellRunTimers (
  VOID
  );

/// Process LaunchQueue entries (must not run inside a WndProc dispatch).
VOID
ShellProcessLaunchQueue (
  VOID
  );

/// Push/pop launch frames.
VOID
ShellPushFrame (
  IN UINTN  FrameId
  );

VOID
ShellPopFrame (
  VOID
  );

UINTN
ShellCurFrame (
  VOID
  );

// ---------------------------------------------------------------------------
// ShellWindows.c
// ---------------------------------------------------------------------------

SHELL_WINDOW *
ShellWindowAlloc (
  VOID
  );

SHELL_WINDOW *
ShellWindowFind (
  IN GOOD_EFI_UI_WINDOW  Handle
  );

VOID
ShellWindowRaise (
  IN SHELL_WINDOW  *Win
  );

VOID
ShellActivate (
  IN SHELL_WINDOW  *Win      // NULL = clear focus
  );

VOID
ShellCloseRequest (
  IN SHELL_WINDOW  *Win      // WM_CLOSE
  );

VOID
ShellDestroyWindowInt (
  IN SHELL_WINDOW  *Win
  );

/// Recompute client size from frame geometry; realloc buffer; queue WM_SIZE.
EFI_STATUS
ShellApplyGeometry (
  IN SHELL_WINDOW  *Win,
  IN INT32         X,
  IN INT32         Y,
  IN UINT32        FrameW,
  IN UINT32        FrameH
  );

/// Frame rectangle of the maximized state (excludes the taskbar).
VOID
ShellMaximizedBounds (
  OUT INT32   *X,
  OUT INT32   *Y,
  OUT UINT32  *W,
  OUT UINT32  *H
  );

/// Window state transitions, shared by the protocol SetWindowState and the
/// Win+Up / Win+Down hotkeys.
EFI_STATUS
ShellWindowMinimize (
  IN SHELL_WINDOW  *Win
  );

EFI_STATUS
ShellWindowMaximize (
  IN SHELL_WINDOW  *Win
  );

EFI_STATUS
ShellWindowRestore (
  IN SHELL_WINDOW  *Win
  );

/// Dirty a window's frame + shadow extent.
VOID
ShellDirtyWindow (
  IN CONST SHELL_WINDOW  *Win
  );

/// TRUE if the caption button in slot Index (0 min, 1 max/restore, 2 close)
/// is shown for this window's style/state; hit-testing and painting agree on
/// it so an empty slot never swallows a click.
BOOLEAN
ShellCaptionBtnVisible (
  IN CONST SHELL_WINDOW  *Win,
  IN INT32               Index
  );

/// Hit-test one window by screen point: HT_* (HT_EDGE carries EDGE_* bits).
INT32
ShellTitlebarHit (
  IN CONST SHELL_WINDOW  *Win,
  IN INT32               ScreenX,
  IN INT32               ScreenY
  );

VOID
ShellClientOrigin (
  IN  SHELL_WINDOW  *Win,
  OUT INT32         *Cx,
  OUT INT32         *Cy
  );

/// Window under screen point or NULL; *Hit = HT_*, *TB / *Tile for shell UI.
SHELL_WINDOW *
ShellWindowAt (
  IN  INT32   ScreenX,
  IN  INT32   ScreenY,
  OUT INT32   *Hit,
  OUT INT32   *Slot
  );

/// Frame + titlebar + buffer composite of one window into the Screen mirror,
/// clipped to the given dirty region.
VOID
ShellPaintWindow (
  IN SHELL_WINDOW      *Win,
  IN CONST DIRTY_RECT  *Region
  );

/// Convert screen point to window client coords.
VOID
ShellScreenToClient (
  IN  SHELL_WINDOW  *Win,
  IN  INT32         Sx,
  IN  INT32         Sy,
  OUT INT32         *Cx,
  OUT INT32         *Cy
  );

// ---------------------------------------------------------------------------
// ShellCompositor.c
// ---------------------------------------------------------------------------

VOID
ShellCompositorInit (
  VOID
  );

VOID
ShellCompositorShutdown (
  VOID
  );

VOID
ShellRenderWallpaper (
  IN UINT32  Preset
  );

VOID
ShellDirty (
  IN INT32   X,
  IN INT32   Y,
  IN UINT32  W,
  IN UINT32  H
  );

VOID
ShellDirtyAll (
  VOID
  );

VOID
ShellPresent (
  VOID
  );

/// Draw an icon sprite scaled by integer nearest-neighbour (e.g. 48 -> 24).
VOID
ShellDrawIconScaled (
  IN OUT UINT32        *Dst,
  IN     UINT32        DstW,
  IN     UINT32        DstH,
  IN     INT32         dx,
  IN     INT32         dy,
  IN     INT32         dw,
  IN     INT32         dh,
  IN     CONST UI_SPRITE  *Icon
  );

/// Same, but recolors every visible pixel to Tint (alpha kept).  Tint == 0
/// keeps the sprite's own colors; used for monochrome glyphs on light themes.
VOID
ShellDrawIconScaledTint (
  IN OUT UINT32           *Dst,
  IN     UINT32           DstW,
  IN     UINT32           DstH,
  IN     INT32            dx,
  IN     INT32            dy,
  IN     INT32            dw,
  IN     INT32            dh,
  IN     CONST UI_SPRITE  *Icon,
  IN     UINT32           Tint
  );

// ---------------------------------------------------------------------------
// ShellUi.c (taskbar, start menu, message box)
// ---------------------------------------------------------------------------

/// Copy the cached taskbar strip into the mirror within rect R.
VOID
ShellUiCopyTaskbar (
  IN CONST DIRTY_RECT  *R
  );

/// Copy the cached start-menu panel into the mirror within rect R.
VOID
ShellUiCopyPanel (
  IN CONST DIRTY_RECT  *R
  );

/// Panel bounds (cached); TRUE when the start menu panel is displayed.
BOOLEAN
ShellUiPanelRect (
  OUT INT32   *X,
  OUT INT32   *Y,
  OUT UINT32  *W,
  OUT UINT32  *H
  );

/// Wheel over the open start panel: scroll the tile window (+1 = up).
VOID
ShellUiSmWheel (
  IN INT32  Delta
  );

/// Hit-test inside the start panel: HT_SM_TILE / HT_SM_SEARCH / HT_SM_POWER /
/// HT_STARTMENU; *Slot = tile index when HT_SM_TILE.
INT32
ShellUiHitTestPanel (
  IN  INT32   ScreenX,
  IN  INT32   ScreenY,
  OUT INT32   *Slot
  );

/// Hit-test the taskbar strip: HT_TB_* / HT_TASKBAR; *Slot for HT_TB_APP.
INT32
ShellUiHitTestTaskbar (
  IN  INT32   ScreenX,
  IN  INT32   ScreenY,
  OUT INT32   *Slot
  );

/// Taskbar cache dirty (clock/hover/running apps changed).
VOID
ShellUiInvalidateTaskbar (
  VOID
  );

/// Pump hook: TRUE when the HH:MM text changed (invalidates the strip cache);
/// the caller dirties the clock area so the new minutes get pushed.
BOOLEAN
ShellUiClockPulse (
  VOID
  );

/// Rebuild gShell.SearchIdx / SearchCount from the app list + SearchText.
VOID
ShellUiFilterStart (
  VOID
  );

/// Add (or reuse) a taskbar button for an application; returns the slot.
INTN
ShellUiRegisterApp (
  IN SHELL_WINDOW     *Win,
  IN CONST CHAR16     *Name,
  IN CONST UI_SPRITE  *Icon
  );

/// Mouse press over shell UI chrome. Returns TRUE if consumed.
BOOLEAN
ShellUiMouseDown (
  IN INT32   X,
  IN INT32   Y,
  IN INT32   Hit,
  IN INT32   Slot
  );

/// Mouse release over shell UI chrome. TRUE = consumed.
BOOLEAN
ShellUiMouseUp (
  IN INT32   X,
  IN INT32   Y,
  IN INT32   Hit,
  IN INT32   Slot
  );

/// Key press while start menu owns the keyboard. TRUE = consumed.
BOOLEAN
ShellUiStartKey (
  IN EFI_KEY_DATA  *Key
  );

/// Shell-internal modal message box (nested pump).
EFI_STATUS
ShellMessageBox (
  IN  SHELL_WINDOW  *Parent OPTIONAL,
  IN  CONST CHAR16  *Title,
  IN  CONST CHAR16  *Text,
  IN  UINT32        Style,
  OUT UINT32        *Button
  );

/// Show/hide start menu.
VOID
ShellStartMenu (
  IN BOOLEAN  Open
  );

// ---------------------------------------------------------------------------
// ShellLauncher.c
// ---------------------------------------------------------------------------

EFI_STATUS
ShellScanVolumes (
  VOID
  );

/// Scan volumes for known *.efi apps; rebuild gShell.Apps.
VOID
ShellScanApps (
  VOID
  );

/// Queue a launch (returns immediately).
EFI_STATUS
ShellQueueLaunch (
  IN EFI_HANDLE   Vol,       // OPTIONAL
  IN CONST CHAR16 *Path
  );

/// Perform queued launch synchronously (called from pump at safe depth).
EFI_STATUS
ShellDoLaunch (
  IN EFI_HANDLE   Vol,
  IN CONST CHAR16 *Path,
  IN CONST CHAR16 *LoadOptions,  // OPTIONAL, kept alive by the caller
  OUT GOOD_EFI_UI_WINDOW *FirstWindow  // OPTIONAL
  );

/// Icon + display name for a file name.
CONST UI_SPRITE *
ShellIconForFile (
  IN CONST CHAR16  *FileName
  );

/// Display name + icon registered for a running launch frame (taskbar use).
/// FALSE when the frame carries no app identity (root / shell frames).
BOOLEAN
ShellLauncherInfoForFrame (
  IN  UINTN             FrameId,
  OUT CHAR16            *Name,             // buffer >= 48
  IN  UINTN             NameMax,
  OUT CONST UI_SPRITE   **Icon             // OPTIONAL
  );

/// Resolve "fsN:\path" style to (volume index, absolute path). TRUE on success.
BOOLEAN
ShellParseFsPath (
  IN  CONST CHAR16  *Path,
  OUT UINTN         *VolIndex,
  OUT CHAR16        *Rest,             // buffer >= 256
  UINTN             RestMax
  );

// ---------------------------------------------------------------------------
// ShellProtocol.c (GoodEfiUiProtocol implementation)
// ---------------------------------------------------------------------------

EFI_STATUS
ShellProtocolInstall (
  VOID
  );

VOID
ShellProtocolUninstall (
  VOID
  );

/// A polling window is being destroyed: its undelivered queue + a synthetic
/// WM_DESTROY go to the frame's ghost list so a blocked WaitForEvent returns.
VOID
ShellProtocolNoteDestroy (
  IN SHELL_WINDOW  *Win
  );

/// Drop ghost events left over from a finished launch frame.
VOID
ShellProtocolPurgeFrame (
  IN UINTN  FrameId
  );

// ---------------------------------------------------------------------------
// Inline helpers shared by shell modules
// ---------------------------------------------------------------------------

#define SHELL_CLIENT_X(W)  \
  ((INT32)(((W)->Style & GOOD_EFI_WS_UTILITY) ? (W)->X : (W)->X + SHELL_BORDER))

#define SHELL_CLIENT_Y(W)  \
  ((INT32)(((W)->Style & GOOD_EFI_WS_UTILITY) ? (W)->Y : (W)->Y + SHELL_BORDER + SHELL_TITLEBAR_H))

#define MS_FROM_TICK(Tick)  ((UINT32)(Tick) * SHELL_TICK_MS)

#endif // __SHELL_INTERNAL_H__
