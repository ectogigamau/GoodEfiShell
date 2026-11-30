/** @file
  DualCommander - a Total Commander style two-pane file manager for the
  GoodEfiShell desktop.

  Each pane shows one directory of one mounted SimpleFileSystem volume;
  click a volume button to send it to the active pane. Classic TC keys:

    Tab          switch active pane          F2   rename
    Enter        enter dir / open file       F3   quick view (text + hex)
    Backspace    parent directory            F4   edit in TextEditor.efi
    Ins          mark entry + advance        F5   copy marked to other pane
    Del / F8     delete (recursive, confirm) F6   move marked to other pane
    Ctrl+A       toggle mark all             F7   make directory
    Ctrl+PgUp/PgDn switch pane volume
    PgUp/PgDn/Home/End, letter quick jump, mouse click/drag/wheel
    F10 / Esc    quit

  Copy and move silently overwrite existing files: the UEFI file protocol
  cannot truncate in place, so an existing target is deleted first.
  Directories are copied and deleted recursively. Renames go through
  SetInfo(EFI_FILE_INFO) because the EmulatorPkg host file system leaves
  the EFI_FILE_PROTOCOL.Rename member NULL and implements renames inside
  SetInfo (MoveFile).

  Enter on a text file and F4 load the sibling TextEditor.efi with the file
  path in its LoadOptions and run it; control returns here when the editor
  window is closed. Paths carry a "FSu:" volume prefix so files on any
  mounted volume (not just the first) open on the right one.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/SimpleTextIn.h>           // SCAN_* codes
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/DevicePath.h>             // FILEPATH_DEVICE_PATH
#include <Protocol/LoadedImage.h>
#include <Guid/FileInfo.h>
#include <Guid/FileSystemInfo.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <UiLib.h>

#define DC_VOL_H        30                   // volume button strip
#define DC_HDR_H        22                   // per-pane path header
#define DC_FUNC_H       28                   // bottom function bar
#define DC_ST_H         UI_STATUS_H             // unified status bar
#define DC_GAP          4
#define DC_LIST_PAD     3                    // list origin below the header (paint + hit)

#define DC_MAX_VOLS     8
#define DC_MAX_ENTRIES  1200
#define DC_NAME_LEN     160
#define DC_MAX_PATH     512
#define DC_LIST_CHUNK   512                  // temp listing size in FS ops
#define DC_MAX_COPY     (32u * 1024u * 1024u)
#define DC_VIEW_CAP     (64u * 1024u)
#define DC_VIEW_LINES   4096
#define DC_MAX_DEPTH    12
#define DC_TABW         4                    // display width of a tab
#define DC_TIMER_BLINK  1
#define DC_BLINK_MS     530

#define DC_EDITOR_NAME  L"TextEditor.efi"
#define DC_VIEWER_NAME  L"ImageViewer.efi"

// ---------------------------------------------------------------------------
// Modes, actions
// ---------------------------------------------------------------------------

typedef enum {
  DC_MODE_LIST,
  DC_MODE_VIEW,
  DC_MODE_PROMPT,
  DC_MODE_CONFIRM
} DC_MODE;

typedef enum {
  DC_PROMPT_MKDIR,
  DC_PROMPT_RENAME
} DC_PROMPT_KIND;

typedef enum {
  DC_ACT_RENAME,
  DC_ACT_VIEW,
  DC_ACT_EDIT,
  DC_ACT_COPY,
  DC_ACT_MOVE,
  DC_ACT_MKDIR,
  DC_ACT_DEL,
  DC_ACT_QUIT,
  DC_ACT_COUNT
} DC_ACTION;

STATIC CONST CHAR16  *mFuncText[DC_ACT_COUNT] = {
  L"F2 Rename", L"F3 View", L"F4 Edit", L"F5 Copy",
  L"F6 Move",   L"F7 MkDir", L"F8 Del", L"F10 Quit"
};

// ---------------------------------------------------------------------------
// Panes
// ---------------------------------------------------------------------------

typedef struct {
  CHAR16   Name[DC_NAME_LEN];
  UINT64   Size;
  UINT64   Attr;
  EFI_TIME Time;
  BOOLEAN  IsDir;
  BOOLEAN  Mark;
} DC_ENTRY;

typedef struct {
  EFI_HANDLE  Vol;                           // NULL = no volume
  UINTN       VolIdx;
  CHAR16      Path[DC_MAX_PATH];             // "" = volume root
  DC_ENTRY    *E;                            // DC_MAX_ENTRIES pool
  UINTN       Count;
  UINTN       Sel;                           // caret row
  UINTN       Top;                           // first visible row
} DC_PANE;

// Temporary directory listing used by the FS walkers.
typedef struct {
  CHAR16   Name[DC_NAME_LEN];
  BOOLEAN  IsDir;
} DC_ITEM;

typedef struct {
  INT32   X;
  INT32   Y;
  UINT32  W;
  UINT32  H;
} DC_RECT;

typedef struct {
  DC_RECT  Pane[2];                          // card incl. path header
  DC_RECT  Func;
  DC_RECT  Status;
} DC_LAYOUT;

STATIC GOOD_EFI_UI_WINDOW  mWin;
STATIC UINT32           mWinW;               // cached client size
STATIC UINT32           mWinH;
STATIC DC_PANE          mPane[2];
STATIC UINTN            mActive;
STATIC EFI_HANDLE       mVols[DC_MAX_VOLS];
STATIC UINTN            mVolCount;
STATIC CHAR16           mVolLabel[DC_MAX_VOLS][40];

STATIC DC_MODE          mMode;
STATIC CHAR16           mStatus[200];
STATIC BOOLEAN          mBlink;
STATIC BOOLEAN          mQuit;
STATIC INT32            mHoverFunc;          // -1 none
STATIC INT32            mPressFunc;          // -1 none
STATIC INT32            mHoverVol;           // -1 none

// Prompt (F7 / F2)
STATIC DC_PROMPT_KIND   mPromptKind;
STATIC CHAR16           mPromptLabel[64];
STATIC CHAR16           mPromptBuf[DC_NAME_LEN];
STATIC CHAR16           mPromptOld[DC_NAME_LEN];

// Confirm (F8)
STATIC CHAR16           mConfirmMsg[192];

// Quick viewer
STATIC EFI_HANDLE       mVVol;
STATIC UINTN            mVPane;
STATIC CHAR16           mVPath[DC_MAX_PATH]; // volume-relative file path
STATIC CHAR16           mVName[DC_NAME_LEN];
STATIC UINT8            *mVData;
STATIC UINTN            mVSize;
STATIC CHAR16           *mVText;
STATIC UINTN            mVTextLen;
STATIC UINTN            *mVLineStart;
STATIC UINTN            mVLineCount;
STATIC BOOLEAN          mVIsText;
STATIC UINTN            mVTop;

// Drag selection in a pane list
STATIC BOOLEAN          mDragging;
STATIC INT32            mDragPane;
STATIC UINTN            mDragAnchor;

// LoadOptions for the editor child image (must outlive StartImage entry).
STATIC CHAR16           mEditOpts[DC_MAX_PATH];

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

STATIC
VOID
DcSay (
  IN CONST CHAR16  *Msg
  )
{
  StrCpyS (mStatus, ARRAY_SIZE (mStatus), Msg);
}

STATIC
VOID
DcJoin (
  OUT CHAR16        *Dst,
  IN  UINTN         Cap,
  IN  CONST CHAR16  *Dir,
  IN  CONST CHAR16  *Name
  )
{
  if ((Dir == NULL) || (Dir[0] == L'\0')) {
    StrCpyS (Dst, Cap, Name);
    return;
  }

  StrCpyS (Dst, Cap, Dir);
  StrCatS (Dst, Cap, L"\\");
  StrCatS (Dst, Cap, Name);
}

// Trim the last "\" component of an in-place path.
STATIC
VOID
DcParent (
  IN OUT CHAR16  *Path
  )
{
  INTN  I;

  I = (INTN)StrLen (Path) - 1;

  while ((I >= 0) && (Path[I] != L'\\')) {
    I--;
  }

  if (I < 0) {
    Path[0] = L'\0';
  } else {
    Path[I] = L'\0';
  }
}

STATIC
BOOLEAN
DcIsDotDot (
  IN CONST DC_ENTRY  *E
  )
{
  return (BOOLEAN)((E->Name[0] == L'.') && (E->Name[1] == L'.') && (E->Name[2] == L'\0'));
}

// BaseLib in this tree has no CharUpper/StriColl, keep tiny local ones.
STATIC
CHAR16
DcUpper (
  IN CHAR16  C
  )
{
  if ((C >= L'a') && (C <= L'z')) {
    return (CHAR16)(C - 32);
  }

  return C;
}

// Case-insensitive CHAR16 compare, <0/0/>0.
STATIC
INTN
DcNameColl (
  IN CONST CHAR16  *A,
  IN CONST CHAR16  *B
  )
{
  while ((*A != L'\0') && (DcUpper (*A) == DcUpper (*B))) {
    A++;
    B++;
  }

  return (INTN)DcUpper (*A) - (INTN)DcUpper (*B);
}

STATIC
VOID
DcFmtSize (
  OUT CHAR16  *Dst,
  IN  UINTN   Cap,
  IN  UINT64  Size
  )
{
  UINTN  Whole;
  UINTN  Frac;

  if (Size < 1024ULL) {
    UnicodeSPrint (Dst, Cap * sizeof (CHAR16), L"%Lu", Size);
  } else if (Size < (1024ULL * 1024ULL)) {
    Whole = (UINTN)DivU64x32 (Size, 1024u);
    Frac  = (UINTN)DivU64x32 (ModU64x32 (Size, 1024u), 103u);
    UnicodeSPrint (Dst, Cap * sizeof (CHAR16), L"%Lu.%u KB", Whole, Frac % 10u);
  } else if (Size < (1024ULL * 1024ULL * 1024ULL)) {
    Whole = (UINTN)DivU64x32 (Size, 1024u * 1024u);
    Frac  = (UINTN)DivU64x32 (MultU64x32 (ModU64x32 (Size, 1024u * 1024u), 10u), 1024u * 1024u);
    UnicodeSPrint (Dst, Cap * sizeof (CHAR16), L"%Lu.%u MB", Whole, Frac);
  } else {
    Whole = (UINTN)DivU64x32 (Size, 1024u * 1024u * 1024u);
    Frac  = (UINTN)DivU64x32 (MultU64x32 (ModU64x32 (Size, 1024u * 1024u * 1024u), 100u), 1024u * 1024u * 1024u);
    UnicodeSPrint (Dst, Cap * sizeof (CHAR16), L"%Lu.%02u GB", Whole, Frac);
  }
}

STATIC
VOID
DcFmtTime (
  OUT CHAR16         *Dst,
  IN  CONST EFI_TIME *T
  )
{
  UnicodeSPrint (
    Dst, 32 * sizeof (CHAR16),
    L"%04u-%02u-%02u %02u:%02u",
    T->Year, T->Month, T->Day, T->Hour, T->Minute
    );
}

// ---------------------------------------------------------------------------
// Volumes
// ---------------------------------------------------------------------------

STATIC
VOID
DcEnumVols (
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

  for (I = 0; (I < Count) && (mVolCount < DC_MAX_VOLS); I++) {
    mVols[mVolCount++] = Handles[I];
  }

  FreePool (Handles);

  // Best-effort labels from EFI_FILE_SYSTEM_INFO; fall back to "FSn".
  for (I = 0; I < mVolCount; I++) {
    EFI_STATUS                       S2;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
    EFI_FILE_HANDLE                  Root;
    EFI_FILE_SYSTEM_INFO             *FsInfo;
    UINTN                            BufSize;
    CHAR16                           *Lbl;
    UINTN                            LblMax;
    UINTN                            L;

    UnicodeSPrint (mVolLabel[I], sizeof (mVolLabel[I]), L"FS%u", (UINT32)I);

    S2 = gBS->HandleProtocol (mVols[I], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (S2)) {
      continue;
    }

    S2 = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (S2)) {
      continue;
    }

    BufSize = SIZE_OF_EFI_FILE_SYSTEM_INFO + 512;
    FsInfo  = AllocatePool (BufSize);

    if (FsInfo != NULL) {
      S2 = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &BufSize, FsInfo);

      if (!EFI_ERROR (S2) && (BufSize >= SIZE_OF_EFI_FILE_SYSTEM_INFO + 2 * sizeof (CHAR16))) {
        Lbl    = (CHAR16 *)((UINT8 *)FsInfo + SIZE_OF_EFI_FILE_SYSTEM_INFO);
        LblMax = (BufSize - SIZE_OF_EFI_FILE_SYSTEM_INFO) / sizeof (CHAR16);
        LblMax--;

        L = 0;

        while ((L < LblMax) && (Lbl[L] != L'\0')) {
          mVolLabel[I][L] = Lbl[L];
          L++;
        }

        mVolLabel[I][L] = L'\0';

        if (L == 0) {
          UnicodeSPrint (mVolLabel[I], sizeof (mVolLabel[I]), L"FS%u", (UINT32)I);
        }
      }

      FreePool (FsInfo);
    }

    Root->Close (Root);
  }

  DEBUG ((DEBUG_ERROR, "DC: %u volume(s)\n", (UINT32)mVolCount));
}

// Open Path on one volume handle. Attributes only matter with CREATE.
STATIC
EFI_STATUS
DcOpenOnVol (
  IN  EFI_HANDLE       Vol,
  IN  CONST CHAR16     *Path,
  IN  UINT64           Mode,
  IN  UINT64           Attributes,
  OUT EFI_FILE_HANDLE  *File
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_HANDLE                  Root;

  Fs   = NULL;
  Root = NULL;

  if (Vol == NULL) {
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (Vol, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = Root->Open (Root, File, (CHAR16 *)Path, Mode, Attributes);
  Root->Close (Root);

  return Status;
}

// ---------------------------------------------------------------------------
// Pane loading
// ---------------------------------------------------------------------------

// Sort order: directories first, then case-insensitive by name.
STATIC
INTN
DcEntryCmp (
  IN CONST DC_ENTRY  *A,
  IN CONST DC_ENTRY  *B
  )
{
  if (A->IsDir != B->IsDir) {
    return A->IsDir ? -1 : 1;
  }

  return DcNameColl (A->Name, B->Name);
}

STATIC
UINT32
DcRowH (
  VOID
  )
{
  return gFontUiSm.LineHeight + 3;
}

// Visible list rows: defined after the layout helper.
STATIC
UINTN
DcRows (
  VOID
  );

STATIC
VOID
DcScrollIntoView (
  IN DC_PANE  *P
  )
{
  UINTN  Rows;

  Rows = DcRows ();

  if (P->Sel < P->Top) {
    P->Top = P->Sel;
  } else if (P->Sel >= P->Top + Rows) {
    P->Top = P->Sel + 1 - Rows;
  }
}

STATIC
VOID
DcReload (
  IN OUT DC_PANE  *P
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Dir;
  EFI_FILE_INFO    *Info;
  UINTN            BufSize;
  UINTN            InfoSize;
  UINTN            N;
  UINTN            I;
  UINTN            J;
  UINTN            Base;
  DC_ENTRY         Tmp;

  P->Count = 0;
  P->Sel   = 0;
  P->Top   = 0;

  if (P->Vol == NULL) {
    return;
  }

  Status = DcOpenOnVol (P->Vol, (P->Path[0] != L'\0') ? P->Path : L".", EFI_FILE_MODE_READ, 0, &Dir);
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (
      mStatus, sizeof (mStatus),
      L"Open %s failed: %r", (P->Path[0] != L'\0') ? P->Path : L"(root)", Status
      );
    return;
  }

  // ".." row when inside a directory.
  if (P->Path[0] != L'\0') {
    StrCpyS (P->E[0].Name, DC_NAME_LEN, L"..");
    P->E[0].IsDir = TRUE;
    P->E[0].Mark  = FALSE;
    P->E[0].Size  = 0;
    ZeroMem (&P->E[0].Time, sizeof (P->E[0].Time));
    P->Count = 1;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + (512 * sizeof (CHAR16));
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    Dir->Close (Dir);
    return;
  }

  while (P->Count < DC_MAX_ENTRIES) {
    BufSize = InfoSize;
    Status  = Dir->Read (Dir, &BufSize, Info);

    if (EFI_ERROR (Status) || (BufSize < SIZE_OF_EFI_FILE_INFO)) {
      break;
    }

    if ((Info->Size < SIZE_OF_EFI_FILE_INFO) || (Info->Size > BufSize)) {
      break;
    }

    if ((StrCmp (Info->FileName, L".") == 0) || (StrCmp (Info->FileName, L"..") == 0)) {
      continue;
    }

    N = (Info->Size - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16);
    N--;

    if (N >= DC_NAME_LEN) {
      N = DC_NAME_LEN - 1;
    }

    CopyMem (P->E[P->Count].Name, Info->FileName, N * sizeof (CHAR16));
    P->E[P->Count].Name[N] = L'\0';
    P->E[P->Count].Size    = Info->FileSize;
    P->E[P->Count].Attr    = Info->Attribute;
    P->E[P->Count].Time    = Info->ModificationTime;
    P->E[P->Count].IsDir   = (Info->Attribute & EFI_FILE_DIRECTORY) != 0;
    P->E[P->Count].Mark    = FALSE;
    P->Count++;
  }

  FreePool (Info);
  Dir->Close (Dir);

  // Insertion sort everything after the optional ".." row.
  Base = (P->Path[0] != L'\0') ? 1 : 0;

  for (I = Base + 1; I < P->Count; I++) {
    J = I;
    CopyMem (&Tmp, &P->E[I], sizeof (DC_ENTRY));

    while ((J > Base) && (DcEntryCmp (&Tmp, &P->E[J - 1]) < 0)) {
      CopyMem (&P->E[J], &P->E[J - 1], sizeof (DC_ENTRY));
      J--;
    }

    CopyMem (&P->E[J], &Tmp, sizeof (DC_ENTRY));
  }

  DEBUG ((DEBUG_ERROR, "DC: load pane path='%s' -> %u entries\n", P->Path, (UINT32)P->Count));
}

STATIC
VOID
DcSetVolume (
  IN OUT DC_PANE  *P,
  IN     UINTN    VolIdx
  )
{
  if (VolIdx >= mVolCount) {
    return;
  }

  P->Vol     = mVols[VolIdx];
  P->VolIdx  = VolIdx;
  P->Path[0] = L'\0';
  DcReload (P);
}

STATIC
VOID
DcCycleVol (
  IN DC_PANE  *P,
  IN INTN     Delta
  )
{
  INTN  Idx;

  if (mVolCount == 0) {
    return;
  }

  Idx = (INTN)P->VolIdx + Delta;

  if (Idx < 0) {
    Idx = (INTN)mVolCount - 1;
  } else if ((UINTN)Idx >= mVolCount) {
    Idx = 0;
  }

  DcSetVolume (P, (UINTN)Idx);
}

// ---------------------------------------------------------------------------
// FS operations
// ---------------------------------------------------------------------------

// List directory names (skips "." and "..").
STATIC
EFI_STATUS
DcListDir (
  IN  CONST CHAR16  *Path,
  IN  EFI_HANDLE    Vol,
  OUT DC_ITEM       *Items,
  IN  UINTN         Max,
  OUT UINTN         *Count
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Dir;
  EFI_FILE_INFO    *Info;
  UINTN            BufSize;
  UINTN            InfoSize;
  UINTN            N;

  *Count = 0;

  Status = DcOpenOnVol (Vol, Path, EFI_FILE_MODE_READ, 0, &Dir);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + (512 * sizeof (CHAR16));
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    Dir->Close (Dir);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = EFI_SUCCESS;

  while (*Count < Max) {
    BufSize = InfoSize;
    Status  = Dir->Read (Dir, &BufSize, Info);

    if (EFI_ERROR (Status) || (BufSize < SIZE_OF_EFI_FILE_INFO)) {
      Status = EFI_SUCCESS;                    // normal end of iteration
      break;
    }

    if ((Info->Size < SIZE_OF_EFI_FILE_INFO) || (Info->Size > BufSize)) {
      break;
    }

    if ((StrCmp (Info->FileName, L".") == 0) || (StrCmp (Info->FileName, L"..") == 0)) {
      continue;
    }

    N = (Info->Size - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16);
    N--;

    if (N >= DC_NAME_LEN) {
      N = DC_NAME_LEN - 1;
    }

    CopyMem (Items[*Count].Name, Info->FileName, N * sizeof (CHAR16));
    Items[*Count].Name[N] = L'\0';
    Items[*Count].IsDir   = (Info->Attribute & EFI_FILE_DIRECTORY) != 0;
    (*Count)++;
  }

  FreePool (Info);
  Dir->Close (Dir);
  return Status;
}

// Delete Path when it exists. Delete() closes the handle per the UEFI
// spec (the EmulatorPkg thunk frees it), so never Close() after Delete().
STATIC
EFI_STATUS
DcDeleteIfExists (
  IN EFI_HANDLE    Vol,
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  File;

  Status = DcOpenOnVol (Vol, Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0, &File);

  if (Status == EFI_NOT_FOUND) {
    // Nothing to overwrite - that is success, not an error.
    return EFI_SUCCESS;
  }

  if (!EFI_ERROR (Status)) {
    Status = File->Delete (File);
    DEBUG ((DEBUG_ERROR, "DC: del-overwrite %s -> %r\n", Path, Status));
  }

  return Status;
}

STATIC
EFI_STATUS
DcDeleteFile (
  IN EFI_HANDLE    Vol,
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  File;

  Status = DcOpenOnVol (Vol, Path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0, &File);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = File->Delete (File);
  DEBUG ((DEBUG_ERROR, "DC: delete %s -> %r\n", Path, Status));
  return Status;
}

STATIC
EFI_STATUS
DcDeleteTree (
  IN EFI_HANDLE    Vol,
  IN CONST CHAR16  *Path,
  IN UINTN         Depth
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  Last;
  DC_ITEM     *Items;
  UINTN       Count;
  UINTN       I;
  CHAR16      Child[DC_MAX_PATH];

  if (Depth > DC_MAX_DEPTH) {
    return EFI_UNSUPPORTED;
  }

  Items = AllocatePool (DC_LIST_CHUNK * sizeof (DC_ITEM));

  if (Items == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = DcListDir (Path, Vol, Items, DC_LIST_CHUNK, &Count);

  if (EFI_ERROR (Status)) {
    FreePool (Items);
    return Status;
  }

  if (Count >= DC_LIST_CHUNK) {
    FreePool (Items);
    return EFI_UNSUPPORTED;                    // too many children to enumerate
  }

  Last = EFI_SUCCESS;

  for (I = 0; I < Count; I++) {
    DcJoin (Child, ARRAY_SIZE (Child), Path, Items[I].Name);

    if (Items[I].IsDir) {
      Status = DcDeleteTree (Vol, Child, Depth + 1);
    } else {
      Status = DcDeleteFile (Vol, Child);
    }

    if (EFI_ERROR (Status)) {
      Last = Status;
    }
  }

  FreePool (Items);

  if (!EFI_ERROR (Last)) {
    Last = DcDeleteFile (Vol, Path);
  }

  return Last;
}

// Create a directory (attributes matter only with CREATE).
STATIC
EFI_STATUS
DcCreateDir (
  IN EFI_HANDLE    Vol,
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Dir;

  Status = DcOpenOnVol (
             Vol, Path,
             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
             EFI_FILE_DIRECTORY,
             &Dir
             );

  if (EFI_ERROR (Status)) {
    return Status;
  }

  Dir->Flush (Dir);
  Dir->Close (Dir);
  DEBUG ((DEBUG_ERROR, "DC: mkdir %s\n", Path));
  return EFI_SUCCESS;
}

// Like DcCreateDir but "already exists" is success (for tree mirroring).
STATIC
EFI_STATUS
DcEnsureDir (
  IN EFI_HANDLE    Vol,
  IN CONST CHAR16  *Path
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Dir;

  Status = DcOpenOnVol (Vol, Path, EFI_FILE_MODE_READ, 0, &Dir);

  if (!EFI_ERROR (Status)) {
    Dir->Close (Dir);
    return EFI_SUCCESS;
  }

  return DcCreateDir (Vol, Path);
}

STATIC
EFI_STATUS
DcCopyFile (
  IN EFI_HANDLE    SVol,
  IN CONST CHAR16  *Src,
  IN EFI_HANDLE    DVol,
  IN CONST CHAR16  *Dst,
  IN OUT UINTN     *Files
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  F;
  EFI_FILE_INFO    *Info;
  UINTN            InfoSize;
  UINTN            BufSize;
  UINTN            Size;
  UINTN            Done;
  UINTN            Chunk;
  UINT8            *Data;

  Data = NULL;

  Status = DcOpenOnVol (SVol, Src, EFI_FILE_MODE_READ, 0, &F);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "DC: copy open src '%s' -> %r\n", Src, Status));
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 512;
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    F->Close (F);
    return EFI_OUT_OF_RESOURCES;
  }

  BufSize = InfoSize;
  Status  = F->GetInfo (F, &gEfiFileInfoGuid, &BufSize, Info);

  if (EFI_ERROR (Status) || (BufSize < SIZE_OF_EFI_FILE_INFO)) {
    FreePool (Info);
    F->Close (F);
    return EFI_VOLUME_CORRUPTED;
  }

  Size = (UINTN)Info->FileSize;
  FreePool (Info);

  if ((UINT64)Size > DC_MAX_COPY) {
    F->Close (F);
    return EFI_UNSUPPORTED;
  }

  Data = AllocatePool ((Size > 0) ? Size : 1);

  if (Data == NULL) {
    F->Close (F);
    return EFI_OUT_OF_RESOURCES;
  }

  Done = 0;

  while (Done < Size) {
    Chunk = Size - Done;

    if (Chunk > (64u * 1024u)) {
      Chunk = 64u * 1024u;
    }

    BufSize = Chunk;
    Status  = F->Read (F, &BufSize, Data + Done);

    if (EFI_ERROR (Status) || (BufSize == 0)) {
      break;
    }

    Done += BufSize;
  }

  F->Close (F);

  if (Done != Size) {
    FreePool (Data);
    return EFI_DEVICE_ERROR;
  }

  // Truncating create does not exist: drop the old target first.
  Status = DcDeleteIfExists (DVol, Dst);

  if (EFI_ERROR (Status)) {
    FreePool (Data);
    return Status;
  }

  Status = DcOpenOnVol (
             DVol, Dst,
             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
             0,
             &F
             );

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "DC: copy create dst '%s' -> %r\n", Dst, Status));
    FreePool (Data);
    return Status;
  }

  BufSize = Size;
  Status  = F->Write (F, &BufSize, Data);

  if (!EFI_ERROR (Status)) {
    F->Flush (F);
    (*Files)++;
  }

  F->Close (F);
  FreePool (Data);

  DEBUG ((DEBUG_ERROR, "DC: copy %s -> %s %r (%u bytes)\n", Src, Dst, Status, (UINT32)Size));
  return Status;
}

STATIC
EFI_STATUS
DcCopyTree (
  IN EFI_HANDLE     SVol,
  IN CONST CHAR16   *Src,
  IN EFI_HANDLE     DVol,
  IN CONST CHAR16   *Dst,
  IN BOOLEAN        SrcIsDir,
  IN UINTN          Depth,
  IN OUT UINTN      *Files,
  IN OUT EFI_STATUS *LastErr
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  Local;
  DC_ITEM     *Items;
  UINTN       Count;
  UINTN       I;
  CHAR16      SChild[DC_MAX_PATH];
  CHAR16      DChild[DC_MAX_PATH];

  if (Depth > DC_MAX_DEPTH) {
    *LastErr = EFI_UNSUPPORTED;
    return EFI_UNSUPPORTED;
  }

  if (!SrcIsDir) {
    Status = DcCopyFile (SVol, Src, DVol, Dst, Files);

    if (EFI_ERROR (Status)) {
      *LastErr = Status;
    }

    return Status;
  }

  Status = DcEnsureDir (DVol, Dst);

  if (EFI_ERROR (Status)) {
    *LastErr = Status;
    return Status;
  }

  Items = AllocatePool (DC_LIST_CHUNK * sizeof (DC_ITEM));

  if (Items == NULL) {
    *LastErr = EFI_OUT_OF_RESOURCES;
    return EFI_OUT_OF_RESOURCES;
  }

  Status = DcListDir (Src, SVol, Items, DC_LIST_CHUNK, &Count);

  if (EFI_ERROR (Status) || (Count >= DC_LIST_CHUNK)) {
    FreePool (Items);
    *LastErr = EFI_UNSUPPORTED;
    return EFI_UNSUPPORTED;
  }

  Local = EFI_SUCCESS;

  for (I = 0; I < Count; I++) {
    DcJoin (SChild, ARRAY_SIZE (SChild), Src, Items[I].Name);
    DcJoin (DChild, ARRAY_SIZE (DChild), Dst, Items[I].Name);

    if (EFI_ERROR (DcCopyTree (SVol, SChild, DVol, DChild, Items[I].IsDir, Depth + 1, Files, &Local))) {
      *LastErr = Local;
    }
  }

  FreePool (Items);
  return EFI_SUCCESS;
}

// Rename inside one directory via SetInfo(EFI_FILE_INFO): the host file
// system implements renames in SetInfo and leaves Rename() NULL.
STATIC
EFI_STATUS
DcRename (
  IN DC_PANE       *P,
  IN CONST CHAR16  *OldName,
  IN CONST CHAR16  *NewName
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  Parent;
  EFI_FILE_HANDLE  Target;
  EFI_FILE_INFO    *Info;
  UINT8            *Buf;
  UINTN            BufSize;
  UINTN            Cap;

  Status = DcOpenOnVol (
             P->Vol,
             (P->Path[0] != L'\0') ? P->Path : L".",
             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
             0,
             &Parent
             );

  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Parent->Open (
                     Parent, &Target, (CHAR16 *)OldName,
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                     0
                     );

  if (EFI_ERROR (Status)) {
    Parent->Close (Parent);
    return Status;
  }

  BufSize = SIZE_OF_EFI_FILE_INFO + ((DC_NAME_LEN + 8) * sizeof (CHAR16));
  Buf     = AllocatePool (BufSize);

  if (Buf == NULL) {
    Target->Close (Target);
    Parent->Close (Parent);
    return EFI_OUT_OF_RESOURCES;
  }

  // GetInfo() shrinks BufSize to the actual info size; keep the real buffer
  // capacity so a new name longer than the old one still fits.
  Cap      = BufSize;
  Status   = Target->GetInfo (Target, &gEfiFileInfoGuid, &BufSize, Buf);

  if (!EFI_ERROR (Status) && (Cap >= SIZE_OF_EFI_FILE_INFO + StrSize (NewName))) {
    Info = (EFI_FILE_INFO *)Buf;
    StrCpyS (
      Info->FileName,
      (Cap - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16),
      NewName
      );
    Info->Size = SIZE_OF_EFI_FILE_INFO + StrSize (NewName);
    Status     = Target->SetInfo (Target, &gEfiFileInfoGuid, Info->Size, Info);
  } else if (!EFI_ERROR (Status)) {
    Status = EFI_BUFFER_TOO_SMALL;
  }

  FreePool (Buf);
  Target->Close (Target);
  Parent->Close (Parent);

  DEBUG ((DEBUG_ERROR, "DC: rename %s -> %s %r\n", OldName, NewName, Status));
  return Status;
}

// ---------------------------------------------------------------------------
// Quick viewer
// ---------------------------------------------------------------------------

STATIC
VOID
DcViewFree (
  VOID
  )
{
  if (mVData != NULL) {
    FreePool (mVData);
    mVData = NULL;
  }

  if (mVText != NULL) {
    FreePool (mVText);
    mVText = NULL;
  }

  if (mVLineStart != NULL) {
    FreePool (mVLineStart);
    mVLineStart = NULL;
  }

  mVSize      = 0;
  mVTextLen   = 0;
  mVLineCount = 0;
}

// Load mVPath from mVVol; decide text vs hex; build the line table.
STATIC
EFI_STATUS
DcViewLoad (
  VOID
  )
{
  EFI_STATUS       Status;
  EFI_FILE_HANDLE  F;
  EFI_FILE_INFO    *Info;
  UINTN            InfoSize;
  UINTN            BufSize;
  UINTN            Size;
  UINTN            Done;
  UINTN            Chunk;
  UINTN            I;
  UINTN          Lines;
  UINTN            Write;
  UINTN            Bad;
  BOOLEAN          Utf16;
  UINT8            *Data;

  Data = NULL;
  F    = NULL;

  Status = DcOpenOnVol (mVVol, mVPath, EFI_FILE_MODE_READ, 0, &F);

  if (EFI_ERROR (Status)) {
    UnicodeSPrint (mStatus, sizeof (mStatus), L"View %s: %r", mVName, Status);
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 512;
  Info     = AllocatePool (InfoSize);

  if (Info == NULL) {
    F->Close (F);
    return EFI_OUT_OF_RESOURCES;
  }

  BufSize = InfoSize;
  Status  = F->GetInfo (F, &gEfiFileInfoGuid, &BufSize, Info);
  Size    = 0;

  if (!EFI_ERROR (Status) && (BufSize >= SIZE_OF_EFI_FILE_INFO)) {
    Size = (UINTN)Info->FileSize;
  }

  FreePool (Info);

  if (Size > DC_VIEW_CAP) {
    Size = DC_VIEW_CAP;                      // partial preview is fine
  }

  Data = AllocatePool ((Size > 0) ? Size : 1);

  if (Data == NULL) {
    F->Close (F);
    return EFI_OUT_OF_RESOURCES;
  }

  Done = 0;

  while (Done < Size) {
    Chunk = Size - Done;

    if (Chunk > (64u * 1024u)) {
      Chunk = 64u * 1024u;
    }

    BufSize = Chunk;
    Status  = F->Read (F, &BufSize, Data + Done);

    if (EFI_ERROR (Status) || (BufSize == 0)) {
      break;
    }

    Done += BufSize;
  }

  F->Close (F);
  DcViewFree ();

  mVData = Data;
  mVSize = Done;

  // Classify: UTF-16LE BOM wins; otherwise many control bytes => hex.
  Utf16 = (BOOLEAN)((Done >= 2) && (Data[0] == 0xFF) && (Data[1] == 0xFE));
  Bad   = 0;

  if (!Utf16) {
    for (I = 0; I < Done; I++) {
      if ((Data[I] < 0x20) && (Data[I] != '\t') && (Data[I] != '\n') && (Data[I] != '\r')) {
        Bad++;
      }
    }
  }

  mVIsText = (BOOLEAN)(Utf16 || (Bad <= ((Done / 25) + 8)));

  if (mVIsText) {
    if (Utf16 && (Done >= 2)) {
      mVTextLen = (Done - 2) / 2;

      if (mVTextLen > DC_VIEW_LINES * 4096) {
        mVTextLen = DC_VIEW_LINES * 4096;
      }

      mVText = AllocatePool ((mVTextLen + 2) * sizeof (CHAR16));

      if (mVText == NULL) {
        mVIsText = FALSE;
      } else {
        for (I = 0; I < mVTextLen; I++) {
          mVText[I] = (CHAR16)(Data[2 + (I * 2)] | ((UINT16)Data[3 + (I * 2)] << 8));
        }
      }
    } else {
      mVTextLen = Done;
      mVText    = AllocatePool ((mVTextLen + 2) * sizeof (CHAR16));

      if (mVText == NULL) {
        mVIsText = FALSE;
      } else {
        for (I = 0; I < mVTextLen; I++) {
          mVText[I] = (CHAR16)Data[I];
        }
      }
    }
  }

  if (mVIsText) {
    Lines = (mVTextLen == 0) ? 0 : 1;

    for (I = 0; I < mVTextLen; I++) {
      if ((mVText[I] == L'\n') && (Lines < DC_VIEW_LINES)) {
        Lines++;
      }
    }

    mVLineStart = AllocatePool ((Lines + 1) * sizeof (UINTN));

    if (mVLineStart == NULL) {
      mVIsText    = FALSE;
      mVLineCount = 0;
    } else {
      mVLineStart[0] = 0;
      Write          = 1;

      for (I = 0; (I < mVTextLen) && (Write <= Lines); I++) {
        if ((mVText[I] == L'\n') && (Write < Lines)) {
          mVLineStart[Write++] = I + 1;
        }
      }

      while (Write <= Lines) {
        mVLineStart[Write++] = mVTextLen;
      }

      mVLineCount = Lines;
    }
  }

  DEBUG ((DEBUG_ERROR, "DC: view %s size=%u text=%a lines=%u\n", mVName, (UINT32)Done, mVIsText ? "yes" : "no", (UINT32)mVLineCount));
  return EFI_SUCCESS;
}

STATIC
UINTN
DcViewTotalLines (
  VOID
  )
{
  if (mVIsText) {
    return mVLineCount;
  }

  return (mVSize + 15) / 16;
}

// ---------------------------------------------------------------------------
// Editor launch (F4, Enter on text): run the sibling TextEditor.efi with the
// file path as its LoadOptions. The path carries a "FSu:" volume prefix so
// the editor opens the file on this pane's volume, not a look-alike on
// another one. The editor is looked up next to DualCommander.efi on the
// volume this image was loaded from.
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
DcLaunchEditor (
  IN UINTN         VolIdx,
  IN CONST CHAR16  *RelPath
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Parent;

  UnicodeSPrint (mEditOpts, sizeof (mEditOpts), L"FS%u:\\%s", (UINT32)VolIdx, RelPath);

  Parent = NULL;
  Status = gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Parent);

  if (EFI_ERROR (Status) || (Parent == NULL)) {
    DcSay (L"Editor: parent image handle unavailable");
    return EFI_NOT_FOUND;
  }

  //
  // Hand the editor to the shell (LaunchAppEx) instead of running it as a
  // nested image of our own: the editor then owns a launch frame of its own,
  // gets its own taskbar button, and that button dies with it.  A raw
  // StartImage would leave the editor inside Dual Commander's frame, so its
  // taskbar entry would be re-attached to this window when the editor closed.
  //
  DcSay (L"Editing in TextEditor - close its window to come back");

  Status = UiLaunchEx (Parent->DeviceHandle, DC_EDITOR_NAME, mEditOpts);
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (
      mStatus, sizeof (mStatus),
      L"Cannot start %s (%r) - keep it next to DualCommander.efi",
      DC_EDITOR_NAME, Status
      );
    return Status;
  }

  DEBUG ((DEBUG_ERROR, "DC: editor launch returned %r\n", Status));

  // The editor may have created/changed files.
  DcReload (&mPane[0]);
  DcReload (&mPane[1]);
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Viewer launch: picture files open in the sibling ImageViewer.efi with the
// file path as its LoadOptions instead of the text/binary hex viewer.
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
DcIsImageName (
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

// Extensions the TextEditor can edit; Enter on such a file opens it there
// instead of the read-only text/hex viewer.
STATIC CONST CHAR16  *mTextExts[] = {
  L"txt",  L"log",  L"md",   L"nsh",  L"help", L"ini",  L"cfg",
  L"conf", L"inf",  L"dsc",  L"fdf",  L"dec",  L"uni",  L"csv",
  L"tsv",  L"json", L"xml",  L"yml",  L"yaml", L"c",    L"h",
  L"cpp",  L"py",   L"sh",   L"bat",  L"ps1",  L"diff", L"patch"
};

STATIC
BOOLEAN
DcIsTextName (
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
EFI_STATUS
DcLaunchViewer (
  IN UINTN         VolIdx,
  IN CONST CHAR16  *RelPath
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Parent;

  UnicodeSPrint (mEditOpts, sizeof (mEditOpts), L"FS%u:\\%s", (UINT32)VolIdx, RelPath);

  Parent = NULL;
  Status = gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Parent);

  if (EFI_ERROR (Status) || (Parent == NULL)) {
    DcSay (L"Viewer: parent image handle unavailable");
    return EFI_NOT_FOUND;
  }

  // own launch frame through the shell, same reasoning as DcLaunchEditor
  DcSay (L"Viewing in ImageViewer - close its window to come back");

  Status = UiLaunchEx (Parent->DeviceHandle, DC_VIEWER_NAME, mEditOpts);
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (
      mStatus, sizeof (mStatus),
      L"Cannot start %s (%r) - keep it next to DualCommander.efi",
      DC_VIEWER_NAME, Status
      );
    return Status;
  }

  DEBUG ((DEBUG_ERROR, "DC: viewer launch returned %r\n", Status));
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

STATIC
UINTN
DcMarkedCount (
  IN DC_PANE  *P
  )
{
  UINTN  I;
  UINTN  N;

  N = 0;

  for (I = 0; I < P->Count; I++) {
    if (P->E[I].Mark && !DcIsDotDot (&P->E[I])) {
      N++;
    }
  }

  return N;
}

// Operation sources: the marked entries, else the caret entry.
// ".." is never a source.
STATIC
UINTN
DcSources (
  IN  DC_PANE  *P,
  OUT DC_ITEM  *Items,
  IN  UINTN    Max
  )
{
  UINTN  I;
  UINTN  N;

  N = 0;

  if (DcMarkedCount (P) > 0) {
    for (I = 0; (I < P->Count) && (N < Max); I++) {
      if (P->E[I].Mark && !DcIsDotDot (&P->E[I])) {
        StrCpyS (Items[N].Name, DC_NAME_LEN, P->E[I].Name);
        Items[N].IsDir = P->E[I].IsDir;
        N++;
      }
    }
  } else if ((P->Sel < P->Count) && !DcIsDotDot (&P->E[P->Sel])) {
    StrCpyS (Items[0].Name, DC_NAME_LEN, P->E[P->Sel].Name);
    Items[0].IsDir = P->E[P->Sel].IsDir;
    N = 1;
  }

  return N;
}

STATIC
VOID
DcActionEnter (
  IN BOOLEAN  EditText   // TRUE: text files go to TextEditor.efi (Enter, double-click)
  )
{
  DC_PANE   *P;
  DC_ENTRY  *E;
  CHAR16    Next[DC_MAX_PATH];

  P = &mPane[mActive];

  if (P->Sel >= P->Count) {
    return;
  }

  E = &P->E[P->Sel];

  if (E->IsDir) {
    if (DcIsDotDot (E)) {
      DcParent (P->Path);
    } else {
      DcJoin (Next, ARRAY_SIZE (Next), P->Path, E->Name);
      StrCpyS (P->Path, ARRAY_SIZE (P->Path), Next);
    }

    DcReload (P);
  } else {
    DcJoin (mVPath, ARRAY_SIZE (mVPath), P->Path, E->Name);
    StrCpyS (mVName, ARRAY_SIZE (mVName), E->Name);
    mVVol  = P->Vol;
    mVPane = mActive;

    // pictures belong to ImageViewer, text files to TextEditor; the internal
    // text/hex viewer is only the fallback when the sibling cannot load
    if (DcIsImageName (E->Name)) {
      if (!EFI_ERROR (DcLaunchViewer (P->VolIdx, mVPath))) {
        return;
      }
    } else if (EditText && DcIsTextName (E->Name)) {
      if (!EFI_ERROR (DcLaunchEditor (P->VolIdx, mVPath))) {
        return;
      }
    }

    if (!EFI_ERROR (DcViewLoad ())) {
      mVTop = 0;
      mMode = DC_MODE_VIEW;
    }
  }
}

STATIC
VOID
DcActionParent (
  VOID
  )
{
  DC_PANE  *P;
  CHAR16   Came [DC_NAME_LEN];
  UINTN    I;

  P = &mPane[mActive];

  if (P->Path[0] == L'\0') {
    return;
  }

  // Remember where we came from and put the caret back on it.
  {
    INTN  Slash;

    Slash = (INTN)StrLen (P->Path) - 1;

    while ((Slash >= 0) && (P->Path[Slash] != L'\\')) {
      Slash--;
    }

    StrCpyS (Came, ARRAY_SIZE (Came), &P->Path[Slash + 1]);
  }

  DcParent (P->Path);
  DcReload (P);

  for (I = 0; I < P->Count; I++) {
    if (DcNameColl (P->E[I].Name, Came) == 0) {
      P->Sel = I;
      break;
    }
  }

  DcScrollIntoView (P);
}

STATIC
VOID
DcActionCopyMove (
  IN BOOLEAN  Move
  )
{
  DC_PANE    *Src;
  DC_PANE    *Dst;
  DC_ITEM    *Items;
  EFI_STATUS LastErr;
  EFI_STATUS LocalErr;
  UINTN      Count;
  UINTN      I;
  UINTN      Files;
  UINTN      Fails;
  UINTN      Local;
  EFI_STATUS E;
  CHAR16     SFull[DC_MAX_PATH];
  CHAR16     DFull[DC_MAX_PATH];
  CHAR16     Msg[200];

  Src = &mPane[mActive];
  Dst = &mPane[mActive ^ 1];

  Items = AllocatePool (DC_LIST_CHUNK * sizeof (DC_ITEM));

  if (Items == NULL) {
    return;
  }

  Count = DcSources (Src, Items, DC_LIST_CHUNK);

  if (Count == 0) {
    DcSay (L"Nothing selected");
    FreePool (Items);
    return;
  }

  if ((Src->Vol == Dst->Vol) && (StrCmp (Src->Path, Dst->Path) == 0)) {
    DcSay (L"Both panels show the same folder - pick another target");
    FreePool (Items);
    return;
  }

  Files    = 0;
  Fails    = 0;
  LastErr  = EFI_SUCCESS;

  for (I = 0; I < Count; I++) {
    Local     = 0;
    LocalErr  = EFI_SUCCESS;

    DcJoin (SFull, ARRAY_SIZE (SFull), Src->Path, Items[I].Name);
    DcJoin (DFull, ARRAY_SIZE (DFull), Dst->Path, Items[I].Name);

    E = DcCopyTree (Src->Vol, SFull, Dst->Vol, DFull, Items[I].IsDir, 0, &Local, &LocalErr);

    if (EFI_ERROR (E) || EFI_ERROR (LocalErr)) {
      Fails++;
      LastErr = EFI_ERROR (E) ? E : LocalErr;
    } else {
      Files += Local;

      if (Move) {
        // Move = copy (done) + remove the source tree.
        E = Items[I].IsDir
            ? DcDeleteTree (Src->Vol, SFull, 0)
            : DcDeleteFile (Src->Vol, SFull);

        if (EFI_ERROR (E)) {
          Fails++;
          LastErr = E;
        }
      }
    }
  }

  FreePool (Items);

  DcReload (Dst);
  DcReload (Src);

  if (Fails == 0) {
    UnicodeSPrint (
      Msg, sizeof (Msg),
      L"%s %u file(s) -> %s%s",
      Move ? L"Moved" : L"Copied",
      (UINT32)Files,
      mVolLabel[Dst->VolIdx],
      (Dst->Path[0] != L'\0') ? Dst->Path : L""
      );
  } else {
    UnicodeSPrint (
      Msg, sizeof (Msg),
      L"%s finished with errors: %u file(s) ok, %u error(s) (%r)",
      Move ? L"Move" : L"Copy",
      (UINT32)Files, (UINT32)Fails, LastErr
      );
  }

  DcSay (Msg);
}

STATIC
VOID
DcActionDeleteConfirm (
  VOID
  )
{
  DC_PANE  *P;
  DC_ITEM  *Items;
  UINTN    Count;

  P = &mPane[mActive];

  Items = AllocatePool (DC_LIST_CHUNK * sizeof (DC_ITEM));

  if (Items == NULL) {
    return;
  }

  Count = DcSources (P, Items, DC_LIST_CHUNK);
  FreePool (Items);

  if (Count == 0) {
    DcSay (L"Nothing selected");
    return;
  }

  if (Count == 1) {
    UnicodeSPrint (
      mConfirmMsg, sizeof (mConfirmMsg),
      L"Delete '%s' permanently? Directories recursively.",
      (P->Sel < P->Count) ? P->E[P->Sel].Name : L"item"
      );
  } else {
    UnicodeSPrint (
      mConfirmMsg, sizeof (mConfirmMsg),
      L"Delete %u item(s) permanently? Directories recursively.",
      (UINT32)Count
      );
  }

  mMode = DC_MODE_CONFIRM;
}

STATIC
VOID
DcActionDeleteRun (
  VOID
  )
{
  DC_PANE     *P;
  DC_ITEM     *Items;
  UINTN       Count;
  UINTN       I;
  UINTN       Ok;
  UINTN       Fails;
  EFI_STATUS  E;
  CHAR16      Full[DC_MAX_PATH];
  CHAR16      Msg[200];

  P = &mPane[mActive];

  Items = AllocatePool (DC_LIST_CHUNK * sizeof (DC_ITEM));

  if (Items == NULL) {
    return;
  }

  Count = DcSources (P, Items, DC_LIST_CHUNK);
  Ok    = 0;
  Fails = 0;

  for (I = 0; I < Count; I++) {
    DcJoin (Full, ARRAY_SIZE (Full), P->Path, Items[I].Name);

    if (Items[I].IsDir) {
      E = DcDeleteTree (P->Vol, Full, 0);
    } else {
      E = DcDeleteFile (P->Vol, Full);
    }

    if (EFI_ERROR (E)) {
      Fails++;
    } else {
      Ok++;
    }
  }

  FreePool (Items);
  DcReload (P);

  UnicodeSPrint (Msg, sizeof (Msg), L"Deleted %u item(s), %u error(s)", (UINT32)Ok, (UINT32)Fails);
  DcSay (Msg);
}

STATIC
BOOLEAN
DcNameOk (
  IN CONST CHAR16  *Name
  )
{
  UINTN  I;

  if (Name[0] == L'\0') {
    return FALSE;
  }

  for (I = 0; Name[I] != L'\0'; I++) {
    if ((Name[I] == L'\\') || (Name[I] == L'/') || (Name[I] == L':') ||
        (Name[I] == L'*') || (Name[I] == L'?') || (Name[I] == L'"') ||
        (Name[I] == L'<') || (Name[I] == L'>') || (Name[I] == L'|') ||
        (Name[I] < 0x20))
    {
      return FALSE;
    }
  }

  return TRUE;
}

STATIC
VOID
DcPromptBegin (
  IN DC_PROMPT_KIND  Kind
  )
{
  DC_PANE  *P;

  P = &mPane[mActive];

  mPromptKind = Kind;
  mPromptBuf[0] = L'\0';
  mPromptOld[0] = L'\0';

  if (Kind == DC_PROMPT_RENAME) {
    if ((P->Sel >= P->Count) || DcIsDotDot (&P->E[P->Sel])) {
      DcSay (L"Rename: select a file or folder first");
      return;
    }

    StrCpyS (mPromptOld, ARRAY_SIZE (mPromptOld), P->E[P->Sel].Name);
    StrCpyS (mPromptBuf, ARRAY_SIZE (mPromptBuf), P->E[P->Sel].Name);
    StrCpyS (mPromptLabel, ARRAY_SIZE (mPromptLabel), L"Rename to:");
  } else {
    StrCpyS (mPromptLabel, ARRAY_SIZE (mPromptLabel), L"New folder name:");
  }

  mMode = DC_MODE_PROMPT;
}

STATIC
VOID
DcPromptSubmit (
  VOID
  )
{
  DC_PANE     *P;
  EFI_STATUS  Status;
  CHAR16      Full[DC_MAX_PATH];
  CHAR16      Msg[200];

  P     = &mPane[mActive];
  mMode = DC_MODE_LIST;

  if (!DcNameOk (mPromptBuf)) {
    DcSay (L"Invalid name (empty or contains \\ / : * ? \" < > |)");
    return;
  }

  if (mPromptKind == DC_PROMPT_MKDIR) {
    DcJoin (Full, ARRAY_SIZE (Full), P->Path, mPromptBuf);
    Status = DcCreateDir (P->Vol, Full);

    DcReload (P);
    UnicodeSPrint (Msg, sizeof (Msg), L"MkDir %s: %r", mPromptBuf, Status);
    DcSay (Msg);
  } else {
    if (DcNameColl (mPromptOld, mPromptBuf) == 0) {
      DcSay (L"Rename: name unchanged");
      return;
    }

    Status = DcRename (P, mPromptOld, mPromptBuf);

    DcReload (P);
    UnicodeSPrint (Msg, sizeof (Msg), L"Rename %s -> %s: %r", mPromptOld, mPromptBuf, Status);
    DcSay (Msg);
  }
}

STATIC
VOID
DcToggleMarkAll (
  IN DC_PANE  *P
  )
{
  UINTN   I;
  BOOLEAN AnyUnmarked;

  AnyUnmarked = FALSE;

  for (I = 0; I < P->Count; I++) {
    if (!DcIsDotDot (&P->E[I]) && !P->E[I].Mark) {
      AnyUnmarked = TRUE;
      break;
    }
  }

  for (I = 0; I < P->Count; I++) {
    if (!DcIsDotDot (&P->E[I])) {
      P->E[I].Mark = AnyUnmarked;
    }
  }
}

STATIC
BOOLEAN
DcDoAction (
  IN DC_ACTION  Act
  )
{
  DC_PANE   *P;
  DC_ENTRY  *E;

  P = &mPane[mActive];
  E = (P->Sel < P->Count) ? &P->E[P->Sel] : NULL;

  switch (Act) {
    case DC_ACT_RENAME:
      if ((E == NULL) || DcIsDotDot (E)) {
        DcSay (L"Rename: select a file or folder first");
        break;
      }

      DcPromptBegin (DC_PROMPT_RENAME);
      break;

    case DC_ACT_VIEW:
      if ((E == NULL) || E->IsDir) {
        DcSay (L"F3 quick view works on files");
        break;
      }

      DcActionEnter (FALSE);                 // F3 stays in the built-in viewer
      break;

    case DC_ACT_EDIT:
      if ((E == NULL) || E->IsDir) {
        DcSay (L"F4 edit works on files");
        break;
      }

      {
        CHAR16  EditPath[DC_MAX_PATH];

        DcJoin (EditPath, ARRAY_SIZE (EditPath), P->Path, E->Name);
        DcLaunchEditor (P->VolIdx, EditPath);
      }
      break;

    case DC_ACT_COPY:
      DcActionCopyMove (FALSE);
      break;

    case DC_ACT_MOVE:
      DcActionCopyMove (TRUE);
      break;

    case DC_ACT_MKDIR:
      DcPromptBegin (DC_PROMPT_MKDIR);
      break;

    case DC_ACT_DEL:
      DcActionDeleteConfirm ();
      break;

    case DC_ACT_QUIT:
      return TRUE;

    default:
      break;
  }

  return FALSE;
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

STATIC
VOID
DcLayout (
  IN  UINT32     W,
  IN  UINT32     H,
  OUT DC_LAYOUT  *L
  )
{
  INT32  half;

  half = (INT32)W / 2;

  L->Pane[0].X = DC_GAP;
  L->Pane[0].Y = DC_VOL_H + DC_GAP;
  L->Pane[0].W = (UINT32)(half - 3 * DC_GAP / 2);
  L->Pane[0].H = H - DC_VOL_H - DC_FUNC_H - DC_ST_H - DC_GAP * 2 - 4;

  L->Pane[1].X = (INT32)(half + DC_GAP / 2);
  L->Pane[1].Y = L->Pane[0].Y;
  L->Pane[1].W = (UINT32)(W - L->Pane[1].X - DC_GAP);
  L->Pane[1].H = L->Pane[0].H;

  L->Func.X    = 0;
  L->Func.Y    = (INT32)H - DC_ST_H - DC_FUNC_H;
  L->Func.W    = W;
  L->Func.H    = DC_FUNC_H;

  L->Status.X  = 0;
  L->Status.Y  = (INT32)H - DC_ST_H;
  L->Status.W  = W;
  L->Status.H  = DC_ST_H;
}

STATIC
UINTN
DcRows (
  VOID
  )
{
  DC_LAYOUT  L;
  INT32      H;

  DcLayout (mWinW, mWinH, &L);
  H = (INT32)L.Pane[0].H - DC_HDR_H - 8;

  if (H < (INT32)DcRowH ()) {
    return 1;
  }

  return (UINTN)(H / (INT32)DcRowH ());
}

// Volume button i; returns right edge, or 0 when off-strip.
STATIC
INT32
DcVolButton (
  IN  UINTN   I,
  OUT DC_RECT *R
  )
{
  UINTN  J;
  UINTN  W;
  INT32  X;

  if (I >= mVolCount) {
    return 0;
  }

  X = 6;

  for (J = 0; J < I; J++) {
    X += (INT32)(UiTextWidth (&gFontUiSm, mVolLabel[J]) + 22 + 6);
  }

  W = UiTextWidth (&gFontUiSm, mVolLabel[I]) + 22;

  R->X = X;
  R->Y = 4;
  R->W = (UINT32)W;
  R->H = DC_VOL_H - 8;

  return (INT32)(R->X + R->W);
}

STATIC
INT32
DcVolHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  UINTN    I;
  DC_RECT  R;

  if ((Y < 0) || (Y >= DC_VOL_H)) {
    return -1;
  }

  for (I = 0; I < mVolCount; I++) {
    DcVolButton (I, &R);

    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return (INT32)I;
    }
  }

  return -1;
}

// Function button i in absolute client coords; returns right edge.
STATIC
INT32
DcFuncButton (
  IN  DC_ACTION  Act,
  IN  INT32      FuncY,
  OUT DC_RECT    *R
  )
{
  UINTN  W;
  UINTN  I;

  W = 8;

  for (I = 0; I < (UINTN)Act; I++) {
    W += UiTextWidth (&gFontUiSm, mFuncText[I]) + 22;
  }

  R->X = (INT32)W;
  R->Y = FuncY + 2;
  R->W = (UINT32)(UiTextWidth (&gFontUiSm, mFuncText[Act]) + 22);
  R->H = DC_FUNC_H - 4;

  return (INT32)(R->X + R->W);
}

STATIC
INT32
DcFuncHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  INT32     I;
  DC_RECT   R;
  DC_LAYOUT L;

  DcLayout (mWinW, mWinH, &L);

  if ((Y < L.Func.Y) || (Y >= (INT32)(L.Func.Y + DC_FUNC_H))) {
    return -1;
  }

  for (I = 0; I < DC_ACT_COUNT; I++) {
    DcFuncButton ((DC_ACTION)I, L.Func.Y, &R);

    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return I;
    }
  }

  return -1;
}

// Pane index for a client point, or -1; row via Row when inside the list.
STATIC
INT32
DcPaneHit (
  IN  INT32  X,
  IN  INT32  Y,
  OUT INTN   *Row
  )
{
  DC_LAYOUT  L;
  INT32      i;

  DcLayout (mWinW, mWinH, &L);
  *Row = -1;

  for (i = 0; i < 2; i++) {
    if (UiPtInRect (X, Y, L.Pane[i].X, L.Pane[i].Y, L.Pane[i].W, L.Pane[i].H)) {
      if ((UINT32)Y >= (UINT32)(L.Pane[i].Y + DC_HDR_H)) {
        *Row = (INTN)((Y - L.Pane[i].Y - DC_HDR_H - DC_LIST_PAD) / (INT32)DcRowH ()) + (INTN)mPane[i].Top;
      }

      return i;
    }
  }

  return -1;
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

STATIC
VOID
DcQuickJump (
  IN DC_PANE  *P,
  IN CHAR16   Ch
  )
{
  CHAR16   Target;
  CHAR16   First;
  UINTN    I;
  UINTN    Start;

  if (P->Count == 0) {
    return;
  }

  Target = DcUpper (Ch);
  Start  = P->Sel + 1;

  for (I = 0; I < P->Count; I++) {
    UINTN  Idx = (Start + I) % P->Count;

    First = DcUpper (P->E[Idx].Name[0]);

    if (First == Target) {
      P->Sel = Idx;
      DcScrollIntoView (P);
      return;
    }
  }
}

STATIC
VOID
DcMoveSel (
  IN DC_PANE  *P,
  IN INTN     Delta
  )
{
  INTN  S;

  S = (INTN)P->Sel + Delta;

  if (S < 0) {
    S = 0;
  }

  if ((P->Count > 0) && ((UINTN)S >= P->Count)) {
    S = (INTN)P->Count - 1;
  } else if (P->Count == 0) {
    S = 0;
  }

  P->Sel = (UINTN)S;
  DcScrollIntoView (P);
}

STATIC
BOOLEAN
DcKeyList (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  DC_PANE  *P;
  UINTN    Rows;
  CHAR16   Ch;
  BOOLEAN  Ctrl;

  P    = &mPane[mActive];
  Ctrl = (BOOLEAN)((Ev->ShiftState & GOOD_EFI_KS_CTRL) != 0);
  Ch   = (CHAR16)Ev->Char;
  Rows = DcRows ();

  switch (Ev->Scan) {
    case SCAN_UP:
      DcMoveSel (P, -1);
      return FALSE;

    case SCAN_DOWN:
      DcMoveSel (P, 1);
      return FALSE;

    case SCAN_HOME:
      P->Sel = 0;
      DcScrollIntoView (P);
      return FALSE;

    case SCAN_END:
      P->Sel = (P->Count > 0) ? (P->Count - 1) : 0;
      DcScrollIntoView (P);
      return FALSE;

    case SCAN_PAGE_UP:
      if (Ctrl) {
        DcCycleVol (P, -1);
      } else {
        DcMoveSel (P, -(INTN)Rows);
      }

      return FALSE;

    case SCAN_PAGE_DOWN:
      if (Ctrl) {
        DcCycleVol (P, 1);
      } else {
        DcMoveSel (P, (INTN)Rows);
      }

      return FALSE;

    case SCAN_LEFT:
      DcActionParent ();
      return FALSE;

    case SCAN_RIGHT:
      if ((P->Sel < P->Count) && P->E[P->Sel].IsDir) {
        DcActionEnter (FALSE);
      } else {
        mActive ^= 1;
      }

      return FALSE;

    case SCAN_INSERT:
      if ((P->Sel < P->Count) && !DcIsDotDot (&P->E[P->Sel])) {
        P->E[P->Sel].Mark = (BOOLEAN)(!P->E[P->Sel].Mark);
        DcMoveSel (P, 1);
      }

      return FALSE;

    case SCAN_DELETE:
      DcActionDeleteConfirm ();
      return FALSE;

    case SCAN_ESC:
      return TRUE;

    case SCAN_F2:
      return DcDoAction (DC_ACT_RENAME);

    case SCAN_F3:
      DcDoAction (DC_ACT_VIEW);
      return FALSE;

    case SCAN_F4:
      DcDoAction (DC_ACT_EDIT);
      return FALSE;

    case SCAN_F5:
      DcDoAction (DC_ACT_COPY);
      return FALSE;

    case SCAN_F6:
      DcDoAction (DC_ACT_MOVE);
      return FALSE;

    case SCAN_F7:
      DcDoAction (DC_ACT_MKDIR);
      return FALSE;

    case SCAN_F8:
      DcDoAction (DC_ACT_DEL);
      return FALSE;

    case SCAN_F10:
      return TRUE;

    default:
      break;
  }

  if (Ch == L'\t') {
    mActive ^= 1;
    return FALSE;
  }

  if ((Ch == L'\r') || (Ch == L'\n')) {
    DcActionEnter (TRUE);
    return FALSE;
  }

  if ((Ch == CHAR_BACKSPACE) && !Ctrl) {
    DcActionParent ();
    return FALSE;
  }

  //
  // Ctrl+A arrives as SOH (0x01) on any console; the EmulatorPkg Win host
  // never forwards the Ctrl KeyState bit, so trust the control character.
  //
  if (Ch == 1) {                                      // Ctrl+A
    DcToggleMarkAll (P);
    return FALSE;
  }

  if ((Ch >= L' ') && (Ch != 0x7F)) {
    DcQuickJump (P, Ch);
  }

  return FALSE;
}

STATIC
UINTN
DcViewRows (
  VOID
  )
{
  DC_LAYOUT  L;
  INT32      H;
  UINT32     RowH;

  DcLayout (mWinW, mWinH, &L);
  RowH = gFontMono.LineHeight + 2;
  H    = (INT32)L.Pane[mVPane].H - DC_HDR_H - 10;

  if (H < (INT32)RowH) {
    return 1;
  }

  return (UINTN)(H / (INT32)RowH);
}

STATIC
VOID
DcViewScroll (
  IN INTN  Delta
  )
{
  INTN   T;
  INTN   Max;
  UINTN  Total;
  UINTN  Rows;

  Total = DcViewTotalLines ();
  Rows  = DcViewRows ();
  Max   = (Total > Rows) ? (INTN)(Total - Rows) : 0;
  T     = (INTN)mVTop + Delta;

  if (T < 0) {
    T = 0;
  }

  if (T > Max) {
    T = Max;
  }

  mVTop = (UINTN)T;
}

STATIC
BOOLEAN
DcKeyView (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINTN   Rows;
  CHAR16  Ch;

  Rows = DcViewRows ();
  Ch   = (CHAR16)Ev->Char;

  switch (Ev->Scan) {
    case SCAN_ESC:
    case SCAN_F3:
      mMode = DC_MODE_LIST;
      DcViewFree ();
      return FALSE;

    case SCAN_F4:
      mMode = DC_MODE_LIST;
      DcViewFree ();
      DcLaunchEditor (mPane[mVPane].VolIdx, mVPath);
      return FALSE;

    case SCAN_UP:
      DcViewScroll (-1);
      return FALSE;

    case SCAN_DOWN:
      DcViewScroll (1);
      return FALSE;

    case SCAN_PAGE_UP:
      DcViewScroll (-(INTN)Rows);
      return FALSE;

    case SCAN_PAGE_DOWN:
      DcViewScroll ((INTN)Rows);
      return FALSE;

    case SCAN_HOME:
      mVTop = 0;
      return FALSE;

    case SCAN_END:
      DcViewScroll (1000000);
      return FALSE;

    default:
      break;
  }

  if ((Ch == L' ') || (Ch == L'\r')) {
    DcViewScroll ((INTN)Rows);
  } else if (Ch == L'b') {
    DcViewScroll (-(INTN)Rows);
  }

  return FALSE;
}

STATIC
BOOLEAN
DcKeyPrompt (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  CHAR16  Ch;
  UINTN   Len;

  Ch = (CHAR16)Ev->Char;

  if (Ev->Scan == SCAN_ESC) {
    mMode = DC_MODE_LIST;
    DcSay (L"Cancelled");
    return FALSE;
  }

  if ((Ch == L'\r') || (Ch == L'\n')) {
    DcPromptSubmit ();
    return FALSE;
  }

  if (Ch == CHAR_BACKSPACE) {
    Len = StrLen (mPromptBuf);

    if (Len > 0) {
      mPromptBuf[Len - 1] = L'\0';
    }

    return FALSE;
  }

  if (((Ev->ShiftState & GOOD_EFI_KS_CTRL) == 0) && (Ch >= L' ') && (Ch != 0x7F)) {
    if (StrLen (mPromptBuf) < (DC_NAME_LEN - 1)) {
      mPromptBuf[StrLen (mPromptBuf)]     = Ch;
      mPromptBuf[StrLen (mPromptBuf) + 1] = L'\0';
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
DcKeyConfirm (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  CHAR16  Ch;

  Ch = (CHAR16)Ev->Char;

  if (Ev->Scan == SCAN_ESC) {
    mMode = DC_MODE_LIST;
    DcSay (L"Delete cancelled");
    return FALSE;
  }

  if ((Ch == L'\r') || (Ch == L'y') || (Ch == L'Y')) {
    mMode = DC_MODE_LIST;
    DcActionDeleteRun ();
    return FALSE;
  }

  if ((Ch == L'n') || (Ch == L'N')) {
    mMode = DC_MODE_LIST;
    DcSay (L"Delete cancelled");
    return FALSE;
  }

  return FALSE;
}

STATIC
BOOLEAN
DcKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  DEBUG ((DEBUG_ERROR, "DC: key Ch=%x Scan=%x SS=%x mode=%u\n", Ev->Char, Ev->Scan, Ev->ShiftState, (UINT32)mMode));

  switch (mMode) {
    case DC_MODE_VIEW:    return DcKeyView (Ev);
    case DC_MODE_PROMPT:  return DcKeyPrompt (Ev);
    case DC_MODE_CONFIRM: return DcKeyConfirm (Ev);
    case DC_MODE_LIST:
    default:              return DcKeyList (Ev);
  }
}

// ---------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
DcMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  INT32    Hit;
  INTN     Row;
  DC_PANE  *P;

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Hit = DcFuncHit (Ev->X, Ev->Y);

      if (Hit != mHoverFunc) {
        mHoverFunc = Hit;
        UiInvalidateAll (mWin);
      }

      Hit = DcVolHit (Ev->X, Ev->Y);

      if (Hit != mHoverVol) {
        mHoverVol = Hit;
        UiInvalidateAll (mWin);
      }

      if (mDragging && (mMode == DC_MODE_LIST) && ((Ev->Buttons & GOOD_EFI_MB_LEFT) != 0)) {
        Hit = DcPaneHit (Ev->X, Ev->Y, &Row);

        if ((Hit == mDragPane) && (Row >= 0)) {
          UINTN  A;
          UINTN  B;
          UINTN  I;

          P = &mPane[Hit];

          if ((UINTN)Row >= P->Count) {
            Row = (INTN)P->Count - 1;
          }

          if (Row >= 0) {
            A = mDragAnchor;
            B = (UINTN)Row;

            if (B < A) {
              UINTN  T = A;
              A = B;
              B = T;
            }

            for (I = A; I <= B; I++) {
              if (!DcIsDotDot (&P->E[I])) {
                P->E[I].Mark = TRUE;
              }
            }

            P->Sel = (UINTN)Row;
            DcScrollIntoView (P);
            UiInvalidateAll (mWin);
          }
        }
      }

      break;

    case WM_MOUSE_DOWN:
      if (mMode == DC_MODE_VIEW) {
        mMode = DC_MODE_LIST;
        DcViewFree ();
        break;
      }

      if (mMode != DC_MODE_LIST) {
        break;
      }

      Hit = DcVolHit (Ev->X, Ev->Y);

      if (Hit >= 0) {
        DcSetVolume (&mPane[mActive], (UINTN)Hit);
        UiInvalidateAll (mWin);
        break;
      }

      Hit = DcFuncHit (Ev->X, Ev->Y);

      if (Hit >= 0) {
        mPressFunc = Hit;
        UiInvalidateAll (mWin);
        break;
      }

      Hit = DcPaneHit (Ev->X, Ev->Y, &Row);

      if (Hit >= 0) {
        mActive = (UINTN)Hit;
        P       = &mPane[Hit];

        if ((Row >= 0) && ((UINTN)Row < P->Count)) {
          P->Sel = (UINTN)Row;
          DcScrollIntoView (P);
          mDragging   = TRUE;
          mDragPane   = Hit;
          mDragAnchor = (UINTN)Row;
        }

        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_UP:
      if (mPressFunc >= 0) {
        Hit = DcFuncHit (Ev->X, Ev->Y);

        if (Hit == mPressFunc) {
          if (DcDoAction ((DC_ACTION)Hit)) {
            return TRUE;
          }
        }

        mPressFunc = -1;
        UiInvalidateAll (mWin);
      }

      mDragging = FALSE;
      break;

    case WM_MOUSE_DBLCLICK:
      if (mMode == DC_MODE_LIST) {
        Hit = DcPaneHit (Ev->X, Ev->Y, &Row);

        if ((Hit >= 0) && (Row >= 0) && ((UINTN)Row < mPane[Hit].Count)) {
          mActive         = (UINTN)Hit;
          mPane[Hit].Sel  = (UINTN)Row;
          DcActionEnter (TRUE);
          UiInvalidateAll (mWin);
        }
      }

      break;

    case WM_MOUSE_WHEEL:
    {
      INTN   T;
      INTN   Max;
      UINTN  Rows;

      Hit = DcPaneHit (Ev->X, Ev->Y, &Row);

      if (Hit < 0) {
        Hit = (INT32)mActive;
      }

      P    = &mPane[Hit];
      Rows = DcRows ();
      Max  = (P->Count > Rows) ? (INTN)(P->Count - Rows) : 0;
      T    = (INTN)P->Top - (Ev->Wheel * 3);

      if (T < 0) {
        T = 0;
      }

      if (T > Max) {
        T = Max;
      }

      P->Top = (UINTN)T;
      UiInvalidateAll (mWin);
      break;
    }

    case WM_MOUSE_LEAVE:
      if ((mHoverFunc != -1) || (mHoverVol != -1)) {
        mHoverFunc = -1;
        mHoverVol  = -1;
        UiInvalidateAll (mWin);
      }

      break;

    default:
      break;
  }

  return FALSE;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC
VOID
DcPaintVols (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T
  )
{
  UINTN    I;
  DC_RECT  R;

  UiFillRect (Px, W, H, 0, 0, (INT32)W, DC_VOL_H, T->WindowBg);
  UiFillRect (Px, W, H, 0, DC_VOL_H - 1, (INT32)W, 1, T->Divider);

  for (I = 0; I < mVolCount; I++) {
    DcVolButton (I, &R);

    UiFillRound (Px, W, H, R.X, R.Y, R.W, R.H, 4, ((INT32)I == mHoverVol) ? T->ControlBgHover : T->ControlBg, 255);
    UiStrokeRound (
      Px, W, H, R.X, R.Y, R.W, R.H, 4,
      (mPane[mActive].Vol == mVols[I]) ? T->Accent : T->ControlBorder,
      255
      );
    UiTextOutClipped (
      Px, W, H, R.X + 8, R.Y + 3, R.W - 16, mVolLabel[I],
      &gFontUiSm,
      (mPane[mActive].Vol == mVols[I]) ? T->Accent : T->TextPrimary,
      TRUE, R.H - 6
      );
  }
}

//
// Row icons: the same little pixel-art glyphs File Explorer uses - an amber
// folder for directories, a page for files (blue head for .efi images).
//
STATIC
VOID
DcDrawFolderIcon (
  IN OUT UINT32  *Px, UINT32 W, UINT32 H,
  IN INT32       X, IN INT32  Y
  )
{
  UINT32  C = UI_RGB (0xF0, 0xB4, 0x4A);

  UiFillRect (Px, W, H, X + 1, Y + 2, 7, 2, C);
  UiFillRect (Px, W, H, X + 1, Y + 4, 14, 8, C);
  UiFillRect (Px, W, H, X + 2, Y + 6, 12, 5, UI_RGB (0xFF, 0xD2, 0x7A));
}

STATIC
VOID
DcDrawFileIcon (
  IN OUT UINT32  *Px, UINT32 W, UINT32 H,
  IN INT32       X, IN INT32  Y, IN BOOLEAN  IsEfi
  )
{
  CONST UI_THEME  *T   = UiThemeRef ();
  UINT32          Body = IsEfi ? UI_RGB (0x7A, 0xC8, 0xFA)
                               : (T->Dark ? UI_RGB (0xE8, 0xE8, 0xE8) : UI_RGB (0xFC, 0xFC, 0xFC));
  UINT32          Fold = T->Dark ? UI_RGB (0x9A, 0x9A, 0x9A) : UI_RGB (0xC4, 0xC4, 0xC4);
  UINT32          Line = T->Dark ? UI_RGB (0x77, 0x77, 0x77) : UI_RGB (0x8A, 0x8A, 0x8A);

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
BOOLEAN
DcIsEfiName (
  IN CONST CHAR16  *Name
  )
{
  UINTN  Len = StrLen (Name);

  if ((Len < 5) || (Name[Len - 4] != L'.')) {
    return FALSE;
  }

  return (BOOLEAN)(
    (DcUpper (Name[Len - 3]) == L'E') &&
    (DcUpper (Name[Len - 2]) == L'F') &&
    (DcUpper (Name[Len - 1]) == L'I')
    );
}

STATIC
VOID
DcPaintPane (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN CONST DC_LAYOUT  *L,
  IN UINTN          Idx
  )
{
  DC_PANE  *P;
  CONST DC_RECT  *R;
  BOOLEAN  Active;
  CHAR16   Line[DC_NAME_LEN + DC_MAX_PATH + 8];
  CHAR16   Txt[DC_NAME_LEN + 4];
  CHAR16   SizeS[24];
  CHAR16   DateS[32];
  INT32    ListY;
  UINT32   RowH;
  UINTN    Rows;
  UINTN    I;
  UINTN    NameW;
  UINTN    SizeW;
  UINTN    DateW;
  BOOLEAN  ShowDate;
  BOOLEAN  ShowSize;

  P      = &mPane[Idx];
  R      = &L->Pane[Idx];
  Active = (BOOLEAN)(Idx == mActive);

  UiFillRound (Px, W, H, R->X, R->Y, R->W, R->H, 6, T->CardBg, 255);
  UiStrokeRound (
    Px, W, H, R->X, R->Y, R->W, R->H, 6,
    Active ? T->Accent : T->ControlBorder,
    255
    );

  // path header
  if (P->Vol == NULL) {
    StrCpyS (Line, ARRAY_SIZE (Line), L"no volume");
  } else {
    StrCpyS (Line, ARRAY_SIZE (Line), mVolLabel[P->VolIdx]);
    StrCatS (Line, ARRAY_SIZE (Line), L"  ");
    StrCatS (Line, ARRAY_SIZE (Line), (P->Path[0] != L'\0') ? P->Path : L"\\");
  }

  UiTextOutClipped (
    Px, W, H, R->X + 8, R->Y + 3, R->W - 16, Line,
    &gFontUiSm, Active ? T->TextPrimary : T->TextSecondary,
    TRUE, DC_HDR_H - 6
    );
  UiFillRect (Px, W, H, R->X + 2, R->Y + DC_HDR_H, R->W - 4, 1, T->Divider);

  RowH  = DcRowH ();
  ListY = R->Y + DC_HDR_H + DC_LIST_PAD;
  Rows  = DcRows ();

  ShowSize = (R->W >= 280);
  ShowDate = (R->W >= 420);
  SizeW    = ShowSize ? 70 : 0;
  DateW    = ShowDate ? 118 : 0;

  //
  // Leading columns inside a row: 5px mark gutter (the "*"), a 15px icon at
  // +17, then the name at +36, so NameW reserves 38px on the left.
  //
  NameW    = (R->W > (UINT32)(38 + SizeW + DateW)) ? (R->W - 38 - SizeW - DateW) : 40;

  for (I = P->Top; (I < P->Count) && (I < P->Top + Rows); I++) {
    DC_ENTRY  *E  = &P->E[I];
    INT32     y   = ListY + (INT32)((I - P->Top) * RowH);
    UINT32    Fg;

    if ((I == P->Sel) && Active) {
      UiFillRect (Px, W, H, R->X + 2, y, R->W - 4, RowH, T->Accent);
      Fg = T->AccentText;
    } else if (E->Mark && !DcIsDotDot (E)) {
      Fg = T->Accent;
    } else if (DcIsDotDot (E)) {
      Fg = T->TextDisabled;
    } else {
      Fg = T->TextPrimary;
    }

    //
    // Mark gutter, then the folder/page glyph, then the name.  The mark also
    // shows on the active selected row (AccentText on Accent reads fine).
    //
    if (E->Mark && !DcIsDotDot (E)) {
      UiTextOutClipped (Px, W, H, R->X + 5, y + 2, 10, L"*", &gFontUiSm, Fg, TRUE, (INT32)(RowH - 4));
    }

    if (E->IsDir) {
      DcDrawFolderIcon (Px, W, H, R->X + 17, y + (INT32)((RowH - 15) / 2));
    } else {
      DcDrawFileIcon (Px, W, H, R->X + 17, y + (INT32)((RowH - 15) / 2), DcIsEfiName (E->Name));
    }

    StrCpyS (Txt, ARRAY_SIZE (Txt), E->Name);
    UiTextOutClipped (Px, W, H, R->X + 36, y + 2, (INT32)NameW, Txt, &gFontUiSm, Fg, TRUE, (INT32)(RowH - 4));

    if (ShowSize) {
      UINTN  Tw;

      if (DcIsDotDot (E)) {
        SizeS[0] = L'\0';
      } else if (E->IsDir) {
        StrCpyS (SizeS, ARRAY_SIZE (SizeS), L"<DIR>");
      } else {
        DcFmtSize (SizeS, ARRAY_SIZE (SizeS), E->Size);
      }

      Tw = UiTextWidth (&gFontMono, SizeS);

      if (Tw > SizeW) {
        Tw = SizeW;
      }

      UiTextOutClipped (
        Px, W, H,
        R->X + (INT32)(R->W - 12 - SizeW - DateW) + (INT32)(SizeW - Tw),
        y + 2, (INT32)SizeW, SizeS, &gFontMono, Fg, TRUE, (INT32)(RowH - 4)
        );
    }

    if (ShowDate && !DcIsDotDot (E)) {
      DcFmtTime (DateS, &E->Time);
      UiTextOutClipped (
        Px, W, H,
        R->X + (INT32)(R->W - 10 - DateW),
        y + 2, (INT32)DateW, DateS, &gFontMono, Fg, TRUE, (INT32)(RowH - 4)
        );
    }
  }

  //
  // Overlay scrollbar: only when the listing overflows the pane.
  //
  UiScrollBar (
    Px, W, H,
    R->X + (INT32)R->W - 9,
    ListY,
    (INT32)(Rows * RowH),
    (UINT32)P->Top, (UINT32)P->Count, (UINT32)Rows
    );
}

STATIC
VOID
DcPaintFuncBar (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN CONST DC_LAYOUT  *L
  )
{
  INT32      I;
  DC_RECT    R;

  UiFillRect (Px, W, H, 0, L->Func.Y, (INT32)W, DC_FUNC_H, T->WindowBg);
  UiFillRect (Px, W, H, 0, L->Func.Y, (INT32)W, 1, T->Divider);

  for (I = 0; I < DC_ACT_COUNT; I++) {
    DcFuncButton ((DC_ACTION)I, L->Func.Y, &R);

    if ((I == mPressFunc) || (I == mHoverFunc)) {
      UiFillRound (
        Px, W, H, R.X, R.Y, R.W, R.H, 4,
        (I == mPressFunc) ? T->ControlBgPressed : T->ControlBgHover,
        255
        );
    }

    UiTextOutClipped (
      Px, W, H, R.X + 11, R.Y + 5, R.W - 22, mFuncText[I],
      &gFontUiSm, T->TextPrimary, TRUE, R.H - 10
      );
  }
}

STATIC
VOID
DcPaintStatus (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T
  )
{
  UINTN    Marked;
  CHAR16   Right[48];

  Marked = DcMarkedCount (&mPane[mActive]);

  if (Marked > 0) {
    UnicodeSPrint (
      Right, sizeof (Right), L"marked %u / %u",
      (UINT32)Marked, (UINT32)mPane[mActive].Count
      );
  } else {
    UnicodeSPrint (Right, sizeof (Right), L"%u item(s)", (UINT32)mPane[mActive].Count);
  }

  UiStatusBar (Px, W, H, T, mStatus, Right);
}

// Build one viewer text line (tabs expanded) into Out.
STATIC
VOID
DcViewLine (
  OUT CHAR16  *Out,
  IN  UINTN   Cap,
  IN  UINTN   LineIdx
  )
{
  UINTN  Start;
  UINTN  End;
  UINTN  I;
  UINTN  N;
  CHAR16 C;

  Out[0] = L'\0';

  if (!mVIsText || (LineIdx >= mVLineCount)) {
    return;
  }

  Start = mVLineStart[LineIdx];
  End   = (LineIdx + 1 < mVLineCount) ? mVLineStart[LineIdx + 1] : mVTextLen;

  // Drop the trailing line terminator (LF then optional CR).
  if ((End > Start) && (mVText[End - 1] == L'\n')) {
    End--;
  }

  if ((End > Start) && (mVText[End - 1] == L'\r')) {
    End--;
  }

  N = 0;

  for (I = Start; (I < End) && (N < Cap - 8); I++) {
    C = mVText[I];

    if (C == L'\t') {
      do {
        Out[N++] = L' ';
      } while ((N % DC_TABW) != 0);

      continue;
    }

    if ((C < L' ') && (C != 1)) {
      Out[N++] = L'?';
      continue;
    }

    Out[N++] = C;
  }

  Out[N] = L'\0';
}

STATIC
VOID
DcPaintViewer (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN CONST DC_LAYOUT  *L
  )
{
  CONST DC_RECT  *R;
  UINT32   RowH;
  INT32    ListY;
  UINTN    Rows;
  UINTN    Total;
  UINTN    I;
  CHAR16   Title[DC_NAME_LEN + 64];
  CHAR16   Line[512];
  CHAR16   Part[8];

  R     = &L->Pane[mVPane];
  RowH  = gFontMono.LineHeight + 2;
  ListY = R->Y + DC_HDR_H + DC_LIST_PAD;
  Rows  = DcViewRows ();

  UiFillRound (Px, W, H, R->X, R->Y, R->W, R->H, 6, T->CardBg, 255);
  UiStrokeRound (Px, W, H, R->X, R->Y, R->W, R->H, 6, T->Accent, 255);

  if (mVIsText) {
    UnicodeSPrint (Title, sizeof (Title), L"View: %s   (text, Esc/F3 close, F4 edit)", mVName);
  } else {
    UnicodeSPrint (Title, sizeof (Title), L"View: %s   (hex, Esc/F3 close, F4 edit)", mVName);
  }

  UiTextOutClipped (
    Px, W, H, R->X + 8, R->Y + 3, R->W - 16, Title,
    &gFontUiSm, T->Accent, TRUE, DC_HDR_H - 6
    );
  UiFillRect (Px, W, H, R->X + 2, R->Y + DC_HDR_H, R->W - 4, 1, T->Divider);

  Total = DcViewTotalLines ();

  for (I = mVTop; (I < Total) && (I < mVTop + Rows); I++) {
    INT32  y = ListY + (INT32)((I - mVTop) * RowH);

    if (mVIsText) {
      DcViewLine (Line, ARRAY_SIZE (Line), I);
    } else {
      UINTN  Off  = I * 16;
      UINTN  J;
      UINT8  B;

      UnicodeSPrint (Line, sizeof (Line), L"%08X ", (UINT32)Off);

      for (J = 0; J < 16; J++) {
        if (Off + J < mVSize) {
          UnicodeSPrint (Part, sizeof (Part), L"%02X ", mVData[Off + J]);
        } else {
          StrCpyS (Part, ARRAY_SIZE (Part), L"   ");
        }

        StrCatS (Line, ARRAY_SIZE (Line), Part);
      }

      StrCatS (Line, ARRAY_SIZE (Line), L"|");

      for (J = 0; J < 16; J++) {
        B = (Off + J < mVSize) ? mVData[Off + J] : 0;
        Line[StrLen (Line)]     = (CHAR16)((B >= 0x20 && B < 0x7F) ? B : '.');
        Line[StrLen (Line) + 1] = L'\0';
      }

      StrCatS (Line, ARRAY_SIZE (Line), L"|");
    }

    UiTextOutClipped (
      Px, W, H, R->X + 10, y, R->W - 20, Line,
      &gFontMono, T->TextPrimary, TRUE, RowH - 1
      );
  }

  UiScrollBar (
    Px, W, H,
    R->X + (INT32)R->W - 9,
    ListY,
    (INT32)(Rows * RowH),
    (UINT32)mVTop, (UINT32)Total, (UINT32)Rows
    );
}

// One-line dialog bar sitting above the function bar.
STATIC
VOID
DcPaintDialogBar (
  IN UINT32         *Px,
  IN UINT32         W,
  IN UINT32         H,
  IN CONST UI_THEME *T,
  IN CONST DC_LAYOUT  *L
  )
{
  INT32   BarY;
  INT32   BarH;
  CHAR16  Line[256];
  INT32   CaretX;

  BarH = 34;
  BarY = L->Func.Y - BarH - 4;

  UiFillRound (Px, W, H, L->Pane[0].X, BarY, W - 2 * DC_GAP, BarH, 6, T->CardBg, 255);
  UiStrokeRound (Px, W, H, L->Pane[0].X, BarY, W - 2 * DC_GAP, BarH, 6, T->Accent, 255);

  if (mMode == DC_MODE_PROMPT) {
    StrCpyS (Line, ARRAY_SIZE (Line), mPromptLabel);
    StrCatS (Line, ARRAY_SIZE (Line), L" ");
    StrCatS (Line, ARRAY_SIZE (Line), mPromptBuf);

    UiTextOutClipped (
      Px, W, H, L->Pane[0].X + 10, BarY + 8, (INT32)W - 60, Line,
      &gFontUiSm, T->TextPrimary, TRUE, BarH - 16
      );

    if (mBlink) {
      CaretX = L->Pane[0].X + 10 + (INT32)UiTextWidth (&gFontUiSm, Line) + 1;
      UiFillRect (Px, W, H, CaretX, BarY + 7, 1, BarH - 14, T->Accent);
    }
  } else {
    StrCpyS (Line, ARRAY_SIZE (Line), mConfirmMsg);
    StrCatS (Line, ARRAY_SIZE (Line), L"  [Enter/Y = Yes, Esc/N = No]");

    UiTextOutClipped (
      Px, W, H, L->Pane[0].X + 10, BarY + 8, (INT32)W - 40, Line,
      &gFontUiSm, T->TextPrimary, TRUE, BarH - 16
      );
  }
}

STATIC
VOID
DcPaint (
  VOID
  )
{
  UINT32         *Px;
  UINT32         W;
  UINT32         H;
  DC_LAYOUT      L;
  CONST UI_THEME *T;

  if (EFI_ERROR (UiGetBuffer (mWin, &Px, &W, &H))) {
    return;
  }

  if ((mWinW != W) || (mWinH != H)) {
    DcLayout (W, H, &L);
    DEBUG ((DEBUG_ERROR, "DC: client %ux%u funcY=%d\n", W, H, L.Func.Y));
  }

  mWinW = W;
  mWinH = H;
  T     = UiThemeRef ();

  DcLayout (W, H, &L);

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  DcPaintVols (Px, W, H, T);
  DcPaintPane (Px, W, H, T, &L, 0);
  DcPaintPane (Px, W, H, T, &L, 1);
  DcPaintFuncBar (Px, W, H, T, &L);
  DcPaintStatus (Px, W, H, T);

  if (mMode == DC_MODE_VIEW) {
    DcPaintViewer (Px, W, H, T, &L);
  } else if ((mMode == DC_MODE_PROMPT) || (mMode == DC_MODE_CONFIRM)) {
    DcPaintDialogBar (Px, W, H, T, &L);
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
  GOOD_EFI_UI_WINDOW  W;
  GOOD_EFI_UI_EVENT   Ev;
  EFI_STATUS       Status;

  if (EFI_ERROR (UiConnect ())) {
    gST->ConOut->OutputString (gST->ConOut, L"DualCommander needs the GoodEfiShell desktop to be running.\r\n");
    return EFI_UNSUPPORTED;
  }

  ZeroMem (&mPane[0], sizeof (DC_PANE));
  ZeroMem (&mPane[1], sizeof (DC_PANE));

  mPane[0].E = AllocatePool (DC_MAX_ENTRIES * sizeof (DC_ENTRY));
  mPane[1].E = AllocatePool (DC_MAX_ENTRIES * sizeof (DC_ENTRY));

  if ((mPane[0].E == NULL) || (mPane[1].E == NULL)) {
    return EFI_OUT_OF_RESOURCES;
  }

  mWinW = 940;
  mWinH = 580;

  DcEnumVols ();

  if (mVolCount > 0) {
    mPane[0].Vol    = mVols[0];
    mPane[0].VolIdx = 0;
    DcReload (&mPane[0]);

    mPane[1].Vol    = mVols[(mVolCount > 1) ? 1 : 0];
    mPane[1].VolIdx = (mVolCount > 1) ? 1 : 0;
    DcReload (&mPane[1]);

    DcSay (L"Two-pane file manager - Tab switches panes, F10 quits");
  } else {
    DcSay (L"No file system volumes found");
  }

  Status = Ui ()->CreateWindow (
                   Ui (), L"DualCommander", 940, 580,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &W
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mWin = W;
  UiSetTimer (mWin, DC_TIMER_BLINK, DC_BLINK_MS, TRUE);

  while (!mQuit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "DC: UiWait failed %r - exiting\n", Status));
      break;
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        DcPaint ();
        break;

      case WM_TIMER:
        if (mMode == DC_MODE_PROMPT) {
          mBlink = (BOOLEAN)!mBlink;
          DcPaint ();
        }

        break;

      case WM_KEY_DOWN:
        mBlink = TRUE;

        if (DcKey (&Ev)) {
          mQuit = TRUE;
        }

        UiInvalidateAll (mWin);
        break;

      case WM_MOUSE_MOVE:
      case WM_MOUSE_DOWN:
      case WM_MOUSE_UP:
      case WM_MOUSE_WHEEL:
      case WM_MOUSE_LEAVE:
      case WM_MOUSE_DBLCLICK:
        if (Ev.Type != WM_MOUSE_MOVE) {
          DEBUG ((DEBUG_ERROR, "DC: mouse T=%x X=%d Y=%d Wd=%d\n", Ev.Type, Ev.X, Ev.Y, Ev.Wheel));
        }

        if (DcMouse (&Ev)) {
          mQuit = TRUE;
        }

        break;

      case WM_SET_FOCUS:
      case WM_KILL_FOCUS:
        DEBUG ((DEBUG_ERROR, "DC: focus %a\n", (Ev.Type == WM_SET_FOCUS) ? "in" : "out"));
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        DEBUG ((DEBUG_ERROR, "DC: quit on event T=%x\n", Ev.Type));
        mQuit = TRUE;
        break;

      default:
        break;
    }
  }

  DEBUG ((DEBUG_ERROR, "DC: main loop done (quit=%d)\n", (INT32)mQuit));
  UiKillTimer (mWin, DC_TIMER_BLINK);
  Ui ()->DestroyWindow (Ui (), mWin);
  DcViewFree ();
  FreePool (mPane[0].E);
  FreePool (mPane[1].E);
  return EFI_SUCCESS;
}
