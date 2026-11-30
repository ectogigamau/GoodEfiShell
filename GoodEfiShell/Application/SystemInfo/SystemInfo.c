/** @file
  System Information - GoodEfiShell demo application. Reads the CPU through
  CPUID, the memory map through Boot Services, the firmware banner from the
  system table and the desktop state through GoodEfiUiProtocol.

  Every element is anchored to the window's client rect through the UiLib
  flow-layout engine: header (icon + text column) at the top, a divider
  under it, then row strips whose label/value columns share the content
  width by weight. Pixels only ever appear as margins, paddings and row
  heights, so the window can be resized (or maximized with Win+Up) freely.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <UiLib.h>
#include <Generated/GoodEfiAssets.h>

#define SI_TIMER_ID   1
#define SI_ROW_H      26
#define SI_HEAD_GAP   16            // header icon -> text column
#define SI_DIV_GAP    12            // divider <-> header / rows
#define SI_CELL_GAP   12            // label column -> value column
#define SI_LABEL_WT   2             // label : value width split
#define SI_VALUE_WT   3

#define SI_ROW_PROC        0
#define SI_ROW_FEAT        1
#define SI_ROW_MEMTOT      2
#define SI_ROW_MEMFREE     3
#define SI_ROW_FIRMWARE    4
#define SI_ROW_DISPLAY     5
#define SI_ROW_THEME       6
#define SI_ROW_UPTIME      7
#define SI_ROW_HANDLES     8
#define SI_ROW_COUNT       9

STATIC BOOLEAN  mCollected = FALSE;

STATIC CHAR16   mProcessor[96];
STATIC CHAR16   mFeatures[200];
STATIC CHAR16   mMemTotal[32];
STATIC CHAR16   mMemFree[32];
STATIC CHAR16   mFirmware[80];
STATIC CHAR16   mDisplay[32];
STATIC CHAR16   mTheme[48];
STATIC CHAR16   mHandles[24];
STATIC UINT64   mUptimeMs;

STATIC CONST CHAR16  *mRowLabels[SI_ROW_COUNT] = {
  L"Processor",
  L"Features",
  L"Memory total",
  L"Memory free",
  L"Firmware",
  L"Display",
  L"Theme",
  L"Shell uptime",
  L"UEFI handles"
};

// ---------------------------------------------------------------------------
// Collection
// ---------------------------------------------------------------------------

STATIC
VOID
SiCollectCpu (
  VOID
  )
{
  UINT32  MaxLeaf;
  UINT32  MaxExt;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  Unused;
  UINT32  Family;
  UINT32  Model;

  Unused = 0;

  AsmCpuid (0, &MaxLeaf, &Ebx, &Ecx, &Edx);

  // vendor string: EBX EDX ECX
  {
    CHAR8  Vendor[13];

    CopyMem (&Vendor[0],  &Ebx, 4);
    CopyMem (&Vendor[4],  &Edx, 4);
    CopyMem (&Vendor[8],  &Ecx, 4);
    Vendor[12] = 0;

    UnicodeSPrint (mProcessor, sizeof (mProcessor), L"%a", Vendor);
  }

  // brand string lives in extended leaves 0x80000002..4 when present
  MaxExt = 0;
  AsmCpuid (0x80000000, &MaxExt, &Unused, &Unused, &Unused);

  if (MaxExt >= 0x80000004) {
    CHAR8   Brand[49];
    UINTN   I;
    UINT32  *Dwords;

    Brand[48] = 0;
    Dwords    = (UINT32 *)Brand;

    for (I = 0; I < 3; I++) {
      AsmCpuid (
        0x80000002 + (UINT32)I,
        Dwords + I * 4,
        Dwords + I * 4 + 1,
        Dwords + I * 4 + 2,
        Dwords + I * 4 + 3
        );
    }

    UnicodeSPrint (mProcessor, sizeof (mProcessor), L"%a", Brand);
  } else if (MaxLeaf >= 1) {
    AsmCpuid (1, &Eax, &Unused, &Unused, &Unused);

    Family = (Eax >> 8) & 0xF;
    Model  = (Eax >> 4) & 0xF;
    if (Family == 0xF) {
      Family += (Eax >> 20) & 0xFF;
    }

    if ((Family == 6) || (Family == 0xF)) {
      Model += ((Eax >> 16) & 0xF) << 4;
    }

    UnicodeSPrint (
      mProcessor, sizeof (mProcessor),
      L"x86 family %u model %u", Family, Model
      );
  }

  // feature bits
  if (MaxLeaf >= 1) {
    CHAR16  Acc[200];

    AsmCpuid (1, &Unused, &Unused, &Ecx, &Edx);

    Acc[0] = L'\0';

    if ((Edx & BIT25) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"SSE "); }
    if ((Edx & BIT26) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"SSE2 "); }
    if ((Edx & BIT28) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"HTT "); }

    if ((Ecx & BIT0) != 0)  { StrCatS (Acc, ARRAY_SIZE (Acc), L"SSE3 "); }
    if ((Ecx & BIT9) != 0)  { StrCatS (Acc, ARRAY_SIZE (Acc), L"SSSE3 "); }
    if ((Ecx & BIT19) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"SSE4.1 "); }
    if ((Ecx & BIT20) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"SSE4.2 "); }
    if ((Ecx & BIT25) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"AES-NI "); }
    if ((Ecx & BIT28) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"AVX "); }
    if ((Ecx & BIT30) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"RDRAND "); }

    // NX bit comes from extended leaf 1
    MaxExt = 0;
    AsmCpuid (0x80000000, &MaxExt, &Unused, &Unused, &Unused);
    if (MaxExt >= 0x80000001) {
      AsmCpuid (0x80000001, &Unused, &Unused, &Unused, &Edx);
      if ((Edx & BIT20) != 0) { StrCatS (Acc, ARRAY_SIZE (Acc), L"NX "); }
    }

    if (Acc[0] == L'\0') {
      StrCpyS (Acc, ARRAY_SIZE (Acc), L"(none reported)");
    }

    StrCpyS (mFeatures, ARRAY_SIZE (mFeatures), Acc);
  } else {
    StrCpyS (mFeatures, ARRAY_SIZE (mFeatures), L"(cpuid leaf 1 unavailable)");
  }
}

STATIC
VOID
SiCollectMemory (
  VOID
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  EFI_MEMORY_DESCRIPTOR  *Map;
  UINTN                  Key;
  UINTN                  DescSize;
  UINT32                 DescVer;
  UINTN                  I;
  UINT64                 Total;
  UINT64                 Free;
  UINTN                  Retries;

  MapSize = 0;
  Map     = NULL;
  Total   = 0;
  Free    = 0;

  for (Retries = 0; Retries < 5; Retries++) {
    Status = gBS->GetMemoryMap (&MapSize, Map, &Key, &DescSize, &DescVer);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      if (Map != NULL) {
        FreePool (Map);
      }

      MapSize += 4096;
      Map = AllocatePool (MapSize);
      if (Map == NULL) {
        StrCpyS (mMemTotal, ARRAY_SIZE (mMemTotal), L"n/a");
        StrCpyS (mMemFree, ARRAY_SIZE (mMemFree), L"n/a");
        return;
      }

      continue;
    }

    break;
  }

  if (!EFI_ERROR (Status) && (Map != NULL)) {
    for (I = 0; I < (MapSize / DescSize); I++) {
      EFI_MEMORY_DESCRIPTOR  *D;

      D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + (I * DescSize));

      Total += (UINT64)D->NumberOfPages * 4096ULL;
      if (D->Type == EfiConventionalMemory) {
        Free += (UINT64)D->NumberOfPages * 4096ULL;
      }
    }

    UiSizeText (mMemTotal, Total);
    UiSizeText (mMemFree, Free);
  } else {
    StrCpyS (mMemTotal, ARRAY_SIZE (mMemTotal), L"n/a");
    StrCpyS (mMemFree, ARRAY_SIZE (mMemFree), L"n/a");
  }

  if (Map != NULL) {
    FreePool (Map);
  }
}

STATIC
VOID
SiCollectOnce (
  VOID
  )
{
  GOOD_EFI_UI_SYSTEM_INFO  Info;
  EFI_HANDLE            *Handles;
  UINTN                 HandleCount;

  if (mCollected) {
    return;
  }

  SiCollectCpu ();
  SiCollectMemory ();

  if (gST->FirmwareVendor != NULL) {
    UnicodeSPrint (
      mFirmware, sizeof (mFirmware),
      L"%s rev 0x%08x", gST->FirmwareVendor, gST->FirmwareRevision
      );
  } else {
    StrCpyS (mFirmware, ARRAY_SIZE (mFirmware), L"(no vendor string)");
  }

  if (!EFI_ERROR (UiGetInfo (&Info))) {
    UnicodeSPrint (mDisplay, sizeof (mDisplay), L"%u x %u pixels", Info.ScreenWidth, Info.ScreenHeight);
    UnicodeSPrint (mTheme, sizeof (mTheme), L"%s  #%06x", Info.DarkTheme ? L"Dark" : L"Light", Info.AccentColor & 0xFFFFFF);
    mUptimeMs = Info.ShellUptimeMs;
  } else {
    StrCpyS (mDisplay, ARRAY_SIZE (mDisplay), L"shell not running");
    StrCpyS (mTheme, ARRAY_SIZE (mTheme), L"-");
  }

  HandleCount = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &HandleCount, &Handles))) {
    FreePool (Handles);
  }

  UnicodeSPrint (mHandles, sizeof (mHandles), L"%u", (UINT32)HandleCount);

  mCollected = TRUE;
}

// ---------------------------------------------------------------------------
// Layout + painting
// ---------------------------------------------------------------------------

typedef struct {
  UI_RECTI  IconR;                  // header sprite (native size)
  UI_RECTI  TitleR;                 // "UEFI Device"
  UI_RECTI  SubR;                   // one-line blurb under the title
  UI_RECTI  DividerR;               // 1px line across the content box
  UI_RECTI  RowsR;                  // row area; rows below its end clip out
  UI_RECTI  RowR[SI_ROW_COUNT];     // full-width zebra strips
  UI_RECTI  LabelR[SI_ROW_COUNT];   // weighted label column of each row
  UI_RECTI  ValueR[SI_ROW_COUNT];   // weighted value column of each row
} SI_CTX;

STATIC SI_CTX  mCtx;
STATIC BOOLEAN mPainted = FALSE;

/// Derive every rect from the client box; nothing here is anchored to an
/// absolute pixel position. Called from paint, so hit-testing (none today)
/// and the timer invalidation always see the same geometry.
STATIC
VOID
SiLayout (
  IN  INT32   W,
  IN  INT32   H,
  OUT SI_CTX  *C
  )
{
  UI_RECTI  Client  = { 0, 0, W, H };
  UI_RECTI  Content = UiInner (&Client, 20, 16, 20, UI_STATUS_H + 10);
  UI_RECTI  Head;
  UI_RECTI  Rows;
  UI_RECTI  HeadR[2];
  UI_RECTI  ColR[2];
  UI_RECTI  CellR[2];
  UI_ELEM   El[SI_ROW_COUNT];
  INT32     ColH;
  UINTN     I;

  //
  // Header: icon + text column (title over subtitle), centred vertically
  // like a flex row. The column takes all the width the icon leaves.
  //
  ColH = (INT32)gFontUiMd.LineHeight + (INT32)gFontUiSm.LineHeight + 2;

  ZeroMem (El, sizeof (El));
  El[0].W = (INT32)gIconPc.W;
  El[0].H = (INT32)gIconPc.H;
  El[1].W = UI_FILL;
  El[1].H = ColH;

  Head   = Content;
  Head.H = MAX ((INT32)gIconPc.H, ColH);
  UiLayoutFlow (&Head, UI_FLOW_H, SI_HEAD_GAP, UiAlignCenter, UiJustifyStart, El, 2, HeadR);
  C->IconR = HeadR[0];

  ZeroMem (El, sizeof (El));
  El[0].Text = L"UEFI Device";
  El[0].Font = &gFontUiMd;
  El[1].Text = L"Running on the GoodEfiShell desktop";
  El[1].Font = &gFontUiSm;
  El[1].Margin.Top = 2;
  UiLayoutFlow (&HeadR[1], UI_FLOW_V, 0, UiAlignStart, UiJustifyStart, El, 2, ColR);
  C->TitleR = ColR[0];
  C->SubR   = ColR[1];

  //
  // Divider across the content box, SI_DIV_GAP under the header.
  //
  C->DividerR.X = Content.X;
  C->DividerR.Y = Content.Y + Head.H + SI_DIV_GAP;
  C->DividerR.W = Content.W;
  C->DividerR.H = 1;

  //
  // Rows: fixed-height strips stacked from the top of the remaining area
  // (slack falls to the bottom); each strip is then split into weighted
  // label/value columns, so both columns grow with the window.
  //
  Rows   = Content;
  Rows.Y = C->DividerR.Y + SI_DIV_GAP;
  Rows.H = MAX (Content.Y + Content.H - Rows.Y, 0);
  C->RowsR = Rows;

  ZeroMem (El, sizeof (El));

  for (I = 0; I < SI_ROW_COUNT; I++) {
    El[I].H         = SI_ROW_H;
    El[I].AlignSelf = UiAlignStretch;
  }

  UiLayoutFlow (&Rows, UI_FLOW_V, 0, UiAlignStretch, UiJustifyStart, El, SI_ROW_COUNT, C->RowR);

  for (I = 0; I < SI_ROW_COUNT; I++) {
    ZeroMem (El, sizeof (El));
    El[0].W = UI_FILLW (SI_LABEL_WT);
    El[0].H = SI_ROW_H;
    El[1].W = UI_FILLW (SI_VALUE_WT);
    El[1].H = SI_ROW_H;
    UiLayoutFlow (&C->RowR[I], UI_FLOW_H, SI_CELL_GAP, UiAlignStart, UiJustifyStart, El, 2, CellR);
    C->LabelR[I] = CellR[0];
    C->ValueR[I] = CellR[1];
  }
}

STATIC
VOID
SiPaint (
  IN GOOD_EFI_UI_WINDOW  Window
  )
{
  UINT32             *Px;
  UINT32             W;
  UINT32             H;
  CONST UI_THEME     *T;
  UINTN              I;
  CONST CHAR16       *Value;
  CHAR16             Up[24];

  if (EFI_ERROR (UiGetBuffer (Window, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();
  SiCollectOnce ();
  SiLayout ((INT32)W, (INT32)H, &mCtx);
  mPainted = TRUE;

  //
  // Full-client background: after a resize the back buffer still holds a
  // copy of the old (smaller) frame, so every paint must overwrite it
  // completely or the previous layout ghosts through.
  //
  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  // hero
  UiDrawSprite (Px, W, H, mCtx.IconR.X, mCtx.IconR.Y, gIconPc.Px, gIconPc.W, gIconPc.H);

  UiTextOut (
    Px, W, H, mCtx.TitleR.X, UiBaselineY (&mCtx.TitleR, &gFontUiMd),
    L"UEFI Device", &gFontUiMd, T->TextPrimary
    );
  UiTextOut (
    Px, W, H, mCtx.SubR.X, UiBaselineY (&mCtx.SubR, &gFontUiSm),
    L"Running on the GoodEfiShell desktop", &gFontUiSm, T->TextSecondary
    );

  UiLine (
    Px, W, H, mCtx.DividerR.X, mCtx.DividerR.Y,
    mCtx.DividerR.X + mCtx.DividerR.W - 1, mCtx.DividerR.Y, T->Divider, 1
    );

  UnicodeSPrint (
    Up, sizeof (Up),
    L"%u:%02u",
    (UINT32)(mUptimeMs / 60000ULL),
    (UINT32)((mUptimeMs / 1000ULL) % 60ULL)
    );

  for (I = 0; I < SI_ROW_COUNT; I++) {
    if (mCtx.RowR[I].Y + mCtx.RowR[I].H > mCtx.RowsR.Y + mCtx.RowsR.H) {
      break;                          // window shorter than the row list
    }

    if ((I & 1) != 0) {
      UiFillRect (
        Px, W, H, mCtx.RowR[I].X, mCtx.RowR[I].Y, mCtx.RowR[I].W, mCtx.RowR[I].H,
        T->WindowBgAlt
        );
    }

    UiTextOut (
      Px, W, H, mCtx.LabelR[I].X, UiBaselineY (&mCtx.RowR[I], &gFontUiSm),
      mRowLabels[I], &gFontUiSm, T->TextSecondary
      );

    switch (I) {
      case SI_ROW_PROC:    Value = mProcessor; break;
      case SI_ROW_FEAT:    Value = mFeatures;  break;
      case SI_ROW_MEMTOT:  Value = mMemTotal;  break;
      case SI_ROW_MEMFREE: Value = mMemFree;   break;
      case SI_ROW_FIRMWARE:Value = mFirmware;  break;
      case SI_ROW_DISPLAY: Value = mDisplay;   break;
      case SI_ROW_THEME:   Value = mTheme;     break;
      case SI_ROW_UPTIME:  Value = Up;         break;
      default:             Value = mHandles;   break;
    }

    UiTextOutClipped (
      Px, W, H, mCtx.ValueR[I].X, mCtx.ValueR[I].Y, mCtx.ValueR[I].W,
      Value, &gFontUiSm, T->TextPrimary, TRUE, SI_ROW_H
      );
  }

  UiStatusBar (
    Px, W, H, T,
    L"UEFI firmware and desktop overview",
    L"F5 refresh  \x2022  F10 exit"
    );
}

// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
SiWndProc (
  IN     GOOD_EFI_UI_WINDOW  Window,
  IN     VOID             *Context,
  IN OUT GOOD_EFI_UI_EVENT   *Event
  )
{
  GOOD_EFI_UI_SYSTEM_INFO  Info;

  (void)Context;

  switch (Event->Type) {
    case WM_PAINT:
      if (!mCollected) {
        UiSetTimer (Window, SI_TIMER_ID, 1000, TRUE);
      }

      SiPaint (Window);
      break;

    case WM_SIZE:
      UiInvalidateAll (Window);
      break;

    case WM_TIMER:
      if (!EFI_ERROR (UiGetInfo (&Info))) {
        mUptimeMs = Info.ShellUptimeMs;

        //
        // Repaint just the uptime row, using the rect the last paint
        // derived from the current window size.
        //
        if (mPainted) {
          GOOD_EFI_RECT  R;

          R.X = mCtx.RowR[SI_ROW_UPTIME].X;
          R.Y = mCtx.RowR[SI_ROW_UPTIME].Y;
          R.W = (UINT32)mCtx.RowR[SI_ROW_UPTIME].W;
          R.H = (UINT32)mCtx.RowR[SI_ROW_UPTIME].H;
          UiInvalidate (Window, &R);
        }
      }

      break;

    case WM_THEME_CHANGED:
      //
      // The "Theme" row reports the live desktop setting, so re-read it here;
      // the row would otherwise keep naming the mode the window was born in.
      //
      if (!EFI_ERROR (UiGetInfo (&Info))) {
        UnicodeSPrint (
          mTheme, sizeof (mTheme),
          L"%s  #%06x", Info.DarkTheme ? L"Dark" : L"Light", Info.AccentColor & 0xFFFFFF
          );
      }

      UiInvalidateAll (Window);
      break;

    case WM_KEY_DOWN:
      if (Event->Scan == SCAN_F5) {
        //
        // Re-read CPU, memory map and shell state on demand.
        //
        mCollected = FALSE;
        SiCollectOnce ();
        UiInvalidateAll (Window);
      } else if (Event->Scan == SCAN_F10) {
        UiClose ();
      }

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

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return UiRun (ImageHandle, L"System Information", 560, 420, GOOD_EFI_WS_RESIZABLE, SiWndProc, NULL);
}
