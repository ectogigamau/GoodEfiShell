/** @file
  GoodEfiShell chrome: the cached taskbar strip, the Start panel (search + app
  tiles + power), and the shell-owned modal message box.

  The taskbar and the start panel are rendered into small offscreen caches
  and copied into the screen mirror through the compositor.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Shell.h"
#include <Protocol/RealTimeClock.h>

#define TB_SLOT_W      40
#define TB_ICON        24
#define SM_W           460
#define SM_SEARCH_H    36
#define SM_TILE_W      100
#define SM_TILE_H      88
#define SM_GAP         6
#define SM_PAD         16
#define SM_COLS        4
#define SM_BTN_H       28

STATIC UINT32  *mTbBuf     = NULL;
STATIC BOOLEAN mTbValid    = FALSE;
STATIC INT32   mTbHover    = -999;          // cached hover state of the strip
STATIC BOOLEAN mClockOk    = FALSE;
STATIC EFI_TIME mClockCache;

//
// Clock string last shown in the taskbar strip. The pulse helper compares
// against it, so the clock area is only dirtied when HH:MM really changed:
// the display has minute resolution, dirtying it on every second tick would
// repaint identical pixels.
//
STATIC CHAR16  mClockShown[8];

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

STATIC
VOID
Pad2 (
  IN OUT CHAR16  *S,
  IN     UINTN   Pos,
  IN     UINT32  V
  )
{
  S[Pos + 0] = (CHAR16)(L'0' + (V / 10) % 10);
  S[Pos + 1] = (CHAR16)(L'0' + (V % 10));
}

STATIC
VOID
ClockText (
  OUT CHAR16  *S          // >= 6: "HH:MM"
  )
{
  EFI_STATUS  Status;

  S[0] = L'0';
  S[1] = L'0';
  S[2] = L':';
  S[3] = L'0';
  S[4] = L'0';
  S[5] = L'\0';

  if ((gShell.Tick % 20) == 0) {
    mClockOk = FALSE;                      // refetch about once a second
  }

  if (!mClockOk) {
    ZeroMem (&mClockCache, sizeof (mClockCache));
    Status = gRT->GetTime (&mClockCache, NULL);
    if (!EFI_ERROR (Status)) {
      mClockOk = TRUE;
    }

    // without a working RTC the clock simply stays at 00:00
  }

  Pad2 (S, 0, mClockCache.Hour);
  Pad2 (S, 3, mClockCache.Minute);
}

//
// Called once per pump tick. Returns TRUE exactly when the clock text is
// about to change; the caller dirties the clock area and the compositor -
// through the taskbar strip cache - shows the new minutes. The RTC is only
// re-read about once a second, and the strip is only repainted when the
// minute actually rolls (or the caches were invalidated).
//
BOOLEAN
ShellUiClockPulse (
  VOID
  )
{
  CHAR16  Text[8];

  ClockText (Text);
  if (StrCmp (mClockShown, Text) == 0) {
    return FALSE;
  }

  StrCpyS (mClockShown, ARRAY_COUNT (mClockShown), Text);
  mTbValid = FALSE;              // the clock is painted into the strip cache
  return TRUE;
}

// ---------------------------------------------------------------------------
// Taskbar layout + geometry (shared by paint and hit-test)
// ---------------------------------------------------------------------------

STATIC
INT32
TaskbarGroupX (
  VOID
  )
{
  INT32  Total = TB_SLOT_W * (1 + (INT32)gShell.TaskbarCount);
  INT32  X     = ((INT32)gShell.ScreenW - Total) / 2;

  if (X < 8) {
    X = 8;
  }

  return X;
}

INT32
ShellUiHitTestTaskbar (
  IN  INT32   ScreenX,
  IN  INT32   ScreenY,
  OUT INT32   *Slot
  )
{
  INT32  X;
  INT32  i;

  *Slot = -1;

  if (ScreenY < (INT32)(gShell.ScreenH - SHELL_TASKBAR_H)) {
    return HT_NONE;
  }

  X = TaskbarGroupX ();

  if (UiPtInRect (ScreenX, ScreenY, X, (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), TB_SLOT_W, SHELL_TASKBAR_H)) {
    return HT_TB_START;
  }

  for (i = 0; i < (INT32)gShell.TaskbarCount; i++) {
    if (UiPtInRect (ScreenX, ScreenY, X + (i + 1) * TB_SLOT_W,
                    (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), TB_SLOT_W, SHELL_TASKBAR_H))
    {
      *Slot = i;
      return HT_TB_APP;
    }
  }

  if (UiPtInRect (ScreenX, ScreenY, (INT32)gShell.ScreenW - 76,
                  (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), 70, SHELL_TASKBAR_H))
  {
    return HT_TB_CLOCK;
  }

  return HT_TASKBAR;
}

// ---------------------------------------------------------------------------
// Taskbar painting
// ---------------------------------------------------------------------------

STATIC
VOID
TaskbarRender (
  VOID
  )
{
  CONST UI_THEME  *T = UiThemeRef ();
  UINT32          W  = gShell.ScreenW;
  UINT32          H  = SHELL_TASKBAR_H;
  UINT32          *B = mTbBuf;
  INT32           X;
  INT32           i;
  CHAR16          Clock[8];

  // backdrop + top divider
  UiFillRect (B, W, H, 0, 0, (INT32)W, (INT32)H,
              T->Dark ? UI_RGB (0x1C, 0x1C, 0x1C) : UI_RGB (0xF2, 0xF2, 0xF2));
  UiFillRect (B, W, H, 0, 0, (INT32)W, 1,
              T->Dark ? UI_RGB (0x33, 0x33, 0x33) : UI_RGB (0xD0, 0xD0, 0xD0));

  X = TaskbarGroupX ();

  // start button (centered GoodEfi style); HoverTB == -2 means "over start"
  if (gShell.StartMenuOpen || (mTbHover == -2)) {
    UiFillRound (B, W, H, X + 3, (H - 36) / 2, TB_SLOT_W - 6, 36, 6,
                 T->Dark ? UI_RGB (0x3A, 0x3A, 0x3A) : UI_RGB (0xDD, 0xDD, 0xDD), 255);
  }

  // the stock glyph is light; darken it so it reads on the light taskbar
  ShellDrawIconScaledTint (B, W, H, X + (TB_SLOT_W - 24) / 2, (H - 24) / 2, 24, 24, &gIconStart,
                           T->Dark ? UI_RGB (0xE9, 0xED, 0xF2) : UI_RGB (0x24, 0x24, 0x24));

  // running apps
  for (i = 0; i < (INT32)gShell.TaskbarCount; i++) {
    INT32            x = X + (i + 1) * TB_SLOT_W;
    SHELL_WINDOW     *Win = gShell.Taskbar[i].Win;
    BOOLEAN          Active;
    BOOLEAN          Hovered = (mTbHover == i);

    Active = (Win != NULL) && (gShell.Focus == Win) && (Win->State != WIN_STATE_MINIMIZED);

    if (Hovered || Active) {
      UiFillRound (B, W, H, x + 3, (H - 36) / 2, TB_SLOT_W - 6, 36, 6,
                   T->Dark ? UI_RGB (0x3A, 0x3A, 0x3A) : UI_RGB (0xDD, 0xDD, 0xDD), 255);
    }

    if (Win != NULL) {
      ShellDrawIconScaled (B, W, H, x + (TB_SLOT_W - 24) / 2, (H - 24) / 2 - 1, 24, 24,
                           (gShell.Taskbar[i].Icon != NULL) ? gShell.Taskbar[i].Icon : &gIconExe);

      // running indicator pill
      {
        INT32  pw = Active ? 16 : 8;
        UiFillRound (B, W, H, x + (TB_SLOT_W - pw) / 2, (INT32)H - 5, pw, 3, 1,
                     Active ? T->Accent : T->TextSecondary, 255);
      }
    }
  }

  // clock
  ClockText (Clock);
  UiTextOutClipped (B, W, H, (INT32)W - 66, (INT32)H / 2 - 9, 56, Clock, &gFontUiSm,
                    T->TextPrimary, FALSE, 0);
}

STATIC
VOID
TaskbarEnsure (
  VOID
  )
{
  if (mTbBuf == NULL) {
    EFI_STATUS  Status;

    Status = gBS->AllocatePool (
                    EfiRuntimeServicesData,
                    (UINTN)gShell.ScreenW * SHELL_TASKBAR_H * sizeof (UINT32),
                    (VOID **)&mTbBuf
                    );
    if (EFI_ERROR (Status)) {
      mTbBuf = NULL;
      return;
    }
  }

  // Rebuild the strip cache on invalidation or hover change only. The clock
  // does not force a rebuild here any more: ShellUiClockPulse dirties the
  // clock area (and with it this strip) only when HH:MM actually changes.
  if (!mTbValid || (mTbHover != gShell.HoverTB)) {
    TaskbarRender ();
    mTbHover = gShell.HoverTB;
    mTbValid = TRUE;
  }
}

VOID
ShellUiInvalidateTaskbar (
  VOID
  )
{
  mTbValid = FALSE;
}

VOID
ShellUiCopyTaskbar (
  IN CONST DIRTY_RECT  *R
  )
{
  INT32  TbTop = (INT32)(gShell.ScreenH - SHELL_TASKBAR_H);
  INT32  y0, y1;

  // intersection of R with the taskbar band [TbTop, ScreenH)
  if ((R->Y + (INT32)R->H) <= TbTop) {
    return;
  }

  y0 = (R->Y > TbTop) ? R->Y : TbTop;
  y1 = R->Y + (INT32)R->H;
  if (y1 > (INT32)gShell.ScreenH) {
    y1 = (INT32)gShell.ScreenH;
  }

  TaskbarEnsure ();
  if (mTbBuf != NULL) {
    // buffer row 0 == screen row TbTop, so the source row is (y0 - TbTop)
    UiCopyRect (
      gShell.Screen, gShell.ScreenW, gShell.ScreenH,
      R->X, y0,
      mTbBuf, gShell.ScreenW, SHELL_TASKBAR_H,
      R->X, (UINT32)(y0 - TbTop),
      R->W, (UINT32)(y1 - y0)
      );
  }
}

// ---------------------------------------------------------------------------
// Start menu filter
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
NameMatches (
  IN CONST CHAR16  *Name,
  IN CONST CHAR16  *Frag
  )
{
  UINTN  i;
  UINTN  j;

  if (Frag[0] == L'\0') {
    return TRUE;
  }

  //
  // Case-insensitive subsequence match, the way the Windows 11 search box
  // behaves: every typed character must appear in the name in order, but
  // not necessarily adjacent, so "set" finds Settings and "is" finds
  // B(i)os S(et)up. A pure substring test made perfectly reasonable queries
  // look "broken" with an empty list.
  //
  j = 0;
  for (i = 0; (Name[i] != L'\0') && (Frag[j] != L'\0'); i++) {
    CHAR16  c = Name[i];
    CHAR16  f = Frag[j];

    if ((c >= L'A') && (c <= L'Z')) {
      c += 32;
    }

    if ((f >= L'A') && (f <= L'Z')) {
      f += 32;
    }

    if (c == f) {
      j++;
    }
  }

  return Frag[j] == L'\0';
}

VOID
ShellUiFilterStart (
  VOID
  )
{
  UINTN  n = 0;
  UINTN  i;

  for (i = 0; (i < gShell.AppCount) && (n < ARRAY_COUNT (gShell.SearchIdx)); i++) {
    if (NameMatches (gShell.Apps[i].Name, gShell.SearchText)) {
      gShell.SearchIdx[n++] = (INT32)i;
    }
  }

  gShell.SearchCount = (UINT32)n;
  if (gShell.StartSel >= n) {
    gShell.StartSel = 0;
  }
}

// ---------------------------------------------------------------------------
// Start panel geometry + layout
// ---------------------------------------------------------------------------

STATIC
UINT32
SmTileCount (
  VOID
  )
{
  return gShell.SearchCount;
}

//
// Tile scrolling: SmPanelHeight caps the panel at the screen height, so a
// long app list shows a window of rows and scrolls the rest behind it.
// The offset is measured in whole rows.
//
STATIC UINT32  mSmTopRow;

STATIC
UINT32
SmTotalRows (
  VOID
  )
{
  return (SmTileCount () + SM_COLS - 1) / SM_COLS;
}

//
// Tile viewport inside the panel: returns the number of whole rows that
// fit between the header and the power pill; fills the area rect when asked.
//
STATIC
UINT32
SmTileViewport (
  OUT INT32   *OPTIONAL  Y,
  OUT INT32   *OPTIONAL  H
  )
{
  INT32   px, py;
  UINT32  pw, ph;
  INT32   top;
  INT32   area;

  if ((Y != NULL) && (H != NULL)) {
    *Y = 0;
    *H = 0;
  }

  if (!ShellUiPanelRect (&px, &py, &pw, &ph)) {
    return 0;
  }

  top  = py + SM_PAD + SM_SEARCH_H + 12 + 20;
  area = (py + (INT32)ph - SM_PAD - 44 - SM_GAP) - top;

  if (area < 0) {
    area = 0;
  }

  if ((Y != NULL) && (H != NULL)) {
    *Y = top;
    *H = area;
  }

  return (UINT32)area / (SM_TILE_H + SM_GAP);
}

STATIC
VOID
SmClampScroll (
  VOID
  )
{
  UINT32  vis;
  UINT32  tot;

  vis = SmTileViewport (NULL, NULL);
  tot = SmTotalRows ();

  if (tot <= vis) {
    mSmTopRow = 0;
  } else if (mSmTopRow > tot - vis) {
    mSmTopRow = tot - vis;
  }
}

STATIC
BOOLEAN
SmRowVisible (
  IN UINT32  Row
  )
{
  UINT32  vis;

  vis = SmTileViewport (NULL, NULL);
  return (Row >= mSmTopRow) && (Row < mSmTopRow + vis);
}

//
// Keep the keyboard-selected tile inside the scrolled window.
//
STATIC
VOID
SmEnsureSelVisible (
  VOID
  )
{
  UINT32  vis;
  UINT32  row;

  vis = SmTileViewport (NULL, NULL);
  SmClampScroll ();

  if (vis == 0) {
    return;
  }

  row = gShell.StartSel / SM_COLS;

  if (row < mSmTopRow) {
    mSmTopRow = row;
  } else if (row >= mSmTopRow + vis) {
    mSmTopRow = row - vis + 1;
  }
}

STATIC
UINT32
SmPanelHeight (
  VOID
  )
{
  UINT32  n     = SmTileCount ();
  UINT32  rows  = (n + SM_COLS - 1) / SM_COLS;
  UINT32  h;

  if (rows == 0) {
    rows = 1;
  }

  h = SM_PAD + SM_SEARCH_H + 12 + 20 + rows * (SM_TILE_H + SM_GAP) + SM_GAP + 44 + SM_PAD;
  if (h > gShell.ScreenH - SHELL_TASKBAR_H - 12) {
    h = gShell.ScreenH - SHELL_TASKBAR_H - 12;
  }

  return h;
}

BOOLEAN
ShellUiPanelRect (
  OUT INT32   *X,
  OUT INT32   *Y,
  OUT UINT32  *W,
  OUT UINT32  *H
  )
{
  UINT32  h;

  if (!gShell.StartMenuOpen) {
    return FALSE;
  }

  h = SmPanelHeight ();
  *W = SM_W;
  *H = h;
  *X = ((INT32)gShell.ScreenW - (INT32)SM_W) / 2;
  if (*X < 4) {
    *X = 4;
  }

  *Y = (INT32)(gShell.ScreenH - SHELL_TASKBAR_H) - (INT32)h - 6;
  if (*Y < 4) {
    *Y = 4;
  }

  return TRUE;
}

STATIC
VOID
SmTileRect (
  IN  UINT32  Index,
  OUT INT32   *X,
  OUT INT32   *Y,
  OUT UINT32  *W,
  OUT UINT32  *H
  )
{
  INT32   px, py;
  UINT32  pw, ph;
  UINT32  col = Index % SM_COLS;
  UINT32  row = Index / SM_COLS;

  ShellUiPanelRect (&px, &py, &pw, &ph);

  if (row >= mSmTopRow) {
    row -= mSmTopRow;
  }

  *X = px + SM_PAD + (INT32)(col * (SM_TILE_W + SM_GAP));
  *Y = py + SM_PAD + SM_SEARCH_H + 12 + 20 + (INT32)(row * (SM_TILE_H + SM_GAP));
  *W = SM_TILE_W;
  *H = SM_TILE_H;
}

INT32
ShellUiHitTestPanel (
  IN  INT32   ScreenX,
  IN  INT32   ScreenY,
  OUT INT32   *Slot
  )
{
  INT32   px, py;
  UINT32  pw, ph;
  UINT32  n;
  UINT32  i;

  *Slot = -1;

  if (!ShellUiPanelRect (&px, &py, &pw, &ph)) {
    return HT_NONE;
  }

  // search box
  if (UiPtInRect (ScreenX, ScreenY, px + SM_PAD, py + SM_PAD, SM_W - 2 * SM_PAD, SM_SEARCH_H)) {
    return HT_SM_SEARCH;
  }

  // power button (bottom-left pill)
  if (UiPtInRect (ScreenX, ScreenY, px + SM_PAD, py + (INT32)ph - (INT32)SM_PAD - SM_BTN_H, 92, SM_BTN_H)) {
    return HT_SM_POWER;
  }

  n = SmTileCount ();
  for (i = 0; i < n; i++) {
    INT32   tx, ty;
    UINT32  tw, th;

    if (!SmRowVisible (i / SM_COLS)) {
      continue;
    }

    SmTileRect (i, &tx, &ty, &tw, &th);
    if (UiPtInRect (ScreenX, ScreenY, tx, ty, (INT32)tw, (INT32)th)) {
      *Slot = (INT32)i;
      return HT_SM_TILE;
    }
  }

  return HT_STARTMENU;
}

// ---------------------------------------------------------------------------
// Start panel painting
// ---------------------------------------------------------------------------

//
// Paints the start panel straight into the compositor's screen buffer. A
// cached RGBA sprite does not work here: the UiFill*/UiText* primitives blend
// RGB only and never set the source alpha byte, so UiDrawSprite would skip
// every pixel of such a sprite. Buffer clipping inside the primitives keeps
// the rounded corners showing whatever base was composited underneath.
//
STATIC
VOID
SmPaint (
  IN OUT UINT32  *B,
  IN     UINT32  BufW,
  IN     UINT32  BufH
  )
{
  CONST UI_THEME  *T = UiThemeRef ();
  INT32           px, py;
  UINT32          W, H;
  UINT32          n;
  UINT32          i;
  UINT32          Row;
  UINT32          Vis;
  INT32           tY;
  INT32           tH;

  if (!ShellUiPanelRect (&px, &py, &W, &H)) {
    return;
  }

  // card body
  UiFillRound (B, BufW, BufH, px, py, (INT32)W, (INT32)H, 10,
               T->Dark ? UI_RGB (0x2A, 0x2A, 0x2A) : UI_RGB (0xF6, 0xF6, 0xF6), 244);
  UiStrokeRound (B, BufW, BufH, px, py, (INT32)W, (INT32)H, 10, T->WindowBorder, 255);

  // search box
  UiFillRound (B, BufW, BufH, px + SM_PAD, py + SM_PAD, (INT32)W - 2 * SM_PAD, SM_SEARCH_H, 6,
               T->ControlBg, 255);
  UiStrokeRound (B, BufW, BufH, px + SM_PAD, py + SM_PAD, (INT32)W - 2 * SM_PAD, SM_SEARCH_H, 6,
                 T->ControlBorder, 255);
  ShellDrawIconScaledTint (B, BufW, BufH, px + SM_PAD + 10, py + SM_PAD + (SM_SEARCH_H - 16) / 2, 16, 16,
                           &gIconSearch, T->Dark ? UI_RGB (0xE9, 0xED, 0xF2) : T->TextSecondary);

  if (gShell.SearchText[0] != L'\0') {
    UiTextOutClipped (B, BufW, BufH, px + SM_PAD + 34, py + SM_PAD + 2, (INT32)W - 2 * SM_PAD - 44,
                      gShell.SearchText, &gFontUiSm, T->TextPrimary, TRUE, SM_SEARCH_H - 4);
  } else {
    UiTextOutClipped (B, BufW, BufH, px + SM_PAD + 34, py + SM_PAD + 2, (INT32)W - 2 * SM_PAD - 44,
                      L"Search apps", &gFontUiSm, T->TextDisabled, TRUE, SM_SEARCH_H - 4);
  }

  // "All apps" header
  UiTextOut (B, BufW, BufH, px + SM_PAD, py + SM_PAD + SM_SEARCH_H + 12 + (INT32)gFontUiMd.Ascent,
             L"All apps", &gFontUiMd, T->TextPrimary);

  // tiles (SmTileRect returns absolute screen coordinates)
  n = SmTileCount ();
  SmClampScroll ();
  Vis = SmTileViewport (&tY, &tH);

  for (i = 0; i < n; i++) {
    INT32            tx, ty;
    UINT32           tw, th;
    UINTN            AppIdx;
    CONST UI_SPRITE  *Icon;
    CONST CHAR16     *Name;
    BOOLEAN          Hovered = ((INT32)i == gShell.HoverTile);
    BOOLEAN          Sel     = (i == gShell.StartSel);

    Row = i / SM_COLS;

    if (Row < mSmTopRow) {
      continue;
    }

    if (Row >= mSmTopRow + Vis) {
      break;
    }

    SmTileRect (i, &tx, &ty, &tw, &th);

    AppIdx = (UINTN)gShell.SearchIdx[i];
    Icon   = gShell.Apps[AppIdx].Icon;
    Name   = gShell.Apps[AppIdx].Name;

    if (Hovered || Sel) {
      UiFillRound (B, BufW, BufH, tx, ty, (INT32)tw, (INT32)th, 6,
                   T->Dark ? UI_RGB (0x3A, 0x3A, 0x3A) : UI_RGB (0xE4, 0xE4, 0xE4), 255);
    }

    if (Icon != NULL) {
      ShellDrawIconScaled (B, BufW, BufH, tx + ((INT32)tw - 32) / 2, ty + 12, 32, 32, Icon);
    }

    UiTextOutClipped (B, BufW, BufH, tx + 6, ty + 52, (INT32)tw - 12, Name, &gFontUiSm,
                      T->TextPrimary, FALSE, 0);
  }

  if (n == 0) {
    UiTextOut (B, BufW, BufH, px + SM_PAD, py + (INT32)H / 2, L"No results", &gFontUiSm, T->TextSecondary);
  }

  //
  // Scroll indicator for a list taller than the panel (the panel height is
  // capped at the screen, the remaining rows scroll behind the thumb).
  //
  UiScrollBar (
    B, BufW, BufH,
    px + (INT32)W - 10,
    tY,
    tH,
    mSmTopRow, SmTotalRows (), Vis
    );

  // power pill
  {
    INT32  by = py + (INT32)H - SM_PAD - SM_BTN_H;

    UiFillRound (B, BufW, BufH, px + SM_PAD, by, 92, SM_BTN_H, 6,
                 (gShell.HoverTile == -2) ? T->ControlBgHover : T->ControlBg, 255);
    UiStrokeRound (B, BufW, BufH, px + SM_PAD, by, 92, SM_BTN_H, 6, T->ControlBorder, 255);
    ShellDrawIconScaledTint (B, BufW, BufH, px + SM_PAD + 8, by + 6, 16, 16, &gIconPower,
                             T->Dark ? UI_RGB (0xE9, 0xED, 0xF2) : T->TextSecondary);
    UiTextOutClipped (B, BufW, BufH, px + SM_PAD + 30, by + 1, 56, L"Power", &gFontUiSm,
                      T->TextPrimary, TRUE, SM_BTN_H - 2);
  }
}

VOID
ShellUiCopyPanel (
  IN CONST DIRTY_RECT  *R
  )
{
  INT32     px, py;
  UINT32    pw, ph;
  UI_RECTI  a, b, c;

  if (!gShell.StartMenuOpen) {
    return;
  }

  if (!ShellUiPanelRect (&px, &py, &pw, &ph)) {
    return;
  }

  a.X = R->X;
  a.Y = R->Y;
  a.W = (INT32)R->W;
  a.H = (INT32)R->H;
  b.X = px;
  b.Y = py;
  b.W = (INT32)pw;
  b.H = (INT32)ph;

  if (!UiIntersect (&a, &b, &c)) {
    return;
  }

  SmPaint (gShell.Screen, gShell.ScreenW, gShell.ScreenH);
}

// ---------------------------------------------------------------------------
// Start menu open / close
// ---------------------------------------------------------------------------

//
// Damage for a start menu state change. The panel card is the only visual
// element it draws (there is no dimming scrim outside it) and the open state
// also highlights the start button in the cached taskbar strip, so the dirty
// set is the panel rect (plus margin for the rounded corners) and the
// taskbar band - not the whole screen.
//
STATIC
VOID
MenuDamage (
  VOID
  )
{
  INT32    px, py;
  UINT32   pw, ph;

  if (ShellUiPanelRect (&px, &py, &pw, &ph)) {
    ShellDirty (px - 4, py - 4, pw + 8, ph + 8);
  }

  ShellDirty (0, (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), gShell.ScreenW, SHELL_TASKBAR_H);
}

//
// Re-run the app filter and repair the screen for the new panel geometry:
// the filtered set has a different number of rows, so both the old (often
// taller) rect and the new one have to be pushed.
//
STATIC
VOID
SmFilterRepaint (
  VOID
  )
{
  INT32    px, py;
  UINT32   pw, ph;
  BOOLEAN  Had;

  Had = ShellUiPanelRect (&px, &py, &pw, &ph);

  ShellUiFilterStart ();
  SmClampScroll ();

  if (Had) {
    ShellDirty (px - 4, py - 4, pw + 8, ph + 8);
  }

  MenuDamage ();
}

VOID
ShellStartMenu (
  IN BOOLEAN  Open
  )
{
  if (Open == gShell.StartMenuOpen) {
    if (!Open) {
      MenuDamage ();                       // repaint panel + taskbar
    }

    return;
  }

  MenuDamage ();                           // old state: erase a closing panel

  gShell.StartMenuOpen = Open;

  if (Open) {
    ShellScanApps ();                      // pick up freshly dropped .efi files
    gShell.SearchText[0] = L'\0';
    gShell.StartSel      = 0;
    mSmTopRow            = 0;
    ShellUiFilterStart ();
  }

  mTbValid = FALSE;                        // start button highlight follows the menu
  MenuDamage ();                           // new state: paint an opening panel
}

//
// Mouse wheel over the start panel (the shell routes it here while the menu
// is open): scroll the tile window by one row per notch.
//
VOID
ShellUiSmWheel (
  IN INT32  Delta
  )
{
  UINT32  Before;

  Before = mSmTopRow;

  if (Delta > 0) {
    if (mSmTopRow > 0) {
      mSmTopRow--;
    }
  } else if (Delta < 0) {
    mSmTopRow++;
    SmClampScroll ();
  }

  if (mSmTopRow != Before) {
    MenuDamage ();
  }
}

// ---------------------------------------------------------------------------
// Shell UI input
// ---------------------------------------------------------------------------

STATIC
VOID
LaunchAppByIndex (
  IN UINTN  AppIndex
  )
{
  CHAR16  Path[300];

  if (AppIndex >= gShell.AppCount) {
    return;
  }

  StrCpyS (Path, ARRAY_COUNT (Path), L"\\");
  StrCatS (Path, ARRAY_COUNT (Path), gShell.Apps[AppIndex].FileName);

  ShellStartMenu (FALSE);
  ShellQueueLaunch (gShell.Vols[gShell.Apps[AppIndex].VolIndex].Vol, Path);
}

STATIC
VOID
TaskbarAppClick (
  IN UINTN  Slot
  )
{
  SHELL_WINDOW  *Win;

  if (Slot >= gShell.TaskbarCount) {
    return;
  }

  Win = gShell.Taskbar[Slot].Win;
  if (Win == NULL) {
    return;
  }

  if ((gShell.Focus == Win) && (Win->State != WIN_STATE_MINIMIZED)) {
    gShell.Proto.ShowWindow (&gShell.Proto, Win, GOOD_EFI_SW_MINIMIZE);
  } else {
    gShell.Proto.ShowWindow (&gShell.Proto, Win, GOOD_EFI_SW_RESTORE);
  }
}

STATIC
EFI_STATUS
ConfirmExitShell (
  VOID
  )
{
  EFI_STATUS  Result;
  UINT32      Button;

  Result = ShellMessageBox (
             NULL,
             L"GoodEfiShell",
             L"Do you want to leave the graphical shell and return to the UEFI shell?",
             GOOD_EFI_MB_OKCANCEL,
             &Button
             );
  if (!EFI_ERROR (Result) && (Button == GOOD_EFI_MB_RESULT_OK)) {
    gShell.ExitRequested = TRUE;
  }

  return EFI_SUCCESS;
}

BOOLEAN
ShellUiMouseDown (
  IN INT32   X,
  IN INT32   Y,
  IN INT32   Hit,
  IN INT32   Slot
  )
{
  switch (Hit) {
    case HT_TB_START:
      ShellStartMenu (!gShell.StartMenuOpen);
      return TRUE;

    case HT_TB_CLOCK:
      ShellStartMenu (!gShell.StartMenuOpen);
      return TRUE;

    case HT_TB_APP:
      if (gShell.StartMenuOpen) {
        ShellStartMenu (FALSE);
      }

      TaskbarAppClick ((UINTN)Slot);
      return TRUE;

    case HT_SM_POWER:
      // the panel is painted over the dialog, and the first click meant for
      // a button would only close the menu
      ShellStartMenu (FALSE);
      ConfirmExitShell ();
      return TRUE;

    case HT_SM_TILE:
      if ((Slot >= 0) && ((UINT32)Slot < gShell.SearchCount)) {
        gShell.StartSel = (UINT32)Slot;
        LaunchAppByIndex ((UINTN)gShell.SearchIdx[Slot]);
      }

      return TRUE;

    case HT_SM_SEARCH:
      return TRUE;                          // keyboard is always captured

    case HT_STARTMENU:
      return TRUE;                          // clicked panel background

    default:
      break;
  }

  return FALSE;
}

BOOLEAN
ShellUiMouseUp (
  IN INT32   X,
  IN INT32   Y,
  IN INT32   Hit,
  IN INT32   Slot
  )
{
  // all shell chrome reacts on button-down; swallow the matching up so apps
  // behind the chrome never see half a click
  switch (Hit) {
    case HT_TB_START:
    case HT_TB_CLOCK:
    case HT_TB_APP:
    case HT_SM_POWER:
    case HT_SM_TILE:
    case HT_SM_SEARCH:
    case HT_STARTMENU:
      return TRUE;
    default:
      break;
  }

  X = X;
  Y = Y;
  Slot = Slot;
  return FALSE;
}

//
// The host delivers WM_CHAR verbatim as UnicodeChar, so a non-Latin keyboard
// layout (e.g. the Russian one) feeds this ASCII-only search box Cyrillic
// letters that can never match an app name. Map such a key onto the Latin
// letter printed on the same physical keycap (ЙЦУКЕН -> QWERTY): a user who
// forgot to switch layouts and types "BIOS" produces "ыщук" from the very
// keys, and searches for bios. Returns 0 when the key has no Latin twin.
//
STATIC
CHAR16
SmLatinKey (
  IN CHAR16  C
  )
{
  //
  // Russian lowercase letters, in ЙЦУКЕН key order, and the Latin letters
  // printed on the same physical keys. Ё / Ё sit on the ` key.
  //
  STATIC CONST CHAR16  Ru[] = {
    0x0439, 0x0446, 0x0443, 0x043A, 0x0435, 0x043D, 0x0433, 0x0448, 0x0449,
    0x0437, 0x0445, 0x044A, 0x0444, 0x044B, 0x0432, 0x0430, 0x043F, 0x0440,
    0x043E, 0x043B, 0x0434, 0x0436, 0x044D, 0x044F, 0x0447, 0x0441, 0x043C,
    0x0438, 0x0442, 0x044C, 0x044E, 0x0431, 0
  };
  STATIC CONST CHAR16  En[] = L"qwertyuiop[]asdfghjkl;z'xcvbnm,.";
  BOOLEAN  Upper;
  CHAR16   Low;
  CHAR16   R;
  UINTN    I;

  if (C == 0x0451) {                // ё
    return L'`';
  }

  if (C == 0x0401) {                // Ё
    return L'~';
  }

  Upper = FALSE;
  Low   = C;
  if ((C >= 0x0410) && (C <= 0x042F)) {          // А .. Я
    Upper = TRUE;
    Low   = (CHAR16)(C + 0x20);
  }

  for (I = 0; Ru[I] != 0; I++) {
    if (Ru[I] == Low) {
      R = En[I];
      if (Upper && (R >= L'a') && (R <= L'z')) {
        R = (CHAR16)(R - 32);
      }

      return R;
    }
  }

  return 0;
}

BOOLEAN
ShellUiStartKey (
  IN EFI_KEY_DATA  *Key
  )
{
  UINT32  n = gShell.SearchCount;

  //
  // The logo key itself is handled (edge-detected) by ShellRouteKey before
  // this point; nothing here has to care about it.
  //
  if (!gShell.StartMenuOpen) {
    return FALSE;
  }

  //
  // Enter is not in the ScanCode switch below: the host delivers it as
  // UnicodeChar 0x0D with ScanCode 0, and SCAN_CR is a character value, not
  // a scan code, so matching it there would be dead code.
  //
  if ((Key->Key.UnicodeChar == CHAR_CARRIAGE_RETURN) ||
      (Key->Key.UnicodeChar == CHAR_LINEFEED))
  {
    if (n > 0) {
      ShellMarkLaunchEnter ();                                       // see ShellMain.c
      LaunchAppByIndex ((UINTN)gShell.SearchIdx[gShell.StartSel]);   // closes the menu
    }

    return TRUE;
  }

  switch (Key->Key.ScanCode) {
    case SCAN_ESC:
      if (gShell.SearchText[0] != L'\0') {
        gShell.SearchText[0] = L'\0';
        SmFilterRepaint ();
      } else {
        ShellStartMenu (FALSE);
      }

      return TRUE;

    case SCAN_UP:
      if (n > SM_COLS) {
        gShell.StartSel = (gShell.StartSel + n - SM_COLS) % n;
        SmEnsureSelVisible ();
        MenuDamage ();
      }

      return TRUE;

    case SCAN_DOWN:
      if (n > SM_COLS) {
        gShell.StartSel = (gShell.StartSel + SM_COLS) % n;
        SmEnsureSelVisible ();
        MenuDamage ();
      }

      return TRUE;

    case SCAN_LEFT:
      if ((n > 0) && ((gShell.StartSel % SM_COLS) != 0)) {
        gShell.StartSel--;
        SmEnsureSelVisible ();
        MenuDamage ();
      }

      return TRUE;

    case SCAN_RIGHT:
      if ((n > 0) && (((gShell.StartSel + 1) % SM_COLS) != 0) && (gShell.StartSel + 1 < n)) {
        gShell.StartSel++;
        SmEnsureSelVisible ();
        MenuDamage ();
      }

      return TRUE;

    case SCAN_BACK_SPACE:
      {
        UINTN  len = StrLen (gShell.SearchText);

        if (len > 0) {
          gShell.SearchText[len - 1] = L'\0';
          SmFilterRepaint ();
        }
      }

      return TRUE;

    default:
      break;
  }

  if ((Key->Key.UnicodeChar >= L' ') && (Key->Key.UnicodeChar < 128)) {
    UINTN  len = StrLen (gShell.SearchText);

    if (len + 1 < ARRAY_COUNT (gShell.SearchText)) {
      gShell.SearchText[len]     = Key->Key.UnicodeChar;
      gShell.SearchText[len + 1] = L'\0';
      SmFilterRepaint ();
    }

    return TRUE;
  }

  {
    CHAR16  Latin = SmLatinKey (Key->Key.UnicodeChar);

    if (Latin != 0) {
      UINTN  len = StrLen (gShell.SearchText);

      if (len + 1 < ARRAY_COUNT (gShell.SearchText)) {
        gShell.SearchText[len]     = Latin;
        gShell.SearchText[len + 1] = L'\0';
        SmFilterRepaint ();
      }
    }
  }

  return TRUE;                               // start menu eats everything else
}

// ---------------------------------------------------------------------------
// Taskbar registration (used by the launcher)
// ---------------------------------------------------------------------------

INTN
ShellUiRegisterApp (
  IN SHELL_WINDOW     *Win,
  IN CONST CHAR16     *Name,
  IN CONST UI_SPRITE  *Icon
  )
{
  UINTN  I;

  for (I = 0; I < gShell.TaskbarCount; I++) {
    if (gShell.Taskbar[I].Win == Win) {
      return (INTN)I;
    }
  }

  if (gShell.TaskbarCount >= ARRAY_COUNT (gShell.Taskbar)) {
    return -1;
  }

  gShell.Taskbar[gShell.TaskbarCount].Win  = Win;
  gShell.Taskbar[gShell.TaskbarCount].Icon = Icon;
  StrCpyS (gShell.Taskbar[gShell.TaskbarCount].Name, 48, Name);
  gShell.TaskbarCount++;

  ShellUiInvalidateTaskbar ();
  ShellDirty (0, (INT32)(gShell.ScreenH - SHELL_TASKBAR_H), gShell.ScreenW, SHELL_TASKBAR_H);
  return (INTN)gShell.TaskbarCount - 1;
}

// ---------------------------------------------------------------------------
// Modal message box
// ---------------------------------------------------------------------------

typedef struct {
  CONST CHAR16  *Title;
  CONST CHAR16  *Text;
  UINT32        Style;
  UINT32        Result;
  UINT32        BtnCount;
  UINT32        BtnId[2];
  UINT32        BtnX[2];
  UINT32        BtnW[2];
  UINT32        BtnY;
  UINT32        BtnH;
  UINT32        HoverBtn;                  // index or 0xFFFFFFFF
  UINT32        CW;
  UINT32        CH;
} MSGBOX_CTX;

STATIC CONST CHAR16  *mBtnNames[2];

STATIC
UINT32
AdvSm (
  IN CHAR16  C
  )
{
  if ((C >= gFontUiSm.FirstChar) &&
      ((UINT32)(C - gFontUiSm.FirstChar) < gFontUiSm.CharCount))
  {
    return gFontUiSm.Advance[C - gFontUiSm.FirstChar];
  }

  return (UINT32)(gFontUiSm.MaxAdvance / 2);
}

//
// Greedy word-wrap of Text into at most MaxLines lines, each no wider than
// MaxW pixels (Segoe UI small metrics). When Store is TRUE, Lines[i] / Lens[i]
// receive the (start, length) of every line inside Text; the original string
// is never modified. Explicit '\n' always breaks; a word that no longer fits
// moves to the next line and is hard-broken only when a single word alone is
// wider than MaxW. Returns the number of produced lines.
//
STATIC
UINT32
WrapText (
  IN  CONST CHAR16  *Text,
  IN  UINT32        MaxW,
  IN  BOOLEAN       Store,
  OUT CONST CHAR16  **Lines,              // each entry: start..end via Lens
  OUT UINT32        *Lens,
  IN  UINT32        MaxLines
  )
{
  UINT32  Count;
  UINT32  Start;
  UINT32  Pos;
  UINT32  End;
  UINT32  Width;
  UINT32  WordW;
  UINT32  LastSpace;

  if (MaxW == 0) {
    MaxW = 1;
  }

  Count = 0;
  Start = 0;

  while ((Text[Start] != L'\0') && (Count < MaxLines)) {
    Pos       = Start;
    End       = Start;
    Width     = 0;
    WordW     = 0;
    LastSpace = (UINT32)-1;

    if (Text[Pos] == L'\n') {
      //
      // Empty line (consecutive newlines).
      //
      if (Store) {
        Lines[Count] = Text + Start;
        Lens[Count]  = 0;
      }

      Count++;
      Start = Pos + 1;
      continue;
    }

    while ((Text[Pos] != L'\0') && (Text[Pos] != L'\n')) {
      if (Text[Pos] == L' ') {
        //
        // The word finished here fits (it passed the per-char check), so
        // commit it plus the space and remember this space as a wrap point.
        //
        Width += WordW;
        WordW  = 0;
        if (Width != 0) {
          LastSpace = Pos;
        }

        Width += AdvSm (L' ');
        End = Pos + 1;
        Pos++;
        continue;
      }

      WordW += AdvSm (Text[Pos]);
      if (Width + WordW > MaxW) {
        break;                        // this word no longer fits
      }

      End = Pos + 1;
      Pos++;
    }

    if ((Text[Pos] == L'\0') || (Text[Pos] == L'\n')) {
      //
      // The rest of this physical line fits completely.
      //
      if (Store) {
        Lines[Count] = Text + Start;
        Lens[Count]  = Pos - Start;
      }

      Count++;
      Start = Pos + 1;
      break;
    }

    if (LastSpace != (UINT32)-1) {
      //
      // Wrap after the last fitting space; the oversized word retries on the
      // next line.
      //
      if (Store) {
        Lines[Count] = Text + Start;
        Lens[Count]  = LastSpace - Start;
      }

      Count++;
      Start = LastSpace + 1;
    } else {
      //
      // A single word wider than the box: hard-break after what fit,
      // always consuming at least one character to make progress.
      //
      UINT32  Cut = (End > Start) ? End : (Start + 1);

      if (Store) {
        Lines[Count] = Text + Start;
        Lens[Count]  = Cut - Start;
      }

      Count++;
      Start = Cut;
    }
  }

  return Count;
}

STATIC
EFI_STATUS
EFIAPI
MsgBoxProc (
  IN     GOOD_EFI_UI_WINDOW  Window,
  IN     VOID             *Context,
  IN OUT GOOD_EFI_UI_EVENT   *Event
  )
{
  MSGBOX_CTX        *Ctx = (MSGBOX_CTX *)Context;
  SHELL_WINDOW      *Win = ShellWindowFind (Window);
  CONST UI_THEME    *T   = UiThemeRef ();
  UINT32            *B;
  CONST CHAR16      *Lines[24];
  UINT32            Lens[24];
  UINT32            N;
  UINT32            i;

  if ((Win == NULL) || (Ctx == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Event->Type) {
    case WM_KEY_DOWN:
      if ((Event->Char == CHAR_CARRIAGE_RETURN) || (Event->Scan == SCAN_CR)) {
        Ctx->Result = (Ctx->HoverBtn < Ctx->BtnCount)
                        ? Ctx->BtnId[Ctx->HoverBtn] : Ctx->BtnId[0];
        gShell.ModalDone = TRUE;
      } else if ((Event->Char == CHAR_ESCAPE) || (Event->Scan == SCAN_ESC)) {
        Ctx->Result = (Ctx->BtnCount > 1) ? Ctx->BtnId[1] : Ctx->BtnId[0];
        gShell.ModalDone = TRUE;
      } else if ((Event->Char == CHAR_TAB) || (Event->Scan == SCAN_RIGHT) ||
                 (Event->Scan == SCAN_DOWN) || (Event->Scan == SCAN_LEFT) ||
                 (Event->Scan == SCAN_UP))
      {
        //
        // Tab / arrow keys cycle the highlighted button so the dialog can be
        // answered entirely from the keyboard. Shift+Tab and Left/Up walk
        // backwards.
        //
        if (Ctx->BtnCount > 0) {
          BOOLEAN  Back = ((Event->ShiftState & GOOD_EFI_KS_SHIFT) != 0) ||
                          (Event->Scan == SCAN_LEFT) || (Event->Scan == SCAN_UP);

          if (Ctx->HoverBtn >= Ctx->BtnCount) {
            Ctx->HoverBtn = Back ? Ctx->BtnCount - 1 : 0;
          } else {
            Ctx->HoverBtn = Back
                              ? (Ctx->HoverBtn + Ctx->BtnCount - 1) % Ctx->BtnCount
                              : (Ctx->HoverBtn + 1) % Ctx->BtnCount;
          }
        }
      } else {
        break;
      }

      // fall through to repaint

    case WM_MOUSE_MOVE:
    case WM_MOUSE_DOWN:
      if (Event->Type != WM_KEY_DOWN) {
        UINT32  NewHover = 0xFFFFFFFF;

        for (i = 0; i < Ctx->BtnCount; i++) {
          if (UiPtInRect ((INT32)Event->X, (INT32)Event->Y,
                          (INT32)Ctx->BtnX[i], (INT32)Ctx->BtnY,
                          (INT32)Ctx->BtnW[i], (INT32)Ctx->BtnH))
          {
            NewHover = i;
            break;
          }
        }

        if ((Event->Type == WM_MOUSE_DOWN) && (NewHover != 0xFFFFFFFF)) {
          Ctx->Result = Ctx->BtnId[NewHover];
          gShell.ModalDone = TRUE;
        }

        if ((Ctx->HoverBtn == NewHover) && (Event->Type == WM_MOUSE_MOVE)) {
          break;                              // no visual change
        }

        Ctx->HoverBtn = NewHover;
      }
      // fall through to repaint

    case WM_MOUSE_UP:
    case WM_PAINT:
    case WM_SIZE:
      B = Win->Buf;
      if (B == NULL) {
        break;
      }

      UiFillRect (B, Ctx->CW, Ctx->CH, 0, 0, (INT32)Ctx->CW, (INT32)Ctx->CH, T->WindowBg);

      N = WrapText (Ctx->Text, Ctx->CW - 60, TRUE, Lines, Lens, ARRAY_COUNT (Lines));
      {
        INT32  y = 18;

        for (i = 0; (i < N) && (i < 24); i++) {
          CHAR16  Row[300];
          UINT32  j;
          UINT32  L = Lens[i];

          if (L > ARRAY_COUNT (Row) - 1) {
            L = ARRAY_COUNT (Row) - 1;
          }

          for (j = 0; j < L; j++) {
            Row[j] = Lines[i][j];
          }

          Row[L] = L'\0';
          UiTextOut (B, Ctx->CW, Ctx->CH, 30, y + (INT32)gFontUiSm.Ascent, Row, &gFontUiSm, T->TextPrimary);
          y += (INT32)gFontUiSm.LineHeight + 3;
        }
      }

      // buttons
      for (i = 0; i < Ctx->BtnCount; i++) {
        UINT32  Cbg;
        UINT32  CTxt;

        if (i == 0) {                        // default button = accent
          Cbg  = (Ctx->HoverBtn == i) ? UiLerpColor (T->Accent, UI_RGB (255, 255, 255), 32) : T->Accent;
          CTxt = T->AccentText;
        } else {
          Cbg  = (Ctx->HoverBtn == i) ? T->ControlBgHover : T->ControlBg;
          CTxt = T->TextPrimary;
        }

        UiFillRound (B, Ctx->CW, Ctx->CH, (INT32)Ctx->BtnX[i], (INT32)Ctx->BtnY,
                     (INT32)Ctx->BtnW[i], (INT32)Ctx->BtnH, 4, Cbg, 255);
        UiStrokeRound (B, Ctx->CW, Ctx->CH, (INT32)Ctx->BtnX[i], (INT32)Ctx->BtnY,
                       (INT32)Ctx->BtnW[i], (INT32)Ctx->BtnH, 4, T->ControlBorder, 255);
        {
          UINT32  Tw = UiTextWidth (&gFontUiSm, mBtnNames[Ctx->BtnId[i]]);
          UiTextOut (
            B, Ctx->CW, Ctx->CH,
            (INT32)(Ctx->BtnX[i] + (Ctx->BtnW[i] - Tw) / 2),
            (INT32)(Ctx->BtnY + Ctx->BtnH / 2 + gFontUiSm.Ascent / 2 - 1),
            mBtnNames[Ctx->BtnId[i]], &gFontUiSm, CTxt
            );
        }
      }

      ShellDirtyWindow (Win);
      break;

    case WM_CLOSE:
      Ctx->Result = (Ctx->BtnCount > 1) ? Ctx->BtnId[1] : Ctx->BtnId[0];
      gShell.ModalDone = TRUE;
      gShell.Proto.DestroyWindow (&gShell.Proto, Window);
      break;

    case WM_DESTROY:
      // pointer may still "hover" a destroyed button
      break;

    default:
      break;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
ShellMessageBox (
  IN  SHELL_WINDOW  *Parent OPTIONAL,
  IN  CONST CHAR16  *Title,
  IN  CONST CHAR16  *Text,
  IN  UINT32        Style,
  OUT UINT32        *Button
  )
{
  MSGBOX_CTX      Ctx;
  SHELL_WINDOW    *Win;
  CONST CHAR16    *Lines[24];
  UINT32          Lens[24];
  UINT32          N;
  UINT32          TextW;
  UINT32          Cw;
  UINT32          Ch;
  UINT32          FrameW;
  UINT32          FrameH;
  INT32           X, Y;

  if (Button != NULL) {
    *Button = GOOD_EFI_MB_RESULT_CANCEL;
  }

  mBtnNames[0] = (Style == GOOD_EFI_MB_YESNO) ? L"Yes" : L"OK";
  mBtnNames[1] = (Style == GOOD_EFI_MB_YESNO) ? L"No"  : L"Cancel";

  // measure
  ZeroMem (&Ctx, sizeof (Ctx));
  Ctx.Title  = Title;
  Ctx.Text   = Text;
  Ctx.Style  = Style;
  Ctx.Result = 0xFFFFFFFF;
  Ctx.HoverBtn = 0;              // default button starts highlighted: Enter
                                 // answers immediately and Tab has a visible
                                 // starting point (mouse move overrides it)

  TextW = 0;
  N     = 0;
  {
    // widest single word + total wrapped estimate
    CONST CHAR16  *p = Text;

    while (*p != L'\0') {
      UINT32  w = 0;

      while ((*p != L'\0') && (*p != L' ') && (*p != L'\n')) {
        w += ((UINT8)gFontUiSm.Advance[
                ((*p - gFontUiSm.FirstChar) < gFontUiSm.CharCount)
                  ? (*p - gFontUiSm.FirstChar) : 0]);
        p++;
      }

      if (w > TextW) {
        TextW = w;
      }

      while ((*p == L' ') || (*p == L'\n')) {
        p++;
      }
    }
  }

  Cw = TextW + 80;
  if (Cw < 340) {
    Cw = 340;
  }

  if (Cw > 520) {
    Cw = 520;
  }

  N = WrapText (Text, Cw - 60, FALSE, Lines, Lens, ARRAY_COUNT (Lines));
  if (N > 24) {
    N = 24;
  }

  Ch = 18 + N * (gFontUiSm.LineHeight + 3) + 20 + 34 + 16;

  Ctx.CW = Cw;
  Ctx.CH = Ch;
  Ctx.BtnCount  = (Style == GOOD_EFI_MB_OK) ? 1 : 2;
  Ctx.BtnId[0]  = (Style == GOOD_EFI_MB_YESNO) ? GOOD_EFI_MB_RESULT_YES : GOOD_EFI_MB_RESULT_OK;
  Ctx.BtnId[1]  = (Style == GOOD_EFI_MB_YESNO) ? GOOD_EFI_MB_RESULT_NO  : GOOD_EFI_MB_RESULT_CANCEL;
  Ctx.BtnW[0]   = 120;
  Ctx.BtnW[1]   = 120;
  Ctx.BtnH      = 34;
  Ctx.BtnY      = Ch - 16 - 34;

  //
  // Right-aligned button row, GoodEfi order: OK left of Cancel. (BtnX is part of
  // the painted and hit-tested geometry, so it must be laid out here; leaving
  // it zeroed put both buttons on top of the text.)
  //
  if (Ctx.BtnCount == 1) {
    Ctx.BtnX[0] = Cw - 16 - Ctx.BtnW[0];
  } else {
    Ctx.BtnX[1] = Cw - 16 - Ctx.BtnW[1];
    Ctx.BtnX[0] = Ctx.BtnX[1] - 8 - Ctx.BtnW[0];
  }

  FrameW = Cw + 2 * SHELL_BORDER;
  FrameH = Ch + 2 * SHELL_BORDER + SHELL_TITLEBAR_H;

  X = ((INT32)gShell.ScreenW - (INT32)FrameW) / 2;
  Y = ((INT32)gShell.ScreenH - SHELL_TASKBAR_H - (INT32)FrameH) / 2;
  if (Parent != NULL) {
    INT32  Px = Parent->X + ((INT32)Parent->W - (INT32)FrameW) / 2;
    INT32  Py = Parent->Y + ((INT32)Parent->H - (INT32)FrameH) / 2;

    if ((Px > 0) && (Py > 0) && (Px + (INT32)FrameW < (INT32)gShell.ScreenW)) {
      X = Px;
    }

    if (Py > 0 && (Py + (INT32)FrameH < (INT32)(gShell.ScreenH - SHELL_TASKBAR_H))) {
      Y = Py;
    }
  }

  Win = ShellWindowAlloc ();
  if (Win == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  StrCpyS (Win->Title, GOOD_EFI_UI_MAX_TITLE, (Title != NULL) ? Title : L"Message");
  Win->Style = GOOD_EFI_WS_NO_MINIMIZE | GOOD_EFI_WS_NO_MAXIMIZE | GOOD_EFI_WS_NO_TASKBAR;
  ShellApplyGeometry (Win, X, Y, FrameW, FrameH);
  Win->DlgProc  = MsgBoxProc;
  Win->DlgCtx   = &Ctx;
  Win->WndProc  = NULL;                      // queued WM_PAINT for repaints
  Win->DlgModal = TRUE;

  ShellWindowRaise (Win);
  ShellActivate (Win);

  gShell.Modal     = Win;                    // grab all input while pumping
  gShell.ModalDone = FALSE;

  //
  // Force an initial paint (the GoodEfiUiLib wrappers are app-side only; the
  // shell dispatches into its own dialog windows directly).
  //
  {
    GOOD_EFI_UI_EVENT  InitEv;

    ZeroMem (&InitEv, sizeof (InitEv));
    InitEv.Type = WM_PAINT;
    ShellDispatchEvent (Win, &InitEv);
  }

  //
  // Nested pump until a button was chosen or the dialog was destroyed.
  //
  {
    UINT32  IdleRun = 0;

    while (!gShell.ModalDone && (Win->Signature == GOOD_EFI_SIG) && !gShell.ExitRequested) {
      UINTN    I;
      BOOLEAN  Work;

      Work = ShellPump ();

      //
      // Global hotkeys can queue launches while a modal is up (Ctrl+Alt+S
      // captures any surface, including this dialog); drain the queue here
      // too or they would stall until the modal closes.
      //
      for (I = 0; I < ARRAY_COUNT (gShell.LaunchQueue); I++) {
        if (gShell.LaunchQueue[I].Used) {
          ShellProcessLaunchQueue ();
          break;
        }
      }

      ShellPace (Work, &IdleRun);           // same pacing as the root pump loop
    }
  }

  if (Win->Signature == GOOD_EFI_SIG) {
    if (gShell.Modal == Win) {
      gShell.Modal = NULL;
    }

    ShellDestroyWindowInt (Win);
  }

  if (gShell.ModalDone) {
    gShell.ModalDone = FALSE;
  }

  if (Button != NULL) {
    *Button = (Ctx.Result == 0xFFFFFFFF) ? ((Style == GOOD_EFI_MB_OK) ? GOOD_EFI_MB_RESULT_OK : GOOD_EFI_MB_RESULT_CANCEL)
                                         : Ctx.Result;
  }

  return EFI_SUCCESS;
}
