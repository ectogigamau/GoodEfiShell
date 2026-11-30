/** @file
  UiLayout - HTML-style flow layout for GoodEfiShell applications.

  A small, allocation-free box model that gives apps the HTML/CSS knobs
  without a widget tree:

    - UiInner(): container box minus padding = content box (CSS box model);
    - UiLayoutFlow(): stack elements along one axis (row or column). Each
      element carries a margin (outside its box) and padding (inside, folded
      into UI_AUTO measurement), a fixed / UI_AUTO (content-sized) / UI_FILL
      (grows evenly) main-axis size, and a cross-axis alignment; the
      container adds gap spacing and main-axis justification - the same
      behaviour as CSS display:flex with margin, padding, flex-grow,
      align-items and justify-content.

  Output is plain absolute rects: paint into them, hit-test against them,
  recompute on WM_SIZE. Pure integer math; nothing is allocated.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <UiLib.h>

// ---------------------------------------------------------------------------
// Measurement helpers
// ---------------------------------------------------------------------------

/// Extent of one element along the text axis (Text width + horizontal
/// padding) or across it (font line box + vertical padding).
STATIC
INT32
AutoExtent (
  IN  CONST UI_ELEM  *E,
  IN  CONST UI_FONT  *F,
  IN  BOOLEAN        AlongText
  )
{
  INT32  W;

  if (AlongText) {
    W = (E->Text != NULL) ? (INT32)UiTextWidth (F, E->Text) : 0;
    return W + E->PadL + E->PadR;
  }

  return ((E->Text != NULL) ? (INT32)F->LineHeight : 0) + E->PadT + E->PadB;
}

/// Cross-axis alignment: the element's own if set, else the container's
/// (an Inherit container default means Start).
STATIC
UI_ALIGN
EffAlign (
  IN  CONST UI_ELEM  *E,
  IN  UI_ALIGN       Default
  )
{
  if (E->AlignSelf != UiAlignInherit) {
    return E->AlignSelf;
  }

  return (Default == UiAlignInherit) ? UiAlignStart : Default;
}

/// Margins that sit before/after the element on the main axis.
STATIC
VOID
MainMargins (
  IN  CONST UI_ELEM  *E,
  IN  BOOLEAN        Horiz,
  OUT INT32          *Before,
  OUT INT32          *After
  )
{
  if (Horiz) {
    *Before = E->Margin.Left;
    *After  = E->Margin.Right;
  } else {
    *Before = E->Margin.Top;
    *After  = E->Margin.Bottom;
  }
}

/// Margins that sit above/below the element on the cross axis.
STATIC
VOID
CrossMargins (
  IN  CONST UI_ELEM  *E,
  IN  BOOLEAN        Horiz,
  OUT INT32          *Before,
  OUT INT32          *After
  )
{
  if (Horiz) {
    *Before = E->Margin.Top;
    *After  = E->Margin.Bottom;
  } else {
    *Before = E->Margin.Left;
    *After  = E->Margin.Right;
  }
}

/// TRUE when the main-axis size wants the free space (UI_FILL or weighted).
STATIC
BOOLEAN
IsFill (
  IN INT32  S
  )
{
  return (S <= UI_FILL);
}

/// Weight of a fill size: UI_FILL = 1, UI_FILLW(n) = n (floored at 1).
STATIC
INT32
FillWeight (
  IN INT32  S
  )
{
  INT32  Wt;

  Wt = (S == UI_FILL) ? 1 : (-S - 1);
  return (Wt < 1) ? 1 : Wt;
}

// ---------------------------------------------------------------------------
// Box model
// ---------------------------------------------------------------------------

UI_RECTI
UiInner (
  IN  CONST UI_RECTI  *Box,
  IN  INT32           PadL,
  IN  INT32           PadT,
  IN  INT32           PadR,
  IN  INT32           PadB
  )
{
  UI_RECTI  R;

  R.X = Box->X + PadL;
  R.Y = Box->Y + PadT;
  R.W = (Box->W > PadL + PadR) ? (Box->W - PadL - PadR) : 0;
  R.H = (Box->H > PadT + PadB) ? (Box->H - PadT - PadB) : 0;
  return R;
}

INT32
UiLayoutFlow (
  IN  CONST UI_RECTI  *Content,
  IN  UI_FLOW         Flow,
  IN  INT32           Gap,
  IN  UI_ALIGN        Align,
  IN  UI_JUSTIFY      Justify,
  IN  CONST UI_ELEM   *Elems,
  IN  UINTN           Count,
  OUT UI_RECTI        *Rects OPTIONAL
  )
{
  BOOLEAN       Horiz;
  INT32         M0, MLen;                 // main axis start / length
  INT32         C0, CLen;                 // cross axis start / length
  INT32         Total;
  UINTN         I;
  INT32         SumW;                     // total fill weight on the main axis
  INT32         Free;
  INT32         Lead;
  INT32         Cursor;

  if ((Elems == NULL) || (Count == 0)) {
    return 0;
  }

  Horiz = (Flow == UI_FLOW_H);
  M0    = Horiz ? Content->X : Content->Y;
  MLen  = Horiz ? Content->W : Content->H;
  C0    = Horiz ? Content->Y : Content->X;
  CLen  = Horiz ? Content->H : Content->W;

  //
  // Pass 1: how much main-axis space the fixed/UI_AUTO elements and all
  // margins+gaps take, and how much fill weight wants to grow.
  //
  Total = 0;
  SumW  = 0;

  for (I = 0; I < Count; I++) {
    CONST UI_ELEM  *E = &Elems[I];
    CONST UI_FONT  *F = (E->Font != NULL) ? E->Font : &gFontUi;
    INT32          S  = Horiz ? E->W : E->H;
    INT32          MB, MA;

    MainMargins (E, Horiz, &MB, &MA);

    if (IsFill (S)) {
      SumW += FillWeight (S);
    } else {
      if (S == UI_AUTO) {
        S = AutoExtent (E, F, Horiz);
      }

      S      = MAX (S, Horiz ? E->MinW : E->MinH);
      Total += MAX (S, 0) + MB + MA;
    }
  }

  Total += (INT32)(Count - 1) * Gap;

  Free = MLen - Total;

  //
  // Justification only matters when nobody grows to eat the slack.
  //
  Lead = 0;
  if ((SumW == 0) && (Free > 0)) {
    if (Justify == UiJustifyCenter) {
      Lead = Free / 2;
    } else if (Justify == UiJustifyEnd) {
      Lead = Free;
    }
  }

  //
  // Pass 2: absolute placement.
  //
  Cursor = M0 + Lead;

  for (I = 0; I < Count; I++) {
    CONST UI_ELEM  *E  = &Elems[I];
    CONST UI_FONT  *F  = (E->Font != NULL) ? E->Font : &gFontUi;
    UI_ALIGN       Al  = EffAlign (E, Align);
    INT32          MB, MA, CB, CA;
    INT32          Main, Cross;
    BOOLEAN        Stretch;
    INT32          CrossPos;

    MainMargins  (E, Horiz, &MB, &MA);
    CrossMargins (E, Horiz, &CB, &CA);

    // main axis size
    Main = Horiz ? E->W : E->H;

    if (IsFill (Main)) {
      Main = ((SumW > 0) && (Free > 0))
             ? (Free * FillWeight (Main) / SumW)
             : 0;
    } else if (Main == UI_AUTO) {
      Main = AutoExtent (E, F, Horiz);
    }

    Main = MAX (Main, Horiz ? E->MinW : E->MinH);
    Main = MAX (Main, 0);

    // cross axis size + position (fill on the cross axis = stretch)
    Cross   = Horiz ? E->H : E->W;
    Stretch = (Al == UiAlignStretch) || IsFill (Cross);

    if (Stretch) {
      Cross     = MAX (CLen - CB - CA, 0);
      CrossPos  = C0 + CB;
    } else {
      if (Cross == UI_AUTO) {
        Cross = AutoExtent (E, F, !Horiz);
      }

      Cross = MAX (Cross, Horiz ? E->MinH : E->MinW);
      Cross = MAX (Cross, 0);

      if (Al == UiAlignCenter) {
        CrossPos = C0 + CB + (CLen - CB - CA - Cross) / 2;
      } else if (Al == UiAlignEnd) {
        CrossPos = C0 + CLen - CA - Cross;
      } else {
        CrossPos = C0 + CB;
      }
    }

    Cursor += MB;

    if (Rects != NULL) {
      if (Horiz) {
        Rects[I].X = Cursor;
        Rects[I].W = Main;
        Rects[I].Y = CrossPos;
        Rects[I].H = Cross;
      } else {
        Rects[I].Y = Cursor;
        Rects[I].H = Main;
        Rects[I].X = CrossPos;
        Rects[I].W = Cross;
      }
    }

    Cursor += Main + MA + Gap;
  }

  Total = Cursor - M0 - ((INT32)(Count - 1) * Gap);
  return MAX (Total, 0);
}

// ---------------------------------------------------------------------------
// Text placement helpers
// ---------------------------------------------------------------------------

INT32
UiBaselineY (
  IN  CONST UI_RECTI  *R,
  IN  CONST UI_FONT   *Font
  )
{
  return R->Y + (R->H - (INT32)Font->LineHeight) / 2 + (INT32)Font->Ascent;
}

INT32
UiTextCX (
  IN  CONST UI_RECTI   *R,
  IN  CONST UI_FONT    *Font,
  IN  CONST CHAR16     *Text
  )
{
  return R->X + (R->W - (INT32)UiTextWidth (Font, Text)) / 2;
}

// ---------------------------------------------------------------------------
// Unified bottom status bar
// ---------------------------------------------------------------------------

VOID
UiStatusBarEx (
  IN  OUT UINT32     *Buf,
  IN      UINT32     BufW,
  IN      UINT32     BufH,
  IN      UINT32     Bg,
  IN      UINT32     Divider,
  IN      UINT32     LeftColor,
  IN      UINT32     RightColor,
  IN  CONST CHAR16   *Left,
  IN  CONST CHAR16   *Right  OPTIONAL
  )
{
  INT32  Y;
  INT32  RightW;
  INT32  LeftMax;

  if (BufH < UI_STATUS_H) {
    return;
  }

  Y = (INT32)BufH - UI_STATUS_H;

  UiFillRect (Buf, BufW, BufH, 0, Y, (INT32)BufW, UI_STATUS_H, Bg);
  UiFillRect (Buf, BufW, BufH, 0, Y, (INT32)BufW, 1, Divider);

  RightW = ((Right != NULL) && (Right[0] != L'\0'))
           ? (INT32)UiTextWidth (&gFontUiSm, Right)
           : 0;

  if ((Left != NULL) && (Left[0] != L'\0')) {
    //
    // Leave room for the right-aligned text plus a gap; always keep a
    // usable slice so the left message is never fully swallowed.
    //
    LeftMax = (INT32)BufW - 12 - 16 - (RightW + 12);
    if (LeftMax < 40) {
      LeftMax = 40;
    }

    UiTextOutClipped (
      Buf, BufW, BufH, 12, Y, LeftMax, Left,
      &gFontUiSm, LeftColor, TRUE, UI_STATUS_H
      );
  }

  if (RightW > 0) {
    UiTextOutClipped (
      Buf, BufW, BufH, (INT32)BufW - 12 - RightW, Y, RightW, Right,
      &gFontUiSm, RightColor, TRUE, UI_STATUS_H
      );
  }
}

VOID
UiStatusBar (
  IN  OUT UINT32     *Buf,
  IN      UINT32     BufW,
  IN      UINT32     BufH,
  IN  CONST UI_THEME *T,
  IN  CONST CHAR16   *Left,
  IN  CONST CHAR16   *Right  OPTIONAL
  )
{
  UiStatusBarEx (
    Buf, BufW, BufH,
    T->WindowBgAlt, T->Divider, T->TextSecondary, T->TextDisabled,
    Left, Right
    );
}
