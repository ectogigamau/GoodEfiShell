/** @file
  EfiShell - runs the real EDK2 UEFI Shell (Shell.efi) inside a GoodEfiShell
  window.

  The window is a character grid. This application publishes a pseudo console
  (SimpleTextOut + SimpleTextIn + SimpleTextInEx) that renders into that grid,
  points gST->ConOut / gST->ConIn at it and starts Shell.efi, so the shell
  believes it owns the firmware console.

  Shell.efi blocks in gBS->WaitForEvent() on ConIn->WaitForKey, and the desktop
  only moves while somebody calls UiWait(), which is why simply running the
  shell from a GUI app cannot work. The trick used here is that the pseudo
  console's wait events stay signaled forever: the shell's WaitForEvent()
  returns at once and the keystroke read is where control comes back to us.
  ReadKeyStroke() drives the desktop with UiWait() until a key is really
  there, and returns EFI_NOT_READY when there is none, which is exactly what
  the shell's line editor expects (it just loops). The output path pumps a
  few times a second too, so the window keeps repainting while a command runs.

  Shell.efi is loaded from the \efishell folder of the volume this application
  was started from, then from the volume root, and failing both from wherever a
  shell that is already running came from. From a file it is loaded as a
  private copy, see SHELL_COPY_NAME. "-nostartup" is passed so the shell does
  not run the script that boots the desktop.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Guid/FileInfo.h>
#include <IndustryStandard/PeImage.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>
#include <Protocol/Shell.h>
#include <UiLib.h>

#define SHELL_APP_TITLE  L"UEFI Shell"
#define SHELL_FILE_NAME  L"\\efishell\\Shell.efi"
#define SHELL_OPTIONS    L"-nostartup"

//
// Grid geometry. Columns follow from the mono font advance, rows from its
// line height plus a pixel of padding so lines do not touch each other.
//
#define CELL_W      ((UINT32)gFontMono.MaxAdvance)
#define CELL_H      ((UINT32)gFontMono.LineHeight + 2)
#define GRID_X      6
#define GRID_Y      5
#define STATUS_H    UI_STATUS_H
#define MIN_COLS    20
#define MAX_COLS    200
#define ROWS_CAP    500

//
// Scroll wheel: rows moved by one notch.
//
#define WHEEL_ROWS  3

#define PUMP_MS     30   // one UiWait() slice while waiting for a keystroke
#define YIELD_MS    8    // how often output calls let the desktop repaint

#define TAB_WIDTH   8

#define ATTR_NORMAL  EFI_LIGHTGRAY | (EFI_BLACK << 4)

#define RGB(r, g, b)  UI_RGB (r, g, b)

//
// Colours for the 16 EFI text attributes; index 8..15 are the high-intensity
// variants. Matches the palette a physical console uses.
//
STATIC CONST UINT32  mPal[16] = {
  RGB (0x00, 0x00, 0x00), RGB (0x00, 0x00, 0xAA), RGB (0x00, 0xAA, 0x00), RGB (0x55, 0xAA, 0x00),
  RGB (0xAA, 0x00, 0x00), RGB (0xAA, 0x00, 0xAA), RGB (0xAA, 0x55, 0x00), RGB (0xAA, 0xAA, 0xAA),
  RGB (0x55, 0x55, 0x55), RGB (0x55, 0x55, 0xFF), RGB (0x55, 0xFF, 0x55), RGB (0x55, 0xFF, 0xFF),
  RGB (0xFF, 0x55, 0x55), RGB (0xFF, 0x55, 0xFF), RGB (0xFF, 0xFF, 0x55), RGB (0xFF, 0xFF, 0xFF)
};

STATIC CONST UINT32  mBgNormal = RGB (0x0C, 0x12, 0x1C);
STATIC CONST UINT32  mBgStatus = RGB (0x1B, 0x27, 0x36);
STATIC CONST UINT32  mBorder    = RGB (0x2A, 0x39, 0x4B);
STATIC CONST UINT32  mCaret     = RGB (0xD8, 0xE6, 0xF2);
STATIC CONST UINT32  mHintColor = RGB (0x66, 0x7A, 0x90);

// ---------------------------------------------------------------------------
// Character grid: one ring of lines holding the whole scrollback. The screen
// shows the last mRows lines; "mView" is how far the view is pulled back from
// the newest line.
// ---------------------------------------------------------------------------

typedef struct {
  CHAR16  Ch[MAX_COLS + 1];
  UINT8   At[MAX_COLS];
  UINT32  Len;
} GRID_LINE;

STATIC GRID_LINE          mLines[ROWS_CAP];
STATIC UINT64             mTotalLines = 0;     // lines produced, 1-based
STATIC UINT32             mCols       = 80;
STATIC UINT32             mRows       = 25;
STATIC UINT32             mFitRows    = 25;    // rows the window has room for
STATIC UINT32             mVisRows    = 25;    // grid rows actually drawn
STATIC BOOLEAN            mSizeFixed  = FALSE; // mCols/mRows are the console mode now
STATIC UINT32             mView       = 0;     // scrollback offset, 0 = newest
STATIC UINT8              mAttr       = ATTR_NORMAL;

STATIC UINT32             mWinW = 900;
STATIC UINT32             mWinH = 560;

//
// Dirty tracking: the UI protocol repaints whole windows and its events carry
// no rectangle, so changed lines are marked here and turned into one
// UiInvalidate() per output call.
//
STATIC UINT64             mDirtyLo, mDirtyHi;
STATIC BOOLEAN            mDirtyAny = FALSE;
STATIC UINT64             mCursorLine, mCursorCol;
STATIC UINT64             mPrevCursorLine, mPrevCursorCol;

// ---------------------------------------------------------------------------
// Keystrokes
// ---------------------------------------------------------------------------

typedef struct {
  EFI_KEY_DATA  Data;
} KEY_SLOT;

#define KEY_QUEUE  64

STATIC KEY_SLOT   mKeys[KEY_QUEUE];
STATIC UINT32     mKeyHead = 0;
STATIC UINT32     mKeyCount = 0;

STATIC UINT32     mShiftState = EFI_SHIFT_STATE_VALID;

//
// Notify registration for SimpleTextInEx. The shell's Ctrl+C monitor lives
// here; because WinHost cannot run periodic EFI timer events, notifications
// are matched synchronously while a keystroke is queued.
//
#define NOTIFY_MAX  12

typedef struct {
  EFI_KEY_DATA                     Match;
  EFI_KEY_NOTIFY_FUNCTION          Fn;
  VOID                             *Handle;
  BOOLEAN                          Used;
} KEY_NOTIFY;

STATIC KEY_NOTIFY  mNotify[NOTIFY_MAX];
STATIC UINT32      mNextNotifyHandle = 1;

STATIC INT32        mPumpDepth = 0;
STATIC UINT64       mLastYield = 0;
STATIC BOOLEAN      mChildRunning = FALSE;
STATIC BOOLEAN      mExitRequested = FALSE;
STATIC BOOLEAN      mExitTyped = FALSE;
STATIC UINT64       mExitSince = 0;
STATIC BOOLEAN      mQuit = FALSE;

//
// Set once the window is gone. Nothing may touch the drawing buffer after
// that: the desktop has freed it together with the window.
//
STATIC BOOLEAN      mDead = FALSE;

STATIC CHAR16       mFatalBuf[160];
STATIC CONST CHAR16 *mFatal = NULL;

STATIC GOOD_EFI_UI_PROTOCOL  *mUi = NULL;
STATIC GOOD_EFI_UI_WINDOW    mWin = NULL;
STATIC GOOD_EFI_UI_EVENT     mEvent;
STATIC UINT64             mTicks = 0;

STATIC EFI_SIMPLE_TEXT_OUTPUT_MODE       mOutMode;
STATIC EFI_HANDLE                        mConsoleHandle;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL   mConOut;
STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL    mConIn;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL mConInEx;
STATIC EFI_HANDLE                        mOutHandle = NULL;
STATIC EFI_HANDLE                        mInHandle = NULL;
STATIC UINT64                            mLastBreak = 0;
STATIC BOOLEAN                           mCaretOn = TRUE;
STATIC BOOLEAN                           mFocused = TRUE;
STATIC BOOLEAN                           mPaintAll = TRUE;

//
// What the window holds right now: the first grid line it was drawn from and
// the numbers the status bar text was built from. A flush compares against
// these to tell a redraw of one line from a redraw of the whole viewport.
//
STATIC INT64                             mLastTop = -1;
STATIC UINT64                            mStatusLines = MAX_UINT64;
STATIC UINT32                            mStatusView = MAX_UINT32;
STATIC CHAR16                            mExitText[96];

// The real console of this application, restored on the way out.
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL   *mRealConOut;
STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL    *mRealConIn;
STATIC EFI_HANDLE                        mRealOutHandle;
STATIC EFI_HANDLE                        mRealInHandle;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL   *mRealConErr;
STATIC EFI_HANDLE                        mRealErrHandle;

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------

STATIC
VOID
DrawRow (
  IN UINT32   *Px,
  IN UINT32   W,
  IN UINT32   H,
  IN UINT32   Row,
  IN UINT64   Abs
  );

STATIC
VOID
DrawStatus (
  IN UINT32  *Px,
  IN UINT32  W,
  IN UINT32  H
  );

STATIC
VOID
RepaintAll (
  VOID
  );

STATIC
VOID
ReleaseShellHost (
  VOID
  );

STATIC
VOID
HandleEvent (
  IN GOOD_EFI_UI_EVENT  *Ev
  );

STATIC
EFI_STATUS
ReadOneKey (
  OUT EFI_KEY_DATA  *KeyData
  );

STATIC
VOID
PumpOnce (
  IN UINT64  TimeoutMs
  );

STATIC
VOID
InjectLine (
  IN CONST CHAR16  *Line
  );

STATIC
VOID
RepaintStatus (
  VOID
  );

STATIC
VOID
RequestQuit (
  IN BOOLEAN  WindowGone
  );

// ---------------------------------------------------------------------------
// Time and dirty rectangles
// ---------------------------------------------------------------------------

STATIC
UINT64
NowMs (
  VOID
  )
{
  EFI_TIME  T;

  if ((gRT == NULL) || (gRT->GetTime (&T, NULL) != EFI_SUCCESS)) {
    return mTicks * PUMP_MS;
  }

  return DivU64x32 (T.Nanosecond, 1000000) + T.Second * 1000ULL + T.Minute * 60000ULL +
         T.Hour * 3600000ULL + (UINT64)T.Day * 86400000ULL + (UINT64)T.Year * 31536000000ULL;
}

STATIC
GRID_LINE *
SlotOf (
  IN UINT64  Abs
  )
{
  return &mLines[Abs % ROWS_CAP];
}

//
// Absolute index of the first line of the console's screen. A buffer that has
// not filled the screen yet starts at the top, the way a terminal does: the
// newest line sits under the older ones instead of being pushed down to the
// last row. Only once the output is longer than the screen does the view
// become bottom-anchored and follow what the shell writes.
//
STATIC
INT64
TopAbs (
  VOID
  )
{
  INT64  Top;

  Top = (INT64)mTotalLines + 1 - (INT64)mView - (INT64)mRows;
  return (Top < 1) ? 1 : Top;
}

//
// Pixel row that the first drawn grid row starts at. The console keeps the size
// it was started with, so the grid does not follow the window: what fits is
// taken from the bottom of the grid (see ViewTop) and the block itself sits at
// the bottom of the window too. A window taller than the grid gets spare room
// above it, a smaller one cuts rows off the top, and the row with the prompt is
// in both cases on screen.
//
STATIC
INT32
GridOriginY (
  VOID
  )
{
  return (INT32)GRID_Y + (INT32)(mFitRows - mVisRows) * (INT32)CELL_H;
}

//
// Absolute index of the first line drawn in the window. Of the console's screen
// the window shows its last rows, because that is where the shell is writing;
// a buffer shorter than the screen is shown from its first line instead, so the
// window never starts out empty above the output.
//
STATIC
INT64
ViewTop (
  VOID
  )
{
  INT64  Limit;

  Limit = (INT64)mTotalLines - (INT64)mView - (INT64)mVisRows + 1;
  if (Limit < 1) {
    Limit = 1;
  }

  return MIN (TopAbs () + (INT64)(mRows - mVisRows), Limit);
}

//
// Scroll indicator down the right edge: the thumb shows where the viewport
// sits inside the output produced so far. Both scrolling and fresh output
// move it, so it is repainted with every pass.
//
STATIC
VOID
PaintScrollBar (
  IN UINT32  *Px,
  IN UINT32  W,
  IN UINT32  H
  )
{
  INT64  Top;

  Top = ViewTop () - 1;

  if (Top < 0) {
    Top = 0;
  }

  UiScrollBar (
    Px, W, H,
    (INT32)W - 9,
    GridOriginY (),
    (INT32)H - (INT32)STATUS_H - GridOriginY () - 2,
    (UINT32)Top, (UINT32)mTotalLines, mVisRows
    );
}

//
// How far back the wheel may pull the view. What the window shows is the tail of
// the console's screen, so scrolling has to be able to walk the ring back to its
// oldest line with the last of those lines still in the last window row.
//
STATIC
UINT32
MaxView (
  VOID
  )
{
  UINT64  v;

  v = ROWS_CAP - mVisRows;
  if (mTotalLines + 1 > mVisRows) {
    v = MIN (v, mTotalLines + 1 - mVisRows);
  } else {
    v = 0;
  }

  return (UINT32)v;
}

STATIC
VOID
ClampView (
  VOID
  )
{
  if (mView > MaxView ()) {
    mView = MaxView ();
  }
}

STATIC
VOID
MarkDirty (
  IN UINT64  Lo,
  IN UINT64  Hi
  )
{
  if (!mDirtyAny) {
    mDirtyLo    = Lo;
    mDirtyHi    = Hi;
    mDirtyAny   = TRUE;
    return;
  }

  mDirtyLo = MIN (mDirtyLo, Lo);
  mDirtyHi = MAX (mDirtyHi, Hi);
}

//
// Draw everything marked dirty since the last call and tell the compositor.
// Drawing first and invalidating second means the screen never shows a frame
// that is older than the grid.
//
STATIC
VOID
FlushDirty (
  VOID
  )
{
  INT64        Top;
  INT64        Lo;
  INT64        Hi;
  INT64        Row;
  UINT32       *Px;
  UINT32       W;
  UINT32       H;
  GOOD_EFI_RECT   R;

  if (mDead) {
    mDirtyAny = FALSE;
    return;
  }

  if (!mDirtyAny) {
    return;
  }

  //
  // The caret is painted as part of its row, so both the row it left and the
  // row it sits on have to be redrawn.
  //
  MarkDirty (mPrevCursorLine, mPrevCursorLine + 1);
  MarkDirty (mCursorLine, mCursorLine + 1);
  mPrevCursorLine = mCursorLine;
  mDirtyAny = FALSE;

  if ((mWin == NULL) || EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  Top = ViewTop ();

  //
  // A scrolled grid is a different picture in every row: line N simply lives
  // one row higher now. Repainting only the dirty range would leave everything
  // above the new output where it was, so a scrolled viewport is redrawn whole.
  //
  if (Top == mLastTop) {
    Lo = MAX ((INT64)mDirtyLo, MAX (Top, 0));
    Hi = MIN ((INT64)mDirtyHi, Top + mVisRows);
  } else {
    Lo = MAX (Top, 0);
    Hi = Top + mVisRows;
  }

  mLastTop = Top;

  if (Hi > Lo) {
    for (Row = Lo; Row < Hi; Row++) {
      DrawRow (Px, W, H, (UINT32)(Row - Top), (UINT64)Row);
    }

    R.X = (INT32)(GRID_X - 1);
    R.Y = GridOriginY () + (INT32)(Lo - Top) * (INT32)CELL_H - 1;
    R.W = mCols * CELL_W + 2;
    R.H = (UINT32)(Hi - Lo) * CELL_H + 2;
    UiInvalidate (mWin, &R);
  }

  //
  // The scroll indicator column sits on top of the grid and moves with both
  // scrolling and growing output, so it is redrawn and presented each pass.
  //
  PaintScrollBar (Px, W, H);

  R.X = (INT32)W - 12;
  R.Y = GridOriginY () - 2;
  R.W = 12;
  R.H = (INT32)H - (INT32)STATUS_H - GridOriginY ();
  UiInvalidate (mWin, &R);

  //
  // The status bar counts the lines the shell has produced and shows how far
  // back the view is pulled, so it follows the output too.
  //
  if ((mTotalLines != mStatusLines) || (mView != mStatusView)) {
    DrawStatus (Px, W, H);

    R.X          = 0;
    R.Y          = (INT32)(H - STATUS_H);
    R.W          = (INT32)W;
    R.H          = STATUS_H;
    UiInvalidate (mWin, &R);
    mStatusLines = mTotalLines;
    mStatusView  = mView;
  }

  mPaintAll = FALSE;
}

//
// Switch the caret on or off and make the window agree: the rows it was drawn
// on, and the one it would have been drawn on, are redrawn without it.
//
STATIC
VOID
SetCaretVisible (
  IN BOOLEAN  On
  )
{
  if (mCaretOn == On) {
    return;
  }

  mCaretOn = On;

  if (mDead || (mWin == NULL)) {
    return;
  }

  MarkDirty (mPrevCursorLine, mPrevCursorLine + 1);
  MarkDirty (mCursorLine, mCursorLine + 1);
  FlushDirty ();
}

//
// Keep the mode's cursor fields in step. The shell reads Mode->CursorColumn and
// Mode->CursorRow directly and both are meant to be rows of the console's own
// screen, so they follow TopAbs (), not what the window happens to show.
//
STATIC
VOID
SyncMode (
  VOID
  )
{
  INT64  Row;

  Row = (INT64)mCursorLine - TopAbs ();
  if (Row < 0) {
    Row = 0;
  }

  if (Row > (INT64)(mRows - 1)) {
    Row = mRows - 1;
  }

  mOutMode.CursorColumn = (INT32)mCursorCol;
  mOutMode.CursorRow    = (INT32)Row;
}

// ---------------------------------------------------------------------------
// Grid primitives
// ---------------------------------------------------------------------------

STATIC
VOID
ClearLineAbs (
  IN UINT64  Abs
  )
{
  GRID_LINE  *Line;

  Line    = SlotOf (Abs);
  Line->Len  = 0;
  Line->Ch[0] = 0;
  MarkDirty (Abs, Abs + 1);
}

STATIC
VOID
NewLine (
  VOID
  )
{
  mCursorCol = 0;

  if (mCursorLine + 1 > mTotalLines) {
    mTotalLines = mCursorLine + 1;
    ClearLineAbs (mTotalLines);
    mView = 0;
  }

  mCursorLine++;
  ClampView ();

  if (((INT64)mCursorLine < TopAbs ()) || ((INT64)mCursorLine >= TopAbs () + mRows)) {
    //
    // The view was scrolled back while the shell kept printing; follow the
    // output again, otherwise the caret would sit outside the window.
    //
    mView = 0;
  }

  SyncMode ();
}

// ---------------------------------------------------------------------------
// Writing characters
// ---------------------------------------------------------------------------

STATIC
VOID
PutCell (
  IN CHAR16  Ch
  )
{
  GRID_LINE  *Line;
  UINT32     Col;
  UINT32     Idx;

  Line = SlotOf (mCursorLine);
  Col  = (UINT32)mCursorCol;

  if (Col >= mCols) {
    Col = mCols - 1;
  }

  if (Line->Len <= Col) {
    for (Idx = Line->Len; Idx <= Col; Idx++) {
      Line->Ch[Idx] = L' ';
      Line->At[Idx] = mAttr;
    }

    Line->Len = Col + 1;
  }

  Line->Ch[Col]       = Ch;
  Line->At[Col]       = mAttr;
  Line->Ch[Line->Len] = 0;

  MarkDirty (mCursorLine, mCursorLine + 1);
}

STATIC
VOID
PutCh (
  IN CHAR16  Ch
  )
{
  switch (Ch) {
    case 0x0007:                       // bell: nothing to ring
      return;
    case CHAR_BACKSPACE:
      if (mCursorCol > 0) {
        mCursorCol--;
      }

      SyncMode ();
      return;
    case CHAR_TAB:
      mCursorCol = MIN (mCols - 1, (mCursorCol / TAB_WIDTH + 1) * TAB_WIDTH);
      SyncMode ();
      return;
    case CHAR_LINEFEED:
    case 0x000B:                       // vertical tab
    case 0x000C:                       // form feed
      NewLine ();
      return;
    case CHAR_CARRIAGE_RETURN:
      mCursorCol = 0;
      SyncMode ();
      return;
    default:
      break;
  }

  if (Ch < L' ') {
    return;
  }

  PutCell (Ch);

  if (++mCursorCol >= mCols) {
    mCursorCol = 0;
    NewLine ();
  }

  SyncMode ();
}

STATIC
VOID
ClearVisible (
  VOID
  )
{
  INT64  Abs;
  INT64  Idx;

  Abs = TopAbs ();
  for (Idx = 0; Idx < (INT64)mRows; Idx++) {
    if ((Abs + Idx) >= 0) {
      ClearLineAbs ((UINT64)(Abs + Idx));
    }
  }
}

STATIC
VOID
ClearToEnd (
  VOID
  )
{
  GRID_LINE  *Line;
  UINT64     Abs;

  Line = SlotOf (mCursorLine);
  if (Line->Len > mCursorCol) {
    Line->Len = (UINT32)mCursorCol;
    Line->Ch[Line->Len] = 0;
  }

  MarkDirty (mCursorLine, mCursorLine + 1);

  for (Abs = mCursorLine + 1; Abs <= mTotalLines; Abs++) {
    ClearLineAbs (Abs);
  }

  mTotalLines = mCursorLine;
  ClampView ();
  SyncMode ();
}

STATIC
VOID
ClearToStart (
  VOID
  )
{
  GRID_LINE  *Line;
  INT64      Abs;
  INT64      Idx;

  Abs = TopAbs ();
  for (Idx = 0; Idx < (INT64)mCursorLine - Abs; Idx++) {
    if ((Abs + Idx) >= 0) {
      ClearLineAbs ((UINT64)(Abs + Idx));
    }
  }

  Line = SlotOf (mCursorLine);
  for (Idx = 0; Idx < (INT64)mCursorCol; Idx++) {
    if ((UINT64)Idx < Line->Len) {
      Line->Ch[Idx] = L' ';
    }
  }

  MarkDirty (mCursorLine, mCursorLine + 1);
}

// ---------------------------------------------------------------------------
// Pseudo SimpleTextOut
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
OutReset (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN BOOLEAN                          ExtendedVerification
  )
{
  if (ExtendedVerification) {
    return EFI_UNSUPPORTED;
  }

  mAttr    = ATTR_NORMAL;
  mTotalLines = 0;
  mView    = 0;
  ClearLineAbs (0);
  mCursorLine = 0;
  mCursorCol  = 0;

  mOutMode.Attribute    = mAttr;
  mOutMode.CursorVisible = TRUE;
  SyncMode ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutTestString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  return (String == NULL) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutQueryMode (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            ModeNumber,
  OUT UINTN                           *Columns,
  OUT UINTN                           *Rows
  )
{
  if ((This == NULL) || (Columns == NULL) || (Rows == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (ModeNumber != (UINTN)mOutMode.Mode) {
    return EFI_UNSUPPORTED;
  }

  *Columns = mCols;
  *Rows    = mRows;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutSetMode (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            ModeNumber
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return (ModeNumber == (UINTN)mOutMode.Mode) ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

STATIC
EFI_STATUS
EFIAPI
OutSetAttribute (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            Attribute
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  mAttr          = (UINT8)(Attribute & 0x7F);
  mOutMode.Attribute = (INT32)mAttr;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutClearScreen (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  mView = 0;
  ClearVisible ();
  mCursorLine = (UINT64)TopAbs ();
  mCursorCol  = 0;
  SyncMode ();
  FlushDirty ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutSetCursorPosition (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN UINTN                            Column,
  IN UINTN                            Row
  )
{
  INT64  Abs;

  if ((This == NULL) || (Column >= mCols) || (Row >= mRows)) {
    return EFI_INVALID_PARAMETER;
  }

  Abs = TopAbs () + (INT64)Row;
  if (Abs < 0) {
    Abs = 0;
  }

  mCursorLine = (UINT64)Abs;
  mCursorCol  = Column;

  if (mCursorLine > mTotalLines) {
    mTotalLines = mCursorLine;
  }

  ClampView ();
  SyncMode ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutEnableCursor (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN BOOLEAN                          Visible
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  mOutMode.CursorVisible = Visible;
  MarkDirty (mCursorLine, mCursorLine + 1);
  FlushDirty ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
OutOutputString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  if ((This == NULL) || (String == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  mDirtyAny = FALSE;

  while (*String != 0) {
    PutCh (*String++);
  }

  SyncMode ();
  FlushDirty ();

  //
  // Let the desktop paint while the shell produces a lot of text. Only the
  // outermost call pumps and only a few times a second: an UiWait() here can
  // re-enter this function through a repaint, and that would nest forever.
  //
  if ((mChildRunning != FALSE) && (mPumpDepth == 0) && ((NowMs () - mLastYield) >= YIELD_MS)) {
    mLastYield = NowMs ();
    PumpOnce (0);
  }

  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Pseudo SimpleTextIn / SimpleTextInEx
//
// The wait events are real EFI events that are signaled once and stay that
// way. The shell blocks on them with gBS->WaitForEvent(); because they never
// go unsignaled, that call returns immediately and the keystroke read below is
// where the desktop gets to run. ReadKeyStroke() returning EFI_NOT_READY when
// no key is queued is what the shell's line editor loops on.
// ---------------------------------------------------------------------------

STATIC
VOID
ShiftFromUi (
  IN  UINT32       UiShift,
  OUT UINT32       *EfiShift
  )
{
  UINT32  S;

  S = EFI_SHIFT_STATE_VALID;

  if ((UiShift & GOOD_EFI_KS_SHIFT_L) != 0) {
    S |= EFI_LEFT_SHIFT_PRESSED;
  }

  if ((UiShift & GOOD_EFI_KS_SHIFT_R) != 0) {
    S |= EFI_RIGHT_SHIFT_PRESSED;
  }

  if ((UiShift & GOOD_EFI_KS_CTRL_L) != 0) {
    S |= EFI_LEFT_CONTROL_PRESSED;
  }

  if ((UiShift & GOOD_EFI_KS_CTRL_R) != 0) {
    S |= EFI_RIGHT_CONTROL_PRESSED;
  }

  if ((UiShift & GOOD_EFI_KS_ALT_L) != 0) {
    S |= EFI_LEFT_ALT_PRESSED;
  }

  if ((UiShift & GOOD_EFI_KS_ALT_R) != 0) {
    S |= EFI_RIGHT_ALT_PRESSED;
  }

  if ((UiShift & GOOD_EFI_KS_LOGO) != 0) {
    S |= EFI_LEFT_LOGO_PRESSED;
  }

  *EfiShift = S;
}

//
// Keystroke notifications, matched synchronously. The shell registers its
// Ctrl+C and Ctrl+S monitors here; WinHost has no architectural timer, so a
// notification is fired while the keystroke is queued instead of from a
// periodic event.
//
// TRUE is returned when a handler took the keystroke. The SimpleTextInEx
// contract says a handler returning EFI_SUCCESS has consumed the key and
// ReadKeyStroke must not hand it out again, which is what keeps the "c" that
// the Ctrl+C monitor matched from also landing in the command line.
//
STATIC
BOOLEAN
FireKeyNotify (
  IN EFI_KEY_DATA  *Data
  )
{
  UINT32    I;
  BOOLEAN   Consumed;

  Consumed = FALSE;

  for (I = 0; I < NOTIFY_MAX; I++) {
    if (!mNotify[I].Used) {
      continue;
    }

    if ((mNotify[I].Match.Key.ScanCode != 0) &&
        (Data->Key.ScanCode != mNotify[I].Match.Key.ScanCode))
    {
      continue;
    }

    if ((mNotify[I].Match.Key.UnicodeChar != 0) &&
        (Data->Key.UnicodeChar != mNotify[I].Match.Key.UnicodeChar))
    {
      continue;
    }

    if ((mNotify[I].Match.KeyState.KeyShiftState != 0) &&
        ((Data->KeyState.KeyShiftState & mNotify[I].Match.KeyState.KeyShiftState) !=
         mNotify[I].Match.KeyState.KeyShiftState))
    {
      continue;
    }

    if (!EFI_ERROR (mNotify[I].Fn (Data))) {
      Consumed = TRUE;
    }
  }

  return Consumed;
}

STATIC
VOID
QueueKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  KEY_SLOT     *Slot;
  EFI_KEY_DATA Data;

  ShiftFromUi (Ev->ShiftState, &mShiftState);

  ZeroMem (&Data, sizeof (Data));
  Data.Key.UnicodeChar         = (CHAR16)Ev->Char;
  Data.Key.ScanCode            = (CHAR16)Ev->Scan;
  Data.KeyState.KeyShiftState  = mShiftState;
  Data.KeyState.KeyToggleState = 0;

  if (FireKeyNotify (&Data)) {
    return;
  }

  if (mKeyCount == KEY_QUEUE) {
    // a window nobody looks at: drop the oldest keystroke
    mKeyHead = (mKeyHead + 1) % KEY_QUEUE;
    mKeyCount--;
  }

  Slot = &mKeys[(mKeyHead + mKeyCount) % KEY_QUEUE];
  CopyMem (&Slot->Data, &Data, sizeof (Data));
  mKeyCount++;
}

//
// Take the queued keystroke, pumping the desktop until there is one. Never
// called with the pump depth already taken: a nested UiWait() from a repaint
// or from the desktop's own key read would recurse without end.
//
STATIC
EFI_STATUS
ReadOneKey (
  OUT EFI_KEY_DATA  *KeyData
  )
{
  if (mKeyCount == 0) {
    if (mPumpDepth > 0) {
      return EFI_NOT_READY;
    }

    for ( ; ; ) {
      PumpOnce (PUMP_MS);

      if (mKeyCount > 0) {
        break;
      }

      if (mQuit) {
        //
        // The window is going away and the shell is still reading: type it an
        // "exit" line, so that StartImage returns and this application can
        // leave its entry point. Without that the shell would keep prompting
        // on a console that no longer exists.
        //
        if (!mExitTyped) {
          mExitTyped = TRUE;
          InjectLine (L"exit\r");
        } else {
          gBS->Stall (20000);
        }
      }
    }
  }

  CopyMem (KeyData, &mKeys[mKeyHead], sizeof (*KeyData));
  mKeyHead = (mKeyHead + 1) % KEY_QUEUE;
  mKeyCount--;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
InReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (ExtendedVerification) {
    return EFI_UNSUPPORTED;
  }

  mKeyHead  = 0;
  mKeyCount = 0;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
InReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  EFI_KEY_DATA  Data;
  EFI_STATUS    Status;

  if ((This == NULL) || (Key == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = ReadOneKey (&Data);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Key->ScanCode    = Data.Key.ScanCode;
  Key->UnicodeChar = Data.Key.UnicodeChar;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
InExReset (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (ExtendedVerification) {
    return EFI_UNSUPPORTED;
  }

  mKeyHead  = 0;
  mKeyCount = 0;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
InExReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  if ((This == NULL) || (KeyData == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  return ReadOneKey (KeyData);
}

STATIC
EFI_STATUS
EFIAPI
InExSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN OUT EFI_KEY_TOGGLE_STATE           *KeyToggleState
  )
{
  if ((This == NULL) || (KeyToggleState == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((*KeyToggleState & EFI_TOGGLE_STATE_VALID) == 0) {
    return EFI_UNSUPPORTED;
  }

  //
  // Caps/Num/Scroll lock are not tracked here: the keystrokes carry their own
  // shift state, so the shell only needs the call to succeed.
  //
  *KeyToggleState &= (EFI_KEY_TOGGLE_STATE)(~EFI_TOGGLE_STATE_VALID);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
InExRegisterNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *Keydata OPTIONAL,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  UINT32  I;

  if ((This == NULL) || (KeyNotificationFunction == NULL) || (NotifyHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  for (I = 0; I < NOTIFY_MAX; I++) {
    if (!mNotify[I].Used) {
      mNotify[I].Used = TRUE;
      ZeroMem (&mNotify[I].Match, sizeof (mNotify[I].Match));
      if (Keydata != NULL) {
        CopyMem (&mNotify[I].Match, Keydata, sizeof (*Keydata));
      }

      mNotify[I].Fn     = KeyNotificationFunction;
      mNotify[I].Handle = (VOID *)(UINTN)(mNextNotifyHandle + I);
      *NotifyHandle     = mNotify[I].Handle;
      return EFI_SUCCESS;
    }
  }

  return EFI_OUT_OF_RESOURCES;
}

STATIC
EFI_STATUS
EFIAPI
InExUnregisterNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  UINT32  I;

  if ((This == NULL) || (NotificationHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  for (I = 0; I < NOTIFY_MAX; I++) {
    if (mNotify[I].Used && (mNotify[I].Handle == NotificationHandle)) {
      ZeroMem (&mNotify[I], sizeof (mNotify[I]));
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
VOID
ColorsOf (
  IN  UINT8   Attr,
  OUT UINT32  *Fg,
  OUT UINT32  *Bg
  )
{
  *Fg = mPal[Attr & 0x0F];
  *Bg = mPal[(Attr >> 4) & 0x07];
}

//
// One grid row: background runs and the text on top of them. A line shorter
// than the grid is filled with the current attribute's background so that
// overwritten output cannot leave leftovers.
//
STATIC
VOID
DrawRow (
  IN UINT32   *Px,
  IN UINT32   W,
  IN UINT32   H,
  IN UINT32   Row,
  IN UINT64   Abs
  )
{
  GRID_LINE  *Line;
  UINT32     Col;
  UINT32     Run;
  UINT32     End;
  UINT32     K;
  UINT32     N;
  UINT8      Attr;
  UINT32     Fg;
  UINT32     Bg;
  INT32      Y;
  INT32      X;
  INT32      Base;
  CHAR16     RunText[MAX_COLS + 1];
  BOOLEAN    Caret;

  Y    = GridOriginY () + (INT32)Row * (INT32)CELL_H;
  Base = Y + 1 + (INT32)gFontMono.Ascent;
  Line = SlotOf (Abs);
  End  = (Abs > mTotalLines) ? 0 : Line->Len;

  if (End > mCols) {
    End = mCols;
  }

  Caret = (BOOLEAN)((Abs == mCursorLine) && (mView == 0) && (mOutMode.CursorVisible != FALSE) && (mCaretOn != FALSE));

  Col = 0;
  while (Col < mCols) {
    Attr = (Col < End) ? Line->At[Col] : ATTR_NORMAL;

    Run = Col + 1;
    while (Run < mCols) {
      if (((Run < End) ? Line->At[Run] : ATTR_NORMAL) != Attr) {
        break;
      }

      Run++;
    }

    ColorsOf (Attr, &Fg, &Bg);
    X = (INT32)(GRID_X + (UINT64)Col * CELL_W);
    UiFillRect (Px, W, H, X, Y, (INT32)((Run - Col) * CELL_W), (INT32)CELL_H, Bg);

    N = 0;
    for (K = Col; K < Run; K++) {
      RunText[N++] = (K < End) ? Line->Ch[K] : L' ';
    }

    RunText[N] = 0;

    if (N != 0) {
      UiTextOut (Px, W, H, X, Base, RunText, &gFontMono, Fg);
    }

    Col = Run;
  }

  if (Caret) {
    UiFillRect (
      Px, W, H,
      (INT32)(GRID_X + (UINT64)mCursorCol * CELL_W),
      Y + (INT32)CELL_H - 3,
      (INT32)CELL_W,
      2,
      mCaret
      );
  }
}

STATIC
VOID
DrawStatus (
  IN UINT32  *Px,
  IN UINT32  W,
  IN UINT32  H
  )
{
  CHAR16  Text[160];

  if (mView != 0) {
    UnicodeSPrint (
      Text, sizeof (Text),
      L"Shell.efi   %ux%u   scrolled %u - scroll down for the prompt",
      mCols, mRows, mView
      );
  } else if (mFatal != NULL) {
    UnicodeSPrint (Text, sizeof (Text), L"Shell.efi   %s", mFatal);
  } else if (mChildRunning) {
    if (mVisRows < mRows) {
      UnicodeSPrint (
        Text, sizeof (Text),
        L"Shell.efi   %ux%u console   %u lines   %u of %u rows on screen",
        mCols, mRows, (UINT32)MIN (mTotalLines, 999999ULL), mVisRows, mRows
        );
    } else {
      UnicodeSPrint (
        Text, sizeof (Text),
        L"Shell.efi   %ux%u   %u lines   wheel scrolls the history",
        mCols, mRows, (UINT32)MIN (mTotalLines, 999999ULL)
        );
    }
  } else {
    UnicodeSPrint (Text, sizeof (Text), L"Shell.efi   %ux%u   shell ended - close this window", mCols, mRows);
  }

  UiStatusBarEx (
    Px, W, H,
    mBgStatus, mBorder, mHintColor, mHintColor,
    Text, NULL
    );
}

STATIC
VOID
RepaintAll (
  VOID
  )
{
  UINT32   *Px;
  UINT32   W;
  UINT32   H;
  UINT32   Row;
  INT64    Top;

  if (mDead || (mWin == NULL) || EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, mBgNormal);

  Top = ViewTop ();
  for (Row = 0; Row < mVisRows; Row++) {
    DrawRow (Px, W, H, Row, (UINT64)(Top + Row));
  }

  PaintScrollBar (Px, W, H);
  DrawStatus (Px, W, H);

  mDirtyAny       = FALSE;
  mPrevCursorLine = mCursorLine;
  mPaintAll       = FALSE;
  mLastTop        = Top;
  mStatusLines    = mTotalLines;
  mStatusView     = mView;
  UiInvalidate (mWin, NULL);
}

//
// Fit the grid to the client size. Before the shell starts the window decides
// what the console is; once it runs the console keeps that size for good, the
// way a real text mode does, and a resize only changes how much of the grid is
// on screen. The shell caches the mode in its screen logger and would fall over
// if the numbers it reads changed under its feet.
//
STATIC
VOID
FitGrid (
  IN UINT32  ClientW,
  IN UINT32  ClientH
  )
{
  UINT32  Fit;

  mWinW = ClientW;
  mWinH = ClientH;

  Fit = (ClientH - GRID_Y - STATUS_H - 4) / CELL_H;
  Fit = MIN (MAX (Fit, 1), ROWS_CAP);

  mFitRows = Fit;

  if (!mSizeFixed) {
    mCols = (ClientW - 2 * GRID_X) / CELL_W;
    mCols = MIN (MAX (mCols, MIN_COLS), MAX_COLS);
    mRows = MIN (MAX (Fit, 2), ROWS_CAP - 8);

    ClampView ();
    SyncMode ();
  }

  mVisRows  = MIN (mFitRows, mRows);

  //
  // How far back the wheel may pull the view depends on how many rows the window
  // shows, so a resize that took rows away can leave the view too deep.
  //
  ClampView ();

  mPaintAll = TRUE;
}

STATIC
VOID
RepaintStatus (
  VOID
  )
{
  UINT32   *Px;
  UINT32   W;
  UINT32   H;
  GOOD_EFI_RECT  R;

  if (mDead || (mWin == NULL) || EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  DrawStatus (Px, W, H);

  mStatusLines = mTotalLines;
  mStatusView  = mView;

  R.X = 0;
  R.Y = (INT32)(H - STATUS_H);
  R.W = W;
  R.H = STATUS_H;
  UiInvalidate (mWin, &R);
}

// ---------------------------------------------------------------------------
// Keystrokes in, break signals out
// ---------------------------------------------------------------------------

STATIC
VOID
PushKey (
  IN CHAR16  Ch,
  IN UINT32  Scan,
  IN UINT32  EfiShift
  )
{
  KEY_SLOT  *Slot;

  if (mKeyCount == KEY_QUEUE) {
    mKeyHead = (mKeyHead + 1) % KEY_QUEUE;
    mKeyCount--;
  }

  Slot = &mKeys[(mKeyHead + mKeyCount) % KEY_QUEUE];
  ZeroMem (Slot, sizeof (*Slot));
  Slot->Data.Key.UnicodeChar         = Ch;
  Slot->Data.Key.ScanCode            = (CHAR16)Scan;
  Slot->Data.KeyState.KeyShiftState  = EfiShift;
  mKeyCount++;
}

//
// Type a line into the shell as if it had been typed on the keyboard. Used to
// end the shell when its window is closed: "exit" is the one thing that
// always brings a shell back to its caller.
//
STATIC
VOID
InjectLine (
  IN CONST CHAR16  *Line
  )
{
  ShiftFromUi (0, &mShiftState);

  while (*Line != 0) {
    PushKey (*Line++, 0, mShiftState);
  }
}

//
// Closing the window has to end the shell. Step one is the "exit" line; if the
// shell is busy running a command, step two is its own break event, which is
// what Ctrl+C signals in a real shell. Step two repeats until StartImage
// returns - this application must not return from its entry point while the
// child still runs, because the child would then keep using a console that is
// already gone.
//
STATIC
VOID
BreakLadder (
  VOID
  )
{
  EFI_SHELL_PROTOCOL  *Shell;
  UINT64              Now;

  if (!mExitRequested || !mChildRunning) {
    return;
  }

  Now = NowMs ();

  if ((Now - mExitSince) < 1500) {
    return;
  }

  if ((Now - mLastBreak) < 500) {
    return;
  }

  mLastBreak = Now;

  Shell = NULL;
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiShellProtocolGuid, NULL, (VOID **)&Shell)) &&
      (Shell != NULL) && (Shell->ExecutionBreak != NULL))
  {
    gBS->SignalEvent (Shell->ExecutionBreak);
  }
}

//
// The window is going away. Everything else has to follow: the child shell
// reads and writes a console that lives in this application, so it must be
// finished before the entry point returns. "exit" is typed for it right away
// and BreakLadder below takes over when the shell is busy with a command.
//
// WindowGone is TRUE when the desktop destroyed the window (an app that
// ignores close requests is forced closed); after that no drawing call may
// touch the buffer any more.
//
STATIC
VOID
RequestQuit (
  IN BOOLEAN  WindowGone
  )
{
  mQuit = TRUE;

  if (WindowGone) {
    mDead = TRUE;
    mWin  = NULL;
  }

  if (!mChildRunning || mExitRequested) {
    return;
  }

  mExitRequested = TRUE;
  mExitSince     = NowMs ();
  mLastBreak     = mExitSince;

  if (!mDead) {
    UiSetTitle (mWin, L"UEFI Shell - stopping");
  }

  mExitTyped = TRUE;
  InjectLine (L"exit\r");
}

// ---------------------------------------------------------------------------
// The pump: one step of the desktop
// ---------------------------------------------------------------------------

STATIC
VOID
ScrollBy (
  IN INT32  Rows
  )
{
  INT64  v;
  INT64  OldTop;
  INT64  NewTop;
  INT64  Lo;
  INT64  Hi;

  v = (INT64)mView + Rows;
  if (v < 0) {
    v = 0;
  }

  if ((UINT64)v > MaxView ()) {
    v = MaxView ();
  }

  if ((UINT64)v == mView) {
    return;
  }

  //
  // The window slides over the ring, so both the old and the new view show
  // different text and both have to be redrawn.
  //
  OldTop = ViewTop ();
  mView  = (UINT32)v;
  NewTop = ViewTop ();

  Lo = MAX (MIN (OldTop, NewTop), 0);
  Hi = MIN (MAX (OldTop + mVisRows, NewTop + mVisRows), (INT64)mTotalLines + 1);

  SyncMode ();

  if (Hi > Lo) {
    MarkDirty ((UINT64)Lo, (UINT64)Hi);
    FlushDirty ();
  }

  RepaintStatus ();
}

STATIC
VOID
HandleEvent (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  switch (Ev->Type) {
    case WM_KEY_DOWN:
      if (mChildRunning) {
        if (mView != 0) {
          // typing always jumps back to the newest line
          mView = 0;
          SyncMode ();
          RepaintAll ();
        }

        QueueKey (Ev);
      } else {
        mQuit = TRUE;
      }

      break;

    case WM_MOUSE_WHEEL:
      if (Ev->Wheel > 0) {
        ScrollBy (WHEEL_ROWS);
      } else if (Ev->Wheel < 0) {
        ScrollBy (-WHEEL_ROWS);
      }

      break;

    case WM_SIZE:
      FitGrid (Ev->Width, Ev->Height);

      //
      // The desktop reallocates the client buffer and clears it to the window
      // background, so everything on screen is stale even when the grid itself
      // ended up the same size.
      //
      mPaintAll = TRUE;
      RepaintAll ();
      break;

    case WM_THEME_CHANGED:
      // colors changed: the whole window is stale
      mPaintAll = TRUE;
      RepaintAll ();
      break;

    case WM_PAINT:
      //
      // Only a window that really is out of date gets repainted here. Painting
      // ends in UiInvalidate(), and UiInvalidate() queues another WM_PAINT for
      // a polling window: answering every one of them with a repaint would keep
      // this application painting the same pixels as fast as it can, with the
      // shell's keystroke read waiting behind it. The client buffer is kept
      // up to date by the console writes, so otherwise there is nothing to do.
      //
      if (mPaintAll) {
        RepaintAll ();
      }

      break;

    case WM_TIMER:
      //
      // Caret blink. A caret belongs to the window the keyboard is on, so an
      // unfocused window shows none and the row that carried it is restored.
      //
      if (mChildRunning && mFocused && mOutMode.CursorVisible) {
        mCaretOn = (BOOLEAN)!mCaretOn;
        MarkDirty (mCursorLine, mCursorLine + 1);
        FlushDirty ();
      } else {
        SetCaretVisible (FALSE);
      }

      break;

    case WM_ACTIVATE:
      mFocused = (BOOLEAN)(Ev->Value != 0);
      SetCaretVisible (mFocused);
      break;

    case WM_SET_FOCUS:
      mFocused = TRUE;
      SetCaretVisible (TRUE);
      break;

    case WM_KILL_FOCUS:
      mFocused = FALSE;
      SetCaretVisible (FALSE);
      break;

    case WM_CLOSE:
      if (!mChildRunning) {
        mQuit = TRUE;
      } else {
        RequestQuit (FALSE);
      }

      break;

    case WM_SHUTDOWN:
      RequestQuit (FALSE);
      break;

    case WM_DESTROY:
      //
      // The desktop took the window away. It cannot be shown again, so the
      // terminal lets go of its claim on the console: keeping it would lock
      // every later window out of a shell that is no longer reachable.
      //
      ReleaseShellHost ();
      RequestQuit (TRUE);
      break;

    default:
      break;
  }
}

STATIC
VOID
PumpOnce (
  IN UINT64  TimeoutMs
  )
{
  EFI_STATUS  Status;

  mPumpDepth++;

  FlushDirty ();

  Status = UiWait (&mEvent, TimeoutMs);
  if (Status == EFI_NOT_FOUND) {
    // nothing of this application's is left to wait for: the window is gone
    RequestQuit (TRUE);
  } else if (!EFI_ERROR (Status) && (mEvent.Type != WM_NULL)) {
    HandleEvent (&mEvent);
  }

  BreakLadder ();
  mTicks++;

  mPumpDepth--;
}

// ---------------------------------------------------------------------------
// Console swap
// ---------------------------------------------------------------------------

STATIC EFI_HANDLE  mImage;
STATIC EFI_EVENT   mWaitKey = NULL;

//
// Wait notification for the pseudo console's keystroke events. The shell parks
// itself in WaitForEvent (FileHandlesReadLine and the console logger both do),
// and the desktop only runs while this application calls into it, so the wait
// has to be reported as ready: the keystroke itself is produced by the pump
// inside ReadOneKey(). A plain event cannot do this - CheckEvent() clears the
// signaled state when the wait succeeds, and the second wait would never be
// served again.
//
STATIC
VOID
EFIAPI
WaitKeyNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gBS->SignalEvent (Event);
}

STATIC
EFI_STATUS
ConsoleInstall (
  VOID
  )
{
  EFI_STATUS  Status;

  mRealConOut     = gST->ConOut;
  mRealConErr     = gST->StdErr;
  mRealConIn      = gST->ConIn;
  mRealOutHandle  = gST->ConsoleOutHandle;
  mRealErrHandle  = gST->StandardErrorHandle;
  mRealInHandle   = gST->ConsoleInHandle;

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_CALLBACK,
                  WaitKeyNotify,
                  NULL,
                  &mWaitKey
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&mOutMode, sizeof (mOutMode));
  mOutMode.MaxMode       = 0;
  mOutMode.Mode          = 0;
  mOutMode.Attribute     = ATTR_NORMAL;
  mOutMode.CursorColumn  = 0;
  mOutMode.CursorRow     = 0;
  mOutMode.CursorVisible = TRUE;

  ZeroMem (&mConOut, sizeof (mConOut));
  mConOut.Reset             = OutReset;
  mConOut.OutputString      = OutOutputString;
  mConOut.TestString        = OutTestString;
  mConOut.QueryMode         = OutQueryMode;
  mConOut.SetMode           = OutSetMode;
  mConOut.SetAttribute      = OutSetAttribute;
  mConOut.ClearScreen       = OutClearScreen;
  mConOut.SetCursorPosition = OutSetCursorPosition;
  mConOut.EnableCursor      = OutEnableCursor;
  mConOut.Mode              = &mOutMode;

  ZeroMem (&mConIn, sizeof (mConIn));
  mConIn.Reset         = InReset;
  mConIn.ReadKeyStroke = InReadKeyStroke;
  mConIn.WaitForKey    = mWaitKey;

  ZeroMem (&mConInEx, sizeof (mConInEx));
  mConInEx.Reset           = InExReset;
  mConInEx.ReadKeyStrokeEx = InExReadKeyStroke;
  mConInEx.SetState        = InExSetState;
  mConInEx.RegisterKeyNotify   = InExRegisterNotify;
  mConInEx.UnregisterKeyNotify = InExUnregisterNotify;
  mConInEx.WaitForKeyEx    = mWaitKey;

  Status = gBS->InstallProtocolInterface (
                  &mOutHandle,
                  &gEfiSimpleTextOutProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mConOut
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallProtocolInterface (
                  &mInHandle,
                  &gEfiSimpleTextInProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mConIn
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallProtocolInterface (
                  &mInHandle,
                  &gEfiSimpleTextInputExProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mConInEx
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  gST->ConOut              = &mConOut;
  gST->ConsoleOutHandle    = mOutHandle;
  gST->StdErr              = &mConOut;
  gST->StandardErrorHandle = mOutHandle;
  gST->ConIn               = &mConIn;
  gST->ConsoleInHandle     = mInHandle;

  //
  // The console is this size from now on for the rest of the session. The shell
  // copies the mode into its screen logger once and never expects it to move:
  // its history buffer is sized from those numbers, so a mode that changed
  // under it would run the logger past the end of that buffer.
  //
  mSizeFixed = TRUE;

  // the shell writes its prompt through the console it was started with
  mTotalLines   = 0;
  mCursorLine   = 0;
  mCursorCol    = 0;
  mView         = 0;
  mAttr         = ATTR_NORMAL;
  mPaintAll     = TRUE;
  return EFI_SUCCESS;
}

STATIC
VOID
ConsoleRestore (
  VOID
  )
{
  gST->ConOut              = mRealConOut;
  gST->ConsoleOutHandle    = mRealOutHandle;
  gST->StdErr              = mRealConErr;
  gST->StandardErrorHandle = mRealErrHandle;
  gST->ConIn               = mRealConIn;
  gST->ConsoleInHandle     = mRealInHandle;

  if (mInHandle != NULL) {
    gBS->UninstallProtocolInterface (mInHandle, &gEfiSimpleTextInputExProtocolGuid, &mConInEx);
    gBS->UninstallProtocolInterface (mInHandle, &gEfiSimpleTextInProtocolGuid, &mConIn);
    mInHandle = NULL;
  }

  if (mOutHandle != NULL) {
    gBS->UninstallProtocolInterface (mOutHandle, &gEfiSimpleTextOutProtocolGuid, &mConOut);
    mOutHandle = NULL;
  }

  if (mWaitKey != NULL) {
    gBS->CloseEvent (mWaitKey);
    mWaitKey = NULL;
  }
}

// ---------------------------------------------------------------------------
// Starting the shell
// ---------------------------------------------------------------------------

STATIC CHAR16  mOptions[] = SHELL_OPTIONS;

//
// Where Shell.efi is looked for, in order. The sub folder keeps the shell out
// of the Start menu, which lists every .efi in the volume root; the root is
// tried as well because that is where a file dropped onto the emulator lands.
//
STATIC CONST CHAR16  *mShellPaths[] = {
  SHELL_FILE_NAME,                          // \efishell\Shell.efi
  L"\\Shell.efi"                            // next to this application
};

//
// A shell loaded twice from the same file is one and the same module on this
// platform: the loader runs an image out of the DLL file it maps into the
// host process for source level debug (EmulatorPkg WinHost.c), so a second
// LoadImage of the same Shell.efi hands back the same code and the same
// global variables. The shell keeps everything in those globals - its console
// logger first of all - and when the child walks out of them it frees the
// logger the boot shell still prints through. The next print of the boot
// shell, its prompt included, trips an ASSERT in ConsoleLogger.c and takes
// the emulator down.
//
// So a child started from a file goes through a copy of it with one byte of
// its CodeView name changed: the loader then looks for a DLL that is not
// there, gives up on the mapping and runs the image out of its own relocated
// buffer - globals of its own, both shells intact. What it costs is source
// level debug of the child, and a file that lives only until LoadImage is
// through.
//
#define SHELL_COPY_NAME  L"ShellGui.efi"
#define SHELL_COPY_MAX   SIZE_16MB

STATIC
EFI_STATUS
FsRoot (
  IN  EFI_HANDLE         Volume,
  OUT EFI_FILE_PROTOCOL  **Root
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;

  *Root = NULL;

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
    return EFI_UNSUPPORTED;
  }

  return Fs->OpenVolume (Fs, Root);
}

STATIC
EFI_STATUS
ReadFileAll (
  IN  EFI_HANDLE    Volume,
  IN  CONST CHAR16  *Path,
  OUT VOID          **Data,
  OUT UINTN         *Size
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;
  EFI_FILE_INFO      *Info;
  UINTN              InfoSize;
  UINTN              Total;
  UINTN              Got;
  UINTN              Chunk;
  VOID               *Buffer;
  EFI_STATUS         Status;

  *Data = NULL;
  *Size = 0;

  Status = FsRoot (Volume, &Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 64;
  do {
    Info = AllocatePool (InfoSize);
    if (Info == NULL) {
      File->Close (File);
      Root->Close (Root);
      return EFI_OUT_OF_RESOURCES;
    }

    Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      FreePool (Info);
    }
  } while (Status == EFI_BUFFER_TOO_SMALL);

  if (EFI_ERROR (Status)) {
    File->Close (File);
    Root->Close (Root);
    return Status;
  }

  Total = (UINTN)Info->FileSize;
  FreePool (Info);

  if ((Total == 0) || (Total > SHELL_COPY_MAX)) {
    File->Close (File);
    Root->Close (Root);
    return EFI_UNSUPPORTED;
  }

  Buffer = AllocatePool (Total);
  if (Buffer == NULL) {
    File->Close (File);
    Root->Close (Root);
    return EFI_OUT_OF_RESOURCES;
  }

  Got    = 0;
  Status = EFI_SUCCESS;
  while (Got < Total) {
    Chunk  = Total - Got;
    Status = File->Read (File, &Chunk, (UINT8 *)Buffer + Got);
    if (EFI_ERROR (Status)) {
      break;
    }

    if (Chunk == 0) {
      Status = EFI_DEVICE_ERROR;      // the file stopped short of its size
      break;
    }

    Got += Chunk;
  }

  File->Close (File);
  Root->Close (Root);

  if (EFI_ERROR (Status)) {
    FreePool (Buffer);
    return Status;
  }

  *Data = Buffer;
  *Size = Total;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
WriteFileAll (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *Path,
  IN CONST VOID    *Data,
  IN UINTN         Size
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;
  UINTN              Bytes;
  EFI_STATUS         Status;

  Status = FsRoot (Volume, &Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // A leftover a previous session could not delete would keep its old tail
  // behind a shorter image, so it goes away first.
  if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
    File->Delete (File);              // the handle is closed by the delete
  }

  Status = Root->Open (
                 Root,
                 &File,
                 (CHAR16 *)Path,
                 EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                 0
                 );
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    return Status;
  }

  Bytes  = Size;
  Status = File->Write (File, &Bytes, (VOID *)Data);
  File->Close (File);
  Root->Close (Root);

  if (EFI_ERROR (Status)) {
    return Status;
  }

  return (Bytes == Size) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC
VOID
DeleteFile (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *Path
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;

  if (EFI_ERROR (FsRoot (Volume, &Root))) {
    return;
  }

  if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
    File->Delete (File);              // closes the handle; what stays, stays
  }

  Root->Close (Root);
}

STATIC
BOOLEAN
RvaToFileOffset (
  IN  EFI_IMAGE_SECTION_HEADER  *Sections,
  IN  UINT16                    Count,
  IN  UINT32                    Rva,
  OUT UINT32                    *Offset
  )
{
  UINT16  Index;

  for (Index = 0; Index < Count; Index++) {
    if ((Rva >= Sections[Index].VirtualAddress) &&
        (Rva < (UINT32)(Sections[Index].VirtualAddress + Sections[Index].Misc.VirtualSize)))
    {
      *Offset = Sections[Index].PointerToRawData + (Rva - Sections[Index].VirtualAddress);
      return TRUE;
    }
  }

  return FALSE;
}

//
// Change the first letter of the PDB path the image carries, so that the
// loader's hunt for the matching DLL comes up empty. A different letter and
// not a different case, because Windows paths ignore case. An image without
// a CodeView name has no DLL to be mapped in the first place and can be
// copied as it stands, which is why a miss is no trouble.
//
STATIC
EFI_STATUS
BreakPdbName (
  IN OUT VOID   *Data,
  IN     UINTN  Size
  )
{
  EFI_IMAGE_DOS_HEADER             *Dos;
  UINT8                            *Nt;
  EFI_IMAGE_FILE_HEADER            *FileHdr;
  UINT8                            *OptHdr;
  EFI_IMAGE_SECTION_HEADER         *Sections;
  EFI_IMAGE_DEBUG_DIRECTORY_ENTRY  *Entry;
  UINT8                            *Cv;
  CHAR8                            *Name;
  UINT32                           DebugRva;
  UINT32                           DebugSize;
  UINT32                           HeadersSize;
  UINT32                           DebugOff;
  UINT32                           CvOff;
  UINT32                           NameOff;
  UINTN                            Count;
  UINTN                            Index;
  UINT16                           Magic;

  if ((Size <= sizeof (EFI_IMAGE_DOS_HEADER)) ||
      (((EFI_IMAGE_DOS_HEADER *)Data)->e_magic != EFI_IMAGE_DOS_SIGNATURE))
  {
    return EFI_UNSUPPORTED;
  }

  Dos = (EFI_IMAGE_DOS_HEADER *)Data;
  if (((UINTN)Dos->e_lfanew + sizeof (EFI_IMAGE_NT_HEADERS64) > Size) ||
      (*(UINT32 *)((UINT8 *)Data + Dos->e_lfanew) != EFI_IMAGE_NT_SIGNATURE))
  {
    return EFI_UNSUPPORTED;
  }

  Nt      = (UINT8 *)Data + Dos->e_lfanew;
  FileHdr = (EFI_IMAGE_FILE_HEADER *)(Nt + sizeof (UINT32));
  OptHdr  = Nt + sizeof (UINT32) + sizeof (EFI_IMAGE_FILE_HEADER);
  Magic   = *(UINT16 *)OptHdr;

  if (Magic == EFI_IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
    DebugRva    = ((EFI_IMAGE_NT_HEADERS32 *)Nt)->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_DEBUG].VirtualAddress;
    DebugSize   = ((EFI_IMAGE_NT_HEADERS32 *)Nt)->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_DEBUG].Size;
    HeadersSize = ((EFI_IMAGE_NT_HEADERS32 *)Nt)->OptionalHeader.SizeOfHeaders;
  } else if (Magic == EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
    DebugRva    = ((EFI_IMAGE_NT_HEADERS64 *)Nt)->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_DEBUG].VirtualAddress;
    DebugSize   = ((EFI_IMAGE_NT_HEADERS64 *)Nt)->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_DEBUG].Size;
    HeadersSize = ((EFI_IMAGE_NT_HEADERS64 *)Nt)->OptionalHeader.SizeOfHeaders;
  } else {
    return EFI_UNSUPPORTED;
  }

  if ((DebugRva == 0) || (DebugSize < sizeof (EFI_IMAGE_DEBUG_DIRECTORY_ENTRY))) {
    return EFI_NOT_FOUND;
  }

  Sections = (EFI_IMAGE_SECTION_HEADER *)(OptHdr + FileHdr->SizeOfOptionalHeader);
  if (((UINTN)((UINT8 *)Sections - (UINT8 *)Data) +
       (UINTN)FileHdr->NumberOfSections * sizeof (EFI_IMAGE_SECTION_HEADER)) > Size)
  {
    return EFI_UNSUPPORTED;
  }

  // the debug directory sits either inside the headers, where its rva is its
  // file offset, or inside a section
  if (DebugRva < HeadersSize) {
    DebugOff = DebugRva;
  } else if (!RvaToFileOffset (Sections, FileHdr->NumberOfSections, DebugRva, &DebugOff)) {
    return EFI_NOT_FOUND;
  }

  if ((UINTN)DebugOff + DebugSize > Size) {
    return EFI_UNSUPPORTED;
  }

  Entry = (EFI_IMAGE_DEBUG_DIRECTORY_ENTRY *)((UINT8 *)Data + DebugOff);
  Count = DebugSize / sizeof (*Entry);

  for (Index = 0; Index < Count; Index++) {
    if ((Entry[Index].Type != EFI_IMAGE_DEBUG_TYPE_CODEVIEW) ||
        (Entry[Index].SizeOfData < 2 * sizeof (UINT32)))
    {
      continue;
    }

    if (Entry[Index].Characteristics == 0) {
      CvOff = Entry[Index].FileOffset;
    } else if (!RvaToFileOffset (Sections, FileHdr->NumberOfSections, Entry[Index].RVA, &CvOff)) {
      continue;
    }

    if (((UINTN)CvOff + 2 * sizeof (UINT32) > Size) ||
        ((UINTN)CvOff + Entry[Index].SizeOfData > Size))
    {
      continue;
    }

    Cv = (UINT8 *)Data + CvOff;

    //
    // CodeView records keep their name at a fixed distance behind the
    // header: signature, guid and age for RSDS, signature, offset,
    // signature and age for the older NB10.
    //
    if (*(UINT32 *)Cv == SIGNATURE_32 ('R', 'S', 'D', 'S')) {
      NameOff = 4 + 16 + 4;
    } else if (*(UINT32 *)Cv == SIGNATURE_32 ('N', 'B', '1', '0')) {
      NameOff = 4 + 4 + 4 + 4;
    } else {
      continue;
    }

    if (NameOff >= Entry[Index].SizeOfData) {
      continue;
    }

    Name = (CHAR8 *)(Cv + NameOff);
    if (((UINTN)((UINT8 *)Name - (UINT8 *)Data) + 1) > Size) {
      continue;
    }

    Name[0] = (Name[0] == 'Z') ? 'Y' : 'Z';
    return EFI_SUCCESS;
  }

  return EFI_NOT_FOUND;
}

//
// Load the shell from a private copy of one of the places it lives in.
//
STATIC
EFI_STATUS
LoadShellCopy (
  IN  EFI_HANDLE    Volume,
  IN  CONST CHAR16  *SourcePath,
  OUT EFI_HANDLE    *Image
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;
  CHAR16                    Dir[128];
  CHAR16                    CopyPath[160];
  VOID                      *Data;
  UINTN                     Size;
  UINTN                     DirLen;
  UINTN                     Index;
  EFI_STATUS                Status;

  *Image = NULL;

  DirLen = 0;
  for (Index = 0; SourcePath[Index] != 0; Index++) {
    if (SourcePath[Index] == L'\\') {
      DirLen = Index + 1;
    }
  }

  if (((DirLen + 1) * sizeof (CHAR16) > sizeof (Dir)) ||
      ((DirLen + StrLen (SHELL_COPY_NAME) + 1) * sizeof (CHAR16) > sizeof (CopyPath)))
  {
    return EFI_BAD_BUFFER_SIZE;
  }

  CopyMem (Dir, SourcePath, DirLen * sizeof (CHAR16));
  Dir[DirLen] = L'\0';
  UnicodeSPrint (CopyPath, sizeof (CopyPath), L"%s%s", Dir, SHELL_COPY_NAME);

  Status = ReadFileAll (Volume, SourcePath, &Data, &Size);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  (VOID)BreakPdbName (Data, Size);

  Status = WriteFileAll (Volume, CopyPath, Data, Size);
  FreePool (Data);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  FilePath = FileDevicePath (Volume, CopyPath);
  if (FilePath == NULL) {
    DeleteFile (Volume, CopyPath);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LoadImage (FALSE, mImage, FilePath, NULL, 0, Image);
  DEBUG ((
    DEBUG_ERROR,
    "EfiShell: LoadImage %s (private copy of %s) -> %r\n",
    ConvertDevicePathToText (FilePath, FALSE, FALSE),
    SourcePath,
    Status
    ));
  FreePool (FilePath);

  if (EFI_ERROR (Status)) {
    *Image = NULL;
  }

  // the image is in memory now; the file was only a way of getting a module
  // with globals of its own
  DeleteFile (Volume, CopyPath);

  return Status;
}

//
// A shell that is already running - the one the desktop was started from, or
// one launched earlier - carries the device path its file came from, which is
// a volume or a firmware volume. Loading that same file again is what makes
// the terminal work on a platform where no Shell.efi was placed next to it.
//
// Only a shell publishes the shell protocol on its own image handle, so that
// protocol is what identifies the handle to ask.
//
STATIC
EFI_DEVICE_PATH_PROTOCOL *
ShellPathFromMemory (
  VOID
  )
{
  EFI_HANDLE                 *Handles;
  EFI_DEVICE_PATH_PROTOCOL   *Path;
  EFI_STATUS                 Status;
  UINTN                      Count;
  UINTN                      Index;

  Handles = NULL;
  Count   = 0;
  Path    = NULL;

  if (EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiShellProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        )) ||
      (Handles == NULL) || (Count == 0)) {
    return NULL;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiLoadedImageDevicePathProtocolGuid,
                    (VOID **)&Path
                    );
    if (!EFI_ERROR (Status) && (Path != NULL)) {
      FreePool (Handles);
      return DuplicateDevicePath (Path);
    }
  }

  FreePool (Handles);
  return NULL;
}


//
// The volume this application runs from, which is where Shell.efi is looked
// for. The image handle alone is not enough: a file device path has to hang off
// the handle of the volume, and an image handle carries no device path.
//
STATIC
EFI_HANDLE
ThisVolume (
  VOID
  )
{
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;

  Loaded = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (mImage, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)) ||
      (Loaded == NULL)) {
    return NULL;
  }

  return Loaded->DeviceHandle;
}

STATIC
EFI_STATUS
StartChildShell (
  OUT EFI_HANDLE  *ImageOut
  )
{
  EFI_DEVICE_PATH_PROTOCOL   *FilePath;
  EFI_HANDLE                 Image;
  EFI_HANDLE                 Volume;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  EFI_STATUS                 Status;
  UINT32                     Index;

  *ImageOut = NULL;

  Volume = ThisVolume ();
  Image  = NULL;
  Status = EFI_NOT_FOUND;

  //
  // A private copy first: the note above SHELL_COPY_NAME is why the file
  // itself must not become the child on this platform.
  //
  for (Index = 0; (Volume != NULL) && (Image == NULL) && (Index < ARRAY_SIZE (mShellPaths)); Index++) {
    (VOID)LoadShellCopy (Volume, mShellPaths[Index], &Image);
  }

  //
  // A volume that would not take the copy - read only, or full - gets the
  // file itself: a terminal that works beats an exit that does not.
  //
  if (Image == NULL) {
    for (Index = 0; (Volume != NULL) && (Index < ARRAY_SIZE (mShellPaths)); Index++) {
      FilePath = FileDevicePath (Volume, mShellPaths[Index]);
      if (FilePath == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      Status = gBS->LoadImage (FALSE, mImage, FilePath, NULL, 0, &Image);
      DEBUG ((
        DEBUG_ERROR,
        "EfiShell: LoadImage %s -> %r\n",
        ConvertDevicePathToText (FilePath, FALSE, FALSE),
        Status
        ));
      FreePool (FilePath);

      if (!EFI_ERROR (Status) && (Image != NULL)) {
        break;
      }

      Image = NULL;
    }
  }

  //
  // Nothing next to this application: ask a shell that is already running
  // where its own file came from.
  //
  if (Image == NULL) {
    FilePath = ShellPathFromMemory ();
    if (FilePath != NULL) {
      Status = gBS->LoadImage (FALSE, mImage, FilePath, NULL, 0, &Image);
      DEBUG ((
        DEBUG_ERROR,
        "EfiShell: LoadImage %s (from a running shell) -> %r\n",
        ConvertDevicePathToText (FilePath, FALSE, FALSE),
        Status
        ));
      FreePool (FilePath);
      if (EFI_ERROR (Status)) {
        Image = NULL;
      }
    }
  }

  if (Image == NULL) {
    return EFI_NOT_FOUND;
  }

  Loaded = NULL;
  Status = gBS->HandleProtocol (Image, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (EFI_ERROR (Status)) {
    gBS->UnloadImage (Image);
    return Status;
  }
  //
  // "-nostartup": the volume this runs from holds the script that boots the
  // desktop, and a shell would happily run it again at start up.
  //
  Loaded->LoadOptions     = mOptions;
  Loaded->LoadOptionsSize = sizeof (mOptions);

  *ImageOut = Image;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Writing to the grid outside the child shell
//
// Used before the shell starts and after it ends. It goes straight into the
// grid, so it works whether or not the pseudo console is installed.
// ---------------------------------------------------------------------------

STATIC
VOID
WriteText (
  IN CONST CHAR16  *Text
  )
{
  mDirtyAny = FALSE;

  while (*Text != 0) {
    PutCh (*Text++);
  }

  SyncMode ();
  FlushDirty ();
}

//
// Record why the shell is not (or is no longer) running; the status bar shows
// it and the grid gets the same words.
//
STATIC
VOID
SetFatal (
  IN CONST CHAR16  *Text,
  IN EFI_STATUS    Status
  )
{
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (mFatalBuf, sizeof (mFatalBuf), L"%s (%r)", Text, Status);
  } else {
    UnicodeSPrint (mFatalBuf, sizeof (mFatalBuf), L"%s", Text);
  }

  mFatal = mFatalBuf;
}

// ---------------------------------------------------------------------------
// One terminal at a time
// ---------------------------------------------------------------------------

//
// The pseudo console is installed in the system table, and every image on this
// platform reads the same table, so a second window would take the keyboard
// away from the shell running in the first one. The window that gets here
// first claims a marker; later ones say so and go away. The marker is pool
// memory rather than part of this image because the image can be unloaded
// while the marker has to outlive it, and a claim left behind by a run that
// never said goodbye is recognised as dead and taken over.
//
#define HOST_MARKER_SIGNATURE  SIGNATURE_32 ('e','f','s','h')

typedef struct {
  UINT32   Signature;
  BOOLEAN  Alive;
} HOST_MARKER;

STATIC EFI_GUID  mHostMarkerGuid = {
  0x8f2b6a51, 0x0c4e, 0x4b17, { 0xa3, 0x2d, 0x5e, 0x77, 0x1c, 0x9b, 0x4f, 0x08 }
  };

STATIC EFI_HANDLE   mHostMarkerHandle;
STATIC HOST_MARKER  *mHostMarker;

//
// Returns TRUE when this window may host a shell.
//
STATIC
BOOLEAN
ClaimShellHost (
  VOID
  )
{
  HOST_MARKER  *Marker;

  Marker = NULL;
  if (!EFI_ERROR (gBS->LocateProtocol (&mHostMarkerGuid, NULL, (VOID **)&Marker)) &&
      (Marker != NULL) && (Marker->Signature == HOST_MARKER_SIGNATURE))
  {
    if (Marker->Alive) {
      return FALSE;
    }

    Marker->Alive = TRUE;                 // claim of a run that never finished
    mHostMarker   = Marker;
    return TRUE;
  }

  Marker = AllocateRuntimeZeroPool (sizeof (HOST_MARKER));
  if (Marker == NULL) {
    return TRUE;                          // out of memory is no reason to refuse
  }

  Marker->Signature = HOST_MARKER_SIGNATURE;
  Marker->Alive     = TRUE;

  if (EFI_ERROR (gBS->InstallProtocolInterface (
                        &mHostMarkerHandle,
                        &mHostMarkerGuid,
                        EFI_NATIVE_INTERFACE,
                        Marker
                        )))
  {
    FreePool (Marker);
    return TRUE;
  }

  mHostMarker = Marker;
  return TRUE;
}

STATIC
VOID
ReleaseShellHost (
  VOID
  )
{
  if (mHostMarker != NULL) {
    mHostMarker->Alive = FALSE;
    mHostMarker = NULL;
  }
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
  EFI_HANDLE  Child;
  UINTN       ExitDataSize;
  UINT32      *Px;
  UINT32      BufW;
  UINT32      BufH;
  UINT32      WinW;
  UINT32      WinH;

  mImage   = ImageHandle;
  (VOID)SystemTable;

  Status = UiConnect ();
  if (EFI_ERROR (Status) || (Ui () == NULL)) {
    Print (L"EfiShell: no GoodEfiShell desktop (%r)\r\n", Status);
    return EFI_UNSUPPORTED;
  }

  if (!ClaimShellHost ()) {
    Ui ()->MessageBox (
             Ui (),
             NULL,
             SHELL_APP_TITLE,
             L"UEFI Shell is already running in another window. Close that window first.",
             GOOD_EFI_MB_OK,
             NULL
             );
    return EFI_ALREADY_STARTED;
  }

  //
  // A window that is bigger than the desktop has its title bar and its status
  // bar pushed out of sight, so the terminal takes what the screen has room
  // for, up to the size it likes best.
  //
  WinW = 940;
  WinH = 540;
  {
    GOOD_EFI_UI_SYSTEM_INFO  Info;

    ZeroMem (&Info, sizeof (Info));
    if (!EFI_ERROR (UiGetInfo (&Info)) &&
        (Info.ScreenWidth > 480) && (Info.ScreenHeight > 400)) {
      WinW = MIN (WinW, Info.ScreenWidth - 24);
      WinH = MIN (WinH, Info.ScreenHeight - (UINT32)Info.TaskbarHeight - 64);
    }
  }

  Status = Ui ()->CreateWindow (
                   Ui (), SHELL_APP_TITLE, WinW, WinH,
                   GOOD_EFI_WS_RESIZABLE | GOOD_EFI_WS_NO_MAXIMIZE, NULL, NULL, &mWin
                   );
  if (EFI_ERROR (Status)) {
    Print (L"EfiShell: cannot open a window (%r)\r\n", Status);
    return Status;
  }

  if (!EFI_ERROR (UiGetBuffer (mWin, &Px, &BufW, &BufH))) {
    FitGrid (BufW, BufH);
  }

  // caret blink, and the pace the close ladder is checked at
  UiSetTimer (mWin, 1, 500, TRUE);
  RepaintAll ();

  //
  // The console the shell will use is installed first so that everything it
  // writes, including its own start-up messages, lands in the grid.
  //
  Status = ConsoleInstall ();
  if (EFI_ERROR (Status)) {
    SetFatal (L"cannot install the console", Status);
  } else {
    Child = NULL;
    Status = StartChildShell (&Child);
    if (EFI_ERROR (Status)) {
      SetFatal (L"Shell.efi not found (\\efishell\\Shell.efi)", Status);
    } else {
      mChildRunning = TRUE;
      RepaintStatus ();

      //
      // This is where the shell takes the thread. It only gives it back at
      // ReadKeyStroke() and on its way out, and both are where this
      // application drives the desktop.
      //
      ExitDataSize = 0;
      Status = gBS->StartImage (Child, &ExitDataSize, NULL);
      DEBUG ((DEBUG_ERROR, "EfiShell: the shell stopped with %r\n", Status));

      mChildRunning = FALSE;

      if (EFI_ERROR (Status)) {
        SetFatal (L"the shell stopped", Status);
      }
    }
  }

  ConsoleRestore ();

  if (mWin != NULL) {
    UiKillTimer (mWin, 1);
  }

  //
  // The output stays on screen until it is acknowledged, otherwise the window
  // would vanish with whatever the shell printed last.
  //
  if (!mQuit) {
    if (mFatal != NULL) {
      WriteText (mFatal);
      WriteText (L"\r\n");
    }

    WriteText (L"\r\nShell ended. Press any key to close this window.\r\n");

    while (!mQuit) {
      PumpOnce (PUMP_MS);
    }
  }

  //
  // StartImage has returned, so the child is out of the picture; its image is
  // left loaded because unloading could take away code the shell has left
  // behind. Nothing may draw into a window that is on its way out either.
  //
  mDead = TRUE;

  ReleaseShellHost ();

  Ui ()->DestroyWindow (Ui (), mWin);
  mWin = NULL;

  return EFI_SUCCESS;
}
