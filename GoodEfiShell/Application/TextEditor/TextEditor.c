/** @file
  TextEditor - a GUI text file editor for the GoodEfiShell desktop.

  Opens plain text files (ASCII / Latin-1 / UTF-16LE with BOM) from any
  volume exposing the simple file system protocol, edits them with mouse
  and keyboard (caret, selection, scrolling) and saves them back keeping
  the original encoding and line ending style.

  Toolbar: New / Open / Save buttons plus an editable path field; Enter
  in the field loads the file. Ctrl+N / Ctrl+O / Ctrl+S work when the
  console delivers control characters. Tab inserts 4 spaces; tabs found in
  loaded files are expanded to 4 spaces. A leading "FS0:" volume prefix in
  the path is stripped and the file is looked up on every mounted volume.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/SimpleTextIn.h>           // SCAN_* codes
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/LoadedImage.h>            // LoadOptions from DualCommander F4
#include <Guid/FileInfo.h>                   // EFI_FILE_INFO
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <UiLib.h>

#define TE_TB_H          40                  // toolbar height
#define TE_ST_H          UI_STATUS_H            // unified status bar
#define TE_BTN_H         26
#define TE_PATH_LEN      256
#define TE_STATUS_LEN    160
#define TE_MAX_FILE      (1024 * 1024)       // load cap
#define TE_GUTTER        56                  // line number column width
#define TE_PAD           8                   // text padding after gutter
#define TE_TAB           4                   // spaces per Tab key
#define TE_DRAW_CHARS    512                 // stack buffer per painted line
#define TE_TIMER_BLINK   1
#define TE_BLINK_MS      530

#define TE_BTN_NEW       0
#define TE_BTN_OPEN      1
#define TE_BTN_SAVE      2
#define TE_BTN_COUNT     3

STATIC CONST CHAR16  *mBtnText[TE_BTN_COUNT] = { L"New", L"Open", L"Save" };

// ---------------------------------------------------------------------------
// Document model: array of lines, each a growable CHAR16 buffer
// ---------------------------------------------------------------------------

typedef struct {
  CHAR16  *T;
  UINTN   Len;
  UINTN   Cap;
} TE_LINE;

STATIC TE_LINE          *mLines;
STATIC UINTN            mLineCount;
STATIC UINTN            mLineCap;
STATIC GOOD_EFI_UI_WINDOW  mWin;

STATIC UINTN    mCurR, mCurC;               // caret
STATIC UINTN    mSelR, mSelC;               // selection anchor
STATIC UINTN    mTopR;                      // first visible line
STATIC INT32    mLeftC;                     // first visible column (chars)
STATIC BOOLEAN  mDragging;
STATIC BOOLEAN  mDirty;
STATIC BOOLEAN  mBlink    = TRUE;
STATIC BOOLEAN  mFocused  = TRUE;
STATIC INT32    mHoverBtn = -1;
STATIC INT32    mPressBtn = -1;

STATIC CHAR16   mPath[TE_PATH_LEN];
STATIC BOOLEAN  mPathFocus;
STATIC CHAR16   mStatus[TE_STATUS_LEN];
STATIC BOOLEAN  mWasUtf16;                  // loaded UTF-16LE: save back as such
STATIC BOOLEAN  mCrlf;                      // keep CRLF line endings

STATIC EFI_HANDLE  mVols[16];
STATIC UINTN       mVolCount;
STATIC EFI_HANDLE  mFileVol;                // volume the file came from

// ---------------------------------------------------------------------------
// Line helpers
// ---------------------------------------------------------------------------

// Overlap-safe byte move (BaseMemoryLib here has no MoveMem).
STATIC
VOID
TeMove (
  IN       VOID       *Dst,
  IN CONST VOID       *Src,
  IN       UINTN      Len
  )
{
  UINT8        *D;
  CONST UINT8  *S;
  UINTN        I;

  D = (UINT8 *)Dst;
  S = (CONST UINT8 *)Src;

  if ((D == S) || (Len == 0)) {
    return;
  }

  if ((D < S) || (D >= (S + Len))) {
    CopyMem (D, S, Len);                       // disjoint
  } else if (D > S) {
    for (I = Len; I > 0; I--) {
      D[I - 1] = S[I - 1];
    }
  } else {
    for (I = 0; I < Len; I++) {
      D[I] = S[I];
    }
  }
}

STATIC
EFI_STATUS
TeLineSet (
  IN OUT TE_LINE  *L,
  IN     UINTN    Cap
  )
{
  CHAR16  *N;

  if (Cap <= L->Cap) {
    return EFI_SUCCESS;
  }

  Cap = MAX (Cap, L->Cap * 2);
  Cap = MAX (Cap, 32);

  N = AllocatePool (Cap * sizeof (CHAR16));
  if (N == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (L->T != NULL) {
    CopyMem (N, L->T, L->Len * sizeof (CHAR16));
    FreePool (L->T);
  }

  L->T   = N;
  L->Cap = Cap;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
TeArrayEnsure (
  IN UINTN  Need
  )
{
  TE_LINE  *N;
  UINTN    Cap;

  if (Need <= mLineCap) {
    return EFI_SUCCESS;
  }

  Cap = MAX (Need, mLineCap * 2);
  Cap = MAX (Cap, 64);

  N = AllocatePool (Cap * sizeof (TE_LINE));
  if (N == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (mLines != NULL) {
    CopyMem (N, mLines, mLineCount * sizeof (TE_LINE));
    FreePool (mLines);
  }

  mLines   = N;
  mLineCap = Cap;
  return EFI_SUCCESS;
}

// Insert a copy of S (N chars) as a new line at position At.
STATIC
EFI_STATUS
TeInsertRow (
  IN UINTN         At,
  IN CONST CHAR16  *S,
  IN UINTN         N
  )
{
  EFI_STATUS  Status;
  TE_LINE     *L;

  Status = TeArrayEnsure (mLineCount + 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (At < mLineCount) {
    TeMove (&mLines[At + 1], &mLines[At], (mLineCount - At) * sizeof (TE_LINE));
  }

  L = &mLines[At];
  L->T   = NULL;
  L->Len = 0;
  L->Cap = 0;

  Status = TeLineSet (L, N + 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (N > 0) {
    CopyMem (L->T, S, N * sizeof (CHAR16));
  }

  L->Len     = N;
  mLineCount++;
  return EFI_SUCCESS;
}

STATIC
VOID
TeRemoveRow (
  IN UINTN  At
  )
{
  if (At >= mLineCount) {
    return;
  }

  if (mLines[At].T != NULL) {
    FreePool (mLines[At].T);
  }

  if (At + 1 < mLineCount) {
    TeMove (&mLines[At], &mLines[At + 1], (mLineCount - At - 1) * sizeof (TE_LINE));
  }

  mLineCount--;
}

// Replace the whole document with Text (LF separated, Len chars).
STATIC
EFI_STATUS
TeSetText (
  IN CONST CHAR16  *Text,
  IN UINTN         Len
  )
{
  EFI_STATUS  Status;
  UINTN       I;
  UINTN       Start;

  while (mLineCount > 0) {
    TeRemoveRow (mLineCount - 1);
  }

  Start = 0;

  for (I = 0; I <= Len; I++) {
    if ((I == Len) || (Text[I] == L'\n')) {
      Status = TeInsertRow (mLineCount, Text + Start, I - Start);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Start = I + 1;
    }
  }

  if (mLineCount == 0) {
    Status = TeInsertRow (0, L"", 0);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  mCurR = mCurC = 0;
  mSelR = mSelC = 0;
  mTopR = 0;
  mLeftC = 0;
  return EFI_SUCCESS;
}

STATIC
VOID
TeFreeDoc (
  VOID
  )
{
  while (mLineCount > 0) {
    TeRemoveRow (mLineCount - 1);
  }

  if (mLines != NULL) {
    FreePool (mLines);
    mLines = NULL;
  }

  mLineCap = 0;
}

STATIC
EFI_STATUS
TeInsertCh (
  IN UINTN   R,
  IN UINTN   C,
  IN CHAR16  Ch
  )
{
  EFI_STATUS  Status;
  TE_LINE     *L;

  if (R >= mLineCount) {
    return EFI_INVALID_PARAMETER;
  }

  L = &mLines[R];

  if (C > L->Len) {
    C = L->Len;
  }

  Status = TeLineSet (L, L->Len + 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (C < L->Len) {
    TeMove (&L->T[C + 1], &L->T[C], (L->Len - C) * sizeof (CHAR16));
  }

  L->T[C] = Ch;
  L->Len++;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
TeHasSel (
  VOID
  )
{
  return (mSelR != mCurR) || (mSelC != mCurC);
}

STATIC
VOID
TeClearSel (
  VOID
  )
{
  mSelR = mCurR;
  mSelC = mCurC;
}

STATIC
VOID
TeSelRange (
  OUT UINTN  *R1,
  OUT UINTN  *C1,
  OUT UINTN  *R2,
  OUT UINTN  *C2
  )
{
  if ((mSelR < mCurR) || ((mSelR == mCurR) && (mSelC <= mCurC))) {
    *R1 = mSelR;
    *C1 = mSelC;
    *R2 = mCurR;
    *C2 = mCurC;
  } else {
    *R1 = mCurR;
    *C1 = mCurC;
    *R2 = mSelR;
    *C2 = mSelC;
  }
}

// Delete [R1,C1)..(R2,C2). Assumes the range is ordered and valid.
STATIC
EFI_STATUS
TeDeleteRange (
  IN UINTN  R1,
  IN UINTN  C1,
  IN UINTN  R2,
  IN UINTN  C2
  )
{
  EFI_STATUS  Status;
  TE_LINE     *A;
  TE_LINE     *B;
  UINTN       K;

  if ((R1 == R2) && (C1 == C2)) {
    return EFI_SUCCESS;
  }

  if (R1 >= mLineCount) {
    return EFI_INVALID_PARAMETER;
  }

  A = &mLines[R1];

  if (C1 > A->Len) {
    C1 = A->Len;
  }

  if (R2 > R1) {
    B = &mLines[MIN (R2, mLineCount - 1)];

    if (C2 > B->Len) {
      C2 = B->Len;
    }

    Status = TeLineSet (A, C1 + (B->Len - C2) + 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    TeMove (&A->T[C1], &B->T[C2], (B->Len - C2) * sizeof (CHAR16));
    A->Len = C1 + (B->Len - C2);

    // drop rows R1+1..R2 (their content already merged into row R1)
    for (K = R2; K > R1; K--) {
      TeRemoveRow (K);
    }
  } else {
    if (C2 > A->Len) {
      C2 = A->Len;
    }

    TeMove (&A->T[C1], &A->T[C2], (A->Len - C2) * sizeof (CHAR16));
    A->Len -= (C2 - C1);
  }

  mCurR = R1;
  mCurC = C1;
  TeClearSel ();
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Layout (pure math, recomputed for paint and hit-testing)
// ---------------------------------------------------------------------------

typedef struct {
  UI_RECTI  Btn[TE_BTN_COUNT];
  UI_RECTI  Path;
  UI_RECTI  Body;
} TE_LAYOUT;

STATIC
VOID
TeLayout (
  IN  UINT32     W,
  IN  UINT32     H,
  OUT TE_LAYOUT  *L
  )
{
  INT32  I;
  INT32  X;
  INT32  Bw;
  INT32  Top = (TE_TB_H - TE_BTN_H) / 2 + 1;

  X = (INT32)W - 12;

  for (I = TE_BTN_COUNT - 1; I >= 0; I--) {
    Bw = (INT32)UiTextWidth (&gFontUiSm, mBtnText[I]) + 26;
    if (Bw < 44) {
      Bw = 44;
    }

    X         -= Bw;
    L->Btn[I].X = X;
    L->Btn[I].Y = Top;
    L->Btn[I].W = Bw;
    L->Btn[I].H = TE_BTN_H;
    X         -= 8;
  }

  L->Path.X = 12;
  L->Path.Y = Top;
  L->Path.W = MAX (X - 8 - 12, 120);
  L->Path.H = TE_BTN_H;

  L->Body.X = 0;
  L->Body.Y = TE_TB_H;
  L->Body.W = (INT32)W;
  L->Body.H = MAX ((INT32)H - TE_TB_H - TE_ST_H, 0);
}

STATIC
INT32
TeBtnHit (
  IN UINT32  W,
  IN UINT32  H,
  IN INT32   X,
  IN INT32   Y
  )
{
  TE_LAYOUT  L;
  INT32      I;

  TeLayout (W, H, &L);

  for (I = 0; I < TE_BTN_COUNT; I++) {
    if (UiPtInRect (X, Y, L.Btn[I].X, L.Btn[I].Y, L.Btn[I].W, L.Btn[I].H)) {
      return I;
    }
  }

  return -1;
}

STATIC
UINT32
TeRowH (
  VOID
  )
{
  return gFontMono.LineHeight;
}

STATIC
INT32
TeCharW (
  VOID
  )
{
  return (INT32)UiTextWidth (&gFontMono, L"0");
}

STATIC
UINTN
TeVisibleRows (
  IN CONST TE_LAYOUT  *L
  )
{
  INT32  Rows = (L->Body.H - 8) / (INT32)TeRowH ();

  return (Rows < 1) ? 1 : (UINTN)Rows;
}

// Keep the caret inside the visible area (vertical + horizontal scroll).
STATIC
VOID
TeEnsureVisible (
  VOID
  )
{
  UINT32      W;
  UINT32      H;
  TE_LAYOUT   L;
  UINTN       Rows;
  INT32       ViewW;
  INT32       Cw;
  INT32       X;

  if (EFI_ERROR (UiGetGeometry (mWin, NULL, NULL, &W, &H, NULL))) {
    return;
  }

  TeLayout (W, H, &L);
  Rows  = TeVisibleRows (&L);
  Cw    = TeCharW ();
  ViewW = L.Body.W - TE_GUTTER - 2 * TE_PAD;

  if (mCurR < mTopR) {
    mTopR = mCurR;
  } else if (mCurR >= mTopR + Rows) {
    mTopR = mCurR - Rows + 1;
  }

  X = (INT32)mCurC * Cw;

  if (X < (mLeftC * Cw)) {
    mLeftC = X / Cw;
  } else if (X - (mLeftC * Cw) > ViewW - Cw) {
    mLeftC += (X - (mLeftC * Cw) - ViewW + Cw) / Cw + 1;
  }

  if (mLeftC < 0) {
    mLeftC = 0;
  }
}

// ---------------------------------------------------------------------------
// File I/O
// ---------------------------------------------------------------------------

STATIC
VOID
TeEnumVols (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       I;
  UINTN       Count;
  EFI_HANDLE  *Handles;

  mVolCount = 0;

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

  for (I = 0; (I < Count) && (mVolCount < ARRAY_SIZE (mVols)); I++) {
    mVols[mVolCount++] = Handles[I];
  }

  FreePool (Handles);
}

// Open Path Mode on one specific volume handle.
STATIC
EFI_STATUS
TeOpenOnVol (
  IN  EFI_HANDLE       Vol,
  IN  CONST CHAR16     *Path,
  IN  UINT64           Mode,
  OUT EFI_FILE_HANDLE  *File
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_HANDLE                  Root;

  Fs   = NULL;
  Root = NULL;

  Status = gBS->HandleProtocol (
                  Vol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  (VOID **)&Fs
                  );
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = Root->Open (Root, File, (CHAR16 *)Path, Mode, 0);
  Root->Close (Root);

  if (EFI_ERROR (Status)) {
    return Status;
  }

  return EFI_SUCCESS;
}

// Open Path READ/WRITE on the first volume that has (or accepts) it.
STATIC
EFI_STATUS
TeOpenOnAnyVol (
  IN  CONST CHAR16     *Path,
  IN  UINT64           Mode,
  OUT EFI_HANDLE       *Vol,   OPTIONAL
  OUT EFI_FILE_HANDLE  *File
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  Last;
  UINTN       I;

  Last = EFI_NOT_FOUND;

  for (I = 0; I < mVolCount; I++) {
    Status = TeOpenOnVol (mVols[I], Path, Mode, File);

    if (!EFI_ERROR (Status)) {
      if (Vol != NULL) {
        *Vol = mVols[I];
      }

      return EFI_SUCCESS;
    }

    Last = Status;
  }

  return Last;
}

// Recognise a leading "FS3:" style volume alias; u = volume index, the same
// enumeration order as the shell's fs0..fsN. TRUE + index when present.
STATIC
BOOLEAN
TeParseVolPrefix (
  IN  CONST CHAR16  *Path,
  OUT UINTN         *Index
  )
{
  UINTN   I;
  UINTN   V;

  if (((Path[0] != L'f') && (Path[0] != L'F')) ||
      ((Path[1] != L's') && (Path[1] != L'S')))
  {
    return FALSE;
  }

  I = 2;

  if ((Path[I] < L'0') || (Path[I] > L'9')) {
    return FALSE;
  }

  V = 0;

  while ((Path[I] >= L'0') && (Path[I] <= L'9')) {
    V = V * 10 + (UINTN)(Path[I] - L'0');
    I++;
  }

  if (Path[I] != L':') {
    return FALSE;
  }

  *Index = V;
  return TRUE;
}

// Drop a leading volume alias ("FS1:", or a legacy single-letter "X:") and
// any leading slashes: Root->Open() takes paths relative to the volume root,
// the alias itself is not understood.
STATIC
VOID
TeStripVol (
  IN  CONST CHAR16  *In,
  OUT CHAR16        *Out,
  IN  UINTN         OutSize
  )
{
  UINTN  Want;

  if (TeParseVolPrefix (In, &Want)) {
    while (*In != L':') {
      In++;
    }

    In++;
  } else if ((In[0] != L'\0') && (In[1] != L'\0') && (In[2] == L':')) {
    In += 3;
  }

  while ((*In == L'\\') || (*In == L'/')) {
    In++;
  }

  StrCpyS (Out, OutSize, In);
}

STATIC
EFI_STATUS
TeLoadFile (
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS       Status;
  EFI_HANDLE       Vol;
  EFI_FILE_HANDLE  File;
  EFI_FILE_INFO    *Info;
  UINTN            InfoSize;
  UINTN            Size;
  UINT8            *Data;
  UINTN            ReadSize;
  CHAR16           *Norm;
  UINTN            N;
  UINTN            I;
  UINTN            J;
  CHAR16           C;
  BOOLEAN          Specified;
  UINTN            Want;
  CHAR16           Real[TE_PATH_LEN];

  Specified = TeParseVolPrefix (Path, &Want);
  TeStripVol (Path, Real, ARRAY_SIZE (Real));

  Info = AllocatePool (SIZE_OF_EFI_FILE_INFO + 512);
  if (Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  // an explicit FSu: alias must resolve on that exact volume; without one
  // the first volume carrying the path wins
  if (Specified && (Want < mVolCount)) {
    Vol    = mVols[Want];
    Status = TeOpenOnVol (Vol, Real, EFI_FILE_MODE_READ, &File);
  } else if (Specified) {
    FreePool (Info);
    return EFI_NOT_FOUND;
  } else {
    Status = TeOpenOnAnyVol (Real, EFI_FILE_MODE_READ, &Vol, &File);
  }

  if (EFI_ERROR (Status)) {
    FreePool (Info);
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 512;
  Status   = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
  if (EFI_ERROR (Status)) {
    File->Close (File);
    FreePool (Info);
    return Status;
  }

  Size = (UINTN)Info->FileSize;

  if (Size > TE_MAX_FILE) {
    File->Close (File);
    FreePool (Info);
    return EFI_VOLUME_FULL;
  }

  Data = NULL;

  if (Size > 0) {
    Data = AllocatePool (Size);
    if (Data == NULL) {
      File->Close (File);
      FreePool (Info);
      return EFI_OUT_OF_RESOURCES;
    }

    ReadSize = Size;
    Status   = File->Read (File, &ReadSize, Data);
    File->Close (File);
    FreePool (Info);

    if (EFI_ERROR (Status)) {
      FreePool (Data);
      return Status;
    }

    Size = ReadSize;
  } else {
    File->Close (File);
    FreePool (Info);
  }

  //
  // Decode into CHAR16 and normalize newlines to LF. UTF-16LE files carry a
  // FF FE BOM; everything else is treated as 8-bit (Latin-1 superset).
  // Tabs expand to TE_TAB spaces, so column math stays trivial.
  //
  Norm = AllocatePool ((Size * TE_TAB + 2) * sizeof (CHAR16));
  if (Norm == NULL) {
    if (Data != NULL) {
      FreePool (Data);
    }

    return EFI_OUT_OF_RESOURCES;
  }

  N         = 0;
  mCrlf     = FALSE;
  mWasUtf16 = (Size >= 2) && (Data[0] == 0xFF) && (Data[1] == 0xFE);

  if (mWasUtf16) {
    for (I = 2; I + 1 < Size; I += 2) {
      C = (CHAR16)(Data[I] | ((UINT16)Data[I + 1] << 8));

      if ((C == L'\r') && (I + 3 < Size) && (Data[I + 2] == 0x0A) && (Data[I + 3] == 0x00)) {
        mCrlf = TRUE;
        continue;
      }

      if (C == L'\t') {
        for (J = 0; J < TE_TAB; J++) {
          Norm[N++] = L' ';
        }

        continue;
      }

      Norm[N++] = (C == L'\r') ? L'\n' : C;
    }
  } else {
    for (I = 0; I < Size; I++) {
      C = (CHAR16)Data[I];

      if ((C == L'\r') && (I + 1 < Size) && (Data[I + 1] == 0x0A)) {
        mCrlf = TRUE;
        continue;
      }

      if (C == L'\t') {
        for (J = 0; J < TE_TAB; J++) {
          Norm[N++] = L' ';
        }

        continue;
      }

      Norm[N++] = (C == L'\r') ? L'\n' : C;
    }
  }

  if (Data != NULL) {
    FreePool (Data);
  }

  Status = TeSetText (Norm, N);
  FreePool (Norm);

  if (!EFI_ERROR (Status)) {
    mFileVol = Vol;
    mDirty   = FALSE;
    DEBUG ((DEBUG_ERROR, "TE: load %s size=%u utf16=%d crlf=%d lines=%u\n",
            Path, (UINT32)Size, (UINTN)mWasUtf16, (UINTN)mCrlf, (UINT32)mLineCount));
  }

  return Status;
}

STATIC
EFI_STATUS
TeSaveFile (
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS       Status;
  EFI_HANDLE       Vol;
  EFI_FILE_HANDLE  File;
  UINT8            *Data;
  UINTN            Total;
  UINTN            Pos;
  UINTN            R;
  UINTN            I;
  CHAR16           C;
  UINTN            W;
  UINTN            NlLen;
  CONST CHAR16     *Nl;
  UINTN            Want;
  EFI_FILE_INFO    *Info;
  BOOLEAN          Truncated;
  CHAR16           Real[TE_PATH_LEN];

  TeStripVol (Path, Real, ARRAY_SIZE (Real));

  W     = mWasUtf16 ? 2 : 1;
  NlLen = mCrlf ? (mWasUtf16 ? 4 : 2) : (mWasUtf16 ? 2 : 1);
  Nl    = mCrlf ? L"\r\n" : L"\n";

  Total = 0;

  for (R = 0; R < mLineCount; R++) {
    Total += mLines[R].Len * W;

    if (R + 1 < mLineCount) {
      Total += NlLen;
    }
  }

  if (mWasUtf16) {
    Total += 2;                                       // FF FE BOM
  }

  Data = NULL;

  if (Total > 0) {
    Data = AllocatePool (Total);
    if (Data == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    Pos = 0;

    if (mWasUtf16) {
      Data[Pos++] = 0xFF;
      Data[Pos++] = 0xFE;
    }

    for (R = 0; R < mLineCount; R++) {
      for (I = 0; I < mLines[R].Len; I++) {
        C = mLines[R].T[I];

        if (mWasUtf16) {
          Data[Pos++] = (UINT8)(C & 0xFF);
          Data[Pos++] = (UINT8)(C >> 8);
        } else {
          Data[Pos++] = (UINT8)((C < 0x100) ? C : '?');
        }
      }

      if (R + 1 < mLineCount) {
        for (I = 0; I < StrLen (Nl); I++) {
          C = Nl[I];

          if (mWasUtf16) {
            Data[Pos++] = (UINT8)(C & 0xFF);
            Data[Pos++] = (UINT8)(C >> 8);
          } else {
            Data[Pos++] = (UINT8)C;
          }
        }
      }
    }
  }

  // Save back onto the volume the file came from - an explicit FSu: prefix
  // overrides that - otherwise use the first volume that accepts a
  // read/write/create open.
  Vol = mFileVol;

  if (TeParseVolPrefix (Path, &Want) && (Want < mVolCount)) {
    Vol = mVols[Want];
  }

  File   = NULL;
  Status = EFI_NOT_FOUND;

  if (Vol != NULL) {
    Status = TeOpenOnVol (Vol, Real,
                          EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                          &File);
  }

  if (EFI_ERROR (Status)) {
    Status = TeOpenOnAnyVol (Real,
                             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                             &Vol, &File);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "TE: save open %s -> %r\n", Real, Status));

    if (Data != NULL) {
      FreePool (Data);
    }

    return Status;
  }

  //
  // Truncate with SetInfo(EndOfFile = 0) first, then write the whole
  // document: the standard UEFI 2.x truncation move (the firmware does the
  // same for NvVars). Delete() + re-create used to work on the EmulatorPkg
  // thunk but is unreliable on the QEMU vfat target - the re-created entry
  // kept the old size there, silently chopping the tail off every save that
  // grew the file. Keep the delete path as a fallback for volumes that
  // reject SetInfo().
  //
  Info     = AllocateZeroPool (SIZE_OF_EFI_FILE_INFO + sizeof (CHAR16));
  Truncated = FALSE;

  if (Info != NULL) {
    Info->Size     = SIZE_OF_EFI_FILE_INFO;
    Info->FileSize = 0;

    Status    = File->SetInfo (File, &gEfiFileInfoGuid, Info->Size, Info);
    Truncated = !EFI_ERROR (Status);
    FreePool (Info);

    if (!Truncated) {
      DEBUG ((DEBUG_ERROR, "TE: save truncate %s -> %r\n", Real, Status));
    }
  }

  if (!Truncated) {
    //
    // Delete() closes the handle per spec (the EmulatorPkg thunk frees it
    // right away) - Close() must NOT follow it here.
    //
    Status = File->Delete (File);
    File   = NULL;
    Status = TeOpenOnVol (Vol, Real,
                          EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                          &File);

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "TE: save recreate %s -> %r\n", Real, Status));

      if (Data != NULL) {
        FreePool (Data);
      }

      return Status;
    }
  }

  if (Total > 0) {
    W = Total;
    Status = File->Write (File, &W, Data);
  }

  File->Close (File);

  if (Data != NULL) {
    FreePool (Data);
  }

  mFileVol = Vol;
  DEBUG ((DEBUG_ERROR, "TE: save %s -> %r bytes=%u\n", Path, Status, (UINT32)Total));
  return Status;
}

// ---------------------------------------------------------------------------
// Actions and status line
// ---------------------------------------------------------------------------

STATIC
VOID
TeSay (
  IN CONST CHAR16  *Fmt,  OPTIONAL
  ...
  )
{
  CHAR16  Msg[TE_STATUS_LEN];
  VA_LIST Args;

  if ((Fmt == NULL) || (Fmt[0] == L'\0')) {
    mStatus[0] = L'\0';
    return;
  }

  VA_START (Args, Fmt);
  UnicodeVSPrint (Msg, sizeof (Msg), Fmt, Args);
  VA_END (Args);
  StrCpyS (mStatus, ARRAY_SIZE (mStatus), Msg);
}

STATIC
EFI_STATUS
TeNewDoc (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = TeSetText (L"", 0);
  if (!EFI_ERROR (Status)) {
    mPath[0] = L'\0';
    mDirty   = FALSE;
    mFileVol = NULL;
    mCrlf    = FALSE;
    mWasUtf16 = FALSE;
  }

  return Status;
}

STATIC
VOID
TeDoOpen (
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS  Status;
  CHAR16      Msg[TE_STATUS_LEN];

  Status = TeLoadFile (Path);

  if (!EFI_ERROR (Status)) {
    UnicodeSPrint (Msg, sizeof (Msg), L"Opened %s", Path);
  } else {
    UnicodeSPrint (Msg, sizeof (Msg), L"Open %s failed: %r", Path, Status);
  }

  TeSay (Msg);
}

STATIC
VOID
TeDoSave (
  VOID
  )
{
  EFI_STATUS  Status;
  CHAR16      Msg[TE_STATUS_LEN];

  if (mPath[0] == L'\0') {
    TeSay (L"No file name - type a path in the toolbar, then Save");
    return;
  }

  Status = TeSaveFile (mPath);

  if (!EFI_ERROR (Status)) {
    mDirty = FALSE;
    UnicodeSPrint (Msg, sizeof (Msg), L"Saved %s (%u lines)", mPath, (UINT32)mLineCount);
  } else {
    UnicodeSPrint (Msg, sizeof (Msg), L"Save %s failed: %r", mPath, Status);
  }

  TeSay (Msg);
}

STATIC
VOID
TeDoButton (
  IN INT32  Index
  )
{
  switch (Index) {
    case TE_BTN_NEW:
      TeNewDoc ();
      TeSay (L"New file");
      break;

    case TE_BTN_OPEN:
      mPathFocus = TRUE;
      break;

    case TE_BTN_SAVE:
      TeDoSave ();
      break;

    default:
      return;
  }

  UiInvalidateAll (mWin);
}

// ---------------------------------------------------------------------------
// Editing primitives
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
TeTypeCh (
  IN CHAR16  Ch
  )
{
  EFI_STATUS  Status;

  if (TeHasSel ()) {
    UINTN  R1;
    UINTN  C1;
    UINTN  R2;
    UINTN  C2;

    TeSelRange (&R1, &C1, &R2, &C2);
    Status = TeDeleteRange (R1, C1, R2, C2);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Status = TeInsertCh (mCurR, mCurC, Ch);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mCurC++;
  mDirty = TRUE;
  TeClearSel ();                       // anchor follows the caret, else the
                                       // next keystroke would eat this char
  TeEnsureVisible ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
TeTypeStr (
  IN CONST CHAR16  *S
  )
{
  EFI_STATUS  Status;

  while (*S != L'\0') {
    Status = TeTypeCh (*S++);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  return EFI_SUCCESS;
}

// Split the current line at the caret (Enter).
STATIC
EFI_STATUS
TeEnter (
  VOID
  )
{
  EFI_STATUS  Status;
  TE_LINE     *L;
  UINTN       Keep;
  CHAR16      Buf[256];
  UINTN       N;

  if (TeHasSel ()) {
    UINTN  R1;
    UINTN  C1;
    UINTN  R2;
    UINTN  C2;

    TeSelRange (&R1, &C1, &R2, &C2);
    TeDeleteRange (R1, C1, R2, C2);
  }

  L    = &mLines[mCurR];
  Keep = L->Len - mCurC;

  if (Keep <= ARRAY_SIZE (Buf)) {
    N = Keep;
    CopyMem (Buf, &L->T[mCurC], N * sizeof (CHAR16));
    L->Len = mCurC;

    Status = TeInsertRow (mCurR + 1, Buf, N);
  } else {
    // very long tail: move ownership instead of copying twice
    Status = TeInsertRow (mCurR + 1, L"", 0);
    if (!EFI_ERROR (Status)) {
      TE_LINE  *M = &mLines[mCurR + 1];

      Status = TeLineSet (M, Keep + 1);
      if (!EFI_ERROR (Status)) {
        CopyMem (M->T, &L->T[mCurC], Keep * sizeof (CHAR16));
        M->Len = Keep;
        L->Len = mCurC;
      }
    }
  }

  if (!EFI_ERROR (Status)) {
    mCurR++;
    mCurC  = 0;
    mDirty = TRUE;
    TeClearSel ();
    TeEnsureVisible ();
  }

  return Status;
}

STATIC
EFI_STATUS
TeBackspace (
  VOID
  )
{
  EFI_STATUS  Status;
  TE_LINE     *L;
  TE_LINE     *P;
  UINTN       OldLen;

  if (TeHasSel ()) {
    UINTN  R1;
    UINTN  C1;
    UINTN  R2;
    UINTN  C2;

    TeSelRange (&R1, &C1, &R2, &C2);
    mDirty = TRUE;
    return TeDeleteRange (R1, C1, R2, C2);
  }

  L = &mLines[mCurR];

  if (mCurC > 0) {
    TeMove (&L->T[mCurC - 1], &L->T[mCurC], (L->Len - mCurC) * sizeof (CHAR16));
    L->Len--;
    mCurC--;
    mDirty = TRUE;
    TeClearSel ();                     // otherwise the next key eats a char
    TeEnsureVisible ();
    return EFI_SUCCESS;
  }

  if (mCurR == 0) {
    return EFI_SUCCESS;
  }

  // join with the previous line
  P      = &mLines[mCurR - 1];
  OldLen = P->Len;

  Status = TeLineSet (P, OldLen + L->Len + 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  CopyMem (&P->T[OldLen], L->T, L->Len * sizeof (CHAR16));
  P->Len += L->Len;

  TeRemoveRow (mCurR);
  mCurR--;
  mCurC  = OldLen;
  mDirty = TRUE;
  TeClearSel ();
  TeEnsureVisible ();
  return EFI_SUCCESS;
}

// Delete forward (Del key).
STATIC
EFI_STATUS
TeDelKey (
  VOID
  )
{
  EFI_STATUS  Status;
  TE_LINE     *L;

  if (TeHasSel ()) {
    UINTN  R1;
    UINTN  C1;
    UINTN  R2;
    UINTN  C2;

    TeSelRange (&R1, &C1, &R2, &C2);
    mDirty = TRUE;
    return TeDeleteRange (R1, C1, R2, C2);
  }

  L = &mLines[mCurR];

  if (mCurC < L->Len) {
    TeMove (&L->T[mCurC], &L->T[mCurC + 1], (L->Len - mCurC - 1) * sizeof (CHAR16));
    L->Len--;
    mDirty = TRUE;
    return EFI_SUCCESS;
  }

  if (mCurR + 1 < mLineCount) {
    TE_LINE  *Nx = &mLines[mCurR + 1];

    Status = TeLineSet (L, L->Len + Nx->Len + 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    CopyMem (&L->T[L->Len], Nx->T, Nx->Len * sizeof (CHAR16));
    L->Len += Nx->Len;
    TeRemoveRow (mCurR + 1);
    mDirty = TRUE;
    return EFI_SUCCESS;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
TeSelectAll (
  VOID
  )
{
  mSelR  = 0;
  mSelC  = 0;
  mCurR  = mLineCount - 1;
  mCurC  = mLines[mLineCount - 1].Len;
  TeEnsureVisible ();
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
TeIsPathCh (
  IN CHAR16  C
  )
{
  return (((C >= L'a') && (C <= L'z')) || ((C >= L'A') && (C <= L'Z')) ||
          ((C >= L'0') && (C <= L'9')) || (C == L'.') || (C == L'_') ||
          (C == L'-') || (C == L':') || (C == L'\\') || (C == L'/') ||
          (C == L' '));
}

STATIC
VOID
TeClampCaret (
  VOID
  )
{
  if (mCurR >= mLineCount) {
    mCurR = mLineCount - 1;
  }

  if (mCurC > mLines[mCurR].Len) {
    mCurC = mLines[mCurR].Len;
  }
}

STATIC
VOID
TeKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32   C;
  BOOLEAN  Shift;
  BOOLEAN  Ctrl;
  UINTN    Rows;

  C     = Ev->Char;
  Shift = (Ev->ShiftState & GOOD_EFI_KS_SHIFT) ? TRUE : FALSE;
  Ctrl  = (Ev->ShiftState & GOOD_EFI_KS_CTRL) ? TRUE : FALSE;

  DEBUG ((DEBUG_ERROR, "TE: key Ch=%x Scan=%x SS=%x\n", C, Ev->Scan, Ev->ShiftState));

  if (mPathFocus) {
    if ((C == 0x0D) || (C == 0x0A)) {
      mPathFocus = FALSE;

      if (mPath[0] != L'\0') {
        TeDoOpen (mPath);
      }
    } else if (C == 0x1B) {
      mPathFocus = FALSE;
    } else if (C == 0x08) {
      if (mPath[0] != L'\0') {
        mPath[StrLen (mPath) - 1] = L'\0';
      }
    } else if (TeIsPathCh ((CHAR16)C) && (StrLen (mPath) < (TE_PATH_LEN - 1))) {
      UINTN  Len = StrLen (mPath);

      mPath[Len]     = (CHAR16)C;
      mPath[Len + 1] = L'\0';
    }

    UiInvalidateAll (mWin);
    return;
  }

  // shortcuts (control characters may arrive either as raw codes or as
  // letters with the Ctrl state bit set, depending on the input path)
  if ((C == 0x13) || (Ctrl && ((C == L's') || (C == L'S')))) {
    TeDoSave ();
    UiInvalidateAll (mWin);
    return;
  }

  if ((C == 0x0F) || (Ctrl && ((C == L'o') || (C == L'O')))) {
    mPathFocus = TRUE;
    UiInvalidateAll (mWin);
    return;
  }

  if ((C == 0x0E) || (Ctrl && ((C == L'n') || (C == L'N')))) {
    TeDoButton (TE_BTN_NEW);
    return;
  }

  if ((C == 0x01) || (Ctrl && ((C == L'a') || (C == L'A')))) {
    TeSelectAll ();
    UiInvalidateAll (mWin);
    return;
  }

  // plain text insertion
  if ((C >= 0x20) && (C != 0x7F)) {
    TeTypeCh ((CHAR16)C);
    UiInvalidateAll (mWin);
    return;
  }

  switch (C) {
    case 0x08:                                     // backspace
      TeBackspace ();
      UiInvalidateAll (mWin);
      return;

    case 0x09:                                     // tab
      TeTypeStr (L"    ");
      UiInvalidateAll (mWin);
      return;

    case 0x0D:                                     // enter
    case 0x0A:
      TeEnter ();
      UiInvalidateAll (mWin);
      return;

    case 0x1B:                                     // esc
      if (TeHasSel ()) {
        TeClearSel ();
        UiInvalidateAll (mWin);
      }

      return;

    default:
      break;
  }

  // navigation
  if (Ev->Scan == SCAN_NULL) {
    return;
  }

  Rows = 20;

  switch (Ev->Scan) {
    case SCAN_UP:
      if (mCurR > 0) {
        mCurR--;
      }

      break;

    case SCAN_DOWN:
      if (mCurR + 1 < mLineCount) {
        mCurR++;
      }

      break;

    case SCAN_LEFT:
      if (mCurC > 0) {
        mCurC--;
      } else if (mCurR > 0) {
        mCurR--;
        mCurC = mLines[mCurR].Len;
      }

      break;

    case SCAN_RIGHT:
      if (mCurC < mLines[mCurR].Len) {
        mCurC++;
      } else if (mCurR + 1 < mLineCount) {
        mCurR++;
        mCurC = 0;
      }

      break;

    case SCAN_HOME:
      mCurC = 0;
      break;

    case SCAN_END:
      mCurC = mLines[mCurR].Len;
      break;

    case SCAN_PAGE_UP:
      mCurR = (mCurR > Rows) ? (mCurR - Rows) : 0;
      break;

    case SCAN_PAGE_DOWN:
      mCurR = MIN (mCurR + Rows, mLineCount - 1);
      break;

    case SCAN_DELETE:
      TeDelKey ();
      UiInvalidateAll (mWin);
      return;

    default:
      return;
  }

  TeClampCaret ();

  if (!Shift) {
    TeClearSel ();
  }

  TeEnsureVisible ();
  UiInvalidateAll (mWin);
}

// ---------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------

STATIC
VOID
TePosFromXY (
  IN  CONST TE_LAYOUT  *L,
  IN  INT32            X,
  IN  INT32            Y,
  OUT UINTN            *Row,
  OUT UINTN            *Col
  )
{
  INT32   Dy;
  UINTN   R;
  INT32   Cw;
  INT32   Tx;

  Dy = Y - L->Body.Y - 4;

  if (Dy < 0) {
    Dy = 0;
  }

  R  = mTopR + (UINTN)(Dy / (INT32)TeRowH ());
  Cw = TeCharW ();
  Tx = TE_GUTTER + TE_PAD;

  if (R >= mLineCount) {
    R = mLineCount - 1;
  }

  if (X < L->Body.X + Tx) {
    *Col = 0;
  } else {
    *Col = (UINTN)mLeftC + (UINTN)((X - L->Body.X - Tx) / Cw);
  }

  if (*Col > mLines[R].Len) {
    *Col = mLines[R].Len;
  }

  *Row = R;
}

STATIC
VOID
TeMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32      W;
  UINT32      H;
  TE_LAYOUT   L;
  INT32       Hit;
  UINTN       R;
  UINTN       Cw;

  if (EFI_ERROR (UiGetGeometry (mWin, NULL, NULL, &W, &H, NULL))) {
    return;
  }

  TeLayout (W, H, &L);

  if (Ev->Type != WM_MOUSE_MOVE) {
    DEBUG ((DEBUG_ERROR, "TE: mouse T=%x X=%d Y=%d Bt=%x\n", Ev->Type, Ev->X, Ev->Y, Ev->Buttons));
  }

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Hit = TeBtnHit (W, H, Ev->X, Ev->Y);

      if (Hit != mHoverBtn) {
        mHoverBtn = Hit;
        UiInvalidateAll (mWin);
      }

      if (mDragging && UiPtInRect (Ev->X, Ev->Y, L.Body.X, L.Body.Y, L.Body.W, L.Body.H)) {
        TePosFromXY (&L, Ev->X, Ev->Y, &R, &Cw);

        if ((R != mCurR) || (Cw != mCurC)) {
          mCurR = R;
          mCurC = Cw;
          UiInvalidateAll (mWin);
        }
      }

      break;

    case WM_MOUSE_DOWN:
      Hit = TeBtnHit (W, H, Ev->X, Ev->Y);

      if (Hit >= 0) {
        mPressBtn  = Hit;
        mPathFocus = FALSE;
      } else if (UiPtInRect (Ev->X, Ev->Y, L.Path.X, L.Path.Y, L.Path.W, L.Path.H)) {
        mPathFocus = TRUE;
      } else if (UiPtInRect (Ev->X, Ev->Y, L.Body.X, L.Body.Y, L.Body.W, L.Body.H)) {
        TePosFromXY (&L, Ev->X, Ev->Y, &R, &Cw);
        mCurR      = R;
        mCurC      = Cw;
        mSelR      = R;
        mSelC      = Cw;
        mDragging  = TRUE;
        mPathFocus = FALSE;
      } else {
        mPathFocus = FALSE;
      }

      UiInvalidateAll (mWin);
      break;

    case WM_MOUSE_UP:
      mDragging = FALSE;

      if (mPressBtn >= 0) {
        Hit = TeBtnHit (W, H, Ev->X, Ev->Y);

        if (Hit == mPressBtn) {
          TeDoButton (Hit);
        }

        mPressBtn = -1;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_WHEEL:
      if (UiPtInRect (Ev->X, Ev->Y, L.Body.X, L.Body.Y, L.Body.W, L.Body.H)) {
        INTN   Rows = (INTN)TeVisibleRows (&L);
        INTN   Max  = (mLineCount > (UINTN)Rows) ? (INTN)(mLineCount - Rows) : 0;
        INTN   Top  = (INTN)mTopR - Ev->Wheel * 3;

        if (Top < 0) {
          Top = 0;
        } else if (Top > Max) {
          Top = Max;
        }

        mTopR = (UINTN)Top;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_LEAVE:
      mDragging = FALSE;
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
VOID
TePaintToolbar (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN CONST TE_LAYOUT  *L
  )
{
  INT32         I;
  UINT32        Bg;
  UINT32        Border;
  INT32         CaretX;
  CONST CHAR16  *Shown;

  UiFillRect (Px, W, H, 0, 0, (INT32)W, TE_TB_H, T->WindowBg);
  UiFillRect (Px, W, H, 0, TE_TB_H - 1, (INT32)W, 1, T->Divider);

  // path field
  UiFillRound (Px, W, H, L->Path.X, L->Path.Y, L->Path.W, L->Path.H, 4, T->ControlBg, 255);
  UiStrokeRound (
    Px, W, H, L->Path.X, L->Path.Y, L->Path.W, L->Path.H, 4,
    mPathFocus ? T->Accent : T->ControlBorder, 255
    );

  if (mPath[0] != L'\0') {
    Shown = mPath;
  } else {
    Shown = L"path on a mounted volume, e.g. README.TXT";
  }

  UiTextOutClipped (
    Px, W, H, L->Path.X + 8, L->Path.Y + 1, L->Path.W - 16, Shown,
    &gFontMono,
    (mPath[0] != L'\0') ? T->TextPrimary : T->TextDisabled,
    TRUE,
    L->Path.H - 2
    );

  if (mPathFocus && mBlink) {
    CaretX = L->Path.X + 8 + (INT32)UiTextWidth (&gFontMono, mPath) + 1;

    if (CaretX < L->Path.X + L->Path.W - 3) {
      UiFillRect (Px, W, H, CaretX, L->Path.Y + 5, 1, L->Path.H - 10, T->Accent);
    }
  }

  // buttons
  for (I = 0; I < TE_BTN_COUNT; I++) {
    if (mPressBtn == I) {
      Bg = T->ControlBgPressed;
    } else if (mHoverBtn == I) {
      Bg = T->ControlBgHover;
    } else {
      Bg = T->ControlBg;
    }

    Border = (mHoverBtn == I) ? T->Accent : T->ControlBorder;

    UiFillRound (Px, W, H, L->Btn[I].X, L->Btn[I].Y, L->Btn[I].W, L->Btn[I].H, 6, Bg, 255);
    UiStrokeRound (Px, W, H, L->Btn[I].X, L->Btn[I].Y, L->Btn[I].W, L->Btn[I].H, 6, Border, 255);

    UiTextOut (
      Px, W, H,
      UiTextCX (&L->Btn[I], &gFontUiSm, mBtnText[I]),
      UiBaselineY (&L->Btn[I], &gFontUiSm),
      mBtnText[I], &gFontUiSm,
      T->TextPrimary
      );
  }
}

STATIC
VOID
TePaintBody (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN CONST TE_LAYOUT  *L
  )
{
  UINTN    Rows;
  UINTN    I;
  UINTN    R;
  UINTN    N;
  UINTN    K;
  INT32    y;
  INT32    RowH;
  INT32    Cw;
  INT32    Tx;
  INT32    BodyR;
  BOOLEAN  HasSel;
  UINTN    R1;
  UINTN    C1;
  UINTN    R2;
  UINTN    C2;
  CHAR16   Num[16];
  CHAR16   Draw[TE_DRAW_CHARS];

  RowH  = (INT32)TeRowH ();
  Cw    = TeCharW ();
  Tx    = TE_GUTTER + TE_PAD;
  BodyR = L->Body.X + L->Body.W - 4;

  // line-number gutter
  UiFillRect (Px, W, H, L->Body.X, L->Body.Y, TE_GUTTER, L->Body.H, T->WindowBgAlt);
  UiFillRect (Px, W, H, L->Body.X + TE_GUTTER - 1, L->Body.Y, 1, L->Body.H, T->Divider);

  HasSel = TeHasSel ();

  if (HasSel) {
    TeSelRange (&R1, &C1, &R2, &C2);
  }

  Rows = TeVisibleRows (L);

  for (I = 0; I < Rows; I++) {
    R = mTopR + I;

    if (R >= mLineCount) {
      break;
    }

    y = L->Body.Y + 4 + (INT32)I * RowH;

    // current line band
    if ((R == mCurR) && !mPathFocus) {
      UiBlendRect (Px, W, H, Tx - 4, y, BodyR - (Tx - 4), RowH - 1, T->Accent, 16);
    }

    // selection on this row
    if (HasSel && (R >= R1) && (R <= R2)) {
      INT32  Sc1 = (INT32)((R == R1) ? C1 : 0);
      INT32  Sc2 = (INT32)((R == R2) ? C2 : mLines[R].Len);
      INT32  x0  = Tx + (Sc1 - mLeftC) * Cw;
      INT32  x1  = Tx + (Sc2 - mLeftC) * Cw;

      if (x0 < Tx) {
        x0 = Tx;
      }

      if (x1 > BodyR) {
        x1 = BodyR;
      }

      if (x1 > x0) {
        UiBlendRect (Px, W, H, x0, y, x1 - x0, RowH - 1, T->Accent, 85);
      }
    }

    // line number, right aligned
    UnicodeSPrint (Num, sizeof (Num), L"%u", (UINT32)(R + 1));
    UiTextOut (
      Px, W, H, TE_GUTTER - 8 - (INT32)UiTextWidth (&gFontMono, Num),
      y + (INT32)gFontMono.Ascent, Num, &gFontMono,
      (R == mCurR) ? T->TextPrimary : T->TextDisabled
      );

    if (mLeftC > 0) {
      UiTextOut (Px, W, H, L->Body.X + TE_GUTTER - 12, y + (INT32)gFontMono.Ascent,
                 L">", &gFontMono, T->TextSecondary);
    }

    // visible slice of the line
    N = 0;

    for (K = (UINTN)mLeftC; (K < mLines[R].Len) && (N < (TE_DRAW_CHARS - 1)); K++) {
      Draw[N++] = mLines[R].T[K];
    }

    Draw[N] = L'\0';

    UiTextOut (Px, W, H, Tx, y + (INT32)gFontMono.Ascent, Draw, &gFontMono, T->TextPrimary);
  }

  UiScrollBar (
    Px, W, H,
    L->Body.X + L->Body.W - 9,
    L->Body.Y + 4,
    (INT32)(Rows * RowH),
    (UINT32)mTopR, (UINT32)mLineCount, (UINT32)Rows
    );

  // caret
  if (mFocused && mBlink && !mPathFocus &&
      (mCurR >= mTopR) && (mCurR < (mTopR + Rows)))
  {
    INT32  cx = Tx + ((INT32)mCurC - mLeftC) * Cw;
    INT32  cy = L->Body.Y + 4 + (INT32)(mCurR - mTopR) * RowH;

    if ((cx >= (Tx - Cw)) && (cx <= BodyR)) {
      UiFillRect (Px, W, H, cx, cy + 1, 1, RowH - 3, T->Accent);
    }
  }
}

STATIC
VOID
TePaintStatus (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T
  )
{
  CHAR16  Info[160];

  UnicodeSPrint (
    Info, sizeof (Info), L"%s%s%s %s",
    mDirty ? L"Modified   " : L"",
    TeHasSel () ? L"Selection   " : L"",
    mWasUtf16 ? L"UTF-16" : L"ANSI",
    mCrlf ? L"CRLF" : L"LF"
    );

  UiStatusBar (
    Px, W, H, T,
    (mStatus[0] != L'\0') ? mStatus : L"Ready",
    Info
    );
}

STATIC
VOID
TePaint (
  VOID
  )
{
  UINT32         *Px;
  UINT32         W;
  UINT32         H;
  CONST UI_THEME *T;
  TE_LAYOUT      L;

  if (EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();
  TeLayout (W, H, &L);

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  TePaintToolbar (Px, W, H, T, &L);
  TePaintBody (Px, W, H, T, &L);
  TePaintStatus (Px, W, H, T);
}

STATIC
VOID
TeUpdateTitle (
  VOID
  )
{
  CHAR16  Title[TE_PATH_LEN + 32];

  if (mPath[0] != L'\0') {
    UnicodeSPrint (
      Title, sizeof (Title),
      mDirty ? L"*TextEditor - %s" : L"TextEditor - %s", mPath
      );
  } else {
    UnicodeSPrint (
      Title, sizeof (Title),
      mDirty ? L"*TextEditor" : L"TextEditor"
      );
  }

  UiSetTitle (mWin, Title);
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
  GOOD_EFI_UI_WINDOW  W;
  GOOD_EFI_UI_EVENT   Ev;
  EFI_STATUS       Status;
  BOOLEAN          Quit;
  BOOLEAN          LastDirty;
  CHAR16           LastPath[TE_PATH_LEN];

  if (EFI_ERROR (UiConnect ())) {
    gST->ConOut->OutputString (gST->ConOut, L"TextEditor needs the GoodEfiShell desktop to be running.\r\n");
    return EFI_UNSUPPORTED;
  }

  TeEnumVols ();

  Status = TeSetText (L"", 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Ui ()->CreateWindow (
                   Ui (), L"TextEditor", 760, 520,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &W
                   );
  if (EFI_ERROR (Status)) {
    TeFreeDoc ();
    return Status;
  }

  mWin     = W;
  mFocused = TRUE;

  StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Ready - type a path in the bar above, press Enter");

  //
  // LoadOptions (set by DualCommander's F4): a file path to open right away.
  // Accepts a raw NUL-terminated or raw-sized CHAR16 buffer; takes the first
  // token, or the text between quotes.
  //
  {
    EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
    CHAR16                     Opt[TE_PATH_LEN];
    CHAR16                     *Start;
    CHAR16                     *Stop;
    UINTN                      Chars;

    Loaded = NULL;

    if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)) &&
        (Loaded != NULL) && (Loaded->LoadOptions != NULL) && (Loaded->LoadOptionsSize >= sizeof (CHAR16)))
    {
      Chars = Loaded->LoadOptionsSize / sizeof (CHAR16);

      if (Chars > ARRAY_SIZE (Opt) - 1) {
        Chars = ARRAY_SIZE (Opt) - 1;
      }

      CopyMem (Opt, Loaded->LoadOptions, Chars * sizeof (CHAR16));
      Opt[Chars] = L'\0';

      Start = Opt;

      while ((*Start == L' ') || (*Start == L'\t')) {
        Start++;
      }

      if (*Start == L'"') {
        Start++;
        Stop = Start;

        while ((*Stop != L'\0') && (*Stop != L'"')) {
          Stop++;
        }

        *Stop = L'\0';
      } else {
        Stop = Start;

        while ((*Stop != L'\0') && (*Stop != L' ') && (*Stop != L'\t')) {
          Stop++;
        }

        *Stop = L'\0';
      }

      DEBUG ((DEBUG_ERROR, "TE: LoadOptions path='%s'\n", Start));

      if (Start[0] != L'\0') {
        TeDoOpen (Start);
      }
    }
  }

  UiSetTimer (mWin, TE_TIMER_BLINK, TE_BLINK_MS, TRUE);

  Quit        = FALSE;
  LastDirty   = FALSE;
  LastPath[0] = L'\0';

  //
  // Polling event loop: the shell queues coalesced WM_PAINT and delivers
  // raw key/mouse input through UiWait().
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
        TePaint ();
        break;

      case WM_TIMER:
        if (Ev.TimerId == TE_TIMER_BLINK) {
          mBlink = !mBlink;
          TePaint ();
        }

        break;

      case WM_KEY_DOWN:
        mBlink = TRUE;
        TeKey (&Ev);
        break;

      case WM_MOUSE_MOVE:
      case WM_MOUSE_DOWN:
      case WM_MOUSE_UP:
      case WM_MOUSE_WHEEL:
      case WM_MOUSE_LEAVE:
        mBlink = TRUE;
        TeMouse (&Ev);
        break;

      case WM_SET_FOCUS:
        mFocused = TRUE;
        TePaint ();
        break;

      case WM_KILL_FOCUS:
        mFocused  = FALSE;
        mDragging = FALSE;
        TePaint ();
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        DEBUG ((DEBUG_ERROR, "TE: quit on event T=%x\n", Ev.Type));
        Quit = TRUE;
        break;

      default:
        break;
    }

    if ((mDirty != LastDirty) || (StrCmp (mPath, LastPath) != 0)) {
      LastDirty = mDirty;
      StrCpyS (LastPath, ARRAY_SIZE (LastPath), mPath);
      TeUpdateTitle ();
    }
  }

  UiKillTimer (mWin, TE_TIMER_BLINK);
  Ui ()->DestroyWindow (Ui (), mWin);
  TeFreeDoc ();
  return EFI_SUCCESS;
}