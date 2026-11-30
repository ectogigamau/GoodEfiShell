/** @file
  ImageViewer - a GUI picture viewer for the GoodEfiShell desktop.

  Shows BMP / PNG / JPEG files (decoders live in ImgDec.c and ImgJpeg.c).
  Opens with a file path passed as LoadOptions (DualCommander Enter and File
  Explorer double-click do this), or from the Start menu: with no argument it
  picks the first picture found in the root of the first volume, then in a
  "samples" folder next to the volume root.

  Toolbar: Prev / Next walk the folder the current file lives in; - Fit 1:1 +
  control the zoom (fixed-point, anchored at the window centre; the mouse
  wheel zooms at the cursor). Drag pans when the picture is zoomed past fit.
  The path field is editable: click or press 'o', type a path, Enter opens
  it. A leading "FS0:" volume prefix is stripped and the file is looked up
  on every mounted volume.

  Keys:  Left/Right prev/next   +/- zoom   0 or F fit   1 one-to-one
         Home/End first/last    o edit path   Esc close (blur in the field)
         double-click toggles fit / one-to-one

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/SimpleTextIn.h>           // SCAN_* codes
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/LoadedImage.h>            // LoadOptions from DualCommander
#include <Guid/FileInfo.h>                   // EFI_FILE_INFO
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <UiLib.h>
#include "ImgDec.h"

#define IV_TB_H        40                    // toolbar height
#define IV_ST_H        UI_STATUS_H             // unified status bar
#define IV_BTN_H       26
#define IV_PATH_LEN    256
#define IV_STATUS_LEN  200
#define IV_MAX_SIB     400                   // listed sibling pictures
#define IV_ZOOM_MIN    32                    // /1024  (~3 %)
#define IV_ZOOM_MAX    16384                 // /1024  (16x)
#define IV_CHECK_A     0xFFE8E8E8u           // checkerboard under alpha
#define IV_CHECK_B     0xFFFFFFFFu

#define IV_BTN_PREV    0
#define IV_BTN_NEXT    1
#define IV_BTN_ZOOMOUT 2
#define IV_BTN_FIT     3
#define IV_BTN_ONE2ONE 4
#define IV_BTN_ZOOMIN  5
#define IV_BTN_COUNT   6

STATIC CONST CHAR16  *mBtnText[IV_BTN_COUNT] = {
  L"Prev", L"Next", L"-", L"Fit", L"1:1", L"+"
};

// button widths (text fields are wide, zoom buttons narrow)
STATIC CONST INT32   mBtnW[IV_BTN_COUNT] = { 64, 64, 40, 52, 48, 40 };

STATIC GOOD_EFI_UI_WINDOW  mWin;
STATIC IV_IMAGE         mImg;                // Px == NULL while empty
STATIC CHAR16           mPath[IV_PATH_LEN];  // path as shown / edited
STATIC CHAR16           mRel[IV_PATH_LEN];   // volume-relative path of mImg
STATIC EFI_HANDLE       mVol;                // volume mImg was opened from
STATIC CHAR16           mStatus[IV_STATUS_LEN];
STATIC CHAR16           mFmt[8];             // "BMP" / "PNG" / "JPEG"

// view transform
STATIC INT32   mZoomMode;                    // 0 = fit, 1 = fixed mZoom
STATIC INT32   mZoom;                        // /1024, only when mZoomMode 1
STATIC INT32   mPanX;                        // offset from centred, px
STATIC INT32   mPanY;

// interaction state
STATIC BOOLEAN  mFieldFocus;
STATIC INTN     mHoverBtn;
STATIC INTN     mPressBtn;
STATIC BOOLEAN  mPanning;
STATIC INT32    mLastMX;
STATIC INT32    mLastMY;

// sibling picture list (file names inside the current folder)
STATIC CHAR16  *mSibs[IV_MAX_SIB];
STATIC UINTN    mSibCount;
STATIC INTN     mSibCur;

// mounted volumes
STATIC EFI_HANDLE  mVols[16];
STATIC UINTN       mVolCount;

// ---------------------------------------------------------------------------
// File I/O (same "try every volume" convention as TextEditor)
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
IvIsPathCh (
  IN CHAR16  C
  )
{
  if ((C >= L'a') && (C <= L'z')) {
    return TRUE;
  }

  if ((C >= L'A') && (C <= L'Z')) {
    return TRUE;
  }

  if ((C >= L'0') && (C <= L'9')) {
    return TRUE;
  }

  switch (C) {
    case L'\\':
    case L'/':
    case L':':
    case L'.':
    case L'-':
    case L'_':
    case L' ':
    case L'$':
    case L'%':
    case L'~':
    case L'(':
    case L')':
    case L'&':
    case L'\'':
    case L'#':
    case L'@':
    case L',':
    case L';':
    case L'!':
      return TRUE;

    default:
      return FALSE;
  }
}

// case-insensitive ASCII compare of a path tail against a lower-case ext
STATIC
BOOLEAN
IvHasImageExt (
  IN CONST CHAR16  *Name
  )
{
  UINTN  Len;
  UINTN  I;
  CHAR16 C;

  Len = StrLen (Name);

  if (Len < 5) {
    return FALSE;
  }

  // last dot must sit in ".bmp/png/jpg/jpeg" range
  I = Len;

  while ((I > 0) && (Name[I - 1] != L'.')) {
    I--;
  }

  if ((I == 0) || ((Len - I) > 4)) {
    return FALSE;
  }

  CHAR16  Ext[5];
  UINTN   N;

  N = Len - I;

  for (UINTN  K = 0; K < N; K++) {
    C = Name[I + K];

    if ((C >= L'A') && (C <= L'Z')) {
      C = (CHAR16)(C + 32);
    }

    Ext[K] = C;
  }

  Ext[N] = L'\0';

  return (StrCmp (Ext, L"bmp") == 0) || (StrCmp (Ext, L"png") == 0) ||
         (StrCmp (Ext, L"jpg") == 0) || (StrCmp (Ext, L"jpeg") == 0);
}

STATIC
VOID
IvEnumVols (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Count;
  EFI_HANDLE  *Handles;
  UINTN       I;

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

STATIC
EFI_STATUS
IvOpenOnVol (
  IN  EFI_HANDLE       Vol,
  IN  CONST CHAR16     *Path,
  OUT EFI_FILE_HANDLE  *File
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_HANDLE                  Root;

  Fs   = NULL;
  Root = NULL;

  Status = gBS->HandleProtocol (Vol, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);

  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = Fs->OpenVolume (Fs, &Root);

  if (EFI_ERROR (Status) || (Root == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = Root->Open (Root, File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  Root->Close (Root);

  return Status;
}

STATIC
EFI_STATUS
IvOpenOnAnyVol (
  IN  CONST CHAR16     *Path,
  OUT EFI_HANDLE       *Vol,   OPTIONAL
  OUT EFI_FILE_HANDLE  *File
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  Last;
  UINTN       I;

  Last = EFI_NOT_FOUND;

  for (I = 0; I < mVolCount; I++) {
    Status = IvOpenOnVol (mVols[I], Path, File);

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
IvParseVolPrefix (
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

// drop a leading volume alias ("FS1:", or a legacy single-letter "X:")
// and any leading slashes
STATIC
VOID
IvStripVol (
  IN  CONST CHAR16  *In,
  OUT CHAR16        *Out,
  IN  UINTN         OutSize
  )
{
  UINTN  Want;

  if (IvParseVolPrefix (In, &Want)) {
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
VOID
IvFreeSibs (
  VOID
  )
{
  UINTN  I;

  for (I = 0; I < mSibCount; I++) {
    if (mSibs[I] != NULL) {
      FreePool (mSibs[I]);
      mSibs[I] = NULL;
    }
  }

  mSibCount = 0;
  mSibCur   = -1;
}

// List the pictures in the folder that holds Rel (on Vol) and mark the index
// of MyName in it. Rel is volume-relative, MyName its file name part.
STATIC
VOID
IvScanSibs (
  IN EFI_HANDLE    Vol,
  IN CONST CHAR16  *Rel,
  IN CONST CHAR16  *MyName
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Dir;
  EFI_FILE_INFO    *Info;
  UINTN            InfoSize;
  UINTN            BufSize;
  UINTN            NameLen;
  UINTN            Cut;
  CHAR16           DirRel[IV_PATH_LEN];
  CHAR16           Child[IV_PATH_LEN];

  IvFreeSibs ();

  Cut = StrLen (Rel);

  while ((Cut > 0) && (Rel[Cut - 1] != L'\\') && (Rel[Cut - 1] != L'/')) {
    Cut--;
  }

  if (Cut == 0) {
    DirRel[0] = L'\0';                          // volume root
  } else {
    CopyMem (DirRel, Rel, (Cut - 1) * sizeof (CHAR16));
    DirRel[Cut - 1] = L'\0';
  }

  Dir = NULL;

  Status = IvOpenOnVol (Vol, DirRel[0] ? DirRel : L".", &Dir);

  if (EFI_ERROR (Status)) {
    // some file systems accept "" for the root
    Status = IvOpenOnVol (Vol, L".", &Dir);

    if (EFI_ERROR (Status)) {
      return;
    }
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 1024;
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    Dir->Close (Dir);
    return;
  }

  for ( ; ; ) {
    BufSize  = InfoSize;
    Status   = Dir->Read (Dir, &BufSize, Info);

    if (EFI_ERROR (Status) || (BufSize <= SIZE_OF_EFI_FILE_INFO)) {
      break;
    }

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      continue;
    }

    NameLen = StrLen (Info->FileName);

    if ((NameLen == 0) || (NameLen >= IV_PATH_LEN) || !IvHasImageExt (Info->FileName)) {
      continue;
    }

    if (mSibCount >= IV_MAX_SIB) {
      break;
    }

    // store as "DirRel\FileName" so opening needs no extra context
    if (DirRel[0] != L'\0') {
      StrCpyS (Child, ARRAY_SIZE (Child), DirRel);
      StrCatS (Child, ARRAY_SIZE (Child), L"\\");
      StrCatS (Child, ARRAY_SIZE (Child), Info->FileName);
    } else {
      StrCpyS (Child, ARRAY_SIZE (Child), Info->FileName);
    }

    mSibs[mSibCount] = AllocateCopyPool ((StrLen (Child) + 1) * sizeof (CHAR16), Child);

    if (mSibs[mSibCount] == NULL) {
      break;
    }

    if (StrCmp (Info->FileName, MyName) == 0) {
      mSibCur = (INTN)mSibCount;
    }

    mSibCount++;
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  Dir->Close (Dir);
}

// ---------------------------------------------------------------------------
// Loading / navigation
// ---------------------------------------------------------------------------

STATIC
VOID
IvFreeImg (
  VOID
  )
{
  if (mImg.Px != NULL) {
    FreePool (mImg.Px);
  }

  ZeroMem (&mImg, sizeof (mImg));
}

// Peek the container magic; fills mFmt and picks the decoder status.
STATIC
EFI_STATUS
IvDecodeAny (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  )
{
  if ((Size >= 2) && (Data[0] == 'B') && (Data[1] == 'M')) {
    StrCpyS (mFmt, ARRAY_SIZE (mFmt), L"BMP");
    return IvDecodeBmp (Data, Size, Img);
  }

  if ((Size >= 8) && (Data[0] == 0x89) && (Data[1] == 'P') && (Data[2] == 'N') && (Data[3] == 'G')) {
    StrCpyS (mFmt, ARRAY_SIZE (mFmt), L"PNG");
    return IvDecodePng (Data, Size, Img);
  }

  if ((Size >= 2) && (Data[0] == 0xFF) && (Data[1] == 0xD8)) {
    StrCpyS (mFmt, ARRAY_SIZE (mFmt), L"JPEG");
    return IvDecodeJpeg (Data, Size, Img);
  }

  if ((Size >= 3) && (Data[0] == 'G') && (Data[1] == 'I') && (Data[2] == 'F')) {
    StrCpyS (mFmt, ARRAY_SIZE (mFmt), L"GIF");
    return EFI_UNSUPPORTED;
  }

  StrCpyS (mFmt, ARRAY_SIZE (mFmt), L"?");
  return EFI_UNSUPPORTED;
}

// Read the whole file (volume-relative path) into memory. When PrefVol is
// given the file must live on that exact volume; otherwise the first volume
// carrying it wins.
STATIC
EFI_STATUS
IvReadFile (
  IN  CONST CHAR16  *Rel,
  IN  EFI_HANDLE    PrefVol,    OPTIONAL
  OUT EFI_HANDLE    *Vol,     OPTIONAL
  OUT UINT8         **Data,
  OUT UINTN         *Size
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  File;
  EFI_FILE_INFO    *Info;
  UINTN            InfoSize;
  UINTN            FSize;
  UINTN            ReadSize;
  UINT8            *Buf;
  EFI_HANDLE       FoundVol;

  File     = NULL;
  FoundVol = NULL;

  if (PrefVol != NULL) {
    Status = IvOpenOnVol (PrefVol, Rel, &File);

    if (!EFI_ERROR (Status)) {
      FoundVol = PrefVol;
    }
  } else {
    Status = IvOpenOnAnyVol (Rel, &FoundVol, &File);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 512;
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    File->Close (File);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);

  if (EFI_ERROR (Status)) {
    File->Close (File);
    FreePool (Info);
    return Status;
  }

  FSize = (UINTN)Info->FileSize;
  FreePool (Info);

  if ((FSize == 0) || (FSize > IV_MAX_SRC)) {
    File->Close (File);
    return (FSize == 0) ? EFI_BAD_BUFFER_SIZE : EFI_VOLUME_FULL;
  }

  Buf = AllocatePool (FSize);

  if (Buf == NULL) {
    File->Close (File);
    return EFI_OUT_OF_RESOURCES;
  }

  ReadSize = FSize;
  Status   = File->Read (File, &ReadSize, Buf);
  File->Close (File);

  if (EFI_ERROR (Status) || (ReadSize == 0)) {
    FreePool (Buf);
    return EFI_ERROR (Status) ? Status : EFI_BAD_BUFFER_SIZE;
  }

  *Data = Buf;
  *Size = ReadSize;

  if (Vol != NULL) {
    *Vol = FoundVol;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
IvUpdateTitle (
  VOID
  )
{
  CHAR16  Title[IV_PATH_LEN + 32];
  UINTN   Cut;
  UINTN   Start;

  if (mPath[0] == L'\0') {
    StrCpyS (Title, ARRAY_SIZE (Title), L"ImageViewer");
  } else {
    Cut   = 0;
    Start = 0;

    for (Cut = 0; mPath[Cut] != L'\0'; Cut++) {
      if ((mPath[Cut] == L'\\') || (mPath[Cut] == L'/')) {
        Start = Cut + 1;
      }
    }

    UnicodeSPrint (Title, sizeof (Title), L"ImageViewer - %s", mPath + Start);
  }

  UiSetTitle (mWin, Title);
}

// Decode one status code into a friendly status bar line.
STATIC
VOID
IvStatusFromError (
  IN EFI_STATUS  Status
  )
{
  if (Status == EFI_UNSUPPORTED) {
    if (mFmt[0] != L'\0') {
      UnicodeSPrint (mStatus, ARRAY_SIZE (mStatus), L"Unsupported format: %s", mFmt);
    } else {
      StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Not an image file");
    }
  } else if (Status == EFI_VOLUME_FULL) {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Image too large");
  } else if (Status == EFI_NOT_FOUND) {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"File not found");
  } else if (Status == EFI_COMPROMISED_DATA) {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Corrupt image data");
  } else if (Status == EFI_BAD_BUFFER_SIZE) {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"File is empty");
  } else {
    UnicodeSPrint (mStatus, ARRAY_SIZE (mStatus), L"Open failed (%r)", Status);
  }
}

// Open Rel (volume-relative) and show it; RescanSibs refreshes the folder
// walk list with MyName marked current. PrefVol pins the lookup to one
// volume (NULL = search all).
STATIC
EFI_STATUS
IvShowRel (
  IN CONST CHAR16  *Rel,
  IN CONST CHAR16  *Shown,     OPTIONAL
  IN BOOLEAN       RescanSibs,
  IN EFI_HANDLE    PrefVol     OPTIONAL
  )
{
  EFI_STATUS  Status;
  UINT8       *Data;
  UINTN       Size;
  IV_IMAGE    Img;
  EFI_HANDLE  Vol;

  Vol = NULL;

  Status = IvReadFile (Rel, PrefVol, &Vol, &Data, &Size);

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "IV: open '%s' -> %r\n", Rel, Status));
    IvStatusFromError (Status);
    return Status;
  }

  ZeroMem (&Img, sizeof (Img));
  mFmt[0] = L'\0';

  Status = IvDecodeAny (Data, Size, &Img);
  FreePool (Data);

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "IV: decode '%s' -> %r\n", Rel, Status));
    IvStatusFromError (Status);
    return Status;
  }

  IvFreeImg ();
  mImg = Img;

  StrCpyS (mRel, ARRAY_SIZE (mRel), Rel);
  mVol = Vol;

  if (Shown != NULL) {
    StrCpyS (mPath, ARRAY_SIZE (mPath), Shown);
  }

  mZoomMode = 0;
  mZoom     = 1024;
  mPanX     = 0;
  mPanY     = 0;

  if (RescanSibs) {
    UINTN   Cut;
    UINTN   Start;

    Cut   = 0;
    Start = 0;

    for (Cut = 0; Rel[Cut] != L'\0'; Cut++) {
      if ((Rel[Cut] == L'\\') || (Rel[Cut] == L'/')) {
        Start = Cut + 1;
      }
    }

    IvScanSibs (Vol, Rel, Rel + Start);
  }

  UnicodeSPrint (
    mStatus, ARRAY_SIZE (mStatus),
    L"%ux%u  %s%s  %u of %u in folder",
    (UINT32)mImg.W, (UINT32)mImg.H, mFmt,
    mImg.HasAlpha ? L" alpha" : L"",
    (mSibCur >= 0) ? (UINT32)(mSibCur + 1) : 0u,
    (UINT32)mSibCount
    );

  DEBUG ((DEBUG_ERROR, "IV: shown '%s' %ux%u %a\n", Rel, (UINT32)mImg.W, (UINT32)mImg.H, "ok"));
  IvUpdateTitle ();
  UiInvalidateAll (mWin);
  return EFI_SUCCESS;
}

// User-facing open: strips the volume alias, keeps the typed text as shown.
// An "FSu:" alias pins the open to that volume.
STATIC
EFI_STATUS
IvDoOpen (
  IN CONST CHAR16  *TypedPath
  )
{
  CHAR16      Rel[IV_PATH_LEN];
  UINTN       Want;
  EFI_HANDLE  Pref;

  Pref = NULL;

  if (IvParseVolPrefix (TypedPath, &Want)) {
    if (Want >= mVolCount) {
      StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Unknown volume in path");
      return EFI_NOT_FOUND;
    }

    Pref = mVols[Want];
  }

  IvStripVol (TypedPath, Rel, ARRAY_SIZE (Rel));

  if (Rel[0] == L'\0') {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Empty path");
    return EFI_INVALID_PARAMETER;
  }

  if (EFI_ERROR (IvShowRel (Rel, TypedPath, TRUE, Pref))) {
    return EFI_NOT_FOUND;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
IvGotoSibling (
  IN INTN  Index
  )
{
  INTN  I;

  if (mSibCount == 0) {
    return;
  }

  I = ((Index % (INTN)mSibCount) + (INTN)mSibCount) % (INTN)mSibCount;

  IvShowRel (mSibs[I], mSibs[I], FALSE, mVol);
  // mSibCur stays as scanned; the walk order below uses it
  mSibCur = I;
}

STATIC
VOID
IvNext (
  VOID
  )
{
  if (mSibCount == 0) {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"This folder has no other pictures");
    UiInvalidateAll (mWin);
    return;
  }

  IvGotoSibling (mSibCur + 1);
}

STATIC
VOID
IvPrev (
  VOID
  )
{
  if (mSibCount == 0) {
    StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"This folder has no other pictures");
    UiInvalidateAll (mWin);
    return;
  }

  IvGotoSibling (mSibCur - 1);
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
IvFitRect (
  IN  UINT32   Bw,
  IN  UINT32   Bh,
  OUT INT32    *X,
  OUT INT32    *Y,
  OUT INT32    *W,
  OUT INT32    *H
  )
{
  INT32  w;
  INT32  h;
  INT32  s;

  if ((mImg.Px == NULL) || (mImg.W == 0) || (mImg.H == 0) || (Bw == 0) || (Bh == 0)) {
    return EFI_NOT_READY;
  }

  w = (INT32)mImg.W;
  h = (INT32)mImg.H;

  // largest /1024 scale that fits both dimensions
  s = (INT32)MIN (((UINT64)Bw * 1024) / (UINT64)w, ((UINT64)Bh * 1024) / (UINT64)h);

  if (s < 1) {
    s = 1;
  }

  *W = (INT32)(((UINT64)w * (UINT64)s) / 1024);
  *H = (INT32)(((UINT64)h * (UINT64)s) / 1024);
  *X = ((INT32)Bw - *W) / 2;
  *Y = ((INT32)Bh - *H) / 2;
  return EFI_SUCCESS;
}

// Destination rect of the picture in body coordinates, pan clamped.
STATIC
VOID
IvDestRect (
  IN  UINT32  Bw,
  IN  UINT32  Bh,
  OUT INT32   *X,
  OUT INT32   *Y,
  OUT INT32   *W,
  OUT INT32   *H
  )
{
  INT32  s;

  if (EFI_ERROR (IvFitRect (Bw, Bh, X, Y, W, H))) {
    return;
  }

  if (mZoomMode == 0) {
    return;
  }

  s = mZoom;

  *W = (INT32)(((UINT64)mImg.W * (UINT64)s) / 1024);
  *H = (INT32)(((UINT64)mImg.H * (UINT64)s) / 1024);

  if (*W <= (INT32)Bw) {
    *X = ((INT32)Bw - *W) / 2;
  } else {
    *X = ((INT32)Bw - *W) / 2 + mPanX;

    if (*X > 0) {
      *X = 0;
    }

    if (*X + *W < (INT32)Bw) {
      *X = (INT32)Bw - *W;
    }
  }

  if (*H <= (INT32)Bh) {
    *Y = ((INT32)Bh - *H) / 2;
  } else {
    *Y = ((INT32)Bh - *H) / 2 + mPanY;

    if (*Y > 0) {
      *Y = 0;
    }

    if (*Y + *H < (INT32)Bh) {
      *Y = (INT32)Bh - *H;
    }
  }
}

// Convert fit mode into manual mode at the same scale. The fit rect is the
// centred rect, so the pan starts at zero and IvZoomAt's anchor formula
// (which works on the manual transform) takes over from here.
STATIC
VOID
IvToManualZoom (
  IN UINT32  Bw,
  IN UINT32  Bh
  )
{
  INT32  x;
  INT32  y;
  INT32  w;
  INT32  h;
  INT32  s;

  if (mZoomMode != 0) {
    return;
  }

  if (EFI_ERROR (IvFitRect (Bw, Bh, &x, &y, &w, &h)) || (w <= 0)) {
    mZoomMode = 1;
    mZoom     = 1024;
    mPanX     = 0;
    mPanY     = 0;
    return;
  }

  s = (INT32)(((UINT64)w * 1024) / (UINT64)mImg.W);

  if (s < IV_ZOOM_MIN) {
    s = IV_ZOOM_MIN;
  }

  if (s > IV_ZOOM_MAX) {
    s = IV_ZOOM_MAX;
  }

  mZoomMode = 1;
  mZoom     = s;
  mPanX     = 0;
  mPanY     = 0;
}

// Apply a zoom factor Num/Den around the body point (Bx,By) (already manual
// mode). The manual transform is X = (Bw-W)/2 + PanX; keeping Bx pinned on
// the same image point across a scale change k gives
//   dPan = (1 - k) * (Bx - X - W/2).
STATIC
VOID
IvZoomAt (
  IN UINT32  Bw,
  IN UINT32  Bh,
  IN INT32   Bx,
  IN INT32   By,
  IN INT32   Num,
  IN INT32   Den
  )
{
  INT32  x;
  INT32  y;
  INT32  w;
  INT32  h;
  INT32  nz;

  if (mImg.Px == NULL) {
    return;
  }

  IvToManualZoom (Bw, Bh);

  nz = (INT32)(((INT64)mZoom * Num) / Den);

  if (nz < IV_ZOOM_MIN) {
    nz = IV_ZOOM_MIN;
  }

  if (nz > IV_ZOOM_MAX) {
    nz = IV_ZOOM_MAX;
  }

  if (nz == mZoom) {
    return;
  }

  // current rect under the manual transform
  IvDestRect (Bw, Bh, &x, &y, &w, &h);

  mPanX = mPanX + (INT32)(((INT64)(2 * (Bx - x) - w) * (INT64)(mZoom - nz)) / ((INT64)2 * mZoom));
  mPanY = mPanY + (INT32)(((INT64)(2 * (By - y) - h) * (INT64)(mZoom - nz)) / ((INT64)2 * mZoom));
  mZoom = nz;
}

STATIC
VOID
IvPaintImg (
  IN OUT UINT32         *Px,
  IN     UINT32         BufW,
  IN     UINT32         BufH,
  IN     CONST UI_THEME *T
  )
{
  INT32          dx0;
  INT32          dy0;
  INT32          dx1;
  INT32          dy1;
  INT32          rx;
  INT32          ry;
  INT32          rw;
  INT32          rh;
  INT32          bodyH;
  INT32          sy;
  INT32          sx;
  INT32          dx;
  INT32          dy;
  UINT32         bgRow;
  CONST UINT32   *Src;
  UINT32         *Dst;
  UINT32         C;
  UINTN          A;

  if (mImg.Px == NULL) {
    return;
  }

  bodyH = (INT32)BufH - IV_TB_H - IV_ST_H;
  IvDestRect (BufW, (UINT32)bodyH, &rx, &ry, &rw, &rh);

  ry += IV_TB_H;

  dx0 = MAX (rx, 0);
  dy0 = MAX (ry, IV_TB_H);
  dx1 = MIN (rx + rw, (INT32)BufW);
  dy1 = MIN (ry + rh, (INT32)BufH - IV_ST_H);

  if ((dx1 <= dx0) || (dy1 <= dy0) || (rw <= 0) || (rh <= 0)) {
    return;
  }

  Src = mImg.Px;

  for (dy = dy0; dy < dy1; dy++) {
    Dst   = Px + (UINTN)dy * BufW;
    bgRow = T->WindowBg;
    sy    = (INT32)(((INT64)(dy - ry) * (INT64)mImg.H) / (INT64)rh);

    if (sy < 0) {
      sy = 0;
    } else if (sy >= (INT32)mImg.H) {
      sy = (INT32)mImg.H - 1;
    }

    for (dx = dx0; dx < dx1; dx++) {
      sx = (INT32)(((INT64)(dx - rx) * (INT64)mImg.W) / (INT64)rw);

      if (sx < 0) {
        sx = 0;
      } else if (sx >= (INT32)mImg.W) {
        sx = (INT32)mImg.W - 1;
      }

      C = Src[(UINTN)sy * mImg.W + (UINTN)sx];
      A = C >> 24;

      if (A == 255) {
        Dst[dx] = C;
        continue;
      }

      // checkerboard shows through transparent pixels
      if (mImg.HasAlpha && ((((UINTN)(dx + dy) >> 4) & 1) == 0)) {
        bgRow = IV_CHECK_A;
      } else if (mImg.HasAlpha) {
        bgRow = IV_CHECK_B;
      }

      if (A == 0) {
        Dst[dx] = bgRow;
        continue;
      }

      {
        UINT32  D = Dst[dx];
        UINT32  R;
        UINT32  G;
        UINT32  Bl;

        R  = (((C >> 16) & 0xFF) * (UINT32)A + ((D >> 16) & 0xFF) * (255u - (UINT32)A)) >> 8;
        G  = ((((C >> 8) & 0xFF) * (UINT32)A + ((D >> 8) & 0xFF) * (255u - (UINT32)A)) >> 8) & 0xFF;
        Bl = ((C & 0xFF) * (UINT32)A + (D & 0xFF) * (255u - (UINT32)A)) >> 8;

        Dst[dx] = 0xFF000000u | (R << 16) | (G << 8) | Bl;
      }
    }
  }
}

STATIC
VOID
IvPaint (
  VOID
  )
{
  UINT32         *Px;
  UINT32         W;
  UINT32         H;
  UINT32         BodyH;
  CONST UI_THEME *T;
  INT32          bx;
  INT32          bw;
  UINTN          I;
  INT32          X;
  INT32          Y;
  INT32          Wd;
  INT32          Ht;
  CHAR16         Num[32];
  CHAR16         ZoomTxt[16];
  UINT32         ZoomPct;

  if (EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  T = UiThemeRef ();

  BodyH = (H > (IV_TB_H + IV_ST_H)) ? (H - IV_TB_H - IV_ST_H) : 1;

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  // toolbar background
  UiFillRect (Px, W, H, 0, 0, (INT32)W, IV_TB_H, T->ControlBg);
  UiFillRect (Px, W, H, 0, IV_TB_H - 1, (INT32)W, 1, T->Divider);

  // buttons
  bx = 8;
  bw = (INT32)W - 16;

  for (I = 0; I < IV_BTN_COUNT; I++) {
    UI_RECTI  R;
    UINT32    Bg;
    BOOLEAN   Hot;

    R.X = bx;
    R.Y = (IV_TB_H - IV_BTN_H) / 2;
    R.W = mBtnW[I];
    R.H = IV_BTN_H;

    Hot = ((INTN)I == mPressBtn) || (((INTN)I == mHoverBtn) && !mFieldFocus);

    Bg = T->ControlBg;

    if (Hot) {
      Bg = T->ControlBgHover;
    }

    UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 4, Bg, 255);
    UiStrokeRound (Px, W, H, R.X, R.Y, R.W, R.H, 4, T->ControlBorder, 255);
    UiTextOut (
      Px, W, H,
      (INT32)UiTextCX (&R, &gFontUi, mBtnText[I]),
      UiBaselineY (&R, &gFontUi),
      mBtnText[I], &gFontUi, T->TextPrimary
      );

    bx += mBtnW[I] + 6;
  }

  // path field (fills the rest of the toolbar)
  {
    INT32  Fx = bx + 6;
    INT32  Fw = (INT32)W - 8 - Fx;

    if (Fw > 40) {
      UI_RECTI  R;

      R.X = Fx;
      R.Y = (IV_TB_H - IV_BTN_H) / 2;
      R.W = Fw;
      R.H = IV_BTN_H;

      UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 4, T->WindowBg, 255);
      UiStrokeRound (
        Px, W, H, R.X, R.Y, R.W, R.H, 4,
        mFieldFocus ? T->Accent : T->ControlBorder,
        255
        );

      StrCpyS (Num, ARRAY_SIZE (Num), mPath);

      if (mFieldFocus) {
        StrCatS (Num, ARRAY_SIZE (Num), L"|");
      }

      UiTextOutClipped (
        Px, W, H, R.X + 8, R.Y, R.W - 14,
        Num, &gFontUiSm,
        (mPath[0] != L'\0') ? T->TextPrimary : T->TextSecondary,
        TRUE, R.H
        );
    }
  }

  // picture
  IvPaintImg (Px, W, H, T);

  // hint text on an empty viewer
  if (mImg.Px == NULL) {
    UI_RECTI  R;

    R.X = 0;
    R.Y = IV_TB_H;
    R.W = (INT32)W;
    R.H = (INT32)H - IV_TB_H - IV_ST_H;

    UiTextOut (
      Px, W, H,
      UiTextCX (&R, &gFontUi, L"No image - open one from Dual Commander or File Explorer"),
      UiBaselineY (&R, &gFontUi),
      L"No image - open one from Dual Commander or File Explorer",
      &gFontUi, T->TextSecondary
      );
  }

  // status bar
  if (mImg.Px != NULL) {
    if (mZoomMode == 0) {
      if (!EFI_ERROR (IvFitRect (W, BodyH, &X, &Y, &Wd, &Ht))) {
        ZoomPct  = (UINT32)((((UINT64)Wd * 100) + ((UINT64)mImg.W / 2)) / (UINT64)mImg.W);

        if (ZoomPct == 0) {
          ZoomPct = 1;
        }
      } else {
        ZoomPct = 100;
      }
    } else {
      ZoomPct = (UINT32)(((UINT64)mZoom * 100) / 1024);

      if (ZoomPct == 0) {
        ZoomPct = 1;
      }
    }

    UnicodeSPrint (ZoomTxt, sizeof (ZoomTxt), L"%u%%", ZoomPct);
  }

  UiStatusBar (Px, W, H, T, mStatus, (mImg.Px != NULL) ? ZoomTxt : NULL);
}

// ---------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------

// Recompute the toolbar button box for hit-testing.
STATIC
VOID
IvBtnRect (
  IN  UINTN    Index,
  OUT UI_RECTI *R
  )
{
  INT32  X;
  UINTN  I;

  X = 8;

  for (I = 0; I < Index; I++) {
    X += mBtnW[I] + 6;
  }

  R->X = X;
  R->Y = (IV_TB_H - IV_BTN_H) / 2;
  R->W = mBtnW[Index];
  R->H = IV_BTN_H;
}

STATIC
INTN
IvHitButton (
  IN INT32  X,
  IN INT32  Y
  )
{
  UI_RECTI  R;
  UINTN     I;

  for (I = 0; I < IV_BTN_COUNT; I++) {
    IvBtnRect (I, &R);

    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return (INTN)I;
    }
  }

  return -1;
}

STATIC
BOOLEAN
IvHitField (
  IN INT32  X,
  IN INT32  Y
  )
{
  INT32  bx;
  INT32  Fx;
  INT32  Fw;
  UINTN  I;

  bx = 8;

  for (I = 0; I < IV_BTN_COUNT; I++) {
    bx += mBtnW[I] + 6;
  }

  Fx = bx + 6;
  Fw = 0;

  {
    UINT32  Wd;
    UINT32  Ht;
    UINT32  St;

    if (EFI_ERROR (UiGetGeometry (mWin, NULL, NULL, &Wd, &Ht, &St))) {
      return FALSE;
    }

    Fw = (INT32)Wd - 8 - Fx;
  }

  return (Fw > 40) && UiPtInRect (X, Y, Fx, (IV_TB_H - IV_BTN_H) / 2, Fw, IV_BTN_H);
}

STATIC
VOID
IvButton (
  IN INTN  Id
  )
{
  UINT32  Wd;
  UINT32  Ht;
  UINT32  St;

  switch (Id) {
    case IV_BTN_PREV:
      IvPrev ();
      break;

    case IV_BTN_NEXT:
      IvNext ();
      break;

    case IV_BTN_FIT:
      mZoomMode = 0;
      mPanX     = 0;
      mPanY     = 0;
      UiInvalidateAll (mWin);
      break;

    case IV_BTN_ONE2ONE:
      mZoomMode = 1;
      mZoom     = 1024;
      mPanX     = 0;
      mPanY     = 0;
      UiInvalidateAll (mWin);
      break;

    case IV_BTN_ZOOMIN:
    case IV_BTN_ZOOMOUT:
      if (!EFI_ERROR (UiGetGeometry (mWin, NULL, NULL, &Wd, &Ht, &St))) {
        UINT32  Bw = Wd;
        UINT32  Bh = (Ht > (IV_TB_H + IV_ST_H)) ? (Ht - IV_TB_H - IV_ST_H) : 1;

        IvZoomAt (
          Bw,
          Bh,
          (INT32)(Bw / 2),
          (INT32)(Bh / 2),
          (Id == IV_BTN_ZOOMIN) ? 5 : 4,
          (Id == IV_BTN_ZOOMIN) ? 4 : 5
          );
        UiInvalidateAll (mWin);
      }

      break;

    default:
      break;
  }
}

STATIC
VOID
IvMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32  Wd;
  UINT32  Ht;
  UINT32  St;
  INTN    Hit;

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      if (mPanning) {
        mPanX += Ev->X - mLastMX;
        mPanY += (Ev->Y - IV_TB_H) - mLastMY;
        mLastMX = Ev->X;
        mLastMY = Ev->Y - IV_TB_H;
        UiInvalidateAll (mWin);
        return;
      }

      Hit = IvHitButton (Ev->X, Ev->Y);

      if (Hit != mHoverBtn) {
        mHoverBtn = Hit;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DOWN:
      mLastMX = Ev->X;
      mLastMY = Ev->Y - IV_TB_H;

      Hit = IvHitButton (Ev->X, Ev->Y);

      if (Hit >= 0) {
        mPressBtn = Hit;
        UiInvalidateAll (mWin);
        return;
      }

      if (IvHitField (Ev->X, Ev->Y)) {
        mFieldFocus = TRUE;
        UiInvalidateAll (mWin);
        return;
      }

      mFieldFocus = FALSE;

      if ((mImg.Px != NULL) && (Ev->Y >= IV_TB_H)) {
        if ((Ev->Buttons & (GOOD_EFI_MB_LEFT | GOOD_EFI_MB_MIDDLE)) != 0) {
          mPanning  = TRUE;
          mLastMX   = Ev->X;
          mLastMY   = Ev->Y - IV_TB_H;
        }
      }

      break;

    case WM_MOUSE_UP:
      if (mPressBtn >= 0) {
        Hit = IvHitButton (Ev->X, Ev->Y);

        if (Hit == mPressBtn) {
          IvButton (Hit);
        }

        mPressBtn = -1;
        UiInvalidateAll (mWin);
      }

      mPanning = FALSE;
      break;

    case WM_MOUSE_WHEEL:
      if ((mImg.Px != NULL) && (Ev->Wheel != 0) &&
          !EFI_ERROR (UiGetGeometry (mWin, NULL, NULL, &Wd, &Ht, &St)))
      {
        UINT32  Bw = Wd;
        UINT32  Bh = (Ht > (IV_TB_H + IV_ST_H)) ? (Ht - IV_TB_H - IV_ST_H) : 1;
        INT32   Wy;

        Wy = Ev->Y - IV_TB_H;

        if (Wy < 0) {
          Wy = 0;
        } else if (Wy > (INT32)Bh) {
          Wy = (INT32)Bh;
        }

        IvZoomAt (
          Bw,
          Bh,
          (Ev->X < 0) ? 0 : ((Ev->X > (INT32)Bw) ? (INT32)Bw : Ev->X),
          Wy,
          (Ev->Wheel > 0) ? 5 : 4,
          (Ev->Wheel > 0) ? 4 : 5
          );
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DBLCLICK:
      if ((mImg.Px != NULL) && (Ev->Y >= IV_TB_H)) {
        if (mZoomMode == 1) {
          mZoomMode = 0;
          mPanX     = 0;
          mPanY     = 0;
        } else {
          mZoomMode = 1;
          mZoom     = 1024;
          mPanX     = 0;
          mPanY     = 0;
        }

        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_LEAVE:
      mHoverBtn = -1;
      mPanning  = FALSE;
      UiInvalidateAll (mWin);
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

STATIC
VOID
IvKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32  C;

  C = Ev->Char;

  if (mFieldFocus) {
    if ((C == 0x0D) || (C == 0x0A)) {
      mFieldFocus = FALSE;

      if (mPath[0] != L'\0') {
        IvDoOpen (mPath);
      }
    } else if (C == 0x1B) {
      mFieldFocus = FALSE;
    } else if (C == 0x08) {
      if (mPath[0] != L'\0') {
        mPath[StrLen (mPath) - 1] = L'\0';
      }
    } else if (C == 0x01) {
      // Ctrl+A clears the field
      mPath[0] = L'\0';
    } else if (IvIsPathCh ((CHAR16)C) && (StrLen (mPath) < (IV_PATH_LEN - 1))) {
      UINTN  Len = StrLen (mPath);

      mPath[Len]     = (CHAR16)C;
      mPath[Len + 1] = L'\0';
    }

    UiInvalidateAll (mWin);
    return;
  }

  if (C == 0x1B) {
    UiClose ();
    return;
  }

  if ((C == L'o') || (C == L'O') || (C == 0x0F)) {
    mFieldFocus = TRUE;
    UiInvalidateAll (mWin);
    return;
  }

  switch (C) {
    case L'+':
    case L'=':
      IvButton (IV_BTN_ZOOMIN);
      return;

    case L'-':
    case L'_':
      IvButton (IV_BTN_ZOOMOUT);
      return;

    case L'0':
      IvButton (IV_BTN_FIT);
      return;

    case L'1':
      IvButton (IV_BTN_ONE2ONE);
      return;

    case L'f':
    case L'F':
      IvButton (IV_BTN_FIT);
      return;

    default:
      break;
  }

  switch (Ev->Scan) {
    case SCAN_LEFT:
      IvPrev ();
      break;

    case SCAN_RIGHT:
      IvNext ();
      break;

    case SCAN_HOME:
      IvGotoSibling (0);
      break;

    case SCAN_END:
      IvGotoSibling ((INTN)mSibCount - 1);
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

// Try to open the first picture in the given volume-relative directory.
STATIC
BOOLEAN
IvTryFolderFirst (
  IN EFI_HANDLE  Vol,
  IN CONST CHAR16  *DirRel    // "" for the volume root
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Dir;
  EFI_FILE_INFO    *Info;
  UINTN            InfoSize;
  UINTN            BufSize;
  CHAR16           Full[IV_PATH_LEN];
  CHAR16           Shown[IV_PATH_LEN];

  Dir = NULL;

  Status = IvOpenOnVol (Vol, (DirRel[0] != L'\0') ? DirRel : L".", &Dir);

  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 1024;
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    Dir->Close (Dir);
    return FALSE;
  }

  for ( ; ; ) {
    BufSize = InfoSize;

    Status = Dir->Read (Dir, &BufSize, Info);

    //
    // This FAT stack signals end of enumeration with EFI_SUCCESS and a
    // zero-length buffer instead of EFI_NOT_FOUND; stop on both.
    //
    if (EFI_ERROR (Status) || (BufSize <= SIZE_OF_EFI_FILE_INFO)) {
      break;
    }

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      continue;
    }

    if (!IvHasImageExt (Info->FileName)) {
      continue;
    }

    if (DirRel[0] != L'\0') {
      StrCpyS (Full, ARRAY_SIZE (Full), DirRel);
      StrCatS (Full, ARRAY_SIZE (Full), L"\\");
      StrCatS (Full, ARRAY_SIZE (Full), Info->FileName);
    } else {
      StrCpyS (Full, ARRAY_SIZE (Full), Info->FileName);
    }

    StrCpyS (Shown, ARRAY_SIZE (Shown), Full);

    //
    // A candidate that fails to open or decode is skipped: keep reading
    // so one broken file does not kill the auto-open fallback.
    //
    if (!EFI_ERROR (IvShowRel (Full, Shown, TRUE, Vol))) {
      FreePool (Info);
      Dir->Close (Dir);
      return TRUE;
    }
  }

  FreePool (Info);
  Dir->Close (Dir);
  return FALSE;
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  GOOD_EFI_UI_EVENT             Ev;
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  CHAR16                     Opt[IV_PATH_LEN];
  CHAR16                     *Start;
  CHAR16                     *Stop;
  UINTN                      Chars;
  BOOLEAN                    Opened;
  UINTN                      I;

  if (EFI_ERROR (UiConnect ())) {
    gST->ConOut->OutputString (gST->ConOut, L"ImageViewer needs the GoodEfiShell desktop to be running.\r\n");
    return EFI_UNSUPPORTED;
  }

  IvEnumVols ();

  ZeroMem (&mImg, sizeof (mImg));
  mHoverBtn  = -1;
  mPressBtn  = -1;
  mSibCur    = -1;
  mZoomMode  = 0;
  mZoom      = 1024;

  Status = Ui ()->CreateWindow (
                   Ui (), L"ImageViewer", 900, 620,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &mWin
                   );

  if (EFI_ERROR (Status)) {
    return Status;
  }

  StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"No image - press o and type a path, or open from a file manager");

  //
  // LoadOptions (set by DualCommander / File Explorer launches): a picture
  // path. Raw NUL-terminated or raw-sized CHAR16; first token or quoted.
  //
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

    DEBUG ((DEBUG_ERROR, "IV: LoadOptions path='%s'\n", Start));

    if (Start[0] != L'\0') {
      IvDoOpen (Start);
    }
  }

  //
  // No (usable) argument: first picture in a volume root, then \samples.
  //
  Opened = (mImg.Px != NULL);

  if (!Opened) {
    for (I = 0; (I < mVolCount) && !Opened; I++) {
      Opened = IvTryFolderFirst (mVols[I], L"");
    }
  }

  if (!Opened) {
    for (I = 0; (I < mVolCount) && !Opened; I++) {
      Opened = IvTryFolderFirst (mVols[I], L"samples");
    }
  }

  DEBUG ((DEBUG_ERROR, "IV: ready, image=%a\n", Opened ? "yes" : "no"));

  //
  // Polling event loop (same shape as TextEditor).
  //
  for ( ; ; ) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);

    if (EFI_ERROR (Status)) {
      break;
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        IvPaint ();
        break;

      case WM_KEY_DOWN:
        IvKey (&Ev);
        break;

      case WM_MOUSE_MOVE:
      case WM_MOUSE_DOWN:
      case WM_MOUSE_UP:
      case WM_MOUSE_WHEEL:
      case WM_MOUSE_LEAVE:
      case WM_MOUSE_DBLCLICK:
        IvMouse (&Ev);
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        DEBUG ((DEBUG_ERROR, "IV: quit on event T=%x\n", Ev.Type));
        goto Exit;

      default:
        break;
    }
  }

Exit:

  Ui ()->DestroyWindow (Ui (), mWin);
  IvFreeImg ();
  IvFreeSibs ();
  return EFI_SUCCESS;
}
