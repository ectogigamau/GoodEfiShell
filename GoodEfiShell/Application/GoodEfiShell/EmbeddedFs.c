// ---------------------------------------------------------------------------
// EmbeddedFs.c - a read-only volume in memory.
//
// Applications compiled into GoodEfiShell by an embed build (-Embed, see
// Tools\GenEmbedded.py) show up here as ordinary files in one flat root
// directory. The volume is one handle carrying a vendor device path plus
// EFI_SIMPLE_FILE_SYSTEM_PROTOCOL, which is everything the DXE loader needs:
// FileDevicePath(Vol, "\\Hello.efi") + LoadImage reads the bytes straight
// out of this image's .rdata section.
//
// Every write attempt answers EFI_WRITE_PROTECTED - notably EfiShell.efi's
// attempt to copy Shell.efi to ShellGui.efi - so callers fall back to
// loading the embedded file directly, which is the right thing here anyway:
// a file in memory has no host file for the loader to map twice, so each
// LoadImage gets its own relocated copy with private globals.
// ---------------------------------------------------------------------------

#include <Uefi.h>
#include <Guid/FileInfo.h>
#include <Guid/FileSystemInfo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "EmbeddedFs.h"

// ---------------------------------------------------------------------------
// Manifest (EmbeddedApps.c, generated). Without an embed build the table is
// empty and ShellEmbeddedFsInit never registers anything.
// ---------------------------------------------------------------------------

#ifdef SHELL_EMBED_APPS

extern CONST SHELL_EMBED_FILE  gShellEmbedFiles[];
extern UINTN                   gShellEmbedFileCount;

STATIC CONST SHELL_EMBED_FILE *
EmbFile (
  IN UINTN  Index
  )
{
  return &gShellEmbedFiles[Index];
}

STATIC UINTN
EmbCount (
  VOID
  )
{
  return gShellEmbedFileCount;
}

#else

STATIC CONST SHELL_EMBED_FILE  mEmbNone[] = { { NULL, NULL, 0 } };

STATIC CONST SHELL_EMBED_FILE *
EmbFile (
  IN UINTN  Index
  )
{
  return &mEmbNone[Index];
}

STATIC UINTN
EmbCount (
  VOID
  )
{
  return 0;
}

#endif

// ---------------------------------------------------------------------------
// Volume identity: one vendor hardware device path node, nothing else
// ---------------------------------------------------------------------------

// {9a5d5f6c-2f77-4b13-b18d-5c1a63f7c0de}
#define GES_EMBEDDED_DP_GUID                                                \
  { 0x9a5d5f6c, 0x2f77, 0x4b13,                                              \
    { 0xb1, 0x8d, 0x5c, 0x1a, 0x63, 0xf7, 0xc0, 0xde } }

typedef struct {
  VENDOR_DEVICE_PATH       Vendor;
  EFI_DEVICE_PATH_PROTOCOL End;
} EMBEDDED_VOL_DEVICE_PATH;

STATIC EMBEDDED_VOL_DEVICE_PATH  mVolDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP,
      { (UINT8)sizeof (VENDOR_DEVICE_PATH), 0 } },
    GES_EMBEDDED_DP_GUID
  },
  {
    END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { (UINT8)END_DEVICE_PATH_LENGTH, 0 }
  }
};

#define EMBED_VOLUME_LABEL  L"Embedded"

// stamps for the fake directory entries; any fixed date will do
// (EFI_TIME order: Year, Month, Day, Hour, Minute, Second, ...)
STATIC CONST EFI_TIME  mStamp = { 2026, 11, 25, 12, 0, 0, 0, 0, 0, 0 };

STATIC EFI_HANDLE  mVolHandle;

// ---------------------------------------------------------------------------
// File handles
// ---------------------------------------------------------------------------

typedef struct {
  EFI_FILE_PROTOCOL  Io;       // must stay first
  BOOLEAN            IsDir;
  UINTN              FileIdx;  // file: index into the manifest;
                               // dir: next entry to hand out
  UINT64             Pos;      // file: read position
} EMBED_HANDLE;

//
// The EmbedFile* implementations are defined further down this file; declare
// them here so the protocol template below can point at them.
//
EFI_STATUS
EFIAPI
EmbedFileOpen (
  IN  EFI_FILE_PROTOCOL  *This,
  OUT EFI_FILE_PROTOCOL  **NewHandle,
  IN  CHAR16             *FileName,
  IN  UINT64             OpenMode,
  IN  UINT64             Attributes
  );

EFI_STATUS
EFIAPI
EmbedFileClose (
  IN EFI_FILE_PROTOCOL  *This
  );

EFI_STATUS
EFIAPI
EmbedFileDelete (
  IN EFI_FILE_PROTOCOL  *This
  );

EFI_STATUS
EFIAPI
EmbedFileRead (
  IN     EFI_FILE_PROTOCOL  *This,
  IN OUT UINTN              *BufferSize,
  OUT    VOID               *Buffer
  );

EFI_STATUS
EFIAPI
EmbedFileWrite (
  IN    EFI_FILE_PROTOCOL  *This,
  IN OUT UINTN             *BufferSize,
  IN    CONST VOID         *Buffer
  );

EFI_STATUS
EFIAPI
EmbedFileGetPosition (
  IN  EFI_FILE_PROTOCOL  *This,
  OUT UINT64             *Position
  );

EFI_STATUS
EFIAPI
EmbedFileSetPosition (
  IN EFI_FILE_PROTOCOL  *This,
  IN UINT64             Position
  );

EFI_STATUS
EFIAPI
EmbedFileGetInfo (
  IN     EFI_FILE_PROTOCOL  *This,
  IN     EFI_GUID           *InfoType,
  IN OUT UINTN              *BufferSize,
  OUT    VOID               *Buffer
  );

EFI_STATUS
EFIAPI
EmbedFileSetInfo (
  IN EFI_FILE_PROTOCOL  *This,
  IN EFI_GUID           *InfoType,
  IN UINTN              BufferSize,
  IN CONST VOID         *Buffer
  );

EFI_STATUS
EFIAPI
EmbedFileFlush (
  IN EFI_FILE_PROTOCOL  *This
  );

//
// Every handle on this volume is filled from this template. It is what keeps
// the file implementation (and through it the whole embedded manifest)
// reachable: an untouched protocol struct would let the linker drop every
// EmbedFile* function and every payload byte behind them.
//
STATIC CONST EFI_FILE_PROTOCOL  mFileIo = {
  EFI_FILE_PROTOCOL_REVISION,
  EmbedFileOpen,
  EmbedFileClose,
  EmbedFileDelete,
  EmbedFileRead,
  EmbedFileWrite,
  EmbedFileGetPosition,
  EmbedFileSetPosition,
  EmbedFileGetInfo,
  EmbedFileSetInfo,
  EmbedFileFlush,
  NULL,                    // OpenEx/ReadEx/WriteEx/FlushEx: not offered here
  NULL,
  NULL,
  NULL
};

STATIC
EFI_STATUS
AllocFileHandle (
  IN  BOOLEAN            IsDir,
  IN  UINTN              FileIdx,
  OUT EFI_FILE_PROTOCOL  **Out
  )
{
  EMBED_HANDLE  *H;

  H = AllocateZeroPool (sizeof (*H));
  if (H == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  H->Io      = mFileIo;
  H->IsDir   = IsDir;
  H->FileIdx = FileIdx;
  *Out       = &H->Io;
  return EFI_SUCCESS;
}

STATIC
INTN
CiEqHelper (
  IN CONST CHAR16  *A,
  IN CONST CHAR16  *B
  )
{
  CHAR16  a;
  CHAR16  b;

  for ( ; ; ) {
    a = *A++;
    b = *B++;
    if ((a >= L'a') && (a <= L'z')) {
      a = (CHAR16)(a - (L'a' - L'A'));
    }

    if ((b >= L'a') && (b <= L'z')) {
      b = (CHAR16)(b - (L'a' - L'A'));
    }

    if (a != b) {
      return (a < b) ? -1 : 1;
    }

    if (a == L'\0') {
      return 0;
    }
  }
}

//
// Find a manifest entry by root-directory name. Leading "\" and "/" are
// skipped (callers pass both forms); anything with a separator inside does
// not exist here - the volume is flat.
//
STATIC
EFI_STATUS
FindEntry (
  IN  CONST CHAR16  *Name,
  OUT UINTN         *Index
  )
{
  UINTN  I;

  while ((Name[0] == L'\\') || (Name[0] == L'/')) {
    Name++;
  }

  if (Name[0] == L'\0') {
    return EFI_NOT_FOUND;
  }

  for (I = 0; Name[I] != L'\0'; I++) {
    if ((Name[I] == L'\\') || (Name[I] == L'/')) {
      return EFI_NOT_FOUND;                  // flat volume: no sub paths
    }
  }

  for (I = 0; I < EmbCount (); I++) {
    if (CiEqHelper (EmbFile (I)->Name, Name) == 0) {
      *Index = I;
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

// ---------------------------------------------------------------------------
// EFI_FILE_PROTOCOL
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
EmbedFileOpen (
  IN  EFI_FILE_PROTOCOL  *This,
  OUT EFI_FILE_PROTOCOL  **NewHandle,
  IN  CHAR16             *FileName,
  IN  UINT64             OpenMode,
  IN  UINT64             Attributes
  )
{
  EMBED_HANDLE  *H = (EMBED_HANDLE *)This;
  UINTN         Idx;
  EFI_STATUS    Status;

  if ((This == NULL) || (NewHandle == NULL) || (FileName == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (!H->IsDir) {
    return EFI_VOLUME_CORRUPTED;             // nothing below a file
  }

  //
  // ".", "..", "" and "\" all name this flat volume's root; callers such as
  // DualCommander open the root through Open(".") before reading it.
  //
  {
    CONST CHAR16  *RootRef = FileName;

    while ((RootRef[0] == L'\\') || (RootRef[0] == L'/')) {
      RootRef++;
    }

    if ((RootRef[0] == L'\0') ||
        ((RootRef[0] == L'.') &&
         ((RootRef[1] == L'\0') ||
          ((RootRef[1] == L'.') && (RootRef[2] == L'\0')))))
    {
      if ((OpenMode & (EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE)) != 0) {
        return EFI_WRITE_PROTECTED;
      }

      return AllocFileHandle (TRUE, 0, NewHandle);
    }
  }

  Status = FindEntry (FileName, &Idx);
  if (EFI_ERROR (Status)) {
    return Status;                           // create-new lands here too
  }

  if ((OpenMode & (EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE)) != 0) {
    return EFI_WRITE_PROTECTED;
  }

  return AllocFileHandle (FALSE, Idx, NewHandle);
}

EFI_STATUS
EFIAPI
EmbedFileClose (
  IN EFI_FILE_PROTOCOL  *This
  )
{
  if (This != NULL) {
    FreePool (This);
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
EmbedFileDelete (
  IN EFI_FILE_PROTOCOL  *This
  )
{
  return EFI_WRITE_PROTECTED;
}

//
// Fill one EFI_FILE_INFO for manifest entry Index.
//
STATIC
EFI_STATUS
FillFileInfo (
  IN     UINTN         Index,
  IN OUT UINTN         *BufferSize,
  OUT    VOID          *Buffer
  )
{
  EFI_FILE_INFO   *Info;
  CONST CHAR16    *Name;
  UINTN           Needed;
  UINT64          FileSize;
  UINT32          Attribute;

  Name      = EmbFile (Index)->Name;
  FileSize  = EmbFile (Index)->Size;
  Attribute = EFI_FILE_ARCHIVE;

  Needed = SIZE_OF_EFI_FILE_INFO + (StrLen (Name) + 1) * sizeof (CHAR16);
  if (*BufferSize < Needed) {
    *BufferSize = Needed;
    return EFI_BUFFER_TOO_SMALL;
  }

  Info = Buffer;
  ZeroMem (Info, Needed);
  Info->Size            = Needed;
  Info->FileSize        = FileSize;
  Info->PhysicalSize    = FileSize;
  Info->Attribute       = Attribute;
  Info->CreateTime      = mStamp;
  Info->LastAccessTime  = mStamp;
  Info->ModificationTime = mStamp;
  StrCpyS (
    Info->FileName,
    (*BufferSize - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16),
    Name
    );

  *BufferSize = Needed;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
EmbedFileRead (
  IN     EFI_FILE_PROTOCOL  *This,
  IN OUT UINTN              *BufferSize,
  OUT    VOID               *Buffer
  )
{
  EMBED_HANDLE           *H = (EMBED_HANDLE *)This;
  CONST SHELL_EMBED_FILE *f;
  EFI_STATUS             Status;
  UINTN                  Len;
  UINT64                 Rem;

  if ((This == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((*BufferSize > 0) && (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (H->IsDir) {
    if (H->FileIdx >= EmbCount ()) {
      *BufferSize = 0;                       // end of directory
      return EFI_SUCCESS;
    }

    Status = FillFileInfo (H->FileIdx, BufferSize, Buffer);
    if (!EFI_ERROR (Status)) {
      H->FileIdx++;
    }

    return Status;
  }

  f = EmbFile (H->FileIdx);
  if (H->Pos >= f->Size) {
    *BufferSize = 0;                         // end of file
    return EFI_SUCCESS;
  }

  Rem = f->Size - H->Pos;
  Len = (UINTN)((Rem < (UINT64)*BufferSize) ? Rem : (UINT64)*BufferSize);
  CopyMem (Buffer, (CONST UINT8 *)f->Data + (UINTN)H->Pos, Len);
  H->Pos += Len;
  *BufferSize = Len;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
EmbedFileWrite (
  IN    EFI_FILE_PROTOCOL  *This,
  IN OUT UINTN             *BufferSize,
  IN    CONST VOID         *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

EFI_STATUS
EFIAPI
EmbedFileGetPosition (
  IN  EFI_FILE_PROTOCOL  *This,
  OUT UINT64             *Position
  )
{
  EMBED_HANDLE  *H = (EMBED_HANDLE *)This;

  if ((This == NULL) || (Position == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *Position = H->IsDir ? (UINT64)H->FileIdx : H->Pos;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
EmbedFileSetPosition (
  IN EFI_FILE_PROTOCOL  *This,
  IN UINT64             Position
  )
{
  EMBED_HANDLE           *H = (EMBED_HANDLE *)This;
  CONST SHELL_EMBED_FILE *f;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (H->IsDir) {
    // rewind or stay at the current entry token
    if ((Position == 0) || (Position == (UINT64)H->FileIdx)) {
      H->FileIdx = (UINTN)Position;
      return EFI_SUCCESS;
    }

    return EFI_UNSUPPORTED;
  }

  f = EmbFile (H->FileIdx);
  if (Position > f->Size) {
    return EFI_VOLUME_CORRUPTED;
  }

  H->Pos = Position;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
EmbedFileGetInfo (
  IN     EFI_FILE_PROTOCOL  *This,
  IN     EFI_GUID           *InfoType,
  IN OUT UINTN              *BufferSize,
  OUT    VOID               *Buffer
  )
{
  EMBED_HANDLE              *H = (EMBED_HANDLE *)This;
  EFI_FILE_INFO             *Info;
  EFI_FILE_SYSTEM_INFO      *FsInfo;
  CONST CHAR16              *Name;
  UINTN                     Needed;
  UINTN                     I;
  UINT64                    Total;

  if ((This == NULL) || (InfoType == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (CompareGuid (InfoType, &gEfiFileInfoGuid)) {
    if (H->IsDir) {
      Name   = L"\\";
      Needed = SIZE_OF_EFI_FILE_INFO + (StrLen (Name) + 1) * sizeof (CHAR16);
      if (*BufferSize < Needed) {
        *BufferSize = Needed;
        return EFI_BUFFER_TOO_SMALL;
      }

      Info = Buffer;
      ZeroMem (Info, Needed);
      Info->Size      = Needed;
      Info->Attribute = EFI_FILE_DIRECTORY;
      Info->CreateTime       = mStamp;
      Info->LastAccessTime   = mStamp;
      Info->ModificationTime = mStamp;
      StrCpyS (Info->FileName,
               (*BufferSize - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16),
               Name);
      *BufferSize = Needed;
      return EFI_SUCCESS;
    }

    return FillFileInfo (H->FileIdx, BufferSize, Buffer);
  }

  if (H->IsDir && CompareGuid (InfoType, &gEfiFileSystemInfoGuid)) {
    Needed = SIZE_OF_EFI_FILE_SYSTEM_INFO +
             (StrLen (EMBED_VOLUME_LABEL) + 1) * sizeof (CHAR16);
    if (*BufferSize < Needed) {
      *BufferSize = Needed;
      return EFI_BUFFER_TOO_SMALL;
    }

    Total = 0;
    for (I = 0; I < EmbCount (); I++) {
      Total += EmbFile (I)->Size;
    }

    FsInfo = Buffer;
    ZeroMem (FsInfo, Needed);
    FsInfo->Size       = Needed;
    FsInfo->ReadOnly   = TRUE;
    FsInfo->VolumeSize = Total;
    FsInfo->FreeSpace  = 0;
    FsInfo->BlockSize  = 512;
    StrCpyS (FsInfo->VolumeLabel,
             (*BufferSize - SIZE_OF_EFI_FILE_SYSTEM_INFO) / sizeof (CHAR16),
             EMBED_VOLUME_LABEL);
    *BufferSize = Needed;
    return EFI_SUCCESS;
  }

  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
EmbedFileSetInfo (
  IN EFI_FILE_PROTOCOL  *This,
  IN EFI_GUID           *InfoType,
  IN UINTN              BufferSize,
  IN CONST VOID         *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

EFI_STATUS
EFIAPI
EmbedFileFlush (
  IN EFI_FILE_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;                        // nothing to flush
}

// ---------------------------------------------------------------------------
// EFI_SIMPLE_FILE_SYSTEM_PROTOCOL
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
EmbedOpenVolume (
  IN  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *This,
  OUT EFI_FILE_PROTOCOL                **Root
  )
{
  if (This == NULL) {
    return EFI_DEVICE_ERROR;
  }

  return AllocFileHandle (TRUE, 0, Root);
}

STATIC EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  mFs = {
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION,
  EmbedOpenVolume
};

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

EFI_STATUS
ShellEmbeddedFsInit (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mVolHandle != NULL) {
    return EFI_SUCCESS;                      // already there
  }

  if (EmbCount () == 0) {
    return EFI_UNSUPPORTED;                  // not an embed build
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mVolHandle,
                  &gEfiDevicePathProtocolGuid, &mVolDevicePath,
                  &gEfiSimpleFileSystemProtocolGuid, &mFs,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    mVolHandle = NULL;
  }

  DEBUG ((
    DEBUG_ERROR,
    "GES: embedded volume install=%r files=%u\n",
    Status,
    (UINT32)EmbCount ()
    ));

  return Status;
}

VOID
ShellEmbeddedFsShutdown (
  VOID
  )
{
  if (mVolHandle != NULL) {
    gBS->UninstallMultipleProtocolInterfaces (
           mVolHandle,
           &gEfiDevicePathProtocolGuid, &mVolDevicePath,
           &gEfiSimpleFileSystemProtocolGuid, &mFs,
           NULL
           );
    mVolHandle = NULL;
  }
}

EFI_HANDLE
ShellEmbeddedVolume (
  VOID
  )
{
  return mVolHandle;
}

UINTN
ShellEmbeddedCount (
  VOID
  )
{
  return EmbCount ();
}
