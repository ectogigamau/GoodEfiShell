/** @file
  MemView - a GUI memory viewer for the GoodEfiShell desktop.

  Two surfaces: a classic hex dump (16 bytes per row with an ASCII gutter)
  and the UEFI memory map as a clickable table. The toolbar carries an
  address field plus Go / -16 / +16 / -4K / +4K / Map / Refresh buttons;
  the mouse and the keyboard (arrows, PgUp/PgDn, G, M, R, F5) navigate.

  Safety: bytes are only dereferenced inside descriptors reported by
  GetMemoryMap() whose type is RAM-like. Anything else - holes, MMIO,
  unusable memory - renders as "--" instead of crashing the process.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/SimpleTextIn.h>           // SCAN_* codes
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <UiLib.h>

#define MV_TB_H       40                    // toolbar height
#define MV_ST_H       UI_STATUS_H               // unified status bar
#define MV_BTN_H      26
#define MV_MAX_REGS   192                   // memory map rows kept
#define MV_ADDR_DIG   16                    // hex digits of an address

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

typedef struct {
  UINT32  Type;
  UINT64  Base;
  UINT64  Pages;
} MV_REG;

STATIC MV_REG           mRegs[MV_MAX_REGS];
STATIC UINTN            mRegCount;
STATIC UINT64           mAddr;              // address under inspection
STATIC UINTN            mMapTop;            // first visible map row
STATIC BOOLEAN          mShowMap;
STATIC BOOLEAN          mAddrFocus;
STATIC BOOLEAN          mAddrNew;             // typing replaces the prefilled value
STATIC CHAR16           mAddrInput[MV_ADDR_DIG + 1];
STATIC INT32            mHoverBtn = -1;
STATIC INT32            mHoverRow = -1;
STATIC INT32            mPressBtn = -1;
STATIC GOOD_EFI_UI_WINDOW  mWin;

// ---------------------------------------------------------------------------
// Toolbar
// ---------------------------------------------------------------------------

#define MV_BTN_GO      0
#define MV_BTN_BACK16  1
#define MV_BTN_FWD16   2
#define MV_BTN_BACK4K  3
#define MV_BTN_FWD4K   4
#define MV_BTN_MAP     5
#define MV_BTN_REFRESH 6
#define MV_BTN_COUNT   7

STATIC CONST CHAR16  *mBtnText[MV_BTN_COUNT] = {
  L"Go", L"-16", L"+16", L"-4K", L"+4K", L"Map", L"Refresh"
};

STATIC CONST CHAR16  *mTypeNames[] = {
  L"Reserved", L"Loader Code", L"Loader Data", L"BS Code", L"BS Data",
  L"RT Code", L"RT Data", L"Conventional", L"Unusable", L"ACPI Reclaim",
  L"ACPI NVS", L"MMIO", L"MMIO Port", L"PAL", L"Persistent"
};

STATIC
UINT32
MV_ROW_H (
  VOID
  )
{
  return gFontMono.LineHeight + 4;
}

// ---------------------------------------------------------------------------
// Memory map
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
MemReadableType (
  IN UINT32  Type
  )
{
  //
  // RAM-like types only: MMIO / MMIO ports / PAL / unusable memory may
  // have side effects or fault outright, and is rendered as "--".
  //
  return ((Type >= EfiLoaderCode) && (Type <= EfiConventionalMemory)) ||
         (Type == EfiACPIReclaimMemory) ||
         (Type == EfiACPIMemoryNVS) ||
         (Type == EfiPersistentMemory);
}

STATIC
CONST CHAR16 *
MemTypeName (
  IN UINT32  Type
  )
{
  if (Type < ARRAY_SIZE (mTypeNames)) {
    return mTypeNames[Type];
  }

  return L"Unknown";
}

STATIC
EFI_STATUS
MemMapFetch (
  VOID
  )
{
  EFI_STATUS             Status;
  UINTN                  Size;
  UINTN                  Iter;
  UINTN                  DescSize;
  UINTN                  Count;
  UINTN                  I;
  UINTN                  Off;
  UINTN                  MapKey;
  UINT32                 DescVer;
  EFI_MEMORY_DESCRIPTOR  *Map;
  EFI_MEMORY_DESCRIPTOR  *D;

  for (Iter = 0; Iter < 4; Iter++) {
    Size = 0;
    Status = gBS->GetMemoryMap (&Size, NULL, &MapKey, &DescSize, &DescVer);

    Size += 32 * DescSize;                    // slack for churn since the call
    Map  = AllocatePool (Size);
    if (Map == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    Status = gBS->GetMemoryMap (&Size, Map, &MapKey, &DescSize, &DescVer);
    if (Status == EFI_SUCCESS) {
      break;
    }

    FreePool (Map);
    Map = NULL;
  }

  if (Map == NULL) {
    return EFI_DEVICE_ERROR;
  }

  Count = Size / DescSize;
  if (Count > MV_MAX_REGS) {
    Count = MV_MAX_REGS;
  }

  mRegCount = 0;
  for (I = 0, Off = 0; I < Count; I++, Off += DescSize) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Off);
    if (D->NumberOfPages == 0) {
      continue;
    }

    mRegs[mRegCount].Type  = (UINT32)D->Type;
    mRegs[mRegCount].Base  = D->PhysicalStart;
    mRegs[mRegCount].Pages = D->NumberOfPages;
    mRegCount++;
  }

  FreePool (Map);

  // sort by base address (insertion sort: the map is small and nearly sorted)
  for (I = 1; I < mRegCount; I++) {
    MV_REG  Key = mRegs[I];
    INTN    J   = (INTN)I - 1;

    while ((J >= 0) && (mRegs[J].Base > Key.Base)) {
      mRegs[J + 1] = mRegs[J];
      J--;
    }

    mRegs[J + 1] = Key;
  }

  return EFI_SUCCESS;
}

// Full containment of [Addr, Addr+Len) in one descriptor, else -1.
STATIC
INTN
MemRegionOf (
  IN UINT64  Addr,
  IN UINTN   Len
  )
{
  UINTN  I;
  UINT64 Size;

  for (I = 0; I < mRegCount; I++) {
    Size = mRegs[I].Pages * EFI_PAGE_SIZE;

    if ((Addr >= mRegs[I].Base) && (Len <= Size) &&
        ((Addr - mRegs[I].Base) <= (Size - Len)))
    {
      return (INTN)I;
    }
  }

  return -1;
}

STATIC
BOOLEAN
MemByte (
  IN  UINT64  Addr,
  OUT UINT8   *Byte
  )
{
  INTN  I = MemRegionOf (Addr, 1);

  if ((I < 0) || !MemReadableType (mRegs[I].Type)) {
    return FALSE;
  }

  *Byte = *(volatile UINT8 *)(UINTN)Addr;
  return TRUE;
}

// ---------------------------------------------------------------------------
// Layout (pure math, recomputed for paint and hit-testing)
// ---------------------------------------------------------------------------

typedef struct {
  UI_RECTI  Btn[MV_BTN_COUNT];
  UI_RECTI  Addr;
  UI_RECTI  Body;
} MV_LAYOUT;

STATIC
VOID
MemLayout (
  IN  UINT32     W,
  IN  UINT32     H,
  OUT MV_LAYOUT  *L
  )
{
  INT32  I;
  INT32  X;
  INT32  Bw;
  INT32  Top = (MV_TB_H - MV_BTN_H) / 2 + 1;

  X = (INT32)W - 12;

  for (I = MV_BTN_COUNT - 1; I >= 0; I--) {
    Bw = (INT32)UiTextWidth (&gFontUiSm, mBtnText[I]) + 26;
    if (Bw < 44) {
      Bw = 44;
    }

    X       -= Bw;
    L->Btn[I].X = X;
    L->Btn[I].Y = Top;
    L->Btn[I].W = Bw;
    L->Btn[I].H = MV_BTN_H;
    X       -= 8;
  }

  L->Addr.X = 12;
  L->Addr.Y = Top;
  L->Addr.W = MAX (X - 8 - 12, 120);
  L->Addr.H = MV_BTN_H;

  L->Body.X = 0;
  L->Body.Y = MV_TB_H;
  L->Body.W = (INT32)W;
  L->Body.H = MAX ((INT32)H - MV_TB_H - MV_ST_H, 0);
}

STATIC
INT32
MemBtnHit (
  IN UINT32  W,
  IN UINT32  H,
  IN INT32   X,
  IN INT32   Y
  )
{
  MV_LAYOUT  L;
  INT32      I;

  MemLayout (W, H, &L);

  for (I = 0; I < MV_BTN_COUNT; I++) {
    if (UiPtInRect (X, Y, L.Btn[I].X, L.Btn[I].Y, L.Btn[I].W, L.Btn[I].H)) {
      return I;
    }
  }

  return -1;
}

// ---------------------------------------------------------------------------
// Navigation actions
// ---------------------------------------------------------------------------

STATIC
VOID
MemGoto (
  IN UINT64  Addr
  )
{
  DEBUG ((DEBUG_ERROR, "MV: goto %lx\n", Addr));

  mAddr = Addr;

  if (MemRegionOf (mAddr, 1) < 0) {
    // land on the first readable region instead of a dead hole
    UINTN  I;

    for (I = 0; I < mRegCount; I++) {
      if (MemReadableType (mRegs[I].Type)) {
        mAddr = mRegs[I].Base;
        break;
      }
    }
  }

  mAddrFocus = FALSE;
}

STATIC
VOID
MemStep (
  IN INT64  Delta
  )
{
  DEBUG ((DEBUG_ERROR, "MV: step %ld addr %lx\n", Delta, mAddr));

  if (Delta < 0) {
    mAddr = (mAddr < (UINT64)(-Delta)) ? 0 : (mAddr - (UINT64)(-Delta));
  } else {
    mAddr += (UINT64)Delta;
  }

  mAddr &= ~((UINT64)0xF);
}

STATIC
VOID
MemRefresh (
  VOID
  )
{
  MemMapFetch ();

  if (mMapTop >= mRegCount) {
    mMapTop = 0;
  }

  mHoverRow = -1;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
VOID
MemPaintToolbar (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN MV_LAYOUT      *L
  )
{
  INT32    I;
  CHAR16   AddrText[MV_ADDR_DIG + 3];
  INT32    CaretX;
  UINT32   Bg;
  UINT32   Border;

  UiFillRect (Px, W, H, 0, 0, (INT32)W, MV_TB_H, T->WindowBg);
  UiFillRect (Px, W, H, 0, MV_TB_H - 1, (INT32)W, 1, T->Divider);

  // address field
  UiFillRound (Px, W, H, L->Addr.X, L->Addr.Y, L->Addr.W, L->Addr.H, 4, T->ControlBg, 255);
  UiStrokeRound (
    Px, W, H, L->Addr.X, L->Addr.Y, L->Addr.W, L->Addr.H, 4,
    mAddrFocus ? T->Accent : T->ControlBorder, 255
    );

  if (mAddrFocus) {
    StrCpyS (AddrText, ARRAY_SIZE (AddrText), L"0x");
    StrCatS (AddrText, ARRAY_SIZE (AddrText), mAddrInput);
  } else {
    UnicodeSPrint (AddrText, sizeof (AddrText), L"0x%016lx", mAddr);
  }

  UiTextOut (
    Px, W, H, L->Addr.X + 8, UiBaselineY (&L->Addr, &gFontMono),
    AddrText, &gFontMono, T->TextPrimary
    );

  if (mAddrFocus) {
    CaretX = L->Addr.X + 8 + (INT32)UiTextWidth (&gFontMono, AddrText) + 1;

    if (CaretX < L->Addr.X + L->Addr.W - 2) {
      UiFillRect (
        Px, W, H, CaretX, L->Addr.Y + 4, 1,
        L->Addr.H - 8, T->Accent
        );
    }
  }

  // buttons
  for (I = 0; I < MV_BTN_COUNT; I++) {
    if (mPressBtn == I) {
      Bg = T->ControlBgPressed;
    } else if (mHoverBtn == I) {
      Bg = T->ControlBgHover;
    } else {
      Bg = T->ControlBg;
    }

    Border = (mHoverBtn == I) ? T->Accent : T->ControlBorder;

    if ((I == MV_BTN_MAP) && mShowMap) {
      Bg     = T->Accent;
      Border = T->Accent;
    }

    UiFillRound (Px, W, H, L->Btn[I].X, L->Btn[I].Y, L->Btn[I].W, L->Btn[I].H, 6, Bg, 255);
    UiStrokeRound (Px, W, H, L->Btn[I].X, L->Btn[I].Y, L->Btn[I].W, L->Btn[I].H, 6, Border, 255);

    UiTextOut (
      Px, W, H,
      UiTextCX (&L->Btn[I], &gFontUiSm, mBtnText[I]),
      UiBaselineY (&L->Btn[I], &gFontUiSm),
      mBtnText[I], &gFontUiSm,
      ((I == MV_BTN_MAP) && mShowMap) ? T->AccentText : T->TextPrimary
      );
  }
}

STATIC
VOID
MemPaintHex (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN MV_LAYOUT      *L
  )
{
  UINT64  Top;
  UINT32  RowH;
  UINT32  Rows;
  UINT32  R;
  UINTN   I;
  INT32   y;
  INT32   xHex;
  INT32   xAsc;
  INT32   cw;
  CHAR16  Line[64];
  CHAR16  Hex[16 * 3 + 1];
  CHAR16  Asc[17];
  UINT8   B;
  BOOLEAN Ok;

  RowH = MV_ROW_H ();
  Rows = (UINT32)L->Body.H / RowH;
  Top  = mAddr & ~((UINT64)0xF);

  cw   = (INT32)UiTextWidth (&gFontMono, L"0");

  xHex = 10 + (INT32)UiTextWidth (&gFontMono, L"0000000000000000 ");
  xAsc = xHex + cw * 3 * 16 + 8;

  for (R = 0; R < Rows; R++) {
    UINT64  a = Top + (UINT64)R * 16;

    y = L->Body.Y + 4 + (INT32)(R * RowH);

    if ((R * 16) == 0) {
      UiBlendRect (Px, W, H, L->Body.X + 4, y - 2, L->Body.W - 8, (INT32)RowH - 2, T->Accent, 40);
    }

    UnicodeSPrint (Line, sizeof (Line), L"%016lx", a);
    UiTextOut (Px, W, H, 10, y + (INT32)gFontMono.Ascent, Line, &gFontMono, T->TextSecondary);

    Hex[0] = L'\0';
    Asc[0] = L'\0';

    for (I = 0; I < 16; I++) {
      Ok = MemByte (a + I, &B);

      UnicodeSPrint (Line, sizeof (Line), Ok ? L" %02x" : L" --", Ok ? B : 0);
      StrCatS (Hex, ARRAY_SIZE (Hex), Line);

      if (Ok && (B >= 0x20) && (B <= 0x7E)) {
        Line[0] = (CHAR16)B;
        Line[1] = L'\0';
      } else {
        Line[0] = L'.';
        Line[1] = L'\0';
      }

      StrCatS (Asc, ARRAY_SIZE (Asc), Line);
    }

    UiTextOut (Px, W, H, xHex, y + (INT32)gFontMono.Ascent, Hex + 1, &gFontMono, T->TextPrimary);
    UiTextOut (Px, W, H, xAsc, y + (INT32)gFontMono.Ascent, Asc, &gFontMono, T->TextSecondary);
  }
}

STATIC
VOID
MemPaintMap (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN MV_LAYOUT      *L
  )
{
  UINT32  RowH;
  UINT32  Rows;
  UINT32  R;
  INT32   y;
  INT32   xLen;
  INT32   xType;
  INT32   xR;
  CHAR16  Line[64];
  CHAR16  Size[32];

  RowH = MV_ROW_H ();
  Rows = (UINT32)L->Body.H / RowH;

  xLen  = 10 + (INT32)UiTextWidth (&gFontMono, L"0000000000000000  ");
  xType = xLen + (INT32)UiTextWidth (&gFontMono, L"000000000000  ");
  xR    = xType + (INT32)UiTextWidth (&gFontMono, L"Conventional  ");

  y = L->Body.Y + 4;
  UiFillRect (Px, W, H, 0, y - 4, (INT32)W, (INT32)RowH, T->WindowBgAlt);
  UiTextOut (Px, W, H, 10,     y + (INT32)gFontMono.Ascent, L"Base",           &gFontMono, T->TextSecondary);
  UiTextOut (Px, W, H, xLen,   y + (INT32)gFontMono.Ascent, L"Length",         &gFontMono, T->TextSecondary);
  UiTextOut (Px, W, H, xType,  y + (INT32)gFontMono.Ascent, L"Type",           &gFontMono, T->TextSecondary);
  UiTextOut (Px, W, H, xR,     y + (INT32)gFontMono.Ascent, L"R", &gFontMono, T->TextSecondary);

  for (R = 1; R < Rows; R++) {
    UINTN   Idx  = mMapTop + R - 1;
    INT32   ry   = y + (INT32)(R * RowH);
    BOOLEAN Here;
    BOOLEAN Read;

    if (Idx >= mRegCount) {
      break;
    }

    Here = (mAddr >= mRegs[Idx].Base) &&
           (mAddr < mRegs[Idx].Base + mRegs[Idx].Pages * EFI_PAGE_SIZE);
    Read = MemReadableType (mRegs[Idx].Type);

    if (Here) {
      UiBlendRect (Px, W, H, 4, ry - 2, L->Body.W - 8, (INT32)RowH - 2, T->Accent, 55);
    } else if ((INT32)Idx == mHoverRow) {
      UiBlendRect (Px, W, H, 4, ry - 2, L->Body.W - 8, (INT32)RowH - 2, T->TextPrimary, 18);
    }

    UnicodeSPrint (Line, sizeof (Line), L"%016lx", mRegs[Idx].Base);
    UiTextOut (Px, W, H, 10, ry + (INT32)gFontMono.Ascent, Line, &gFontMono,
               Here ? T->Accent : T->TextPrimary);

    UiSizeText (Size, mRegs[Idx].Pages * EFI_PAGE_SIZE);
    UiTextOut (Px, W, H, xLen, ry + (INT32)gFontMono.Ascent, Size, &gFontMono, T->TextPrimary);

    UiTextOut (Px, W, H, xType, ry + (INT32)gFontMono.Ascent,
               MemTypeName (mRegs[Idx].Type), &gFontMono, T->TextPrimary);

    UiTextOut (Px, W, H, xR, ry + (INT32)gFontMono.Ascent,
               Read ? L"R" : L"-", &gFontMono,
               Read ? T->Accent : T->TextDisabled);
  }

  UiScrollBar (
    Px, W, H,
    (INT32)W - 9,
    y + (INT32)RowH,
    (INT32)((Rows - 1) * RowH),
    (UINT32)mMapTop, (UINT32)mRegCount, (UINT32)(Rows - 1)
    );
}

STATIC
VOID
MemPaintStatus (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T
  )
{
  CHAR16  Line[160];
  INTN    I;

  if (mShowMap) {
    UnicodeSPrint (
      Line, sizeof (Line),
      L"%u regions   |   click a row to inspect   |   F5 reload map",
      (UINT32)mRegCount
      );
  } else {
    I = MemRegionOf (mAddr, 1);

    if ((I >= 0) && MemReadableType (mRegs[I].Type)) {
      UINT64  Peek   = 0;
      BOOLEAN Enough = (MemRegionOf (mAddr, 8) >= 0);
      UINTN   J;

      for (J = 0; J < 8; J++) {
        UINT8  B;

        if (!MemByte (mAddr + J, &B)) {
          Peek = 0;
          break;
        }

        Peek |= (UINT64)B << (J * 8);
      }

      if (Enough) {
        UnicodeSPrint (
          Line, sizeof (Line),
          L"%s   |   [0x%016lx] = 0x%016lx   |   G goto, M map, wheel/PgUp scroll",
          MemTypeName (mRegs[I].Type), mAddr, Peek
          );
      } else {
        UnicodeSPrint (
          Line, sizeof (Line),
          L"%s   |   [0x%016lx]   |   G goto, M map, wheel/PgUp scroll",
          MemTypeName (mRegs[I].Type), mAddr
          );
      }
    } else {
      UnicodeSPrint (
        Line, sizeof (Line),
        L"0x%016lx is not inside a readable region   |   M map, G goto",
        mAddr
        );
    }
  }

  UiStatusBar (Px, W, H, T, Line, NULL);
}

STATIC
VOID
MemPaint (
  VOID
  )
{
  UINT32         *Px;
  UINT32         W;
  UINT32         H;
  CONST UI_THEME *T;
  MV_LAYOUT      L;

  if (EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();
  MemLayout (W, H, &L);

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  MemPaintToolbar (Px, W, H, T, &L);

  if (mShowMap) {
    MemPaintMap (Px, W, H, T, &L);
  } else {
    MemPaintHex (Px, W, H, T, &L);
  }

  MemPaintStatus (Px, W, H, T);
}

// ---------------------------------------------------------------------------
// Actions and events
// ---------------------------------------------------------------------------

STATIC
VOID
MemDoButton (
  IN INT32  Index
  )
{
  switch (Index) {
    case MV_BTN_GO:
      if (mAddrInput[0] != L'\0') {
        MemGoto (StrHexToUint64 (mAddrInput));
      }

      break;

    case MV_BTN_BACK16:
      MemStep (-16);
      break;

    case MV_BTN_FWD16:
      MemStep (16);
      break;

    case MV_BTN_BACK4K:
      MemStep (-0x1000);
      break;

    case MV_BTN_FWD4K:
      MemStep (0x1000);
      break;

    case MV_BTN_MAP:
      mShowMap   = !mShowMap;
      mAddrFocus = FALSE;
      mHoverRow  = -1;
      break;

    case MV_BTN_REFRESH:
      MemRefresh ();
      break;

    default:
      return;
  }

  UiInvalidateAll (mWin);
}

STATIC
VOID
MemFocusAddr (
  VOID
  )
{
  UINTN    I;
  UINT64   V = mAddr;
  CHAR16   Digits[MV_ADDR_DIG + 1];

  for (I = MV_ADDR_DIG; I > 0; I--) {
    Digits[I - 1] = (CHAR16)(L"0123456789ABCDEF"[V & 0xF]);
    V >>= 4;
  }

  Digits[MV_ADDR_DIG] = L'\0';

  // keep leading zeros out of the editor: they are re-added by the format
  for (I = 0; (I < (MV_ADDR_DIG - 1)) && (Digits[I] == L'0'); I++) {
  }

  StrCpyS (mAddrInput, ARRAY_SIZE (mAddrInput), Digits + I);
  mAddrFocus = TRUE;
  mAddrNew   = TRUE;
}

STATIC
VOID
MemKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32  C = Ev->Char;

  DEBUG ((DEBUG_ERROR, "MV: key Ch=%x Scan=%x\n", C, Ev->Scan));

  if (mAddrFocus) {
    if (((C >= L'0') && (C <= L'9')) ||
        ((C >= L'a') && (C <= L'f')) ||
        ((C >= L'A') && (C <= L'F')))
    {
      // the first keystroke replaces the address shown when focus began
      if (mAddrNew) {
        mAddrInput[0] = L'\0';
        mAddrNew      = FALSE;
      }

      if (StrLen (mAddrInput) < MV_ADDR_DIG) {
        UINTN  Len = StrLen (mAddrInput);

        mAddrInput[Len] = (CHAR16)CharToUpper ((CHAR16)C);
        mAddrInput[Len + 1] = L'\0';
      }
    } else if (C == 0x08) {                           // backspace
      mAddrNew = FALSE;
      if (mAddrInput[0] != L'\0') {
        mAddrInput[StrLen (mAddrInput) - 1] = L'\0';
      }
    } else if ((C == 0x0D) || (C == 0x0A)) {          // enter
      if (mAddrInput[0] != L'\0') {
        MemGoto (StrHexToUint64 (mAddrInput));
      }

      mAddrFocus = FALSE;
    } else if (C == 0x1B) {                           // esc
      mAddrFocus = FALSE;
    } else {
      return;
    }

    UiInvalidateAll (mWin);
    return;
  }

  // view-wide keys
  if ((C == L'g') || (C == L'G') || (C == 0x09)) {    // g / tab
    MemFocusAddr ();
    UiInvalidateAll (mWin);
    return;
  }

  if ((C == L'm') || (C == L'M')) {
    MemDoButton (MV_BTN_MAP);
    return;
  }

  if ((C == L'r') || (C == L'R') || (Ev->Scan == SCAN_F5)) {
    MemDoButton (MV_BTN_REFRESH);
    return;
  }

  // navigation. Scan carries EFI scan codes (see GOOD_EFI_UI_EVENT.Scan):
  // the shell's keyboard path translates PS/2 make codes to EFI values.
  switch (Ev->Scan) {
    case SCAN_UP:
      if (mShowMap) {
        if (mMapTop > 0) {
          mMapTop--;
        }
      } else {
        MemStep (-16);
      }

      break;

    case SCAN_DOWN:
      if (mShowMap) {
        if (mMapTop + 1 < mRegCount) {
          mMapTop++;
        }
      } else {
        MemStep (16);
      }

      break;

    case SCAN_PAGE_UP:
      if (mShowMap) {
        mMapTop = (mMapTop > 16) ? (mMapTop - 16) : 0;
      } else {
        MemStep (-16 * 16);
      }

      break;

    case SCAN_PAGE_DOWN:
      if (mShowMap) {
        mMapTop += 16;
        if (mMapTop >= mRegCount) {
          mMapTop = (mRegCount > 16) ? (mRegCount - 16) : 0;
        }
      } else {
        MemStep (16 * 16);
      }

      break;

    case SCAN_HOME:
      if (mShowMap) {
        mMapTop = 0;
      } else {
        INTN  I = MemRegionOf (mAddr, 1);

        if (I >= 0) {
          mAddr = mRegs[I].Base;
        } else {
          mAddr = 0;
          MemGoto (0);
        }
      }

      break;

    default:
      return;
  }

  UiInvalidateAll (mWin);
}

STATIC
VOID
MemMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32     W;
  UINT32     H;
  MV_LAYOUT  L;
  INT32      Hit;
  UINTN      Row;

  if (Ev->Type != WM_MOUSE_MOVE) {
    DEBUG ((DEBUG_ERROR, "MV: mouse T=%u X=%d Y=%d Wd=%d Bt=%u\n", Ev->Type, Ev->X, Ev->Y, Ev->Wheel, Ev->Buttons));
  }

  if (EFI_ERROR (UiGetGeometry (mWin, NULL, NULL, &W, &H, NULL))) {
    return;
  }

  MemLayout (W, H, &L);

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Hit = MemBtnHit (W, H, Ev->X, Ev->Y);

      Row = 0xFFFFFFFF;

      if (mShowMap && UiPtInRect (Ev->X, Ev->Y, L.Body.X, L.Body.Y, L.Body.W, L.Body.H)) {
        UINTN  Idx = mMapTop + (UINTN)((Ev->Y - L.Body.Y - 4) / (INT32)MV_ROW_H ());

        if ((Idx >= 1) && (Idx < mRegCount)) {
          Row = Idx - 1;                               // row 0 is the header
        }
      } else if (mShowMap) {
        Row = 0xFFFFFFFF;
      }

      if (((INT32)Row != mHoverRow) || (Hit != mHoverBtn)) {
        mHoverRow = (Row == 0xFFFFFFFF) ? -1 : (INT32)Row;
        mHoverBtn = Hit;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DOWN:
      Hit = MemBtnHit (W, H, Ev->X, Ev->Y);

      if (Hit >= 0) {
        mPressBtn  = Hit;
        mAddrFocus = FALSE;
      } else if (UiPtInRect (Ev->X, Ev->Y, L.Addr.X, L.Addr.Y, L.Addr.W, L.Addr.H)) {
        MemFocusAddr ();
      } else {
        mAddrFocus = FALSE;

        if (mShowMap && UiPtInRect (Ev->X, Ev->Y, L.Body.X, L.Body.Y, L.Body.W, L.Body.H)) {
          UINTN  Idx = mMapTop + (UINTN)((Ev->Y - L.Body.Y - 4) / (INT32)MV_ROW_H ());

          if ((Idx >= 1) && (Idx < mRegCount)) {
            mAddr    = mRegs[Idx - 1].Base;
            mShowMap = FALSE;
          }
        }
      }

      UiInvalidateAll (mWin);
      break;

    case WM_MOUSE_UP:
      if (mPressBtn >= 0) {
        Hit = MemBtnHit (W, H, Ev->X, Ev->Y);

        if (Hit == mPressBtn) {
          MemDoButton (Hit);
        }

        mPressBtn = -1;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_WHEEL:
      if (mShowMap) {
        if (Ev->Wheel < 0) {
          if (mMapTop + 3 < mRegCount) {
            mMapTop += 3;
          }
        } else if (mMapTop > 0) {
          mMapTop -= (mMapTop > 3) ? 3 : mMapTop;
        }
      } else {
        MemStep ((Ev->Wheel < 0) ? 48 : -48);
      }

      UiInvalidateAll (mWin);
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  GOOD_EFI_UI_WINDOW  W;
  GOOD_EFI_UI_EVENT   Ev;
  EFI_STATUS       Status;
  BOOLEAN          Quit;

  if (EFI_ERROR (UiConnect ())) {
    gST->ConOut->OutputString (gST->ConOut, L"MemView needs the GoodEfiShell desktop to be running.\r\n");
    return EFI_UNSUPPORTED;
  }

  MemMapFetch ();

  //
  // MemGoto lands on the first readable descriptor when the requested
  // address is not covered by the map (image data is host-side memory in
  // EmulatorPkg and deliberately not dereferenced).
  //
  MemGoto ((UINT64)(UINTN)&mRegs[0] & ~((UINT64)0xF));

  Status = Ui ()->CreateWindow (
                   Ui (), L"MemView", 860, 540,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &W
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mWin = W;
  Quit = FALSE;

  //
  // Polling event loop (no WndProc): the shell queues coalesced WM_PAINT and
  // delivers raw key/mouse input through UiWait().
  //
  while (!Quit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);
    if (EFI_ERROR (Status)) {
      break;                                   // window gone / shell exiting
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        MemPaint ();
        break;

      case WM_KEY_DOWN:
        MemKey (&Ev);
        break;

      case WM_MOUSE_MOVE:
      case WM_MOUSE_DOWN:
      case WM_MOUSE_UP:
      case WM_MOUSE_WHEEL:
        MemMouse (&Ev);
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        Quit = TRUE;
        break;

      default:
        break;
    }
  }

  Ui ()->DestroyWindow (Ui (), mWin);
  return EFI_SUCCESS;
}
