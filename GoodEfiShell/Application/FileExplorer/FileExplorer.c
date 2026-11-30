/** @file
  File Explorer - GoodEfiShell demo application. Browses every FAT volume the
  firmware sees (FS0..FSn, same enumeration order as the shell), shows the
  files in a list and can launch .efi applications through the shell.
  Picture files (BMP/PNG/JPG/JPEG) open in the sibling ImageViewer.efi and
  text files (TXT/LOG/NSH/C/INF/...) in the sibling TextEditor.efi; both are
  handed to the shell so they run in a launch frame of their own (own taskbar
  button, like DualCommander). Anything else - and any file whose sibling app
  cannot be started - opens in the built-in viewer: text (ASCII or UTF-16LE)
  or a hex dump for binary data. F4 or the Edit button sends the viewed file
  to TextEditor.efi.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/LoadedImage.h>
#include <Guid/FileInfo.h>
#include <UiLib.h>

#define FE_MAX_VOLS     8
#define FE_MAX_ENTRIES  160
#define FE_NAME_LEN     72

#define FE_VIEW_MAX     (128 * 1024)               // viewer load cap
#define FE_VIEW_TAB     4                          // tab stop, columns
#define FE_VIEW_CHUNK   (16 * 1024)                // file->Read chunk

#define FE_TB_H         40                       // toolbar
#define FE_VS_H         26                       // volume strip
#define FE_ROW_H        26
#define FE_STATUS_H     UI_STATUS_H

#define ID_NONE         (-1)
#define ID_BACK         (-2)
#define ID_REFRESH      (-3)
#define ID_EDIT         (-4)

typedef struct {
  CHAR16   Name[FE_NAME_LEN];
  UINT64   Size;
  UINT64   Attr;
} FE_ENTRY;

typedef struct {
  GOOD_EFI_UI_WINDOW  Window;
  EFI_HANDLE   Vols[FE_MAX_VOLS];
  UINTN        VolCount;
  UINTN        Vol;
  CHAR16       Path[256];                        // "" = root, else no leading '\'
  FE_ENTRY     *Entries;
  UINTN        EntryCount;
  UINTN        Folders;
  UINTN        Sel;
  INT32        Hover;                            // row index or button id
  INT32        Press;                            // button id being pressed
  INT32        Scroll;
  BOOLEAN      Busy;
  EFI_STATUS   LastError;

  // Read-only text viewer rendered inside this same window (Viewing mode).
  BOOLEAN      Viewing;
  CHAR16       ViewName[FE_NAME_LEN];
  CHAR8        *ViewData;                        // raw bytes loaded
  UINTN        ViewLen;                          // bytes loaded (<= FE_VIEW_MAX)
  UINT64       ViewSize;                         // full size on disk
  BOOLEAN      ViewIsText;                       // FALSE: hex dump of ViewData
  CHAR16       *ViewText;                        // text lines, NUL per line
  UINT32       *ViewLineOff;                     // ViewText offset of each line
  INT32        ViewLineCount;
  INT32        ViewScroll;                       // top visible line
} FE_CTX;

// ---------------------------------------------------------------------------

STATIC VOID
FeViewClose (
  IN FE_CTX  *Ctx
  );

STATIC VOID
FeEditViewed (
  IN FE_CTX  *Ctx
  );

// ---------------------------------------------------------------------------
// Volumes
// ---------------------------------------------------------------------------

STATIC
VOID
FeScanVolumes (
  IN FE_CTX  *Ctx
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       I;

  Ctx->VolCount = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return;
  }

  for (I = 0; (I < Count) && (Ctx->VolCount < FE_MAX_VOLS); I++) {
    Ctx->Vols[Ctx->VolCount++] = Handles[I];
  }

  FreePool (Handles);
}

// ---------------------------------------------------------------------------
// Directory reading
// ---------------------------------------------------------------------------

STATIC
CHAR16
FeLowChar (
  IN CHAR16  C
  )
{
  return (CHAR16)(((C >= L'A') && (C <= L'Z')) ? (CHAR16)(C + 32) : C);
}

// ASCII case-insensitive strcmp; the edk2 Unicode StriCmp was dropped
// from BaseLib in this tree.
STATIC
INTN
FeStriCmp (
  IN CONST CHAR16  *S1,
  IN CONST CHAR16  *S2
  )
{
  while ((*S1 != L'\0') && (FeLowChar (*S1) == FeLowChar (*S2))) {
    S1++;
    S2++;
  }

  return (INTN)FeLowChar (*S1) - (INTN)FeLowChar (*S2);
}

STATIC
VOID
FeAddEntry (
  IN FE_CTX         *Ctx,
  IN CONST CHAR16   *Name,
  IN UINT64         Size,
  IN UINT64         Attr
  )
{
  FE_ENTRY  *E;
  UINTN     I;
  FE_ENTRY  Tmp;

  if (Ctx->EntryCount >= FE_MAX_ENTRIES) {
    return;
  }

  E = &Ctx->Entries[Ctx->EntryCount++];
  StrCpyS (E->Name, FE_NAME_LEN, Name);
  E->Size = Size;
  E->Attr = Attr;

  if ((Attr & EFI_FILE_DIRECTORY) != 0) {
    Ctx->Folders++;
  }

  // insertion sort: directories first, then case-insensitive by name
  I = Ctx->EntryCount - 1;
  while (I > 0) {
    BOOLEAN  CurDir = (Ctx->Entries[I].Attr & EFI_FILE_DIRECTORY) != 0;
    BOOLEAN  PrvDir = (Ctx->Entries[I - 1].Attr & EFI_FILE_DIRECTORY) != 0;

    if (CurDir == PrvDir) {
      if (FeStriCmp (Ctx->Entries[I].Name, Ctx->Entries[I - 1].Name) >= 0) {
        break;
      }
    } else if (PrvDir) {
      break;
    }

    Tmp = Ctx->Entries[I];
    Ctx->Entries[I] = Ctx->Entries[I - 1];
    Ctx->Entries[I - 1] = Tmp;
    I--;
  }
}

STATIC
VOID
FeReload (
  IN FE_CTX  *Ctx
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_HANDLE                  Root;
  EFI_FILE_HANDLE                  Dir;
  EFI_FILE_INFO                    *Info;
  UINTN                            BufSize;
  UINTN                            InfoSize;
  CONST CHAR16                     *Name;
  UINTN                            Len;

  Ctx->EntryCount = 0;
  Ctx->Folders    = 0;
  Ctx->Scroll     = 0;
  Ctx->Sel        = FE_MAX_ENTRIES;
  Ctx->LastError  = EFI_SUCCESS;
  FeViewClose (Ctx);                             // navigating leaves the viewer

  if (Ctx->Vol >= Ctx->VolCount) {
    Ctx->LastError = EFI_NOT_FOUND;
    return;
  }

  Status = gBS->HandleProtocol (
                  Ctx->Vols[Ctx->Vol],
                  &gEfiSimpleFileSystemProtocolGuid,
                  (VOID **)&Fs
                  );
  if (EFI_ERROR (Status)) {
    Ctx->LastError = Status;
    return;
  }

  Root = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    Ctx->LastError = Status;
    return;
  }

  Dir = Root;
  if (Ctx->Path[0] != L'\0') {
    Status = Root->Open (Root, &Dir, Ctx->Path, EFI_FILE_MODE_READ, 0);
    Root->Close (Root);
    if (EFI_ERROR (Status)) {
      Ctx->LastError = Status;
      return;
    }
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + (512 * sizeof (CHAR16));
  Info     = AllocatePool (InfoSize);
  if (Info == NULL) {
    Dir->Close (Dir);
    Ctx->LastError = EFI_OUT_OF_RESOURCES;
    return;
  }

  for ( ; ; ) {
    BufSize = InfoSize;
    Status  = Dir->Read (Dir, &BufSize, Info);
    if (EFI_ERROR (Status) || (BufSize == 0)) {
      break;
    }

    if ((Info->Size < SIZE_OF_EFI_FILE_INFO) || (Info->Size > BufSize)) {
      continue;
    }

    Name = Info->FileName;
    Len  = (Info->Size - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16);
    if ((Len == 0) || (Name[Len - 1] != L'\0')) {
      if (Len < 2) {
        continue;
      }

      ((CHAR16 *)Name)[Len - 1] = L'\0';
    }

    if ((StrCmp (Name, L".") == 0) || (StrCmp (Name, L"..") == 0)) {
      continue;
    }

    if (StrLen (Name) >= FE_NAME_LEN) {
      continue;
    }

    FeAddEntry (Ctx, Name, Info->FileSize, Info->Attribute);
  }

  FreePool (Info);
  Dir->Close (Dir);
}

// ---------------------------------------------------------------------------
// Read-only text viewer (same window, "Viewing" mode)
// ---------------------------------------------------------------------------

STATIC
VOID
FeViewClose (
  IN FE_CTX  *Ctx
  )
{
  if (Ctx->ViewData != NULL) {
    FreePool (Ctx->ViewData);
    Ctx->ViewData = NULL;
  }

  if (Ctx->ViewText != NULL) {
    FreePool (Ctx->ViewText);
    Ctx->ViewText = NULL;
  }

  if (Ctx->ViewLineOff != NULL) {
    FreePool (Ctx->ViewLineOff);
    Ctx->ViewLineOff = NULL;
  }

  Ctx->ViewLen       = 0;
  Ctx->ViewSize      = 0;
  Ctx->ViewIsText    = FALSE;
  Ctx->ViewLineCount = 0;
  Ctx->ViewScroll    = 0;
  Ctx->Viewing       = FALSE;
}

// Classify like DualCommander: a UTF-16LE BOM wins; otherwise the sample is
// text unless it is full of control bytes (below 0x20, excluding TAB/LF/CR).
// High bytes (UTF-8 etc.) stay text - they just render through the font.
STATIC
BOOLEAN
FeSampleIsText (
  IN CONST UINT8  *Data,
  IN UINTN        Len,
  OUT BOOLEAN     *Utf16
  )
{
  UINTN  I;
  UINTN  Bad = 0;

  *Utf16 = (BOOLEAN)((Len >= 2) && (Data[0] == 0xFF) && (Data[1] == 0xFE));

  if (!*Utf16) {
    for (I = 0; I < Len; I++) {
      if ((Data[I] < 0x20) && (Data[I] != '\t') && (Data[I] != '\n') && (Data[I] != '\r')) {
        Bad++;
      }
    }
  }

  return (BOOLEAN)(*Utf16 || (Bad <= ((Len / 25) + 8)));
}

// Split a decoded CHAR16 source into lines: LF breaks, CR dropped, TAB
// expanded to FE_VIEW_TAB column stops, other control bytes become '?'.
// Fills ViewText/ViewLineOff/ViewLineCount.
STATIC
VOID
FeBuildLines (
  IN FE_CTX         *Ctx,
  IN CONST CHAR16   *Src,
  IN UINTN          SrcLen
  )
{
  UINTN   I;
  UINTN   Out;
  UINTN   Col;
  UINT32  Lines;
  CHAR16  *T;
  UINT32  *Off;

  T   = Ctx->ViewText;
  Off = Ctx->ViewLineOff;

  Out    = 0;
  Lines  = 0;
  Col    = 0;
  Off[0] = 0;

  for (I = 0; I < SrcLen; I++) {
    CHAR16  C = Src[I];

    if (C == L'\n') {
      T[Out++]     = L'\0';
      Off[++Lines] = (UINT32)Out;
      Col          = 0;
      continue;
    }

    if (C == L'\r') {
      continue;
    }

    if (C == L'\t') {
      do {
        T[Out++] = L' ';
        Col++;
      } while (((Col % FE_VIEW_TAB) != 0) && (Col < 256));

      continue;
    }

    T[Out++] = ((C < L' ') && (C != 1)) ? L'?' : C;
    Col++;
  }

  if ((SrcLen == 0) || (Src[SrcLen - 1] != L'\n')) {
    Lines++;
  }

  T[Out]     = L'\0';
  Off[Lines] = (UINT32)Out;
  Ctx->ViewLineCount = (INT32)Lines;
}

// One hex-dump row for line LineIdx: "00000010  7F 45 4C ...  |....|".
STATIC
VOID
FeHexLine (
  IN CONST FE_CTX  *Ctx,
  OUT CHAR16       *Out,
  IN  UINTN        Cap,
  IN  UINTN        LineIdx
  )
{
  UINTN  Start = LineIdx * 16;
  UINTN  J;

  UnicodeSPrint (Out, Cap * sizeof (CHAR16), L"%08X ", (UINT32)Start);

  for (J = 0; J < 16; J++) {
    CHAR16  Part[8];

    if ((Start + J) < Ctx->ViewLen) {
      UnicodeSPrint (Part, sizeof (Part), L"%02X ", (UINT8)Ctx->ViewData[Start + J]);
    } else {
      StrCpyS (Part, ARRAY_SIZE (Part), L"   ");
    }

    StrCatS (Out, Cap, Part);
  }

  StrCatS (Out, Cap, L"|");

  for (J = 0; J < 16; J++) {
    UINT8   B = ((Start + J) < Ctx->ViewLen) ? (UINT8)Ctx->ViewData[Start + J] : 0;
    CHAR16  G[3];

    G[0] = (CHAR16)((B >= 0x20) && (B < 0x7F) ? B : L'.');
    G[1] = L'\0';
    StrCatS (Out, Cap, G);
  }

  StrCatS (Out, Cap, L"|");
}

// Total viewer lines in the current mode (text lines vs. 16-byte hex rows).
STATIC
INT32
FeViewTotalLines (
  IN FE_CTX  *Ctx
  )
{
  if (Ctx->ViewIsText) {
    return Ctx->ViewLineCount;
  }

  return (INT32)((Ctx->ViewLen + 15) / 16);
}

// Visible viewer rows for the current window size.
STATIC
INT32
FeViewRows (
  IN FE_CTX  *Ctx
  )
{
  UINT32  W;
  UINT32  H;
  INT32   Rows;
  INT32   Top;

  if (EFI_ERROR (UiGetGeometry (Ctx->Window, NULL, NULL, &W, &H, NULL))) {
    return 1;
  }

  Top  = FE_TB_H + 1 + 6;
  Rows = ((INT32)H - FE_STATUS_H - 4 - Top) / ((INT32)gFontMono.LineHeight + 2);
  return (Rows < 1) ? 1 : Rows;
}

STATIC
VOID
FeClampViewScroll (
  IN FE_CTX  *Ctx
  )
{
  INT32  Max;

  Max = FeViewTotalLines (Ctx) - FeViewRows (Ctx);
  if (Max < 0) {
    Max = 0;
  }

  if (Ctx->ViewScroll > Max) {
    Ctx->ViewScroll = Max;
  }

  if (Ctx->ViewScroll < 0) {
    Ctx->ViewScroll = 0;
  }
}

// Load up to FE_VIEW_MAX bytes of a file and switch to Viewing mode. Text is
// decoded to lines (UTF-16LE BOM honoured); anything classified binary is
// shown as a hex dump, mirroring DualCommander's viewer.
STATIC
EFI_STATUS
FeViewOpen (
  IN FE_CTX    *Ctx,
  IN FE_ENTRY  *E
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_HANDLE                  Root;
  EFI_FILE_HANDLE                  File;
  CHAR16                           Full[320];
  CHAR8                            *Data;
  UINTN                            Total;
  UINTN                            ReadSize;
  BOOLEAN                          Utf16;
  BOOLEAN                          IsText;
  UINTN                            SrcLen;
  CHAR16                           *Src;
  CHAR16                           *Text;
  UINT32                           *Off;

  Full[0] = L'\\';
  Full[1] = L'\0';
  if (Ctx->Path[0] != L'\0') {
    StrCatS (Full, ARRAY_SIZE (Full), Ctx->Path);
    StrCatS (Full, ARRAY_SIZE (Full), L"\\");
  }

  StrCatS (Full, ARRAY_SIZE (Full), E->Name);

  Status = gBS->HandleProtocol (
                  Ctx->Vols[Ctx->Vol],
                  &gEfiSimpleFileSystemProtocolGuid,
                  (VOID **)&Fs
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Root = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  File = NULL;
  Status = Root->Open (Root, &File, Full, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    UiMsgBox (
      Ctx->Window,
      L"File Explorer",
      L"Cannot open this file for reading.",
      GOOD_EFI_MB_OK,
      NULL
      );
    return Status;
  }

  Data = AllocatePool (FE_VIEW_MAX);
  if (Data == NULL) {
    File->Close (File);
    Root->Close (Root);
    return EFI_OUT_OF_RESOURCES;
  }

  Total = 0;
  while (Total < FE_VIEW_MAX) {
    ReadSize = FE_VIEW_MAX - Total;
    if (ReadSize > FE_VIEW_CHUNK) {
      ReadSize = FE_VIEW_CHUNK;
    }

    Status = File->Read (File, &ReadSize, Data + Total);
    if (EFI_ERROR (Status) || (ReadSize == 0)) {
      break;
    }

    Total += ReadSize;
  }

  File->Close (File);
  Root->Close (Root);

  if ((Total == 0) && EFI_ERROR (Status) && (Status != EFI_DEVICE_ERROR)) {
    FreePool (Data);
    UiMsgBox (
      Ctx->Window,
      L"File Explorer",
      L"Cannot read this file.",
      GOOD_EFI_MB_OK,
      NULL
      );
    return Status;
  }

  FeViewClose (Ctx);

  Ctx->ViewData = Data;
  Ctx->ViewLen  = Total;
  Ctx->ViewSize = E->Size;
  StrCpyS (Ctx->ViewName, FE_NAME_LEN, E->Name);
  Ctx->ViewScroll = 0;
  Ctx->Viewing    = TRUE;

  IsText = FeSampleIsText ((CONST UINT8 *)Data, Total, &Utf16);

  if (!IsText) {
    Ctx->ViewIsText = FALSE;                     // hex dump straight from ViewData
    return EFI_SUCCESS;
  }

  // Decode to a CHAR16 source (skipping the UTF-16 BOM), then build the line
  // table from it. Worst case output: every source char a TAB expanded to.
  SrcLen = Utf16 ? ((Total - 2) / 2) : Total;
  Src    = AllocatePool ((SrcLen + 2) * sizeof (CHAR16));
  Text   = AllocatePool ((SrcLen * 4 + 16) * sizeof (CHAR16));
  Off    = AllocatePool ((SrcLen + 4) * sizeof (UINT32));

  if ((Src == NULL) || (Text == NULL) || (Off == NULL)) {
    if (Src  != NULL) {
      FreePool (Src);
    }

    if (Text != NULL) {
      FreePool (Text);
    }

    if (Off != NULL) {
      FreePool (Off);
    }

    Ctx->ViewIsText = FALSE;                     // out of memory: hex still works
    return EFI_SUCCESS;
  }

  if (Utf16) {
    UINTN  I;

    for (I = 0; I < SrcLen; I++) {
      Src[I] = (CHAR16)(((UINT8)Data[2 + (I * 2)]) | ((UINT16)(UINT8)Data[3 + (I * 2)] << 8));
    }
  } else {
    UINTN  I;

    for (I = 0; I < SrcLen; I++) {
      Src[I] = (CHAR16)(UINT8)Data[I];
    }
  }

  Ctx->ViewText    = Text;
  Ctx->ViewLineOff = Off;
  Ctx->ViewIsText  = TRUE;
  FeBuildLines (Ctx, Src, SrcLen);
  FreePool (Src);
  return EFI_SUCCESS;
}

STATIC
VOID
FePaintView (
  IN FE_CTX              *Ctx,
  IN OUT UINT32          *Px,
  IN     UINT32          W,
  IN     UINT32          H,
  IN     CONST UI_THEME  *T
  )
{
  INT32   Top;
  INT32   RowH;
  INT32   Rows;
  INT32   Total;
  INT32   I;
  INT32   NumW;
  INT32   TextX;
  INT32   Y;
  CHAR16  Buf[300];
  CHAR16  Num[16];

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  // ---- toolbar: back + edit buttons, full file path
  {
    UINT32  Bg = (Ctx->Hover == ID_BACK) ? T->ControlBgHover : T->ControlBg;

    UiFillRound (Px, W, H, 8, 6, 68, 28, 5, Bg, 255);
    UiStrokeRound (Px, W, H, 8, 6, 68, 28, 5, T->ControlBorder, 255);
    UiTextOut (
      Px, W, H, 22,
      6 + (28 - (INT32)gFontUiSm.LineHeight) / 2 + (INT32)gFontUiSm.Ascent,
      L"< Back", &gFontUiSm, T->TextPrimary
      );
  }

  {
    UINT32  Bg = (Ctx->Hover == ID_EDIT) ? T->ControlBgHover : T->ControlBg;

    UiFillRound (Px, W, H, 82, 6, 64, 28, 5, Bg, 255);
    UiStrokeRound (Px, W, H, 82, 6, 64, 28, 5, T->ControlBorder, 255);
    UiTextOut (
      Px, W, H, 96,
      6 + (28 - (INT32)gFontUiSm.LineHeight) / 2 + (INT32)gFontUiSm.Ascent,
      L"Edit", &gFontUiSm, T->TextPrimary
      );
  }

  {
    CHAR16  Disp[300];

    UnicodeSPrint (Disp, sizeof (Disp), L"FS%u:\\", (UINT32)Ctx->Vol);
    if (Ctx->Path[0] != L'\0') {
      StrCatS (Disp, sizeof (Disp) / sizeof (CHAR16), Ctx->Path);
      StrCatS (Disp, sizeof (Disp) / sizeof (CHAR16), L"\\");
    }

    StrCatS (Disp, sizeof (Disp) / sizeof (CHAR16), Ctx->ViewName);
    UiTextOutClipped (
      Px, W, H, 156, 6, (INT32)W - 170, Disp, &gFontUi, T->TextPrimary, TRUE, 28
      );
  }

  // ---- body: numbered text lines, or a hex dump for binary data
  Top  = FE_TB_H + 1 + 6;
  RowH = (INT32)gFontMono.LineHeight + 2;
  Rows = ((INT32)H - FE_STATUS_H - 4 - Top) / RowH;
  if (Rows < 1) {
    Rows = 1;
  }

  FeClampViewScroll (Ctx);
  Total = FeViewTotalLines (Ctx);

  TextX = 8;

  if (Ctx->ViewIsText) {
    NumW = 2 * (INT32)UiTextWidth (&gFontMono, L"0");
    {
      INT32  D;
      INT32  N;

      D = 1;
      for (N = Total; N >= 10; N /= 10) {
        D++;
      }

      NumW = D * (INT32)UiTextWidth (&gFontMono, L"0");
    }

    TextX = 8 + NumW + 10;
  }

  for (I = 0; I < Rows; I++) {
    INT32  Line = Ctx->ViewScroll + I;

    if (Line >= Total) {
      break;
    }

    Y = Top + I * RowH;

    if (!Ctx->ViewIsText) {
      FeHexLine (Ctx, Buf, ARRAY_SIZE (Buf), (UINTN)Line);
      UiTextOutClipped (
        Px, W, H, TextX, Y, (INT32)W - TextX - 8, Buf, &gFontMono, T->TextPrimary,
        TRUE, RowH
        );
      continue;
    }

    UnicodeSPrint (Num, sizeof (Num), L"%u", (UINT32)(Line + 1));
    UiTextOut (
      Px, W, H, 8 + NumW - (INT32)UiTextWidth (&gFontMono, Num),
      Y + 1 + (INT32)gFontMono.Ascent, Num, &gFontMono, T->TextSecondary
      );

    UiTextOutClipped (
      Px, W, H, TextX, Y, (INT32)W - TextX - 8,
      Ctx->ViewText + Ctx->ViewLineOff[Line], &gFontMono, T->TextPrimary,
      TRUE, RowH
      );
  }

  if (Ctx->ViewLen == 0) {
    UiTextOut (
      Px, W, H, 16, Top + 20, L"File is empty.", &gFontUi, T->TextSecondary
      );
  }

  UiScrollBar (
    Px, W, H,
    (INT32)W - 9,
    Top,
    (INT32)H - FE_STATUS_H - 4 - Top,
    (UINT32)Ctx->ViewScroll, (UINT32)Total, (UINT32)Rows
    );

  // ---- status bar
  UnicodeSPrint (
    Buf, sizeof (Buf), L"%u lines, %Lu bytes, %s%s",
    (UINT32)Total, Ctx->ViewSize,
    Ctx->ViewIsText ? L"text" : L"hex",
    (Ctx->ViewSize > Ctx->ViewLen) ? L", truncated" : L""
    );
  UiStatusBar (Px, W, H, T, L"Esc or Back to close, F4 to edit", Buf);
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

STATIC
VOID
FeGoRoot (
  IN FE_CTX  *Ctx
  )
{
  Ctx->Path[0] = L'\0';
  FeReload (Ctx);
  UiInvalidateAll (Ctx->Window);
}

STATIC
VOID
FeBack (
  IN FE_CTX  *Ctx
  )
{
  INTN  I;

  if (Ctx->Path[0] == L'\0') {
    return;
  }

  I = (INTN)StrLen (Ctx->Path) - 1;
  while ((I >= 0) && (Ctx->Path[I] != L'\\')) {
    I--;
  }

  if (I < 0) {
    Ctx->Path[0] = L'\0';
  } else {
    Ctx->Path[I] = L'\0';
  }

  FeReload (Ctx);
  UiInvalidateAll (Ctx->Window);
}

STATIC
VOID
FeEnterDir (
  IN FE_CTX         *Ctx,
  IN CONST CHAR16   *Name
  )
{
  CHAR16  New[256];

  if (Ctx->Path[0] != L'\0') {
    StrCpyS (New, ARRAY_SIZE (New), Ctx->Path);
    StrCatS (New, ARRAY_SIZE (New), L"\\");
  } else {
    New[0] = L'\0';
  }

  StrCatS (New, ARRAY_SIZE (New), Name);

  StrCpyS (Ctx->Path, ARRAY_SIZE (Ctx->Path), New);
  FeReload (Ctx);
  UiInvalidateAll (Ctx->Window);
}

// ---------------------------------------------------------------------------
// Sibling app launch: pictures open in ImageViewer.efi, text files in
// TextEditor.efi. The file path goes to the child as its LoadOptions, with a
// "FSu:" volume prefix (u = volume index, same enumeration order as the
// shell) so the target picks this very volume even when other volumes hold
// files with the same name.
// ---------------------------------------------------------------------------

#define FE_VIEWER_NAME  L"ImageViewer.efi"
#define FE_EDITOR_NAME  L"TextEditor.efi"

STATIC CHAR16  mLaunchOpts[320];

// Extensions the TextEditor can edit; anything else stays in the built-in
// read-only viewer.
STATIC CONST CHAR16  *mTextExts[] = {
  L"txt",  L"log",  L"md",   L"nsh",  L"help", L"ini",  L"cfg",
  L"conf", L"inf",  L"dsc",  L"fdf",  L"dec",  L"uni",  L"csv",
  L"tsv",  L"json", L"xml",  L"yml",  L"yaml", L"c",    L"h",
  L"cpp",  L"py",   L"sh",   L"bat",  L"ps1",  L"diff", L"patch"
};

STATIC
BOOLEAN
FeIsTextName (
  IN CONST CHAR16  *Name
  )
{
  UINTN   Len;
  UINTN   I;
  UINTN   C;
  CHAR16  Ext[5];
  CHAR16  Ch;

  Len = StrLen (Name);

  if (Len < 4) {
    return FALSE;
  }

  I = Len;

  while ((I > 0) && (Name[I - 1] != L'.')) {
    I--;
  }

  if ((I == 0) || ((Len - I) > 4)) {
    return FALSE;
  }

  for (C = 0; I + C < Len; C++) {
    Ch     = Name[I + C];
    Ext[C] = ((Ch >= L'A') && (Ch <= L'Z')) ? (CHAR16)(Ch + 32) : Ch;
  }

  Ext[Len - I] = L'\0';

  for (C = 0; C < ARRAY_SIZE (mTextExts); C++) {
    if (StrCmp (Ext, mTextExts[C]) == 0) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
FeIsImageName (
  IN CONST CHAR16  *Name
  )
{
  UINTN   Len;
  UINTN   I;
  UINTN   C;
  CHAR16  Ext[5];
  CHAR16  Ch;

  Len = StrLen (Name);

  if (Len < 5) {
    return FALSE;
  }

  I = Len;

  while ((I > 0) && (Name[I - 1] != L'.')) {
    I--;
  }

  if ((I == 0) || ((Len - I) > 4)) {
    return FALSE;
  }

  for (C = 0; I + C < Len; C++) {
    Ch     = Name[I + C];
    Ext[C] = ((Ch >= L'A') && (Ch <= L'Z')) ? (CHAR16)(Ch + 32) : Ch;
  }

  Ext[Len - I] = L'\0';

  return (StrCmp (Ext, L"bmp") == 0) || (StrCmp (Ext, L"png") == 0) ||
         (StrCmp (Ext, L"jpg") == 0) || (StrCmp (Ext, L"jpeg") == 0);
}

// True when the extension is exactly "efi" - a mere ".efi" substring in the
// middle of a name (notes.efi.txt) must not make the file look runnable.
STATIC
BOOLEAN
FeIsEfiName (
  IN CONST CHAR16  *Name
  )
{
  UINTN   Len;
  UINTN   I;
  UINTN   C;
  CHAR16  Ext[5];
  CHAR16  Ch;

  Len = StrLen (Name);

  if (Len < 5) {
    return FALSE;
  }

  I = Len;

  while ((I > 0) && (Name[I - 1] != L'.')) {
    I--;
  }

  //  I stops just past the dot, so Len - I counts the extension characters
  //  without it: "efi" is three, not four.
  if ((I == 0) || ((Len - I) != 3)) {
    return FALSE;
  }

  for (C = 0; I + C < Len; C++) {
    Ch     = Name[I + C];
    Ext[C] = ((Ch >= L'A') && (Ch <= L'Z')) ? (CHAR16)(Ch + 32) : Ch;
  }

  Ext[Len - I] = L'\0';

  return StrCmp (Ext, L"efi") == 0;
}

STATIC
EFI_STATUS
FeLaunchSibling (
  IN FE_CTX         *Ctx,
  IN CONST CHAR16   *AppName,
  IN CONST CHAR16   *FileName        // file in the current folder, passed to the app
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Parent;

  // "FSu:\dir\file" - the sibling apps parse this volume alias themselves
  UnicodeSPrint (mLaunchOpts, sizeof (mLaunchOpts), L"FS%u:\\", (UINT32)Ctx->Vol);

  if (Ctx->Path[0] != L'\0') {
    StrCatS (mLaunchOpts, ARRAY_SIZE (mLaunchOpts), Ctx->Path);
    StrCatS (mLaunchOpts, ARRAY_SIZE (mLaunchOpts), L"\\");
  }

  StrCatS (mLaunchOpts, ARRAY_SIZE (mLaunchOpts), FileName);

  Parent = NULL;
  Status = gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Parent);

  if (EFI_ERROR (Status) || (Parent == NULL)) {
    UiMsgBox (
      Ctx->Window,
      L"File Explorer",
      L"Cannot find the volume this app runs from.",
      GOOD_EFI_MB_OK,
      NULL
      );
    return EFI_NOT_FOUND;
  }

  //
  // Hand the app to the shell (LaunchAppEx) instead of running it as a
  // nested image of our own: it then owns a launch frame of its own, gets
  // its own taskbar button, and that button dies with it. A raw StartImage
  // would leave it inside File Explorer's frame, so its taskbar entry would
  // be re-attached to this window when the child closed (same fix as in
  // DualCommander).
  //
  Status = UiLaunchEx (Parent->DeviceHandle, AppName, mLaunchOpts);

  if (EFI_ERROR (Status)) {
    CHAR16  Msg[320];

    DEBUG ((DEBUG_ERROR, "FE: launch %s -> %r\n", AppName, Status));
    UnicodeSPrint (
      Msg, sizeof (Msg),
      L"Cannot start %s (%r) - keep it next to FileExplorer.efi.",
      AppName, Status
      );
    UiMsgBox (Ctx->Window, L"File Explorer", Msg, GOOD_EFI_MB_OK, NULL);
  }

  return Status;
}

// Open the file currently open in the built-in viewer with TextEditor.efi.
STATIC
VOID
FeEditViewed (
  IN FE_CTX  *Ctx
  )
{
  if (!Ctx->Viewing) {
    return;
  }

  if (!EFI_ERROR (FeLaunchSibling (Ctx, FE_EDITOR_NAME, Ctx->ViewName))) {
    FeReload (Ctx);                      // leaves the viewer, lists fresh files
    UiInvalidateAll (Ctx->Window);
  }
}

STATIC
VOID
FeOpenEntry (
  IN FE_CTX   *Ctx,
  IN UINTN    Index
  )
{
  FE_ENTRY  *E;
  CHAR16     Full[320];

  if (Index >= Ctx->EntryCount) {
    return;
  }

  E = &Ctx->Entries[Index];

  if ((E->Attr & EFI_FILE_DIRECTORY) != 0) {
    FeEnterDir (Ctx, E->Name);
    return;
  }

  // pictures belong to ImageViewer, text files to TextEditor; the built-in
  // text/hex viewer is only the fallback when the sibling cannot start
  if (FeIsImageName (E->Name)) {
    if (!EFI_ERROR (FeLaunchSibling (Ctx, FE_VIEWER_NAME, E->Name))) {
      UiInvalidateAll (Ctx->Window);
      return;
    }
  } else if (FeIsTextName (E->Name)) {
    if (!EFI_ERROR (FeLaunchSibling (Ctx, FE_EDITOR_NAME, E->Name))) {
      FeReload (Ctx);                  // the editor may have created or changed files
      UiInvalidateAll (Ctx->Window);
      return;
    }
  }

  if (!FeIsEfiName (E->Name)) {
    FeViewOpen (Ctx, E);
    UiInvalidateAll (Ctx->Window);
    return;
  }

  {
    UINT32  Answer;
    CHAR16  Q[320];

    UnicodeSPrint (Q, sizeof (Q), L"Run \"%s\"?", E->Name);
    if (EFI_ERROR (UiMsgBox (Ctx->Window, L"File Explorer", Q, GOOD_EFI_MB_YESNO, &Answer))) {
      return;
    }

    if (Answer != GOOD_EFI_MB_RESULT_YES) {
      return;
    }
  }

  Full[0] = L'\\';
  Full[1] = L'\0';
  if (Ctx->Path[0] != L'\0') {
    StrCatS (Full, ARRAY_SIZE (Full), Ctx->Path);
    StrCatS (Full, ARRAY_SIZE (Full), L"\\");
  }

  StrCatS (Full, ARRAY_SIZE (Full), E->Name);

  UiLaunch (Ctx->Vols[Ctx->Vol], Full);
  UiInvalidateAll (Ctx->Window);
}

// ---------------------------------------------------------------------------
// Layout + hit testing
// ---------------------------------------------------------------------------

#define FE_LIST_TOP  (FE_TB_H + 1 + FE_VS_H + 5)

STATIC
INT32
FeListRows (
  IN FE_CTX  *Ctx
  )
{
  UINT32  W;
  UINT32  H;
  INT32   Rows;

  if (EFI_ERROR (UiGetGeometry (Ctx->Window, NULL, NULL, &W, &H, NULL))) {
    return 1;
  }

  Rows = ((INT32)H - FE_LIST_TOP - FE_STATUS_H - 4) / FE_ROW_H;
  return (Rows < 1) ? 1 : Rows;
}

STATIC
VOID
FeClampScroll (
  IN FE_CTX  *Ctx
  )
{
  INT32  Max;

  Max = (INT32)Ctx->EntryCount - FeListRows (Ctx);
  if (Max < 0) {
    Max = 0;
  }

  if (Ctx->Scroll > Max) {
    Ctx->Scroll = Max;
  }

  if (Ctx->Scroll < 0) {
    Ctx->Scroll = 0;
  }
}

STATIC
INT32
FeHit (
  IN FE_CTX  *Ctx,
  IN INT32   X,
  IN INT32   Y
  )
{
  UINT32  W;
  UINT32  H;
  INT32   Row;

  if (EFI_ERROR (UiGetGeometry (Ctx->Window, NULL, NULL, &W, &H, NULL))) {
    return ID_NONE;
  }

  if (Ctx->Viewing) {
    // viewer mode: Back and Edit toolbar buttons are actionable
    if ((Y >= 6) && (Y < 6 + 28)) {
      if ((X >= 8) && (X < 76)) {
        return ID_BACK;
      }

      // Matches the painted Edit button (82, 6, 64, 28).
      if ((X >= 82) && (X < 82 + 64)) {
        return ID_EDIT;
      }
    }

    return ID_NONE;
  }

  if ((Y >= 6) && (Y < 6 + 28)) {
    if ((X >= 8) && (X < 76)) {
      return ID_BACK;
    }

    if ((X >= (INT32)W - 44) && (X < (INT32)W - 12)) {
      return ID_REFRESH;
    }
  }

  if ((Y >= FE_TB_H + 1) && (Y < FE_TB_H + 1 + FE_VS_H)) {
    INT32  I = (X - 8) / 54;
    if ((X >= 8) && (I >= 0) && ((UINTN)I < Ctx->VolCount) && (X < 8 + I * 54 + 48)) {
      return 100 + I;                            // volume button
    }
  }

  if ((Y >= FE_LIST_TOP) && ((INT32)H - FE_STATUS_H > Y)) {
    Row = (Y - FE_LIST_TOP) / FE_ROW_H;
    if ((Row + Ctx->Scroll) < (INT32)Ctx->EntryCount) {
      return Row + Ctx->Scroll;                  // entry row
    }
  }

  return ID_NONE;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
VOID
FeDrawFolderIcon (
  IN OUT UINT32  *Px, UINT32 W, UINT32 H,
  IN INT32  X, IN INT32  Y
  )
{
  UINT32  C = UI_RGB (0xF0, 0xB4, 0x4A);

  UiFillRect (Px, W, H, X + 1, Y + 2, 7, 2, C);
  UiFillRect (Px, W, H, X + 1, Y + 4, 14, 8, C);
  UiFillRect (Px, W, H, X + 2, Y + 6, 12, 5, UI_RGB (0xFF, 0xD2, 0x7A));
}

STATIC
VOID
FeDrawFileIcon (
  IN OUT UINT32  *Px, UINT32 W, UINT32 H,
  IN INT32  X, IN INT32  Y, IN BOOLEAN  IsExe
  )
{
  CONST UI_THEME  *T     = UiThemeRef ();
  UINT32          Body   = IsExe ? UI_RGB (0x7A, 0xC8, 0xFA)
                                 : (T->Dark ? UI_RGB (0xE8, 0xE8, 0xE8) : UI_RGB (0xFC, 0xFC, 0xFC));
  UINT32          Fold   = T->Dark ? UI_RGB (0x9A, 0x9A, 0x9A) : UI_RGB (0xC4, 0xC4, 0xC4);
  UINT32          Line   = T->Dark ? UI_RGB (0x77, 0x77, 0x77) : UI_RGB (0x8A, 0x8A, 0x8A);

  //
  // A light "page" needs an outline to read on the light list background;
  // the dark theme's gray page already stands off the dark background.
  //
  if (!T->Dark) {
    UiFillRect (Px, W, H, X + 1, Y, 13, 15, UI_RGB (0xB4, 0xB4, 0xB4));
  }

  UiFillRect (Px, W, H, X + 2, Y + 1, 11, 13, Body);
  UiFillRect (Px, W, H, X + 10, Y + 1, 3, 3, Fold);
  UiFillRect (Px, W, H, X + 4, Y + 5, 7, 1, Line);
  UiFillRect (Px, W, H, X + 4, Y + 8, 7, 1, Line);
}

STATIC
VOID
FePaint (
  IN FE_CTX  *Ctx
  )
{
  UINT32         *Px;
  UINT32         W;
  UINT32         H;
  CONST UI_THEME *T;
  INT32          Rows;
  INT32          I;
  CHAR16         Buf[300];

  if (EFI_ERROR (UiGetBuffer (Ctx->Window, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();

  if (Ctx->Viewing) {
    FePaintView (Ctx, Px, W, H, T);
    return;
  }

  //
  // The list draws strips and entry rows, not the whole client area, so wipe
  // it first: navigating into a smaller folder would otherwise leave the
  // previous one's entries showing through wherever no row is painted.
  //
  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  // ---- toolbar
  UiFillRect (Px, W, H, 0, 0, (INT32)W, FE_TB_H, T->WindowBgAlt);
  UiFillRect (Px, W, H, 0, FE_TB_H, (INT32)W, 1, T->Divider);

  // back button (enabled only when not at root)
  {
    BOOLEAN  Can = (Ctx->Path[0] != L'\0');
    UINT32   Bg = !Can ? T->WindowBgAlt
                : (Ctx->Hover == ID_BACK) ? T->ControlBgHover : T->ControlBg;

    UiFillRound (Px, W, H, 8, 6, 68, 28, 5, Bg, 255);
    UiStrokeRound (Px, W, H, 8, 6, 68, 28, 5, T->ControlBorder, 255);
    UiTextOut (
      Px, W, H, 22,
      6 + (28 - (INT32)gFontUiSm.LineHeight) / 2 + (INT32)gFontUiSm.Ascent,
      L"< Back", &gFontUiSm, Can ? T->TextPrimary : T->TextDisabled
      );
  }

  // refresh button
  {
    UINT32  Bg = (Ctx->Hover == ID_REFRESH) ? T->ControlBgHover : T->ControlBg;
    UiFillRound (Px, W, H, (INT32)W - 44, 6, 32, 28, 5, Bg, 255);
    UiStrokeRound (Px, W, H, (INT32)W - 44, 6, 32, 28, 5, T->ControlBorder, 255);
    UiTextOut (Px, W, H, (INT32)W - 33, 6 + 20, L"R", &gFontUiMd, T->TextPrimary);
  }

  // path label
  {
    CHAR16  Disp[300];

    UnicodeSPrint (
      Disp, sizeof (Disp), L"FS%u:\\%s",
      (UINT32)Ctx->Vol, Ctx->Path
      );
    UiTextOutClipped (
      Px, W, H, 86, 6, (INT32)W - 150, Disp, &gFontUi, T->TextPrimary, TRUE, 28
      );
  }

  // ---- volume strip
  for (I = 0; (UINTN)I < Ctx->VolCount; I++) {
    INT32   X = 8 + I * 54;
    UINT32  Bg = ((UINTN)I == Ctx->Vol) ? T->Accent
             : (Ctx->Hover == (100 + I)) ? T->ControlBgHover : T->ControlBg;

    UiFillRound (Px, W, H, X, FE_TB_H + 1, 48, FE_VS_H - 2, 4, Bg, 255);
    UiStrokeRound (Px, W, H, X, FE_TB_H + 1, 48, FE_VS_H - 2, 4, T->ControlBorder, 255);
    UnicodeSPrint (Buf, sizeof (Buf), L"FS%u", (UINT32)I);
    UiTextOut (
      Px, W, H, X + (48 - (INT32)UiTextWidth (&gFontUiSm, Buf)) / 2,
      FE_TB_H + 1 + (FE_VS_H - 2 - (INT32)gFontUiSm.LineHeight) / 2 + (INT32)gFontUiSm.Ascent,
      Buf, &gFontUiSm,
      ((UINTN)I == Ctx->Vol) ? T->AccentText : T->TextPrimary
      );
  }

  // ---- file list
  Rows  = FeListRows (Ctx);

  FeClampScroll (Ctx);

  for (I = 0; I < Rows; I++) {
    UINTN   Index = (UINTN)(Ctx->Scroll + I);
    INT32   Ry    = FE_LIST_TOP + I * FE_ROW_H;
    BOOLEAN Sel;
    BOOLEAN Hovered;

    if (Index >= Ctx->EntryCount) {
      break;
    }

    Sel     = (Index == Ctx->Sel);
    Hovered = ((INT32)Index == Ctx->Hover);

    if (Sel) {
      UiFillRect (Px, W, H, 6, Ry, (INT32)W - 12, FE_ROW_H, T->Accent);
    } else if (Hovered) {
      UiFillRect (Px, W, H, 6, Ry, (INT32)W - 12, FE_ROW_H, T->ControlBgHover);
    } else if ((I & 1) != 0) {
      UiFillRect (Px, W, H, 6, Ry, (INT32)W - 12, FE_ROW_H, T->WindowBgAlt);
    }

    if ((Ctx->Entries[Index].Attr & EFI_FILE_DIRECTORY) != 0) {
      FeDrawFolderIcon (Px, W, H, 14, Ry + 6);
    } else {
      FeDrawFileIcon (Px, W, H, 14, Ry + 6, FeIsEfiName (Ctx->Entries[Index].Name));
    }

    UiTextOutClipped (
      Px, W, H, 38, Ry, (INT32)W - 150, Ctx->Entries[Index].Name,
      &gFontUiSm, Sel ? T->AccentText : T->TextPrimary, TRUE, FE_ROW_H
      );

    if ((Ctx->Entries[Index].Attr & EFI_FILE_DIRECTORY) == 0) {
      CHAR16  Sz[32];

      UiSizeText (Sz, Ctx->Entries[Index].Size);
      UiTextOut (
        Px, W, H, (INT32)W - 20 - (INT32)UiTextWidth (&gFontUiSm, Sz), Ry + 18,
        Sz, &gFontUiSm, Sel ? T->AccentText : T->TextSecondary
        );
    }
  }

  // empty directory / error text
  if ((Ctx->EntryCount == 0) && !Ctx->Busy) {
    if (EFI_ERROR (Ctx->LastError)) {
      UnicodeSPrint (Buf, sizeof (Buf), L"Cannot open folder (%r).", Ctx->LastError);
    } else {
      StrCpyS (Buf, ARRAY_SIZE (Buf), L"This folder is empty.");
    }

    UiTextOut (
      Px, W, H, 16, FE_LIST_TOP + 30, Buf, &gFontUi, T->TextSecondary
      );
  }

  UiScrollBar (
    Px, W, H,
    (INT32)W - 9,
    FE_LIST_TOP,
    (INT32)(Rows * FE_ROW_H),
    (UINT32)Ctx->Scroll, (UINT32)Ctx->EntryCount, (UINT32)Rows
    );

  // ---- status bar
  UnicodeSPrint (
    Buf, sizeof (Buf), L"%u items, %u folders",
    (UINT32)Ctx->EntryCount, (UINT32)Ctx->Folders
    );
  UiStatusBar (
    Px, W, H, T, Buf,
    L"Arrows select  \x2022  Enter open  \x2022  Bksp up  \x2022  F5 refresh"
    );
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
FeWndProc (
  IN     GOOD_EFI_UI_WINDOW  Window,
  IN     VOID             *Context,
  IN OUT GOOD_EFI_UI_EVENT   *Event
  )
{
  FE_CTX  *Ctx = (FE_CTX *)Context;
  INT32   Hit;

  Ctx->Window = Window;

  switch (Event->Type) {
    case WM_PAINT:
      FePaint (Ctx);
      break;

    case WM_SIZE:
      UiInvalidateAll (Window);
      break;

    case WM_MOUSE_MOVE:
      Hit = FeHit (Ctx, Event->X, Event->Y);
      if (Hit != Ctx->Hover) {
        Ctx->Hover = Hit;
        UiInvalidateAll (Window);              // hover touches several strips
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Event->Buttons & GOOD_EFI_MB_LEFT) != 0) {
        Ctx->Press = FeHit (Ctx, Event->X, Event->Y);
      }

      break;

    case WM_MOUSE_UP:
      Hit = FeHit (Ctx, Event->X, Event->Y);
      if ((Ctx->Press != ID_NONE) && (Hit == Ctx->Press)) {
        if (Hit == ID_BACK) {
          if (Ctx->Viewing) {
            FeViewClose (Ctx);
            UiInvalidateAll (Window);
          } else {
            FeBack (Ctx);
          }
        } else if (Hit == ID_EDIT) {
          FeEditViewed (Ctx);
        } else if (Hit == ID_REFRESH) {
          FeReload (Ctx);
          UiInvalidateAll (Window);
        } else if (Hit >= 100) {
          Ctx->Vol   = (UINTN)(Hit - 100);
          Ctx->Sel   = FE_MAX_ENTRIES;
          Ctx->Path[0] = L'\0';
          FeReload (Ctx);
          UiInvalidateAll (Window);
        } else if (Hit >= 0) {
          if (Ctx->Sel != (UINTN)Hit) {
            Ctx->Sel = (UINTN)Hit;
            UiInvalidateAll (Window);
          }
        }
      }

      Ctx->Press = ID_NONE;
      break;

    case WM_MOUSE_DBLCLICK:
      Hit = FeHit (Ctx, Event->X, Event->Y);
      if (Hit >= 0) {
        FeOpenEntry (Ctx, (UINTN)Hit);
      }

      break;

    case WM_MOUSE_WHEEL:
      if (Ctx->Viewing) {
        Ctx->ViewScroll -= (INT32)Event->Wheel;
        FeClampViewScroll (Ctx);
      } else {
        Ctx->Scroll -= Event->Wheel;
        FeClampScroll (Ctx);
      }

      UiInvalidate (Window, NULL);
      break;

    case WM_KEY_DOWN:
      if (Ctx->Viewing) {
        INT32   Old = Ctx->ViewScroll;

        switch (Event->Scan) {
          case SCAN_ESC:
            FeViewClose (Ctx);
            UiInvalidateAll (Window);
            break;

          case SCAN_F4:
            FeEditViewed (Ctx);
            break;

          case SCAN_UP:         Ctx->ViewScroll -= 1;      break;
          case SCAN_DOWN:       Ctx->ViewScroll += 1;      break;
          case SCAN_PAGE_UP:    Ctx->ViewScroll -= FeViewRows (Ctx); break;
          case SCAN_PAGE_DOWN:  Ctx->ViewScroll += FeViewRows (Ctx); break;
          case SCAN_HOME:       Ctx->ViewScroll  = 0;      break;
          case SCAN_END:        Ctx->ViewScroll  = 0x7FFFFFFF; break;
          default:              break;
        }

        if (Ctx->Viewing) {
          FeClampViewScroll (Ctx);
          if (Ctx->ViewScroll != Old) {
            UiInvalidate (Window, NULL);
          }
        }
      } else {
        //
        // List mode: the arrows move the selection, Enter opens, Backspace or
        // Esc walks up a directory, F5 rescans and Alt+Left/Right switch the
        // volume tabs. The list scrolls to keep the selection visible.
        //
        INT32    Rows;
        INT32    Sel;
        BOOLEAN  Nav;                       // key navigated away: keep reset Sel

        if (Ctx->EntryCount == 0) {
          break;
        }

        Nav = FALSE;
        // Alt+arrow: cycle the volume tab strip
        if (((Event->ShiftState & GOOD_EFI_KS_ALT) != 0) && (Ctx->VolCount > 1)) {
          if ((Event->Scan == SCAN_RIGHT) || (Event->Scan == SCAN_LEFT)) {
            Ctx->Vol = (Event->Scan == SCAN_RIGHT)
                         ? (Ctx->Vol + 1) % Ctx->VolCount
                         : (Ctx->Vol + Ctx->VolCount - 1) % Ctx->VolCount;
            Ctx->Sel     = FE_MAX_ENTRIES;
            Ctx->Path[0] = L'\0';
            FeReload (Ctx);
            UiInvalidateAll (Window);
            break;
          }
        }

        Rows = FeListRows (Ctx);
        Sel  = (Ctx->Sel < Ctx->EntryCount) ? (INT32)Ctx->Sel : -1;

        switch (Event->Scan) {
          case SCAN_UP:      Sel = (Sel <= 0) ? 0 : (Sel - 1);                    break;
          case SCAN_DOWN:    Sel = (Sel < 0) ? 0 : MIN (Sel + 1, (INT32)Ctx->EntryCount - 1); break;
          case SCAN_PAGE_UP:   Sel = (Sel < 0) ? 0 : MAX (Sel - Rows, 0);         break;
          case SCAN_PAGE_DOWN: Sel = (Sel < 0) ? 0 : MIN (Sel + Rows, (INT32)Ctx->EntryCount - 1); break;
          case SCAN_HOME:    Sel = 0;                                             break;
          case SCAN_END:     Sel = (INT32)Ctx->EntryCount - 1;                    break;

          case SCAN_F5:
            FeReload (Ctx);
            UiInvalidateAll (Window);
            Nav = TRUE;
            break;

          case SCAN_ESC:
            FeBack (Ctx);                    // no-op at the root
            Nav = TRUE;
            break;

          default:
            if (Event->Char == CHAR_CARRIAGE_RETURN) {
              if (Sel >= 0) {
                FeOpenEntry (Ctx, (UINTN)Sel);
              }

              Nav = TRUE;
            } else if (Event->Char == CHAR_BACKSPACE) {
              FeBack (Ctx);
              Nav = TRUE;
            }

            break;
        }

        if (!Nav && (Sel >= 0) && ((UINTN)Sel != Ctx->Sel)) {
          Ctx->Sel = (UINTN)Sel;

          if (Sel < Ctx->Scroll) {
            Ctx->Scroll = Sel;
          } else if (Sel >= Ctx->Scroll + Rows) {
            Ctx->Scroll = Sel - Rows + 1;
          }

          FeClampScroll (Ctx);
          UiInvalidateAll (Window);
        }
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
      FeViewClose (Ctx);
      break;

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
  FE_CTX  *Ctx;

  Ctx = AllocateZeroPool (sizeof (FE_CTX));
  if (Ctx == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Ctx->Sel   = FE_MAX_ENTRIES;
  Ctx->Hover = ID_NONE;
  Ctx->Press = ID_NONE;

  Ctx->Entries = AllocateZeroPool (FE_MAX_ENTRIES * sizeof (FE_ENTRY));
  if (Ctx->Entries == NULL) {
    FreePool (Ctx);
    return EFI_OUT_OF_RESOURCES;
  }

  FeScanVolumes (Ctx);

  if (Ctx->VolCount > 0) {
    FeReload (Ctx);
  } else {
    Ctx->LastError = EFI_NOT_FOUND;
  }

  UiRun (ImageHandle, L"File Explorer", 620, 440, GOOD_EFI_WS_RESIZABLE, FeWndProc, Ctx);

  FreePool (Ctx->Entries);
  FreePool (Ctx);
  return EFI_SUCCESS;
}
