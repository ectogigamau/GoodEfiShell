/** @file
  Settings - GoodEfiShell demo application. Changes the desktop theme, accent
  color and wallpaper through GoodEfiUiSetSystemOption() and offers a few shell
  control messages plus a system information page.

  The whole UI is computed from the client rect with the UiLib flow-layout
  engine: a weighted nav/content split, cards that grow with the window and
  swatch rows anchored inside them. Pixels only appear as margins, paddings
  and intrinsic control sizes, so resizing (Win+Up maximizes) reflows
  everything. SetLayout() caches the rects and both painting and hit testing
  read them, so they can never disagree.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <UiLib.h>

// Weighted split of the client box: the nav rail never gets narrower than
// SET_NAV_MIN (its item text decides), the content pane takes the rest.
#define SET_NAV_WT     2
#define SET_PANE_WT    7
#define SET_NAV_MIN    140

#define SET_ITEM_H     36                    // nav item height
#define SET_MODE_W     112                   // dark/light preview tile
#define SET_MODE_H     64
#define SET_SW_W       42                    // accent swatch
#define SET_SW_H       28
#define SET_TILE_W     72                    // wallpaper preview tile
#define SET_TILE_H     44
#define SET_ROW_H      26                    // info row on the System page
#define SET_BTN_H      34
#define SET_BTN_MIN    120
#define SET_CARD_PAD   14                    // card inner padding
#define SET_GAP        12                    // gap between cards

#define SET_ACCENT_N   8

// interactive element ids
#define ID_NONE       0
#define ID_NAV0       1
#define ID_NAV1       2
#define ID_MODE_DARK  10
#define ID_MODE_LITE  11
#define ID_ACCENT     20                        // .. 27
#define ID_WALL       30                        // .. 33
#define ID_REFRESH    40
#define ID_MINALL     41
#define ID_EXIT       42
#define ID_TIMER      1

STATIC CONST UINT32    mAccents[] = {
  0x4CC2FF, 0x0078D4, 0xE3008C, 0x107C10,
  0xFFB900, 0xD83B01, 0x5C2D91, 0x64768B
};

STATIC CONST CHAR16    *mWallNames[] = { L"Bloom", L"Ring", L"Grid", L"Solid" };
STATIC CONST CHAR16    *mNavNames[]  = { L"Personalization", L"System" };

//
// Every rect the app paints or hit-tests, derived from the client box.
//
typedef struct {
  UI_RECTI  NavR;                              // left rail (minus status strip)
  UI_RECTI  NavTitleR;                         // "Settings" heading
  UI_RECTI  NavItemR[2];                       // page buttons
  UI_RECTI  Pane;                              // content pane content box
  UI_RECTI  PageTitleR;                        // page heading
  UI_RECTI  CardR[3];                          // Personalization cards
  UI_RECTI  ModeR[2];                          // Dark / Light previews
  UI_RECTI  AccentR[SET_ACCENT_N];             // accent swatches
  UI_RECTI  WallR[4];                          // wallpaper tiles
  UI_RECTI  InfoCardR;                         // System page info card
  UI_RECTI  InfoLabelR[8];                     // info row columns
  UI_RECTI  InfoValueR[8];
  UI_RECTI  BtnR[3];                           // Rescan / Minimise / Exit
} SET_LAYOUT;

typedef struct {
  GOOD_EFI_UI_WINDOW  Window;
  UINT32   Page;                               // 0 personalization, 1 system
  BOOLEAN  Dark;
  UINT32   Accent;
  UINT32   Wall;
  INT32    Hover;
  INT32    Press;
  INT32    Focus;                              // keyboard focus element id (ID_NONE = pointer only)
  UINT64   UptimeMs;
  SET_LAYOUT  Ly;
} SET_CTX;

// ---------------------------------------------------------------------------
// Layout (shared by painting and hit testing)
// ---------------------------------------------------------------------------

STATIC
VOID
SetLayout (
  IN  INT32     W,
  IN  INT32     H,
  IN  SET_CTX   *Ctx
  )
{
  SET_LAYOUT  *L   = &Ctx->Ly;
  UI_RECTI    Client = { 0, 0, W, H };
  UI_RECTI    Split  = UiInner (&Client, 0, 0, 0, UI_STATUS_H);
  UI_RECTI    ColR[2];
  UI_RECTI    BodyR[4];
  UI_RECTI    RowBox;
  UI_RECTI    CellR[2];
  UI_RECTI    T;
  UI_ELEM     El[SET_ACCENT_N];
  INT32       LH = (INT32)gFontUiMd.LineHeight;
  INT32       SH = (INT32)gFontUiSm.LineHeight;
  UINTN       I;

  //
  // Nav rail | content pane, sharing the client width by weight.
  //
  ZeroMem (El, sizeof (El));
  El[0].W = UI_FILLW (SET_NAV_WT);
  El[0].MinW = SET_NAV_MIN;
  El[0].H = UI_FILL;
  El[1].W = UI_FILLW (SET_PANE_WT);
  El[1].H = UI_FILL;
  UiLayoutFlow (&Split, UI_FLOW_H, 1, UiAlignStretch, UiJustifyStart, El, 2, ColR);
  L->NavR = ColR[0];

  T.X = L->NavR.X + 16;
  T.Y = L->NavR.Y + 14;
  T.W = L->NavR.W - 32;
  T.H = LH;
  L->NavTitleR = T;

  {
    UI_RECTI  NavC = UiInner (&L->NavR, 12, 14 + LH + 14, 12, 12);

    ZeroMem (El, sizeof (El));
    El[0].H = SET_ITEM_H;
    El[0].AlignSelf = UiAlignStretch;
    El[1].H = SET_ITEM_H;
    El[1].AlignSelf = UiAlignStretch;
    El[1].Margin.Top = 8;
    UiLayoutFlow (&NavC, UI_FLOW_V, 0, UiAlignStretch, UiJustifyStart, El, 2, L->NavItemR);
  }

  L->Pane = UiInner (&ColR[1], 20, 16, 20, 12);

  if (Ctx->Page == 0) {
    //
    // Personalization: heading + three cards that share the vertical
    // slack equally (each a weighted UI_FILL row of the column flow).
    //
    ZeroMem (El, sizeof (El));
    El[0].Text = L"Personalization";
    El[0].Font = &gFontUiMd;                   // UI_AUTO height
    El[1].H = UI_FILLW (2);
    El[1].AlignSelf = UiAlignStretch;
    El[1].Margin.Top = SET_GAP;
    El[2].H = UI_FILLW (1);
    El[2].AlignSelf = UiAlignStretch;
    El[2].Margin.Top = SET_GAP;
    El[3].H = UI_FILLW (2);
    El[3].AlignSelf = UiAlignStretch;
    El[3].Margin.Top = SET_GAP;
    UiLayoutFlow (&L->Pane, UI_FLOW_V, 0, UiAlignStart, UiJustifyStart, El, 4, BodyR);
    L->PageTitleR = BodyR[0];
    L->CardR[0]   = BodyR[1];
    L->CardR[1]   = BodyR[2];
    L->CardR[2]   = BodyR[3];

    // mode previews: intrinsic tiles, anchored inside the first card
    RowBox = UiInner (&L->CardR[0], SET_CARD_PAD, 10, SET_CARD_PAD, 10);
    RowBox.Y += LH + 10;
    RowBox.H = SET_MODE_H + 4 + SH;            // tile + caption below it
    ZeroMem (El, sizeof (El));
    El[0].W = SET_MODE_W;
    El[0].H = SET_MODE_H;
    El[1].W = SET_MODE_W;
    El[1].H = SET_MODE_H;
    UiLayoutFlow (&RowBox, UI_FLOW_H, 16, UiAlignStart, UiJustifyStart, El, 2, L->ModeR);

    // accent swatches
    RowBox = UiInner (&L->CardR[1], SET_CARD_PAD, 10, SET_CARD_PAD, 10);
    RowBox.Y += LH + 10;
    RowBox.H = SET_SW_H;
    ZeroMem (El, sizeof (El));

    for (I = 0; I < SET_ACCENT_N; I++) {
      El[I].W = SET_SW_W;
      El[I].H = SET_SW_H;
    }

    UiLayoutFlow (&RowBox, UI_FLOW_H, 8, UiAlignStart, UiJustifyStart, El, SET_ACCENT_N, L->AccentR);

    // wallpaper tiles + captions
    RowBox = UiInner (&L->CardR[2], SET_CARD_PAD, 10, SET_CARD_PAD, 10);
    RowBox.Y += LH + 10;
    RowBox.H = SET_TILE_H + 4 + SH;
    ZeroMem (El, sizeof (El));

    for (I = 0; I < 4; I++) {
      El[I].W = SET_TILE_W;
      El[I].H = SET_TILE_H;
    }

    UiLayoutFlow (&RowBox, UI_FLOW_H, 12, UiAlignStart, UiJustifyStart, El, 4, L->WallR);
  } else {
    //
    // System: heading + one tall info card (takes all slack) + button strip.
    //
    UI_RECTI  BtnStrip;
    UI_RECTI  CC;

    ZeroMem (El, sizeof (El));
    El[0].Text = L"System";
    El[0].Font = &gFontUiMd;
    El[1].H = UI_FILL;
    El[1].AlignSelf = UiAlignStretch;
    El[1].Margin.Top = SET_GAP;
    El[2].H = SET_BTN_H;
    El[2].AlignSelf = UiAlignStretch;
    El[2].Margin.Top = SET_GAP;
    UiLayoutFlow (&L->Pane, UI_FLOW_V, 0, UiAlignStart, UiJustifyStart, El, 3, BodyR);
    L->PageTitleR = BodyR[0];
    L->InfoCardR  = BodyR[1];
    BtnStrip      = BodyR[2];

    CC = UiInner (&L->InfoCardR, 16, 12, 16, 12);

    ZeroMem (El, sizeof (El));

    for (I = 0; I < 8; I++) {
      El[I].H = SET_ROW_H;
      El[I].AlignSelf = UiAlignStretch;
    }

    UiLayoutFlow (&CC, UI_FLOW_V, 0, UiAlignStretch, UiJustifyStart, El, 8, L->InfoLabelR);

    for (I = 0; I < 8; I++) {
      ZeroMem (El, sizeof (El));
      El[0].W = UI_FILLW (2);
      El[0].H = SET_ROW_H;
      El[1].W = UI_FILLW (3);
      El[1].H = SET_ROW_H;
      UiLayoutFlow (&L->InfoLabelR[I], UI_FLOW_H, 12, UiAlignStart, UiJustifyStart, El, 2, CellR);
      L->InfoLabelR[I] = CellR[0];
      L->InfoValueR[I] = CellR[1];
    }

    // buttons: auto width from text + padding, pinned left in the strip
    ZeroMem (El, sizeof (El));
    El[0].Text = L"Rescan apps";
    El[0].H    = SET_BTN_H;
    El[0].PadL = 18;
    El[0].PadR = 18;
    El[0].MinW = SET_BTN_MIN;
    El[1].Text = L"Minimise all";
    El[1].H    = SET_BTN_H;
    El[1].PadL = 18;
    El[1].PadR = 18;
    El[1].MinW = SET_BTN_MIN;
    El[2].Text = L"Exit shell";
    El[2].H    = SET_BTN_H;
    El[2].PadL = 18;
    El[2].PadR = 18;
    El[2].MinW = SET_BTN_MIN;
    UiLayoutFlow (&BtnStrip, UI_FLOW_H, 12, UiAlignStart, UiJustifyStart, El, 3, L->BtnR);
  }
}

//
// Element rect by id, straight out of the cached layout.
//
STATIC
VOID
SetElemRect (
  IN  CONST SET_CTX  *Ctx,
  IN  INT32          Id,
  OUT UI_RECTI       *R
  )
{
  CONST SET_LAYOUT  *L = &Ctx->Ly;

  switch (Id) {
    case ID_NAV0:
    case ID_NAV1:
      *R = L->NavItemR[Id - ID_NAV0];
      break;

    case ID_MODE_DARK:
    case ID_MODE_LITE:
      *R = L->ModeR[Id - ID_MODE_DARK];
      break;

    case ID_REFRESH:
      *R = L->BtnR[0];
      break;

    case ID_MINALL:
      *R = L->BtnR[1];
      break;

    case ID_EXIT:
      *R = L->BtnR[2];
      break;

    default:
      if ((Id >= ID_ACCENT) && (Id < ID_ACCENT + SET_ACCENT_N)) {
        *R = L->AccentR[Id - ID_ACCENT];
      } else if ((Id >= ID_WALL) && (Id < ID_WALL + 4)) {
        *R = L->WallR[Id - ID_WALL];
      } else {
        R->X = 0;
        R->Y = 0;
        R->W = 0;
        R->H = 0;
      }

      break;
  }
}

STATIC
INT32
SetHit (
  IN SET_CTX  *Ctx,
  IN INT32    X,
  IN INT32    Y
  )
{
  UI_RECTI  R;
  INT32     Ids[] = {
    ID_NAV0, ID_NAV1, ID_MODE_DARK, ID_MODE_LITE,
    ID_ACCENT + 0, ID_ACCENT + 1, ID_ACCENT + 2, ID_ACCENT + 3,
    ID_ACCENT + 4, ID_ACCENT + 5, ID_ACCENT + 6, ID_ACCENT + 7,
    ID_WALL + 0, ID_WALL + 1, ID_WALL + 2, ID_WALL + 3,
    ID_REFRESH, ID_MINALL, ID_EXIT
  };
  UINTN  I;

  for (I = 0; I < ARRAY_SIZE (Ids); I++) {
    INT32  Id = Ids[I];

    if ((Id >= ID_ACCENT) && (Id < ID_ACCENT + (INT32)ARRAY_SIZE (mAccents)) && (Ctx->Page != 0)) {
      continue;
    }

    if ((Id >= ID_WALL) && (Id < ID_WALL + 4) && (Ctx->Page != 0)) {
      continue;
    }

    if ((Id >= ID_REFRESH) && (Ctx->Page != 1)) {
      continue;
    }

    SetElemRect (Ctx, Id, &R);
    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return Id;
    }
  }

  return ID_NONE;
}

//
// Keyboard traversal order for the current page: nav rail first, then the
// page's controls in visual order (top to bottom, left to right).
//
STATIC
UINTN
SetOrder (
  IN  SET_CTX  *Ctx,
  OUT INT32    *Ids,
  IN  UINTN    Max
  )
{
  UINTN  N = 0;
  UINTN  I;

  Ids[N++] = ID_NAV0;
  Ids[N++] = ID_NAV1;

  if (Ctx->Page == 0) {
    Ids[N++] = ID_MODE_DARK;
    Ids[N++] = ID_MODE_LITE;

    for (I = 0; (I < ARRAY_SIZE (mAccents)) && (N < Max); I++) {
      Ids[N++] = (INT32)(ID_ACCENT + I);
    }

    for (I = 0; (I < 4) && (N < Max); I++) {
      Ids[N++] = (INT32)(ID_WALL + I);
    }
  } else {
    Ids[N++] = ID_REFRESH;
    Ids[N++] = ID_MINALL;
    Ids[N++] = ID_EXIT;
  }

  return N;
}

//
// High-contrast focus ring (white inner + dark outer edge) so the keyboard
// caret is visible on both the dark and the light theme, on any swatch.
//
STATIC
VOID
SetPaintFocusRing (
  IN OUT UINT32         *Px, UINT32 W, UINT32 H,
  IN CONST UI_RECTI     *R,
  IN INT32              Radius
  )
{
  UiStrokeRound (Px, W, H, R->X - 4, R->Y - 4, R->W + 8, R->H + 8, Radius + 3,
                 UI_RGB (0xFF, 0xFF, 0xFF), 255);
  UiStrokeRound (Px, W, H, R->X - 5, R->Y - 5, R->W + 10, R->H + 10, Radius + 4,
                 UI_RGB (0x00, 0x00, 0x00), 170);
}

// ---------------------------------------------------------------------------
// Click actions
// ---------------------------------------------------------------------------

STATIC
VOID
SetActivate (
  IN SET_CTX  *Ctx,
  IN INT32    Id
  )
{
  switch (Id) {
    case ID_NAV0:
    case ID_NAV1:
      Ctx->Page = (UINT32)(Id - ID_NAV0);
      UiInvalidateAll (Ctx->Window);
      break;

    case ID_MODE_DARK:
      Ctx->Dark = TRUE;
      UiSetOption (GOOD_EFI_OPT_THEME, 0);
      break;

    case ID_MODE_LITE:
      Ctx->Dark = FALSE;
      UiSetOption (GOOD_EFI_OPT_THEME, 1);
      break;

    case ID_REFRESH:
      UiPost (NULL, GOOD_EFI_UI_MSG_REFRESH, 0);
      UiMsgBox (Ctx->Window, L"Settings", L"The application list was refreshed.", GOOD_EFI_MB_OK, NULL);
      return;

    case ID_MINALL:
      UiPost (NULL, GOOD_EFI_UI_MSG_MINIMIZE_ALL, 0);
      break;

    case ID_EXIT:
    {
      UINT32  Answer;

      if (!EFI_ERROR (UiMsgBox (
             Ctx->Window, L"Settings",
             L"Exit the graphical shell and return to the UEFI command shell?",
             GOOD_EFI_MB_YESNO, &Answer)))
      {
        if (Answer == GOOD_EFI_MB_RESULT_YES) {
          UiPost (NULL, GOOD_EFI_UI_MSG_EXIT_SHELL, 0);
        }
      }

      break;
    }

    default:
      if ((Id >= ID_ACCENT) && (Id < ID_ACCENT + (INT32)ARRAY_SIZE (mAccents))) {
        Ctx->Accent = mAccents[Id - ID_ACCENT];
        UiSetOption (GOOD_EFI_OPT_ACCENT, Ctx->Accent);
      } else if ((Id >= ID_WALL) && (Id < ID_WALL + 4)) {
        Ctx->Wall = (UINT32)(Id - ID_WALL);
        UiSetOption (GOOD_EFI_OPT_WALLPAPER, Ctx->Wall);
      }

      break;
  }

  UiInvalidateAll (Ctx->Window);
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
VOID
SetPaintCard (
  IN OUT UINT32         *Px, UINT32 W, UINT32 H,
  IN CONST UI_THEME     *T,
  IN CONST UI_RECTI     *R,
  IN CONST CHAR16       *Title        // OPTIONAL
  )
{
  UiFillRound (Px, W, H, R->X, R->Y, R->W, R->H, 8, T->CardBg, 255);
  UiStrokeRound (Px, W, H, R->X, R->Y, R->W, R->H, 8, T->ControlBorder, 255);

  if (Title != NULL) {
    UI_RECTI  TR;

    TR.X = R->X + SET_CARD_PAD;
    TR.Y = R->Y + 10;
    TR.W = R->W - 2 * SET_CARD_PAD;
    TR.H = (INT32)gFontUiMd.LineHeight;
    UiTextOut (Px, W, H, TR.X, UiBaselineY (&TR, &gFontUiMd), Title, &gFontUiMd, T->TextPrimary);
  }
}

//
// Mini preview of wallpaper presets 0..3 inside the Background card.
//
STATIC
VOID
SetPaintTileBg (
  IN OUT UINT32      *Px, UINT32 W, UINT32 H,
  IN CONST UI_RECTI  *R,
  IN INT32           Preset
  )
{
  INT32  Gx;
  INT32  Gy;

  switch (Preset) {
    case 0:                                     // bloom: blue -> purple
      UiGradRect (Px, W, H, R->X, R->Y, R->W, R->H, 0x143B66, 0x4B2A78);
      UiFillEllipse (Px, W, H, R->X + R->W / 2, R->Y + R->H / 2, R->W / 4, R->H / 3, 0x4CC2FF, 90);
      break;

    case 1:                                     // ring
      UiFillRect (Px, W, H, R->X, R->Y, R->W, R->H, 0x0A1E33);
      UiFillEllipse (Px, W, H, R->X + R->W / 2, R->Y + R->H / 2, R->W / 3, R->H / 2, 0x2A7ACD, 255);
      UiFillEllipse (Px, W, H, R->X + R->W / 2, R->Y + R->H / 2, R->W / 6, R->H / 4, 0x0A1E33, 255);
      break;

    case 2:                                     // grid
      UiFillRect (Px, W, H, R->X, R->Y, R->W, R->H, 0x18243B);
      for (Gx = 4; Gx < R->W; Gx += 10) {
        UiFillRect (Px, W, H, R->X + Gx, R->Y + 3, 1, R->H - 6, 0x3A5A88);
      }

      for (Gy = 4; Gy < R->H; Gy += 10) {
        UiFillRect (Px, W, H, R->X + 3, R->Y + Gy, R->W - 6, 1, 0x3A5A88);
      }

      break;

    default:                                    // solid
      UiFillRect (Px, W, H, R->X, R->Y, R->W, R->H, 0x20242B);
      break;
  }
}

STATIC
VOID
SetPaintButton (
  IN OUT UINT32         *Px, UINT32 W, UINT32 H,
  IN CONST UI_THEME     *T,
  IN CONST UI_RECTI     *R,
  IN CONST CHAR16       *Text,
  IN BOOLEAN            Hovered,
  IN BOOLEAN            Pressed,
  IN BOOLEAN            Danger
  )
{
  UINT32  Bg = Pressed ? T->ControlBgPressed
         : Hovered ? T->ControlBgHover : T->ControlBg;
  UINT32  Txt = Danger ? UI_RGB (0xF1, 0x70, 0x6A) : T->TextPrimary;
  INT32   Tx;

  UiFillRound (Px, W, H, R->X, R->Y, R->W, R->H, 6, Bg, 255);
  UiStrokeRound (Px, W, H, R->X, R->Y, R->W, R->H, 6, Hovered ? T->Accent : T->ControlBorder, 255);

  Tx = R->X + (R->W - (INT32)UiTextWidth (&gFontUiSm, Text)) / 2;
  UiTextOut (
    Px, W, H, Tx, R->Y + (R->H - (INT32)gFontUiSm.LineHeight) / 2 + (INT32)gFontUiSm.Ascent,
    Text, &gFontUiSm, Txt
    );
}

STATIC
VOID
SetPaint (
  IN SET_CTX  *Ctx
  )
{
  UINT32               *Px;
  UINT32               W;
  UINT32               H;
  CONST UI_THEME       *T;
  CONST SET_LAYOUT     *L;
  GOOD_EFI_UI_SYSTEM_INFO Info;
  UI_RECTI             R;
  INT32                I;
  CHAR16               Buf[96];

  if (EFI_ERROR (UiGetBuffer (Ctx->Window, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();
  SetLayout ((INT32)W, (INT32)H, Ctx);
  L = &Ctx->Ly;

  // whole-window base (the content pane beside the nav rail relies on it)
  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  if (!EFI_ERROR (UiGetInfo (&Info))) {
    Ctx->UptimeMs = Info.ShellUptimeMs;
    Ctx->Dark     = Info.DarkTheme;
    Ctx->Accent   = Info.AccentColor;
  }

  // ---- navigation rail
  UiFillRect (Px, W, H, L->NavR.X, L->NavR.Y, L->NavR.W, (INT32)H, T->WindowBgAlt);
  UiFillRect (Px, W, H, L->NavR.X + L->NavR.W, 0, 1, (INT32)H, T->Divider);

  UiTextOut (
    Px, W, H, L->NavTitleR.X, UiBaselineY (&L->NavTitleR, &gFontUiMd),
    L"Settings", &gFontUiMd, T->TextPrimary
    );

  for (I = 0; I < 2; I++) {
    INT32   Id = ID_NAV0 + I;
    BOOLEAN Sel = (UINT32)I == Ctx->Page;

    R = L->NavItemR[I];
    if (Sel) {
      UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 6, T->ControlBgHover, 255);
      UiFillRect (Px, W, H, R.X + 4, R.Y + 9, 3, R.H - 18, T->Accent);
    } else if (Ctx->Hover == Id) {
      UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 6, T->ControlBg, 255);
    }

    UiTextOut (
      Px, W, H, R.X + 14, R.Y + (R.H - (INT32)gFontUiSm.LineHeight) / 2 + (INT32)gFontUiSm.Ascent,
      mNavNames[I], &gFontUiSm, T->TextPrimary
      );

    if (Ctx->Focus == Id) {
      SetPaintFocusRing (Px, W, H, &R, 6);
    }
  }

  if (Ctx->Page == 0) {
    // ---------- personalization
    UiTextOut (
      Px, W, H, L->PageTitleR.X, UiBaselineY (&L->PageTitleR, &gFontUiMd),
      L"Personalization", &gFontUiMd, T->TextPrimary
      );

    // mode card
    SetPaintCard (Px, W, H, T, &L->CardR[0], L"Choose your mode");
    for (I = 0; I < 2; I++) {
      INT32    Id = ID_MODE_DARK + I;
      BOOLEAN  Sel = ((I == 0) == Ctx->Dark);

      R = L->ModeR[I];
      UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 6,
                   (I == 0) ? UI_RGB (0x1C, 0x1C, 0x1C) : UI_RGB (0xF3, 0xF3, 0xF3), 255);
      // little fake window inside
      UiFillRect (Px, W, H, R.X + 14, R.Y + 16, R.W - 28, 4,
                  (I == 0) ? UI_RGB (0x44, 0x44, 0x44) : UI_RGB (0xC8, 0xC8, 0xC8));
      UiFillRect (Px, W, H, R.X + 14, R.Y + 26, (R.W - 28) / 2, 18,
                  (I == 0) ? UI_RGB (0x30, 0x30, 0x30) : UI_RGB (0xFF, 0xFF, 0xFF));
      UiStrokeRound (Px, W, H, R.X, R.Y, R.W, R.H, 6,
                     Sel ? T->Accent : T->ControlBorder, 255);
      if (Sel) {
        UiStrokeRound (Px, W, H, R.X - 2, R.Y - 2, R.W + 4, R.H + 4, 8, T->Accent, 120);
      }

      StrCpyS (Buf, ARRAY_SIZE (Buf), (I == 0) ? L"Dark" : L"Light");
      UiTextOut (Px, W, H, R.X + (R.W - (INT32)UiTextWidth (&gFontUiSm, Buf)) / 2, R.Y + R.H + 4 + (INT32)gFontUiSm.Ascent,
                 Buf, &gFontUiSm, T->TextSecondary);

      if (Ctx->Focus == Id) {
        SetPaintFocusRing (Px, W, H, &R, 6);
      }
    }

    // accent card
    SetPaintCard (Px, W, H, T, &L->CardR[1], L"Accent colour");
    for (I = 0; I < (INT32)ARRAY_SIZE (mAccents); I++) {
      INT32    Id = ID_ACCENT + I;
      BOOLEAN  Sel = (mAccents[I] == Ctx->Accent);

      R = L->AccentR[I];
      UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 5, mAccents[I], 255);
      UiStrokeRound (Px, W, H, R.X, R.Y, R.W, R.H, 5,
                     Sel ? UI_RGB (0xFF, 0xFF, 0xFF) : T->ControlBorder, 255);
      if (Sel) {
        UiStrokeRound (Px, W, H, R.X - 2, R.Y - 2, R.W + 4, R.H + 4, 7, T->TextPrimary, 255);
      }

      if (Ctx->Focus == Id) {
        SetPaintFocusRing (Px, W, H, &R, 5);
      }
    }

    // wallpaper card
    SetPaintCard (Px, W, H, T, &L->CardR[2], L"Background");
    for (I = 0; I < 4; I++) {
      INT32    Id = ID_WALL + I;
      BOOLEAN  Sel = ((UINT32)I == Ctx->Wall);

      R = L->WallR[I];
      SetPaintTileBg (Px, W, H, &R, I);
      UiStrokeRound (Px, W, H, R.X, R.Y, R.W, R.H, 5,
                     Sel ? T->Accent : T->ControlBorder, 255);
      UiTextOut (
        Px, W, H, R.X + (R.W - (INT32)UiTextWidth (&gFontUiSm, mWallNames[I])) / 2,
        R.Y + R.H + 4 + (INT32)gFontUiSm.Ascent,
        mWallNames[I], &gFontUiSm, Sel ? T->Accent : T->TextSecondary
        );

      if (Ctx->Focus == Id) {
        SetPaintFocusRing (Px, W, H, &R, 5);
      }
    }
  } else {
    // ---------- system
    static CONST CHAR16  *mLabels[] = {
      L"Shell version", L"GUI API (ABI)", L"Display", L"Taskbar",
      L"Theme", L"Accent colour", L"Shell uptime", L"Window"
    };

    CHAR16   Val[96];

    UiTextOut (
      Px, W, H, L->PageTitleR.X, UiBaselineY (&L->PageTitleR, &gFontUiMd),
      L"System", &gFontUiMd, T->TextPrimary
      );
    SetPaintCard (Px, W, H, T, &L->InfoCardR, NULL);

    UnicodeSPrint (Val, sizeof (Val), L"%u.%02u", (UINT32)(Info.ShellVersion >> 16), (UINT32)(Info.ShellVersion & 0xFFFF));

    for (I = 0; I < (INT32)ARRAY_SIZE (mLabels); I++) {
      CONST CHAR16  *Text;

      UiTextOut (
        Px, W, H, L->InfoLabelR[I].X, UiBaselineY (&L->InfoLabelR[I], &gFontUiSm),
        mLabels[I], &gFontUiSm, T->TextSecondary
        );

      switch (I) {
        case 0:  Text = Val; break;
        case 1:  UnicodeSPrint (Buf, sizeof (Buf), L"%u.%u", Info.AbiVersion >> 16, Info.AbiVersion & 0xFFFF); Text = Buf; break;
        case 2:  UnicodeSPrint (Buf, sizeof (Buf), L"%u x %u", Info.ScreenWidth, Info.ScreenHeight); Text = Buf; break;
        case 3:  UnicodeSPrint (Buf, sizeof (Buf), L"%u px (bottom)", (UINT32)Info.TaskbarHeight); Text = Buf; break;
        case 4:  Text = Ctx->Dark ? L"Dark" : L"Light"; break;
        case 5:  UnicodeSPrint (Buf, sizeof (Buf), L"#%06x", Ctx->Accent & 0xFFFFFF); Text = Buf; break;
        case 6:  UnicodeSPrint (Buf, sizeof (Buf), L"%u:%02u", (UINT32)(Ctx->UptimeMs / 60000ULL), (UINT32)((Ctx->UptimeMs / 1000ULL) % 60ULL)); Text = Buf; break;
        default: Text = L"GoodEfiShell desktop"; break;
      }

      UiTextOutClipped (
        Px, W, H, L->InfoValueR[I].X, L->InfoValueR[I].Y, L->InfoValueR[I].W,
        Text, &gFontUiSm, T->TextPrimary, TRUE, SET_ROW_H
        );
    }

    // action buttons
    SetPaintButton (Px, W, H, T, &L->BtnR[0], L"Rescan apps", Ctx->Hover == ID_REFRESH, Ctx->Press == ID_REFRESH, FALSE);
    if (Ctx->Focus == ID_REFRESH) {
      SetPaintFocusRing (Px, W, H, &L->BtnR[0], 6);
    }

    SetPaintButton (Px, W, H, T, &L->BtnR[1], L"Minimise all", Ctx->Hover == ID_MINALL, Ctx->Press == ID_MINALL, FALSE);
    if (Ctx->Focus == ID_MINALL) {
      SetPaintFocusRing (Px, W, H, &L->BtnR[1], 6);
    }

    SetPaintButton (Px, W, H, T, &L->BtnR[2], L"Exit shell", Ctx->Hover == ID_EXIT, Ctx->Press == ID_EXIT, TRUE);
    if (Ctx->Focus == ID_EXIT) {
      SetPaintFocusRing (Px, W, H, &L->BtnR[2], 6);
    }
  }

  // ---- status strip: current settings on the left, key hints on the right
  if (Ctx->Page == 0) {
    UnicodeSPrint (
      Buf,
      sizeof (Buf),
      L"Mode: %s   Accent: #%06x   Background: %s",
      Ctx->Dark ? L"Dark" : L"Light",
      Ctx->Accent & 0xFFFFFF,
      mWallNames[Ctx->Wall & 3]
      );
  } else {
    UnicodeSPrint (Buf, sizeof (Buf), L"System information and shell controls");
  }

  UiStatusBar (
    Px, W, H, T, Buf,
    L"Tab/Arrows move  \x2022  Enter apply  \x2022  F10 exit"
    );
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
SetWndProc (
  IN     GOOD_EFI_UI_WINDOW  Window,
  IN     VOID             *Context,
  IN OUT GOOD_EFI_UI_EVENT   *Event
  )
{
  SET_CTX  *Ctx = (SET_CTX *)Context;
  INT32    Hit;

  Ctx->Window = Window;

  switch (Event->Type) {
    case WM_PAINT:
      SetPaint (Ctx);
      break;

    case WM_SIZE:
      UiInvalidateAll (Window);
      break;

    case WM_MOUSE_MOVE:
      Hit = SetHit (Ctx, Event->X, Event->Y);
      if (Hit != Ctx->Hover) {
        Ctx->Hover = Hit;
        UiInvalidateAll (Window);
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Event->Buttons & GOOD_EFI_MB_LEFT) != 0) {
        Hit = SetHit (Ctx, Event->X, Event->Y);
        if ((Hit != Ctx->Press) || ((Hit != ID_NONE) && (Hit != Ctx->Focus))) {
          Ctx->Press = Hit;
          if (Hit != ID_NONE) {
            Ctx->Focus = Hit;
          }

          UiInvalidateAll (Window);
        }
      }

      break;

    case WM_MOUSE_UP:
      if (Ctx->Press != ID_NONE) {
        Hit = SetHit (Ctx, Event->X, Event->Y);
        if (Hit == Ctx->Press) {
          Ctx->Press = ID_NONE;
          SetActivate (Ctx, Hit);
        } else {
          Ctx->Press = ID_NONE;
          UiInvalidateAll (Window);
        }
      }

      break;

    case WM_KEY_DOWN:
    {
      INT32    Ids[24];
      UINTN    Count;
      UINTN    Pos;
      BOOLEAN  Found;
      BOOLEAN  Back;

      if (Event->Scan == SCAN_F10) {
        UiClose ();
        break;
      }

      //
      // Enter or Space presses the focused control.
      //
      if ((Event->Char == CHAR_CARRIAGE_RETURN) || (Event->Char == L' ')) {
        if (Ctx->Focus != ID_NONE) {
          SetActivate (Ctx, Ctx->Focus);
        }

        break;
      }

      if ((Event->Char != CHAR_TAB) &&
          (Event->Scan != SCAN_RIGHT) && (Event->Scan != SCAN_DOWN) &&
          (Event->Scan != SCAN_LEFT) && (Event->Scan != SCAN_UP) &&
          (Event->Scan != SCAN_HOME) && (Event->Scan != SCAN_END))
      {
        break;
      }

      //
      // Tab / arrows walk the controls of the current page in visual order;
      // Shift+Tab and Left/Up walk backwards; Home/End jump to the ends.
      //
      Count = SetOrder (Ctx, Ids, ARRAY_SIZE (Ids));
      if (Count == 0) {
        break;
      }

      Found = FALSE;
      for (Pos = 0; Pos < Count; Pos++) {
        if (Ids[Pos] == Ctx->Focus) {
          Found = TRUE;
          break;
        }
      }

      Back = ((Event->ShiftState & GOOD_EFI_KS_SHIFT) != 0) ||
             (Event->Scan == SCAN_LEFT) || (Event->Scan == SCAN_UP);

      if (Event->Scan == SCAN_HOME) {
        Pos = 0;
      } else if (Event->Scan == SCAN_END) {
        Pos = Count - 1;
      } else if (!Found) {
        Pos = Back ? (Count - 1) : 0;
      } else {
        Pos = Back ? ((Pos + Count - 1) % Count) : ((Pos + 1) % Count);
      }

      Ctx->Focus = Ids[Pos];
      UiInvalidateAll (Window);
      break;
    }

    case WM_TIMER:
      if ((Ctx->Page == 1) && (Event->TimerId == ID_TIMER) && (Ctx->Ly.InfoCardR.W > 0)) {
        GOOD_EFI_RECT  R;

        R.X = Ctx->Ly.InfoCardR.X;
        R.Y = Ctx->Ly.InfoCardR.Y;
        R.W = (UINT32)Ctx->Ly.InfoCardR.W;
        R.H = (UINT32)Ctx->Ly.InfoCardR.H;
        UiInvalidate (Window, &R);
      }

      break;

    case WM_ACTIVATE:
      if (Event->Value == 1) {
        UiSetTimer (Window, ID_TIMER, 1000, TRUE);
      }

      break;

    case WM_THEME_CHANGED:
      UiInvalidateAll (Window);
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
  SET_CTX              Ctx;
  GOOD_EFI_UI_SYSTEM_INFO Info;

  ZeroMem (&Ctx, sizeof (Ctx));
  Ctx.Dark   = TRUE;
  Ctx.Accent = 0x4CC2FF;

  if (!EFI_ERROR (UiConnect ())) {
    if (!EFI_ERROR (UiGetInfo (&Info))) {
      Ctx.Dark   = Info.DarkTheme;
      Ctx.Accent = Info.AccentColor;
    }
  }

  return UiRun (ImageHandle, L"Settings", 640, 440, GOOD_EFI_WS_RESIZABLE, SetWndProc, &Ctx);
}
