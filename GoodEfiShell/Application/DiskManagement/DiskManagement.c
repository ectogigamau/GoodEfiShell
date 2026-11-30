/** @file
  Disk Management - GoodEfiShell application showing every block device the
  firmware sees: whole disks with their GPT/MBR layout (read straight from
  the media: the GPT header at LBA 1 with CRC check, or the legacy MBR at
  LBA 0), the file systems mounted on the partitions (type, label, capacity
  and free space via EFI_FILE_SYSTEM_INFO) and standalone file systems that
  have no block device behind them, like the emulator's host-directory
  shares.

  The centerpiece is the disk layout bar: every partition drawn as a colour
  block at its real LBA position, unallocated gaps shown in grey, with a
  legend and hover tooltips - the way Disk Management or GParted draw the
  layout of a disk.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>
#include <Protocol/DiskInfo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <Guid/FileSystemInfo.h>
#include <Uefi/UefiGpt.h>
#include <UiLib.h>
#include <Generated/GoodEfiAssets.h>

// The left rail width is a proportion of the client width; see DmListW().
#define TOP_H       56
#define ITEM_H      64
#define HDR_H       30
#define BTN_W       112
#define BTN_H       30
#define ROW_H       44
#define INFO_H      28

#define MAX_DISKS   8
#define MAX_PARTS   20
#define MAX_VOLS    12
#define MAX_HANDLES 96

//
// Partition colour palette (index == PART_INFO.Color).
//
#define CL_SYSTEM     0   // ESP / firmware
#define CL_DATA       1   // basic data
#define CL_RESERVED   2   // MSR / recovery
#define CL_LINUX      3   // linux filesystems
#define CL_SWAP       4   // swap
#define CL_OTHER      5   // anything unknown
#define CL_FREE       6   // unallocated

typedef struct {
  BOOLEAN     HasFs;
  EFI_HANDLE  FsHandle;
  UINT32      FsBlockSize;
  CHAR16      Alias[10];        // FS alias of the mounted volume ("" if none)
  CHAR16      BlkAlias[10];     // BLK alias of the partition block device
  CHAR16      Label[72];
  CHAR16      FsType[24];
  UINT64      TotalBytes;
  UINT64      FreeBytes;
} VOL_INFO;

typedef struct {
  BOOLEAN     IsGap;
  UINT32      Number;           // 1-based partition table index (0 for gaps)
  UINT64      StartLba;
  UINT64      Blocks;
  CHAR16      Name[80];
  CHAR16      TypeDesc[56];
  UINT32      Color;            // palette index
  VOL_INFO    Vol;
} PART_INFO;

typedef struct {
  EFI_HANDLE  Handle;
  UINT32      MediaId;
  CHAR16      Alias[10];
  UINT32      BlockSize;
  UINT64      LbaCount;
  BOOLEAN     ReadOnly;
  BOOLEAN     Removable;
  BOOLEAN     GptValid;
  CHAR16      Style[16];        // GPT / MBR / Raw / "GPT (damaged)"
  CHAR16      Iface[28];
  CHAR16      GuidText[48];
  CHAR16      PathText[260];
  UINT64      UsableFirst;
  UINT64      UsableLast;       // inclusive, valid when a table was parsed
  BOOLEAN     TableSeen;
  PART_INFO   Parts[MAX_PARTS];
  UINTN       PartCount;
} DISK_INFO;

typedef struct {
  EFI_HANDLE  Handle;
  CHAR16      Alias[10];
  CHAR16      PathText[260];
  VOL_INFO    Vol;
} FS_INFO;

STATIC DISK_INFO  mDisks[MAX_DISKS];
STATIC UINTN      mDiskCount;
STATIC FS_INFO    mVols[MAX_VOLS];
STATIC UINTN      mVolCount;

STATIC INT32      mSel          = 0;
STATIC INT32      mHoverRow     = -1;
STATIC BOOLEAN    mHoverRefresh = FALSE;
STATIC INT32      mHoverSeg     = -1;
STATIC INT32      mMouseX       = -1;
STATIC INT32      mMouseY       = -1;
STATIC INT32      mScrollL      = 0;
STATIC INT32      mScrollR      = 0;
STATIC INT32      mMaxScrollL   = 0;
STATIC INT32      mMaxScrollR   = 0;

//
// Keyboard focus area: the Tab key moves the arrow-key destination between
// the disk/volume list and the detail pane. F5 rescans; F10 exits.
//
#define FOCUS_LIST  0
#define FOCUS_PANE  1

STATIC INT32      mFocus        = FOCUS_LIST;

//
// Layout bar geometry of the last paint, for hover hit-testing.
//
STATIC BOOLEAN  mBarValid;
STATIC INT32    mBarX;
STATIC INT32    mBarY;
STATIC INT32    mBarW;
STATIC INT32    mBarH;
STATIC UINTN    mBarSegCount;
STATIC INT32    mBarSegX[MAX_PARTS];
STATIC INT32    mBarSegW[MAX_PARTS];

STATIC CONST UINT32  mPartPal[] = {
  UI_RGB ( 86, 156, 255),   // CL_SYSTEM
  UI_RGB ( 78, 199, 140),   // CL_DATA
  UI_RGB (168, 130, 235),   // CL_RESERVED
  UI_RGB (240, 166,  90),   // CL_LINUX
  UI_RGB (120, 200, 215),   // CL_SWAP
  UI_RGB (150, 158, 172),   // CL_OTHER
  UI_RGB ( 62,  68,  82)    // CL_FREE (dark; a lighter tone in light theme)
};

//
// Well-known GPT partition type GUIDs with a friendly name and colour.
//
typedef struct {
  EFI_GUID      Guid;
  CONST CHAR16  *Name;
  UINT32        Color;
} GPT_TYPE;

STATIC CONST GPT_TYPE  mGptTypes[] = {
  { { 0xC12A7328, 0xF81F, 0x11D2, { 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B } },
    L"EFI system partition",     CL_SYSTEM   },
  { { 0xEBD0A0A2, 0xB9E5, 0x4433, { 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 } },
    L"Basic data partition",     CL_DATA     },
  { { 0xE3C9E316, 0x0B5C, 0x4DB8, { 0xB8, 0x17, 0x83, 0x98, 0x83, 0x64, 0xD4, 0xFB } },
    L"Microsoft reserved",       CL_RESERVED },
  { { 0xDE94BBA4, 0x06D1, 0x4D40, { 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC } },
    L"Windows recovery",         CL_RESERVED },
  { { 0x0FC63DAF, 0x8483, 0x4772, { 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 } },
    L"Linux filesystem",         CL_LINUX    },
  { { 0x0657FD6D, 0xA4AB, 0x43C4, { 0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F } },
    L"Linux swap",               CL_SWAP     },
  { { 0x21686148, 0x6449, 0x6E6F, { 0x74, 0x4E, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49 } },
    L"BIOS boot partition",      CL_LINUX    },
  { { 0xBC13C2FF, 0x59E6, 0x4262, { 0xA3, 0x97, 0xB3, 0x27, 0xB2, 0x0E, 0x4F, 0xAE } },
    L"Linux extended boot",      CL_LINUX    },
  { { 0x024DEE41, 0x33E7, 0x11D3, { 0x9D, 0x69, 0x00, 0x08, 0xC7, 0x67, 0x29, 0x9A } },
    L"MBR signature partition",  CL_OTHER    }
};

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

STATIC
UINT16
Le16 (
  IN CONST UINT8  *B
  )
{
  return (UINT16)(B[0] | (B[1] << 8));
}

STATIC
UINT32
Le32 (
  IN CONST UINT8  *B
  )
{
  return (UINT32)B[0] | ((UINT32)B[1] << 8) | ((UINT32)B[2] << 16) | ((UINT32)B[3] << 24);
}

///
/// Readable black/white for text drawn on a saturated colour block.
///
STATIC
UINT32
TextColorOn (
  IN UINT32  Bg
  )
{
  UINT32  Lum;

  Lum = (UI_R (Bg) * 299 + UI_G (Bg) * 587 + UI_B (Bg) * 114) / 1000;
  return (Lum > 150) ? UI_RGB (16, 16, 20) : UI_RGB (255, 255, 255);
}

STATIC
INT32
ClampI (
  IN INT32  V,
  IN INT32  Lo,
  IN INT32  Hi
  )
{
  if (V < Lo) {
    return Lo;
  }

  if (V > Hi) {
    return Hi;
  }

  return V;
}

///
/// UiSizeText into a bounded buffer.
///
STATIC
VOID
SizeStr (
  OUT CHAR16  *Buf,
  IN  UINTN   BufChars,
  IN  UINT64  Bytes
  )
{
  CHAR16  Tmp[32];

  UiSizeText (Tmp, Bytes);
  StrCpyS (Buf, BufChars, Tmp);
}

STATIC
UINTN
TotalListRows (
  VOID
  )
{
  return mDiskCount + ((mVolCount > 0) ? (mVolCount + 1) : 0);
}

// ---------------------------------------------------------------------------
// Block reads (DiskIo when present, BlockIo as fallback)
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
DiskReadBytes (
  IN  EFI_HANDLE  Handle,
  IN  UINT64      Offset,
  IN  UINTN       Size,
  OUT VOID        *Buffer
  )
{
  EFI_STATUS             Status;
  EFI_DISK_IO_PROTOCOL   *DiskIo;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;

  BlockIo = NULL;
  gBS->HandleProtocol (Handle, &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);

  DiskIo = NULL;
  Status = gBS->HandleProtocol (Handle, &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);
  if (!EFI_ERROR (Status) && (DiskIo != NULL) && (BlockIo != NULL)) {
    return DiskIo->ReadDisk (
                     DiskIo,
                     BlockIo->Media->MediaId,
                     Offset,
                     Size,
                     Buffer
                     );
  }

  if (BlockIo == NULL) {
    return EFI_UNSUPPORTED;
  }

  if (((Offset % BlockIo->Media->BlockSize) != 0) ||
      ((Size % BlockIo->Media->BlockSize) != 0))
  {
    return EFI_UNSUPPORTED;
  }

  return BlockIo->ReadBlocks (
                    BlockIo,
                    BlockIo->Media->MediaId,
                    DivU64x32 (Offset, BlockIo->Media->BlockSize),
                    Size,
                    Buffer
                    );
}

// ---------------------------------------------------------------------------
// File system detection from the boot sector
// ---------------------------------------------------------------------------

STATIC
VOID
DetectFs (
  IN  EFI_HANDLE  Handle,
  OUT CHAR16      *Out,
  IN  UINTN       OutLen
  )
{
  UINT8   Sec[512];
  UINT8   Sb[128];
  UINT8   Iso[6];
  UINT32  TotalClusters;
  UINT32  SecPerClus;
  UINT32  RootDirEntries;
  UINT32  NumFats;
  UINT32  RootSec;
  UINT32  FatSize;
  UINT32  RsvdSec;
  UINT32  TotSec;
  UINT32  Incompat;
  BOOLEAN Journal;

  StrCpyS (Out, OutLen, L"Unknown");

  if (EFI_ERROR (DiskReadBytes (Handle, 0, sizeof (Sec), Sec))) {
    return;
  }

  if (CompareMem (Sec + 3, "EXFAT   ", 8) == 0) {
    StrCpyS (Out, OutLen, L"exFAT");
    return;
  }

  if (CompareMem (Sec + 3, "NTFS    ", 8) == 0) {
    StrCpyS (Out, OutLen, L"NTFS");
    return;
  }

  if (CompareMem (Sec + 54, "FAT     ", 6) == 0) {
    if (CompareMem (Sec + 82, "FAT32   ", 8) == 0) {
      StrCpyS (Out, OutLen, L"FAT32");
      return;
    }

    //
    // FAT12 / FAT16: count the data clusters like the FAT driver does.
    //
    SecPerClus     = Sec[13];
    RsvdSec        = Le16 (Sec + 14);
    RootDirEntries = Le16 (Sec + 17);
    NumFats        = Sec[16];
    TotSec         = Le16 (Sec + 19);
    if (TotSec == 0) {
      TotSec = Le32 (Sec + 32);
    }

    if (NumFats == 0) {
      NumFats = 2;
    }

    FatSize = Le16 (Sec + 22);
    if (FatSize == 0) {
      FatSize = Le32 (Sec + 36);
    }

    if ((SecPerClus != 0) && (FatSize != 0)) {
      RootSec       = ((RootDirEntries * 32) + 511) / 512;
      TotalClusters = (TotSec - RsvdSec - (FatSize * NumFats) - RootSec) / SecPerClus;

      if (TotalClusters < 4085) {
        StrCpyS (Out, OutLen, L"FAT12");
      } else {
        StrCpyS (Out, OutLen, L"FAT16");
      }
    } else {
      StrCpyS (Out, OutLen, L"FAT");
    }

    return;
  }

  //
  // ext2/3/4 superblock at byte offset 1024: s_magic @ +56, s_feature_compat
  // @ +92, s_feature_incompat @ +96.
  //
  if (!EFI_ERROR (DiskReadBytes (Handle, 1024, sizeof (Sb), Sb)) &&
      (Le16 (Sb + 56) == 0xEF53))
  {
    Incompat = Le32 (Sb + 96);
    Journal  = (Le32 (Sb + 92) & 0x0004) != 0;

    if ((Incompat & 0x0060) != 0) {   // EXTENTS | 64BIT
      StrCpyS (Out, OutLen, L"ext4");
    } else if (Journal) {
      StrCpyS (Out, OutLen, L"ext3");
    } else {
      StrCpyS (Out, OutLen, L"ext2");
    }

    return;
  }

  //
  // ISO 9660: "CD001" at byte offset 32769 (sector 16, byte 1).
  //
  if (!EFI_ERROR (DiskReadBytes (Handle, 32769, sizeof (Iso), Iso)) &&
      (CompareMem (Iso, "CD001", 5) == 0))
  {
    StrCpyS (Out, OutLen, L"ISO 9660");
  }
}

// ---------------------------------------------------------------------------
// Volume information through EFI_FILE_SYSTEM_INFO
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
ReadFsInfo (
  IN     EFI_HANDLE  Handle,
  IN OUT VOL_INFO    *Vol
  )
{
  EFI_STATUS                        Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL   *Sfs;
  EFI_FILE                          *Root;
  EFI_FILE_SYSTEM_INFO              *Info;
  UINTN                             Size;
  UINTN                             LabelLen;

  Vol->HasFs    = FALSE;
  Vol->FsHandle = Handle;
  StrCpyS (Vol->FsType, sizeof (Vol->FsType) / sizeof (CHAR16), L"Unknown");

  Sfs = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs)) ||
      (Sfs == NULL))
  {
    return EFI_UNSUPPORTED;
  }

  Root = NULL;
  Status = Sfs->OpenVolume (Sfs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return EFI_UNSUPPORTED;
  }

  Size = 512;
  Info = AllocateZeroPool (Size);
  if (Info == NULL) {
    Root->Close (Root);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &Size, Info);
  if (!EFI_ERROR (Status)) {
    Vol->HasFs       = TRUE;
    Vol->TotalBytes  = Info->VolumeSize;
    Vol->FreeBytes   = Info->FreeSpace;
    Vol->FsBlockSize = Info->BlockSize;

    Vol->Label[0] = 0;
    LabelLen      = 0;
    while ((LabelLen < ((sizeof (Vol->Label) / sizeof (CHAR16)) - 1)) &&
           (LabelLen < ((Size - OFFSET_OF (EFI_FILE_SYSTEM_INFO, VolumeLabel)) / sizeof (CHAR16))))
    {
      if (Info->VolumeLabel[LabelLen] == 0) {
        break;
      }

      Vol->Label[LabelLen] = Info->VolumeLabel[LabelLen];
      LabelLen++;
    }

    Vol->Label[LabelLen] = 0;
  }

  Root->Close (Root);
  FreePool (Info);

  if (!EFI_ERROR (Status)) {
    DetectFs (Handle, Vol->FsType, sizeof (Vol->FsType) / sizeof (CHAR16));
  }

  return Status;
}

// ---------------------------------------------------------------------------
// Partition type naming
// ---------------------------------------------------------------------------

STATIC
CONST GPT_TYPE *
GptTypeLookup (
  IN CONST EFI_GUID  *Guid
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_SIZE (mGptTypes); I++) {
    if (CompareGuid (Guid, &mGptTypes[I].Guid)) {
      return &mGptTypes[I];
    }
  }

  return NULL;
}

STATIC
VOID
MbrTypeName (
  IN  UINT8   Type,
  OUT CHAR16  *Name,
  OUT UINT32  *Color
  )
{
  CONST CHAR16  *Txt;

  *Color = CL_OTHER;

  switch (Type) {
    case 0x01: Txt = L"FAT12";           *Color = CL_DATA;     break;
    case 0x04: Txt = L"FAT16 <32M";      *Color = CL_DATA;     break;
    case 0x06: Txt = L"FAT16";           *Color = CL_DATA;     break;
    case 0x07: Txt = L"NTFS / exFAT";    *Color = CL_DATA;     break;
    case 0x0B: Txt = L"FAT32";           *Color = CL_DATA;     break;
    case 0x0C: Txt = L"FAT32 (LBA)";     *Color = CL_DATA;     break;
    case 0x0E: Txt = L"FAT16 (LBA)";     *Color = CL_DATA;     break;
    case 0x05: Txt = L"Extended";        *Color = CL_OTHER;    break;
    case 0x0F: Txt = L"Extended (LBA)";  *Color = CL_OTHER;    break;
    case 0x27: Txt = L"Recovery";        *Color = CL_RESERVED; break;
    case 0x82: Txt = L"Linux swap";      *Color = CL_SWAP;     break;
    case 0x83: Txt = L"Linux";           *Color = CL_LINUX;    break;
    case 0x8E: Txt = L"Linux LVM";       *Color = CL_LINUX;    break;
    case 0xFD: Txt = L"Linux RAID";      *Color = CL_LINUX;    break;
    case 0xA5: Txt = L"BSD/386";         *Color = CL_OTHER;    break;
    case 0xA8: Txt = L"macOS (Apple)";   *Color = CL_OTHER;    break;
    case 0xAF: Txt = L"HFS / HFS+";      *Color = CL_OTHER;    break;
    case 0xEF: Txt = L"EFI (MBR)";       *Color = CL_SYSTEM;   break;
    default:
      UnicodeSPrint (Name, 56, L"MBR type 0x%02X", Type);
      return;
  }

  StrCpyS (Name, 56, Txt);
}

// ---------------------------------------------------------------------------
// Interface identification (EFI_DISK_INFO_PROTOCOL)
// ---------------------------------------------------------------------------

STATIC
VOID
IdentifyInterface (
  IN OUT DISK_INFO  *Disk
  )
{
  EFI_STATUS              Status;
  EFI_DISK_INFO_PROTOCOL  *DiskInfo;
  CONST EFI_GUID          *G;
  CONST CHAR16            *Txt;

  StrCpyS (Disk->Iface, sizeof (Disk->Iface) / sizeof (CHAR16), L"Block device");

  DiskInfo = NULL;
  Status = gBS->HandleProtocol (Disk->Handle, &gEfiDiskInfoProtocolGuid, (VOID **)&DiskInfo);
  if (EFI_ERROR (Status) || (DiskInfo == NULL)) {
    return;
  }

  G   = &DiskInfo->Interface;
  Txt = NULL;

  if (CompareGuid (G, &gEfiDiskInfoAhciInterfaceGuid)) {
    Txt = L"SATA (AHCI)";
  } else if (CompareGuid (G, &gEfiDiskInfoNvmeInterfaceGuid)) {
    Txt = L"NVMe";
  } else if (CompareGuid (G, &gEfiDiskInfoScsiInterfaceGuid)) {
    Txt = L"SCSI";
  } else if (CompareGuid (G, &gEfiDiskInfoIdeInterfaceGuid)) {
    Txt = L"IDE";
  } else if (CompareGuid (G, &gEfiDiskInfoUsbInterfaceGuid)) {
    Txt = L"USB";
  } else if (CompareGuid (G, &gEfiDiskInfoUfsInterfaceGuid)) {
    Txt = L"UFS";
  } else if (CompareGuid (G, &gEfiDiskInfoSdMmcInterfaceGuid)) {
    Txt = L"SD / MMC";
  } else if (CompareGuid (G, &gEfiVirtualDiskGuid)) {
    Txt = L"Virtual disk";
  } else if (CompareGuid (G, &gEfiVirtualCdGuid)) {
    Txt = L"Virtual CD";
  } else if (CompareGuid (G, &gEmuVirtualDisksGuid)) {
    Txt = L"Emulated disk";
  }

  if (Txt != NULL) {
    StrCpyS (Disk->Iface, sizeof (Disk->Iface) / sizeof (CHAR16), Txt);
  }
}

// ---------------------------------------------------------------------------
// Partition table parsing
// ---------------------------------------------------------------------------

STATIC
PART_INFO *
FindPartByStart (
  IN DISK_INFO  *Disk,
  IN UINT64     StartLba
  )
{
  UINTN  I;

  for (I = 0; I < Disk->PartCount; I++) {
    if (!Disk->Parts[I].IsGap && (Disk->Parts[I].StartLba == StartLba)) {
      return &Disk->Parts[I];
    }
  }

  return NULL;
}

STATIC
PART_INFO *
AddPart (
  IN OUT DISK_INFO  *Disk
  )
{
  PART_INFO  *Part;

  if (Disk->PartCount >= MAX_PARTS) {
    return NULL;
  }

  Part = &Disk->Parts[Disk->PartCount++];
  ZeroMem (Part, sizeof (*Part));
  return Part;
}

STATIC
VOID
ParseGpt (
  IN OUT DISK_INFO  *Disk
  )
{
  EFI_STATUS                   Status;
  EFI_PARTITION_TABLE_HEADER   Pt;
  EFI_PARTITION_TABLE_HEADER   Copy;
  EFI_PARTITION_ENTRY          *Entries;
  EFI_PARTITION_ENTRY          *Entry;
  UINTN                        I;
  UINTN                        Count;
  UINTN                        EntrySize;
  UINT32                       Crc;
  PART_INFO                    *Part;
  CONST GPT_TYPE               *Known;
  UINTN                        NameLen;

  Status = DiskReadBytes (Disk->Handle, Disk->BlockSize, sizeof (Pt), &Pt);
  if (EFI_ERROR (Status) || (Pt.Header.Signature != EFI_PTAB_HEADER_ID)) {
    return;
  }

  if ((Pt.Header.HeaderSize < sizeof (EFI_TABLE_HEADER)) ||
      (Pt.Header.HeaderSize > sizeof (Pt)) ||
      (Pt.MyLBA != 1) ||
      (Pt.SizeOfPartitionEntry < sizeof (EFI_PARTITION_ENTRY)))
  {
    DEBUG ((DEBUG_INFO, "DiskMgmt: GPT header failed sanity checks\n"));
    return;
  }

  //
  // Header CRC: field zeroed, over HeaderSize bytes. A mismatch still leaves
  // the parsed layout on screen, it is only flagged in the style string.
  //
  CopyMem (&Copy, &Pt, sizeof (Pt));
  Copy.Header.CRC32 = 0;
  Crc               = CalculateCrc32 (&Copy, Copy.Header.HeaderSize);
  Disk->GptValid    = (Crc == Pt.Header.CRC32);
  if (!Disk->GptValid) {
    DEBUG ((DEBUG_INFO, "DiskMgmt: GPT header CRC mismatch\n"));
  }

  StrCpyS (Disk->Style, sizeof (Disk->Style) / sizeof (CHAR16), L"GPT");
  UnicodeSPrint (Disk->GuidText, sizeof (Disk->GuidText), L"%g", &Pt.DiskGUID);
  Disk->UsableFirst = Pt.FirstUsableLBA;
  Disk->UsableLast  = Pt.LastUsableLBA;
  Disk->TableSeen   = TRUE;

  EntrySize = Pt.SizeOfPartitionEntry;
  Count     = Pt.NumberOfPartitionEntries;
  if (Count > 128) {
    Count = 128;
  }

  if ((Count * EntrySize) > (EFI_GPT_PART_ENTRY_MIN_SIZE * 4)) {
    Count = (EFI_GPT_PART_ENTRY_MIN_SIZE * 4) / EntrySize;
  }

  Entries = AllocateZeroPool (Count * EntrySize);
  if (Entries == NULL) {
    return;
  }

  Status = DiskReadBytes (
             Disk->Handle,
             MultU64x32 (Pt.PartitionEntryLBA, Disk->BlockSize),
             Count * EntrySize,
             Entries
             );
  if (EFI_ERROR (Status)) {
    FreePool (Entries);
    return;
  }

  for (I = 0; I < Count; I++) {
    Entry = (EFI_PARTITION_ENTRY *)((UINT8 *)Entries + (I * EntrySize));
    if (IsZeroGuid (&Entry->PartitionTypeGUID)) {
      continue;
    }

    Part = FindPartByStart (Disk, Entry->StartingLBA);
    if (Part == NULL) {
      Part = AddPart (Disk);
    }

    if (Part == NULL) {
      break;
    }

    Part->StartLba = Entry->StartingLBA;
    Part->Blocks   = Entry->EndingLBA - Entry->StartingLBA + 1;
    Part->Number   = (UINT32)I + 1;

    Known = GptTypeLookup (&Entry->PartitionTypeGUID);
    if (Known != NULL) {
      StrCpyS (Part->TypeDesc, sizeof (Part->TypeDesc) / sizeof (CHAR16), Known->Name);
      Part->Color = Known->Color;
    } else {
      UnicodeSPrint (
        Part->TypeDesc,
        sizeof (Part->TypeDesc),
        L"Unknown %g",
        &Entry->PartitionTypeGUID
        );
      Part->Color = CL_OTHER;
    }

    //
    // The entry's own name wins when present (fixed 36 CHAR16 field, may be
    // unterminated).
    //
    NameLen = 0;
    while ((NameLen < (sizeof (Entry->PartitionName) / sizeof (CHAR16))) &&
           (Entry->PartitionName[NameLen] != 0))
    {
      NameLen++;
    }

    if (NameLen > 0) {
      CopyMem (Part->Name, Entry->PartitionName, NameLen * sizeof (CHAR16));
      Part->Name[NameLen] = 0;
    } else {
      StrCpyS (Part->Name, sizeof (Part->Name) / sizeof (CHAR16), Part->TypeDesc);
    }
  }

  FreePool (Entries);
}

STATIC
VOID
ParseMbr (
  IN OUT DISK_INFO  *Disk
  )
{
  EFI_STATUS  Status;
  UINT8       Mbr[512];
  UINTN       I;
  UINT8       Type;
  UINT32      Start;
  UINT32      Sectors;
  UINTN       RealCount;
  BOOLEAN     Protective;
  PART_INFO   *Part;

  Status = DiskReadBytes (Disk->Handle, 0, sizeof (Mbr), Mbr);
  if (EFI_ERROR (Status) || (Mbr[510] != 0x55) || (Mbr[511] != 0xAA)) {
    return;
  }

  RealCount  = 0;
  Protective = FALSE;
  for (I = 0; I < 4; I++) {
    Type = Mbr[446 + (I * 16)];
    if (Type == 0) {
      continue;
    }

    if (Type == 0xEE) {
      Protective = TRUE;
      continue;
    }

    RealCount++;
  }

  if (RealCount == 0) {
    //
    // A protective MBR without a usable GPT, or simply an MBR stub.
    //
    StrCpyS (
      Disk->Style,
      sizeof (Disk->Style) / sizeof (CHAR16),
      Protective ? L"GPT (damaged)" : L"Raw"
      );
    Disk->TableSeen = Protective;
    return;
  }

  StrCpyS (Disk->Style, sizeof (Disk->Style) / sizeof (CHAR16), L"MBR");
  Disk->TableSeen   = TRUE;
  Disk->UsableFirst = 1;
  Disk->UsableLast  = Disk->LbaCount - 1;

  for (I = 0; I < 4; I++) {
    Type = Mbr[446 + (I * 16)];
    if ((Type == 0) || (Type == 0xEE)) {
      continue;
    }

    Start   = Le32 (Mbr + 446 + (I * 16) + 8);
    Sectors = Le32 (Mbr + 446 + (I * 16) + 12);
    if (Sectors == 0) {
      continue;
    }

    Part = FindPartByStart (Disk, Start);
    if (Part == NULL) {
      Part = AddPart (Disk);
    }

    if (Part == NULL) {
      break;
    }

    Part->StartLba = Start;
    Part->Blocks   = Sectors;
    Part->Number   = (UINT32)I + 1;
    MbrTypeName (Type, Part->TypeDesc, &Part->Color);
    if (Part->Name[0] == 0) {
      StrCpyS (Part->Name, sizeof (Part->Name) / sizeof (CHAR16), Part->TypeDesc);
    }
  }
}

///
/// Sort the parsed partitions by start LBA and insert "Unallocated" blocks
/// for the free space between them (inside the usable range of the table).
///
STATIC
VOID
InsertGaps (
  IN OUT DISK_INFO  *Disk
  )
{
  PART_INFO  *Sorted;
  PART_INFO  *Out;
  PART_INFO  Key;
  PART_INFO  *Gap;
  UINTN      I;
  UINTN      J;
  UINTN      K;
  UINT64     Cursor;
  UINT64     End;
  UINT64     P;
  STATIC PART_INFO  mSortBuf[MAX_PARTS];
  STATIC PART_INFO  mOutBuf[MAX_PARTS];

  Sorted = mSortBuf;
  Out    = mOutBuf;

  if ((Disk->PartCount == 0) || (Disk->LbaCount == 0)) {
    return;
  }

  //
  // Insertion sort by start LBA (the array is tiny).
  //
  CopyMem (Sorted, Disk->Parts, sizeof (mSortBuf));
  for (I = 1; I < Disk->PartCount; I++) {
    Key = Sorted[I];
    J   = I;
    while ((J > 0) && (Sorted[J - 1].StartLba > Key.StartLba)) {
      Sorted[J] = Sorted[J - 1];
      J--;
    }

    Sorted[J] = Key;
  }

  if (Disk->TableSeen) {
    Cursor = Disk->UsableFirst;
    End    = Disk->UsableLast;
  } else {
    Cursor = 0;
    End    = Disk->LbaCount - 1;
  }

  if (End >= Disk->LbaCount) {
    End = Disk->LbaCount - 1;
  }

  if (End < Cursor) {
    return;
  }

  K = 0;
  for (I = 0; I < Disk->PartCount; I++) {
    P = Sorted[I].StartLba;

    if ((P > Cursor) && (K < MAX_PARTS)) {
      Gap = &Out[K++];
      ZeroMem (Gap, sizeof (*Gap));
      Gap->IsGap    = TRUE;
      Gap->Color    = CL_FREE;
      Gap->StartLba = Cursor;
      Gap->Blocks   = P - Cursor;
      StrCpyS (Gap->Name, sizeof (Gap->Name) / sizeof (CHAR16), L"Unallocated");
    }

    if ((P >= Cursor) && (K < MAX_PARTS)) {
      Out[K++] = Sorted[I];
      Cursor   = P + Sorted[I].Blocks;
    }
  }

  if ((End >= Cursor) && ((End - Cursor + 1) > 0) && (K < MAX_PARTS)) {
    Gap = &Out[K++];
    ZeroMem (Gap, sizeof (*Gap));
    Gap->IsGap    = TRUE;
    Gap->Color    = CL_FREE;
    Gap->StartLba = Cursor;
    Gap->Blocks   = End - Cursor + 1;
    StrCpyS (Gap->Name, sizeof (Gap->Name) / sizeof (CHAR16), L"Unallocated");
  }

  if (K == 0) {
    CopyMem (Disk->Parts, Sorted, sizeof (mSortBuf));
    return;
  }

  CopyMem (Disk->Parts, Out, sizeof (mOutBuf));
  Disk->PartCount = K;
}

// ---------------------------------------------------------------------------
// Enumeration
// ---------------------------------------------------------------------------

///
/// Byte size of a device path excluding its End node, walking only node
/// headers with a hard cap. MAX_UINTN marks a malformed path.
///
STATIC
UINTN
DmPathSize (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path  OPTIONAL
  )
{
  UINTN  Size;
  UINTN  NodeSize;
  UINTN  Guard;

  if (Path == NULL) {
    return MAX_UINTN;
  }

  Size  = 0;
  Guard = 0;
  while (!IsDevicePathEndType (Path)) {
    NodeSize = DevicePathNodeLength (Path);

    //
    // A zero-length node would stall NextDevicePathNode(); never walk more
    // than a sane number of nodes.
    //
    if ((NodeSize < sizeof (EFI_DEVICE_PATH_PROTOCOL)) || (++Guard > 64)) {
      return MAX_UINTN;
    }

    Size += NodeSize;
    Path  = NextDevicePathNode (Path);
  }

  return Size;
}

///
/// A partition device path is the parent disk path plus an HD() node, so the
/// parent disk is the one whose raw path bytes equal the child's path prefix
/// up to (but excluding) that node. Returns the disk index or -1. Pure node
/// walking: no text conversion, nothing can wander over a bad path.
///
STATIC
INTN
FindParentByPath (
  IN EFI_HANDLE  ChildHandle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Child;
  EFI_DEVICE_PATH_PROTOCOL  *P;
  EFI_DEVICE_PATH_PROTOCOL  *DiskPath;
  INTN                      Result;
  UINTN                     Size;
  UINTN                     NodeSize;
  UINTN                     Guard;
  UINTN                     DiskSize;
  UINTN                     D;

  //
  // DevicePathFromHandle() returns the handle's own path, not a copy.
  // Never free it.
  //
  Child = DevicePathFromHandle (ChildHandle);
  if (Child == NULL) {
    return -1;
  }

  Size  = 0;
  P     = Child;
  Guard = 0;
  while (!IsDevicePathEndType (P)) {
    if ((P->Type == MEDIA_DEVICE_PATH) && (P->SubType == MEDIA_HARDDRIVE_DP)) {
      break;
    }

    NodeSize = DevicePathNodeLength (P);
    if ((NodeSize < sizeof (EFI_DEVICE_PATH_PROTOCOL)) || (++Guard > 64)) {
      return -1;
    }

    Size += NodeSize;
    P     = NextDevicePathNode (P);
  }

  if ((Size == 0) || IsDevicePathEndType (P)) {
    return -1;
  }

  Result = -1;
  for (D = 0; D < mDiskCount; D++) {
    DiskPath = DevicePathFromHandle (mDisks[D].Handle);
    DiskSize = DmPathSize (DiskPath);

    if ((DiskSize == Size) && (CompareMem (DiskPath, Child, Size) == 0)) {
      Result = (INTN)D;
      break;
    }
  }

  return Result;
}

STATIC
VOID
Rescan (
  VOID
  )
{
  EFI_STATUS               Status;
  EFI_HANDLE               *BlockHandles;
  UINTN                    BlockCount;
  EFI_HANDLE               *FsHandles;
  UINTN                    FsCount;
  BOOLEAN                  FsTaken[MAX_HANDLES];
  EFI_HANDLE               Child[MAX_HANDLES];
  UINT64                   ChildStart[MAX_HANDLES];
  UINT64                   ChildLen[MAX_HANDLES];
  UINTN                    ChildCount;
  EFI_BLOCK_IO_PROTOCOL    *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL *Dp;
  EFI_DEVICE_PATH_PROTOCOL *P;
  HARDDRIVE_DEVICE_PATH  *HdDp;
  DISK_INFO                *Disk;
  PART_INFO                *Part;
  FS_INFO                  *Fs;
  UINTN                    I;
  UINTN                    J;
  UINTN                    D;
  INTN                     Parent;

  ZeroMem (mDisks, sizeof (mDisks));
  ZeroMem (mVols, sizeof (mVols));
  mDiskCount = 0;
  mVolCount  = 0;
  ChildCount = 0;
  mBarValid  = FALSE;

  BlockHandles = NULL;
  FsHandles    = NULL;
  BlockCount   = 0;
  FsCount      = 0;
  ZeroMem (FsTaken, sizeof (FsTaken));

  //
  // Whole disks first; partition block devices are collected for the second
  // pass. The BLK index mirrors the shell `map` numbering: the position in
  // the ByProtocol(BlockIo) handle list.
  //
  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiBlockIoProtocolGuid,
                  NULL,
                  &BlockCount,
                  &BlockHandles
                  );
  if (!EFI_ERROR (Status)) {
    if (BlockCount > MAX_HANDLES) {
      BlockCount = MAX_HANDLES;
    }

    for (I = 0; I < BlockCount; I++) {
      BlockIo = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (BlockHandles[I], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) ||
          (BlockIo->Media == NULL))
      {
        continue;
      }

      if (!BlockIo->Media->LogicalPartition) {
        if (mDiskCount >= MAX_DISKS) {
          continue;
        }

        Disk = &mDisks[mDiskCount++];
        Disk->Handle    = BlockHandles[I];
        Disk->MediaId   = BlockIo->Media->MediaId;
        Disk->BlockSize = BlockIo->Media->BlockSize;
        Disk->LbaCount  = BlockIo->Media->LastBlock + 1;
        Disk->ReadOnly  = BlockIo->Media->ReadOnly;
        Disk->Removable = BlockIo->Media->RemovableMedia;
        UnicodeSPrint (Disk->Alias, sizeof (Disk->Alias), L"BLK%u", (UINT32)I);

        Dp = DevicePathFromHandle (BlockHandles[I]);
        if (Dp != NULL) {
          CHAR16  *Txt;

          Txt = ConvertDevicePathToText (Dp, FALSE, TRUE);
          if (Txt != NULL) {
            StrCpyS (Disk->PathText, sizeof (Disk->PathText) / sizeof (CHAR16), Txt);
            FreePool (Txt);
          }
        }

        IdentifyInterface (Disk);
      } else if (ChildCount < MAX_HANDLES) {
        UINT64  Start;
        UINT64  Len;

        Start = 0;
        Len   = BlockIo->Media->LastBlock + 1;

        Dp = DevicePathFromHandle (BlockHandles[I]);
        for (P = Dp, J = 0; (P != NULL) && !IsDevicePathEndType (P); P = NextDevicePathNode (P)) {
          if ((P->Type == MEDIA_DEVICE_PATH) && (P->SubType == MEDIA_HARDDRIVE_DP)) {
            HdDp  = (HARDDRIVE_DEVICE_PATH *)P;
            Start = HdDp->PartitionStart;
            Len   = HdDp->PartitionSize;
            break;
          }

          if ((DevicePathNodeLength (P) == 0) || (++J > 64)) {
            break;
          }
        }

        Child[ChildCount]      = BlockHandles[I];
        ChildStart[ChildCount] = Start;
        ChildLen[ChildCount]   = Len;
        ChildCount++;
      }
    }

    FreePool (BlockHandles);
  }

  //
  // Mounted volumes; the FS alias is the position in the
  // ByProtocol(SimpleFileSystem) handle list (again shell `map` style).
  //
  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &FsCount,
                  &FsHandles
                  );
  if (!EFI_ERROR (Status) && (FsCount > MAX_HANDLES)) {
    FsCount = MAX_HANDLES;
  }

  //
  // Attach the partition block devices to their parent disk.
  //
  for (I = 0; I < ChildCount; I++) {
    Parent = FindParentByPath (Child[I]);
    if (Parent < 0) {
      //
      // Fallback: the only disk whose LBA range contains the child.
      //
      for (D = 0; D < mDiskCount; D++) {
        if ((ChildStart[I] + ChildLen[I] <= mDisks[D].LbaCount) &&
            (ChildLen[I] < mDisks[D].LbaCount))
        {
          Parent = (INTN)D;
          break;
        }
      }
    }

    if (Parent < 0) {
      continue;
    }

    Disk = &mDisks[Parent];
    Part = FindPartByStart (Disk, ChildStart[I]);
    if (Part == NULL) {
      Part = AddPart (Disk);
      if (Part == NULL) {
        continue;
      }

      Part->StartLba = ChildStart[I];
      Part->Blocks   = ChildLen[I];
      StrCpyS (Part->Name, sizeof (Part->Name) / sizeof (CHAR16), L"Partition");
      StrCpyS (Part->TypeDesc, sizeof (Part->TypeDesc) / sizeof (CHAR16), L"Partition");
      Part->Color = CL_OTHER;
    }

    UnicodeSPrint (Part->Vol.BlkAlias, sizeof (Part->Vol.BlkAlias), L"BLK%u", (UINT32)I);

    for (J = 0; J < FsCount; J++) {
      if ((FsHandles[J] == Child[I]) && !FsTaken[J]) {
        FsTaken[J] = TRUE;
        UnicodeSPrint (Part->Vol.Alias, sizeof (Part->Vol.Alias), L"FS%u", (UINT32)J);
        ReadFsInfo (Child[I], &Part->Vol);
        break;
      }
    }
  }

  //
  // Partition tables straight from the media.
  //
  for (D = 0; D < mDiskCount; D++) {
    Disk = &mDisks[D];

    if ((Disk->BlockSize != 0) && (Disk->LbaCount > 1)) {
      ParseGpt (Disk);
      if (Disk->Style[0] == 0) {
        ParseMbr (Disk);
      }
    }

    if (Disk->Style[0] == 0) {
      StrCpyS (Disk->Style, sizeof (Disk->Style) / sizeof (CHAR16), L"Raw");
    }

    InsertGaps (Disk);

    //
    // A file system directly on the whole disk (no partition table).
    //
    for (J = 0; J < FsCount; J++) {
      if ((FsHandles[J] == Disk->Handle) && !FsTaken[J]) {
        FsTaken[J] = TRUE;
        Part = AddPart (Disk);
        if (Part != NULL) {
          Part->StartLba = 0;
          Part->Blocks   = Disk->LbaCount;
          Part->Color    = CL_DATA;
          StrCpyS (Part->Name, sizeof (Part->Name) / sizeof (CHAR16), L"Whole media");
          StrCpyS (Part->TypeDesc, sizeof (Part->TypeDesc) / sizeof (CHAR16), L"Whole media");
          UnicodeSPrint (Part->Vol.Alias, sizeof (Part->Vol.Alias), L"FS%u", (UINT32)J);
          UnicodeSPrint (Part->Vol.BlkAlias, sizeof (Part->Vol.BlkAlias), L"%s", Disk->Alias);
          ReadFsInfo (Disk->Handle, &Part->Vol);
        }

        break;
      }
    }
  }

  //
  // Volumes that have no block device of their own (host directory shares).
  //
  for (J = 0; J < FsCount; J++) {
    if (FsTaken[J] || (mVolCount >= MAX_VOLS)) {
      continue;
    }

    Fs = &mVols[mVolCount++];
    Fs->Handle = FsHandles[J];
    UnicodeSPrint (Fs->Alias, sizeof (Fs->Alias), L"FS%u", (UINT32)J);

    UnicodeSPrint (Fs->Vol.BlkAlias, sizeof (Fs->Vol.BlkAlias), L"-");

    Dp = DevicePathFromHandle (FsHandles[J]);
    if (Dp != NULL) {
      CHAR16  *Txt;

      Txt = ConvertDevicePathToText (Dp, FALSE, TRUE);
      if (Txt != NULL) {
        StrCpyS (Fs->PathText, sizeof (Fs->PathText) / sizeof (CHAR16), Txt);
        FreePool (Txt);
      }
    }

    if (EFI_ERROR (ReadFsInfo (FsHandles[J], &Fs->Vol))) {
      StrCpyS (Fs->Vol.FsType, sizeof (Fs->Vol.FsType) / sizeof (CHAR16), L"UEFI volume");
    }
  }

  if (FsHandles != NULL) {
    FreePool (FsHandles);
  }

  if (TotalListRows () == 0) {
    mSel = -1;
  } else if (mSel >= (INT32)TotalListRows ()) {
    mSel = (INT32)TotalListRows () - 1;
  }

  mScrollL = 0;
  mScrollR = 0;

  DEBUG ((
    DEBUG_INFO,
    "DiskMgmt: %u disks, %u standalone volumes\n",
    (UINT32)mDiskCount,
    (UINT32)mVolCount
    ));
}

// ---------------------------------------------------------------------------
// Painting - shared bits
// ---------------------------------------------------------------------------

STATIC INT32  mPaneX;
STATIC INT32  mPaneY;
STATIC INT32  mPaneW;
STATIC INT32  mPaneH;

//
// List | detail split: a proportion of the client width (30 %) with a
// floor, so the disk rail scales with the window instead of staying a
// fixed 288 px. The paint pass caches the width; hit-testing derives the
// same border from it.
//
STATIC UINT32  mWinW = 960;

STATIC
INT32
DmListW (
  VOID
  )
{
  return MAX ((INT32)(mWinW * 30 / 100), 220);
}

STATIC
VOID
RefreshRect (
  IN  UINT32  WinW,
  OUT INT32   *X,
  OUT INT32   *Y
  )
{
  *X = (INT32)WinW - 20 - BTN_W;
  *Y = 13;
}

///
/// Left-list row index at window position, or -1. Row order: disks, then an
/// optional "File systems" header, then the standalone volumes.
///
STATIC
INT32
ListRowAt (
  IN INT32  X,
  IN INT32  Y
  )
{
  INT32  I;
  INT32  Ry;

  if ((X < 0) || (X >= DmListW ())) {
    return -1;
  }

  Ry = TOP_H + 6 - mScrollL;
  for (I = 0; I < (INT32)mDiskCount; I++) {
    if ((Y >= Ry) && (Y < Ry + ITEM_H)) {
      return I;
    }

    Ry += ITEM_H;
  }

  if (mVolCount > 0) {
    Ry += HDR_H;
    for (I = 0; I < (INT32)mVolCount; I++) {
      if ((Y >= Ry) && (Y < Ry + ITEM_H)) {
        return (INT32)mDiskCount + I;
      }

      Ry += ITEM_H;
    }
  }

  return -1;
}

///
/// Unscrolled top Y of a list row. Row order: disks, optional "File
/// systems" header, standalone volumes (mirrors ListRowAt).
///
STATIC
INT32
RowTopOf (
  IN INT32  Idx
  )
{
  INT32  Top;

  Top = TOP_H + 6 + Idx * ITEM_H;
  if ((UINTN)Idx >= mDiskCount) {
    Top += HDR_H;
  }

  return Top;
}

///
/// Scroll the left list so the selected row is visible inside the
/// viewport of the given window height (status strip excluded).
///
STATIC
VOID
EnsureSelVisible (
  IN INT32  WinH
  )
{
  INT32   Hs;
  UINTN   ContentH;
  INT32   Max;
  INT32   Top;

  if (mSel < 0) {
    return;
  }

  Hs = WinH - UI_STATUS_H;
  if (Hs <= TOP_H) {
    return;
  }

  ContentH = mDiskCount * ITEM_H + ((mVolCount > 0) ? (HDR_H + mVolCount * ITEM_H) : 0);
  Max      = ((ContentH + TOP_H + 6) > (UINTN)Hs) ? (INT32)(ContentH - ((UINTN)Hs - TOP_H - 10)) : 0;

  Top = RowTopOf (mSel);
  if ((Top - mScrollL) < TOP_H) {
    mScrollL = Top - TOP_H;
  } else if ((Top - mScrollL + ITEM_H) > (Hs - 2)) {
    mScrollL = Top + ITEM_H - (Hs - 2);
  }

  mScrollL = ClampI (mScrollL, 0, Max);
}

///
/// Table column edges: number, name, file system, label, used, size-right.
///
STATIC
VOID
TableCols (
  IN  INT32  X0,
  IN  INT32  PW,
  OUT INT32  *C
  )
{
  INT32  nameW;
  INT32  fsW;
  INT32  labelW;
  INT32  usedW;

  usedW  = 78;
  fsW    = 84;
  labelW = (PW >= 640) ? 150 : ((PW >= 540) ? 104 : 64);
  nameW  = PW - 40 - fsW - labelW - usedW - 112;
  if (nameW < 84) {
    labelW = (labelW > (84 - nameW + labelW)) ? 0 : labelW - (84 - nameW);
    if (labelW < 0) {
      labelW = 0;
    }

    nameW = PW - 40 - fsW - labelW - usedW - 112;
  }

  if (nameW < 70) {
    nameW = 70;
  }

  C[0] = X0;
  C[1] = X0 + 40;
  C[2] = C[1] + nameW;
  C[3] = C[2] + fsW;
  C[4] = C[3] + labelW;
  C[5] = X0 + PW;
}

STATIC
VOID
PaintTopBar (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T
  )
{
  INT32    Bx;
  INT32    By;
  CHAR16   Sub[96];
  UINTN    VolCount;
  UINT64   Total;
  CHAR16   TotalTxt[24];
  UINTN    D;
  UINTN    I;

  UiFillRect (Px, W, H, 0, 0, (INT32)W, TOP_H, T->WindowBg);

  UiTextOut (Px, W, H, 20, 27, L"Disk Management", &gFontUiMd, T->TextPrimary);

  VolCount = 0;
  Total    = 0;
  for (D = 0; D < mDiskCount; D++) {
    Total += mDisks[D].LbaCount * mDisks[D].BlockSize;
    for (I = 0; I < mDisks[D].PartCount; I++) {
      if (mDisks[D].Parts[I].Vol.HasFs) {
        VolCount++;
      }
    }
  }

  VolCount += mVolCount;
  SizeStr (TotalTxt, sizeof (TotalTxt), Total);
  UnicodeSPrint (
    Sub,
    sizeof (Sub),
    L"%u disk%s  \x2022  %u volume%s  \x2022  %s",
    (UINT32)mDiskCount,
    (mDiskCount == 1) ? L"" : L"s",
    (UINT32)VolCount,
    (VolCount == 1) ? L"" : L"s",
    TotalTxt
    );
  UiTextOut (Px, W, H, 20, 46, Sub, &gFontUiSm, T->TextSecondary);

  //
  // Refresh button.
  //
  RefreshRect (W, &Bx, &By);
  UiFillRound (
    Px, W, H,
    Bx, By, BTN_W, BTN_H, 6,
    mHoverRefresh ? T->ControlBgHover : T->ControlBg,
    255
    );
  UiStrokeRound (Px, W, H, Bx, By, BTN_W, BTN_H, 6, T->ControlBorder, 255);
  UiTextOut (
    Px, W, H,
    Bx + (BTN_W - UiTextWidth (&gFontUiSm, L"Refresh")) / 2,
    By + BTN_H / 2 + 5,
    L"Refresh",
    &gFontUiSm,
    T->TextPrimary
    );

  UiLine (Px, W, H, 0, TOP_H, (INT32)W, TOP_H, T->Divider, 1);
}

STATIC
VOID
PaintRow (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     INT32            Y,
  IN     CONST CHAR16     *Title,
  IN     CONST CHAR16     *Sub,
  IN     BOOLEAN          Selected,
  IN     BOOLEAN          Hovered
  )
{
  if (Selected) {
    UiBlendRect (Px, W, H, 6, Y, DmListW () - 12, ITEM_H, T->Accent, T->Dark ? 72 : 56);
    UiFillRect (Px, W, H, 6, Y + 12, 3, ITEM_H - 24, T->Accent);
  } else if (Hovered) {
    UiBlendRect (Px, W, H, 6, Y, DmListW () - 12, ITEM_H, T->TextPrimary, T->Dark ? 14 : 10);
  }

  UiDrawSprite (Px, W, H, 18, Y + (ITEM_H - (INT32)gIconDrive.H) / 2, gIconDrive.Px, gIconDrive.W, gIconDrive.H);
  UiTextOutClipped (Px, W, H, 78, Y + 12, DmListW () - 92, Title, &gFontUi, T->TextPrimary, FALSE, 20);
  UiTextOutClipped (Px, W, H, 78, Y + 36, DmListW () - 92, Sub, &gFontUiSm, T->TextSecondary, FALSE, 16);
}

STATIC
VOID
PaintList (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T
  )
{
  INT32    Y;
  UINTN    I;
  INT32    Idx;
  CHAR16   Title[96];
  CHAR16   Sub[128];
  DISK_INFO  *Disk;
  FS_INFO    *Fs;
  UINTN    ContentH;
  CHAR16   SizeTxt[24];
  INT32    Hs;

  Hs = (INT32)H - UI_STATUS_H;

  UiFillRect (Px, W, H, 0, TOP_H + 1, DmListW (), Hs - TOP_H - 1, T->WindowBgAlt);
  UiLine (Px, W, H, DmListW (), TOP_H, DmListW (), Hs, T->Divider, 1);

  ContentH = mDiskCount * ITEM_H + ((mVolCount > 0) ? (HDR_H + mVolCount * ITEM_H) : 0);
  if (ContentH + TOP_H + 6 > (UINTN)Hs) {
    mMaxScrollL = (INT32)(ContentH - ((UINTN)Hs - TOP_H - 10));
  } else {
    mMaxScrollL = 0;
  }

  mScrollL = ClampI (mScrollL, 0, mMaxScrollL);

  UiSetClip (0, TOP_H + 1, DmListW (), Hs - TOP_H - 1);

  Y = TOP_H + 6 - mScrollL;

  if (mDiskCount == 0) {
    UiTextOutClipped (Px, W, H, 18, Y + 8, DmListW () - 32, L"No block devices found", &gFontUiSm, T->TextSecondary, FALSE, 18);
  }

  for (I = 0; I < mDiskCount; I++) {
    Disk = &mDisks[I];
    UnicodeSPrint (Title, sizeof (Title), L"Disk %u", (UINT32)I);
    SizeStr (SizeTxt, sizeof (SizeTxt), Disk->LbaCount * Disk->BlockSize);
    UnicodeSPrint (
      Sub,
      sizeof (Sub),
      L"%s  \x2022  %s  \x2022  %s",
      Disk->Alias,
      Disk->Style,
      SizeTxt
      );
    PaintRow (Px, W, H, T, Y, Title, Sub, mSel == (INT32)I, mHoverRow == (INT32)I);
    Y += ITEM_H;
  }

  if (mVolCount > 0) {
    Y += HDR_H;
    UiTextOut (Px, W, H, 18, Y - 10, L"FILE SYSTEMS", &gFontUiSm, T->TextSecondary);

    for (I = 0; I < mVolCount; I++) {
      Fs  = &mVols[I];
      if (Fs->Vol.Label[0] != 0) {
        StrCpyS (Title, sizeof (Title) / sizeof (CHAR16), Fs->Vol.Label);
      } else {
        StrCpyS (Title, sizeof (Title) / sizeof (CHAR16), L"File system");
      }

      SizeStr (SizeTxt, sizeof (SizeTxt), Fs->Vol.TotalBytes);
      UnicodeSPrint (Sub, sizeof (Sub), L"%s  \x2022  %s  \x2022  %s", Fs->Alias, Fs->Vol.FsType, SizeTxt);

      Idx = (INT32)(mDiskCount + I);
      PaintRow (Px, W, H, T, Y, Title, Sub, mSel == Idx, mHoverRow == Idx);
      Y += ITEM_H;
    }
  }

  UiSetClip (0, 0, 0, 0);

  UiScrollBar (
    Px, W, H,
    DmListW () - 8, TOP_H + 6, Hs - TOP_H - 12,
    (UINT32)mScrollL,
    (UINT32)(ContentH > ((UINTN)Hs - TOP_H - 10) ? ContentH : ((UINTN)Hs - TOP_H - 10)),
    (UINT32)(Hs - TOP_H - 10)
    );

  if (mFocus == FOCUS_LIST) {
    UiStrokeRound (Px, W, H, 1, TOP_H + 1, DmListW () - 2, Hs - TOP_H - 2, 0, T->Accent, 200);
  }
}

///
/// One row of the partition table.
///
STATIC
VOID
PaintPartRow (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     CONST INT32      *C,
  IN     CONST PART_INFO  *Part,
  IN     INT32            Y,
  IN     UINT32           BlockSize
  )
{
  CHAR16   Txt[96];
  UINT32   Col;
  INT32    Tw;
  UINT64   Used;

  Col = mPartPal[Part->Color % ARRAY_SIZE (mPartPal)];

  if (!Part->IsGap) {
    UiFillEllipse (Px, W, H, C[0] + 8, Y + 13, 5, 5, Col, 255);
    UnicodeSPrint (Txt, sizeof (Txt), L"%u", Part->Number);
    UiTextOut (Px, W, H, C[0] + 22, Y + 18, Txt, &gFontUiSm, T->TextSecondary);
  } else {
    UiStrokeRound (Px, W, H, C[0] + 3, Y + 8, 10, 10, 2, T->TextDisabled, 160);
  }

  UiTextOutClipped (Px, W, H, C[1], Y + 6, C[2] - C[1] - 6, Part->Name, &gFontUi, Part->IsGap ? T->TextSecondary : T->TextPrimary, FALSE, 18);

  UnicodeSPrint (Txt, sizeof (Txt), L"LBA %lu - %lu", Part->StartLba, Part->StartLba + Part->Blocks - 1);
  UiTextOutClipped (Px, W, H, C[1], Y + 25, C[2] - C[1] - 6, Txt, &gFontUiSm, T->TextDisabled, FALSE, 14);

  UiTextOutClipped (
    Px, W, H, C[2], Y + 6, C[3] - C[2] - 6,
    Part->IsGap ? L"\x2014" : (Part->Vol.HasFs ? Part->Vol.FsType : L"\x2014"),
    &gFontUiSm, T->TextSecondary, TRUE, ROW_H
    );

  UiTextOutClipped (
    Px, W, H, C[3], Y + 6, C[4] - C[3] - 6,
    ((!Part->IsGap && (Part->Vol.Label[0] != 0)) ? Part->Vol.Label : L"\x2014"),
    &gFontUiSm, T->TextSecondary, TRUE, ROW_H
    );

  //
  // In-use mini bar.
  //
  if (!Part->IsGap && Part->Vol.HasFs && (Part->Vol.TotalBytes > 0)) {
    Used  = Part->Vol.TotalBytes - Part->Vol.FreeBytes;
    Tw    = 44;
    UiFillRound (Px, W, H, C[4], Y + (ROW_H / 2) - 3, Tw, 6, 3, T->Divider, 255);
    UiFillRound (
      Px, W, H,
      C[4], Y + (ROW_H / 2) - 3,
      (INT32)MAX ((UINT64)((UINTN)((UINT64)Tw * Used / Part->Vol.TotalBytes)), 2),
      6, 3, mPartPal[CL_DATA], 255
      );

    UnicodeSPrint (Txt, sizeof (Txt), L"%u%%", (UINT32)DivU64x64Remainder (MultU64x32 (Used, 100), Part->Vol.TotalBytes, NULL));
    Tw = (INT32)UiTextWidth (&gFontUiSm, Txt);
    UiTextOut (Px, W, H, C[4] + 48 + (26 - Tw), Y + ROW_H / 2 + 5, Txt, &gFontUiSm, T->TextSecondary);
  } else if (Part->IsGap) {
    UiTextOutClipped (Px, W, H, C[4], Y + 6, C[5] - C[4] - 96, L"free space", &gFontUiSm, T->TextDisabled, TRUE, ROW_H);
  }

  //
  // Size, right aligned at the table's right edge.
  //
  SizeStr (Txt, sizeof (Txt), MultU64x32 (Part->Blocks, BlockSize));
  Tw = (INT32)UiTextWidth (&gFontUiSm, Txt);
  UiTextOut (
    Px, W, H,
    C[5] - Tw, Y + (ROW_H / 2) + 5,
    Txt, &gFontUiSm,
    Part->IsGap ? T->TextDisabled : T->TextPrimary
    );
}

// ---------------------------------------------------------------------------
// The layout bar: every partition as a colour block at its real LBA position
// ---------------------------------------------------------------------------

STATIC
CONST CHAR16 *
PartShortLabel (
  IN CONST PART_INFO  *Part
  )
{
  if (Part->IsGap) {
    return NULL;
  }

  if (Part->Vol.Alias[0] != 0) {
    return Part->Vol.Alias;
  }

  if (Part->Vol.BlkAlias[0] != 0) {
    return Part->Vol.BlkAlias;
  }

  return Part->Name;
}

STATIC
INT32
LegendLineCount (
  IN CONST DISK_INFO  *D,
  IN INT32            MaxW
  )
{
  CHAR16  Txt[140];
  CHAR16  Size[24];
  INT32   Lines;
  INT32   X;
  INT32   W;
  UINTN   I;

  if (D->PartCount == 0) {
    return 0;
  }

  Lines = 1;
  X     = 0;
  for (I = 0; I < D->PartCount; I++) {
    SizeStr (Size, sizeof (Size), MultU64x32 (D->Parts[I].Blocks, D->BlockSize));
    UnicodeSPrint (Txt, sizeof (Txt), L"%s \x2022 %s", D->Parts[I].Name, Size);
    W = 8 + 6 + (INT32)UiTextWidth (&gFontUiSm, Txt) + 18;

    if ((X + W > MaxW) && (X > 0)) {
      Lines++;
      X = 0;
    }

    X += W;
  }

  return Lines;
}

///
/// Draws the capacity card (layout bar + legend) and returns its height.
///
STATIC
INT32
PaintLayoutBar (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     DISK_INFO        *D,
  IN     INT32            X0,
  IN     INT32            Y,
  IN     INT32            PW
  )
{
  CHAR16    Txt[140];
  CHAR16    Size[24];
  INT32     Lines;
  INT32     CardH;
  INT32     Bx;
  INT32     By;
  INT32     Bw;
  INT32     Bh;
  INT32     X;
  INT32     Tw;
  UINTN     I;
  UINT64    TotalBytes;
  UINT32    Col;
  INT32     Sx;
  INT32     Sw;
  INT32     Lw;
  INT32     LineY;
  BOOLEAN   First;

  Lines   = LegendLineCount (D, PW - 32);
  CardH   = 80 + (Lines * 20) + 12;

  UiFillRound (Px, W, H, X0, Y, PW, CardH, 8, T->CardBg, 255);
  UiStrokeRound (Px, W, H, X0, Y, PW, CardH, 8, T->ControlBorder, 255);

  UiTextOut (Px, W, H, X0 + 16, Y + 24, L"Disk layout", &gFontUiSm, T->TextSecondary);

  TotalBytes = MultU64x32 (D->LbaCount, D->BlockSize);
  SizeStr (Size, sizeof (Size), TotalBytes);
  UnicodeSPrint (Txt, sizeof (Txt), L"%s total", Size);
  Tw = (INT32)UiTextWidth (&gFontUiSm, Txt);
  UiTextOut (Px, W, H, X0 + PW - 16 - Tw, Y + 24, Txt, &gFontUiSm, T->TextSecondary);

  Bx = X0 + 16;
  By = Y + 34;
  Bw = PW - 32;
  Bh = 34;

  UiFillRound (
    Px, W, H, Bx, By, Bw, Bh, 6,
    T->Dark ? UI_RGB (40, 44, 54) : UI_RGB (210, 216, 226),
    255
    );

  //
  // Clip to the bar so the square-edged segments stay inside its rounded
  // corners; the pane clip is restored afterwards.
  //
  UiSetClip (Bx, By, Bw, Bh);

  mBarValid    = TRUE;
  mBarX        = Bx;
  mBarY        = By;
  mBarW        = Bw;
  mBarH        = Bh;
  mBarSegCount = 0;

  if ((D->LbaCount == 0) || (Bw <= 0)) {
    UiSetClip (mPaneX, mPaneY, mPaneW, mPaneH);
    UiTextOut (Px, W, H, Bx + 8, By + (Bh / 2) + 5, L"Empty media", &gFontUiSm, T->TextDisabled);
    return CardH;
  }

  for (I = 0; I < D->PartCount; I++) {
    Sx = Bx + (INT32)DivU64x64Remainder (MultU64x32 (D->Parts[I].StartLba, (UINT32)Bw), D->LbaCount, NULL);
    Sw = (INT32)DivU64x64Remainder (MultU64x32 (D->Parts[I].Blocks, (UINT32)Bw), D->LbaCount, NULL);

    if ((D->Parts[I].Blocks > 0) && (Sw < 2)) {
      Sw = 2;
    }

    if (mBarSegCount < MAX_PARTS) {
      mBarSegX[mBarSegCount] = Sx;
      mBarSegW[mBarSegCount] = Sw;
      mBarSegCount++;
    }

    Col = mPartPal[D->Parts[I].Color % ARRAY_SIZE (mPartPal)];
    if (D->Parts[I].IsGap && !T->Dark) {
      Col = UiLerpColor (Col, UI_RGB (255, 255, 255), 110);
    }

    UiFillRect (Px, W, H, Sx, By, Sw, Bh, Col);

    if ((INT32)I == mHoverSeg) {
      UiBlendRect (Px, W, H, Sx, By, Sw, Bh, UI_RGB (255, 255, 255), 46);
    }

    {
      CONST CHAR16  *Label;

      Label = PartShortLabel (&D->Parts[I]);
      if ((Label != NULL) && (Sw > 10)) {
        Lw = (INT32)UiTextWidth (&gFontUiSm, Label);
        if (Lw + 12 <= Sw) {
          UiTextOut (
            Px, W, H,
            Sx + (Sw - Lw) / 2, By + (Bh / 2) + 5,
            Label, &gFontUiSm,
            D->Parts[I].IsGap ? T->TextDisabled : TextColorOn (Col)
            );
        }
      }
    }
  }

  UiSetClip (mPaneX, mPaneY, mPaneW, mPaneH);
  UiStrokeRound (Px, W, H, Bx, By, Bw, Bh, 6, T->ControlBorder, 255);

  //
  // Legend under the bar: colour dot + name + size, wrapped.
  //
  X     = Bx;
  LineY = By + Bh + 10;
  First = TRUE;
  for (I = 0; I < D->PartCount; I++) {
    SizeStr (Size, sizeof (Size), MultU64x32 (D->Parts[I].Blocks, D->BlockSize));
    UnicodeSPrint (Txt, sizeof (Txt), L"%s \x2022 %s", D->Parts[I].Name, Size);
    Tw = (INT32)UiTextWidth (&gFontUiSm, Txt);

    if (!First && (X + 8 + 6 + Tw > Bx + Bw)) {
      LineY += 20;
      X     = Bx;
    }

    if (X + 8 + 6 + Tw > Bx + Bw) {
      //
      // Too wide even on a fresh line: truncate in place.
      //
      Tw = Bx + Bw - X - 14;
      if (Tw < 20) {
        break;
      }
    }

    Col = mPartPal[D->Parts[I].Color % ARRAY_SIZE (mPartPal)];
    if (D->Parts[I].IsGap) {
      UiStrokeRound (Px, W, H, X, LineY, 8, 8, 2, T->TextDisabled, 170);
    } else {
      UiFillRound (Px, W, H, X, LineY, 8, 8, 2, Col, 255);
    }

    UiTextOutClipped (
      Px, W, H, X + 14, LineY - 5, Tw,
      Txt, &gFontUiSm, T->TextSecondary, TRUE, 18
      );

    X     += 8 + 6 + Tw + 18;
    First = FALSE;
  }

  return CardH;
}

STATIC
VOID
PaintTooltip (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     DISK_INFO        *D,
  IN     UINTN            Seg
  )
{
  CONST PART_INFO  *Part;
  CHAR16           Txt[200];
  CHAR16           Size[24];
  INT32            Tw;
  INT32            Bw;
  INT32            Bh;
  INT32            Bx;
  INT32            By;

  if (Seg >= D->PartCount) {
    return;
  }

  Part = &D->Parts[Seg];
  SizeStr (Size, sizeof (Size), MultU64x32 (Part->Blocks, D->BlockSize));
  if (Part->IsGap) {
    UnicodeSPrint (Txt, sizeof (Txt), L"Unallocated  \x2022  %s", Size);
  } else if (Part->Vol.HasFs) {
    UnicodeSPrint (
      Txt,
      sizeof (Txt),
      L"%s  \x2022  %s  \x2022  %s  \x2022  LBA %lu - %lu",
      Part->Name,
      Part->Vol.FsType,
      Size,
      Part->StartLba,
      Part->StartLba + Part->Blocks - 1
      );
  } else {
    UnicodeSPrint (
      Txt,
      sizeof (Txt),
      L"%s  \x2022  %s  \x2022  LBA %lu - %lu",
      Part->Name,
      Size,
      Part->StartLba,
      Part->StartLba + Part->Blocks - 1
      );
  }

  Tw = (INT32)UiTextWidth (&gFontUiSm, Txt);
  Bw = Tw + 20;
  Bh = 26;
  Bx = mMouseX + 14;
  By = mBarY + mBarH + 10;

  if (Bx + Bw > mPaneX + mPaneW - 6) {
    Bx = mPaneX + mPaneW - 6 - Bw;
  }

  UiFillRound (Px, W, H, Bx, By, Bw, Bh, 5, T->TooltipBg, 255);
  UiStrokeRound (Px, W, H, Bx, By, Bw, Bh, 5, T->ControlBorder, 255);
  UiTextOut (Px, W, H, Bx + 10, By + Bh / 2 + 5, Txt, &gFontUiSm, T->TextPrimary);
}

// ---------------------------------------------------------------------------
// Info card ("key: value" rows)
// ---------------------------------------------------------------------------

STATIC
INT32
PaintInfoCard (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     INT32            X0,
  IN     INT32            Y,
  IN     INT32            PW,
  IN     CONST CHAR16     *Title,
  IN     CONST CHAR16     **Labels,
  IN     CONST CHAR16     **Values,
  IN     UINTN            Count
  )
{
  INT32  CardH;
  UINTN  I;

  CardH = 46 + (INT32)(Count * INFO_H) + 10;

  UiFillRound (Px, W, H, X0, Y, PW, CardH, 8, T->CardBg, 255);
  UiStrokeRound (Px, W, H, X0, Y, PW, CardH, 8, T->ControlBorder, 255);
  UiTextOut (Px, W, H, X0 + 16, Y + 26, Title, &gFontUiMd, T->TextPrimary);

  for (I = 0; I < Count; I++) {
    if ((I & 1) != 0) {
      UiFillRect (Px, W, H, X0 + 8, Y + 36 + (INT32)(I * INFO_H), PW - 16, INFO_H, T->WindowBgAlt);
    }

    UiTextOut (Px, W, H, X0 + 16, Y + 54 + (INT32)(I * INFO_H), Labels[I], &gFontUiSm, T->TextSecondary);
    UiTextOutClipped (
      Px, W, H,
      X0 + 160, Y + 36 + (INT32)(I * INFO_H), PW - 176,
      Values[I], &gFontUiSm, T->TextPrimary, TRUE, INFO_H
      );
  }

  return CardH;
}

// ---------------------------------------------------------------------------
// Detail views
// ---------------------------------------------------------------------------

STATIC
VOID
PaintDiskView (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     UINTN            Idx
  )
{
  DISK_INFO       *D;
  INT32           X0;
  INT32           PW;
  INT32           Y;
  INT32           C[6];
  INT32           Tw;
  UINTN           I;
  UINTN           K;
  CHAR16          Title[48];
  CHAR16          Sub[200];
  CHAR16          Txt[64];
  CHAR16          VBlock[24];
  CHAR16          VLba[40];
  CHAR16          VStyle[64];
  CHAR16          VAttr[80];
  CHAR16          VSize[24];
  CONST CHAR16    *Labels[8];
  CONST CHAR16    *Values[8];

  D  = &mDisks[Idx];
  X0 = mPaneX + 22;
  PW = mPaneW - 44;
  Y  = mPaneY + 14 - mScrollR;

  UnicodeSPrint (Title, sizeof (Title), L"Disk %u", (UINT32)Idx);
  SizeStr (VSize, sizeof (VSize), MultU64x32 (D->LbaCount, D->BlockSize));
  UnicodeSPrint (
    Sub,
    sizeof (Sub),
    L"%s  \x2022  %s  \x2022  %s  \x2022  %s",
    D->Alias,
    D->Iface,
    D->Style,
    VSize
    );

  UiTextOut (Px, W, H, X0, Y + 14, Title, &gFontUiMd, T->TextPrimary);
  UiTextOutClipped (Px, W, H, X0, Y + 24, PW, Sub, &gFontUiSm, T->TextSecondary, FALSE, 16);
  Y += 52;

  Y += PaintLayoutBar (Px, W, H, T, D, X0, Y, PW) + 16;

  //
  // Partition table.
  //
  if (D->PartCount > 0) {
    UnicodeSPrint (Txt, sizeof (Txt), L"Partitions");
    UiTextOut (Px, W, H, X0, Y + 16, Txt, &gFontUiMd, T->TextPrimary);
    UnicodeSPrint (Txt, sizeof (Txt), L"%u entries", (UINT32)D->PartCount);
    Tw = (INT32)UiTextWidth (&gFontUiSm, Txt);
    UiTextOut (Px, W, H, X0 + PW - Tw, Y + 16, Txt, &gFontUiSm, T->TextSecondary);
    Y += 28;

    TableCols (X0, PW, C);

    UiTextOut (Px, W, H, C[0], Y + 14, L"#", &gFontUiSm, T->TextDisabled);
    UiTextOut (Px, W, H, C[1], Y + 14, L"Partition", &gFontUiSm, T->TextDisabled);
    UiTextOut (Px, W, H, C[2], Y + 14, L"File system", &gFontUiSm, T->TextDisabled);

    if (C[3] < C[4]) {
      UiTextOut (Px, W, H, C[3], Y + 14, L"Label", &gFontUiSm, T->TextDisabled);
    }

    UiTextOut (Px, W, H, C[4], Y + 14, L"In use", &gFontUiSm, T->TextDisabled);
    UiTextOut (Px, W, H, C[5] - (INT32)UiTextWidth (&gFontUiSm, L"Size"), Y + 14, L"Size", &gFontUiSm, T->TextDisabled);
    Y += 22;
    UiLine (Px, W, H, X0, Y, X0 + PW, Y, T->Divider, 1);

    for (I = 0; I < D->PartCount; I++) {
      Y++;
      PaintPartRow (Px, W, H, T, C, &D->Parts[I], Y, D->BlockSize);
      Y += ROW_H;
      UiLine (Px, W, H, X0, Y, X0 + PW, Y, T->Divider, 1);
    }
  } else {
    UiTextOut (
      Px, W, H, X0, Y + 16,
      L"No partition table - the whole disk is one unformatted range.",
      &gFontUiSm, T->TextSecondary
      );
  }

  Y += 20;

  //
  // Disk details card.
  //
  UnicodeSPrint (VBlock, sizeof (VBlock), L"%u bytes", D->BlockSize);
  UnicodeSPrint (VLba, sizeof (VLba), L"%lu", D->LbaCount);
  if (D->Style[0] == L'G' && D->GuidText[0] != 0) {
    UnicodeSPrint (VStyle, sizeof (VStyle), L"%s \x2022 %s", D->Style, D->GptValid ? L"CRC ok" : L"CRC bad");
  } else {
    StrCpyS (VStyle, sizeof (VStyle) / sizeof (CHAR16), D->Style);
  }

  VAttr[0] = 0;
  if (D->ReadOnly) {
    StrCatS (VAttr, sizeof (VAttr) / sizeof (CHAR16), L"Read-only");
  }

  if (D->Removable) {
    if (VAttr[0] != 0) {
      StrCatS (VAttr, sizeof (VAttr) / sizeof (CHAR16), L" \x2022 ");
    }

    StrCatS (VAttr, sizeof (VAttr) / sizeof (CHAR16), L"Removable");
  }

  if (VAttr[0] == 0) {
    StrCpyS (VAttr, sizeof (VAttr) / sizeof (CHAR16), L"Fixed, writable");
  }

  K       = 0;
  Labels[K] = L"Device path";
  Values[K] = D->PathText;
  K++;
  Labels[K] = L"Interface";
  Values[K] = D->Iface;
  K++;
  Labels[K] = L"Block size";
  Values[K] = VBlock;
  K++;
  Labels[K] = L"LBA count";
  Values[K] = VLba;
  K++;
  Labels[K] = L"Partition style";
  Values[K] = VStyle;
  K++;

  if ((D->Style[0] == L'G') && (D->GuidText[0] != 0)) {
    Labels[K] = L"Disk GUID";
    Values[K] = D->GuidText;
    K++;
  }

  Labels[K] = L"Attributes";
  Values[K] = VAttr;
  K++;

  Y += PaintInfoCard (Px, W, H, T, X0, Y, PW, L"Disk details", Labels, Values, K) + 8;

  mMaxScrollR = (Y + mScrollR > mPaneY + mPaneH) ? (Y + mScrollR - mPaneY - mPaneH) : 0;
}

STATIC
VOID
PaintVolView (
  IN OUT UINT32           *Px,
  IN     UINT32           W,
  IN     UINT32           H,
  IN     CONST UI_THEME   *T,
  IN     UINTN            Idx
  )
{
  FS_INFO         *F;
  INT32           X0;
  INT32           PW;
  INT32           Y;
  INT32           CardH;
  INT32           Bx;
  INT32           By;
  INT32           Bw;
  INT32           Bh;
  INT32           Tw;
  UINT64          Used;
  UINT64          UsedW;
  CHAR16          Title[96];
  CHAR16          Sub[200];
  CHAR16          Txt[128];
  CHAR16          VTotal[24];
  CHAR16          VFree[24];
  CHAR16          VBlock[24];
  CHAR16          VAccess[24];
  CONST CHAR16    *Labels[6];
  CONST CHAR16    *Values[6];
  UINTN           K;

  F  = &mVols[Idx];
  X0 = mPaneX + 22;
  PW = mPaneW - 44;
  Y  = mPaneY + 14 - mScrollR;

  if (F->Vol.Label[0] != 0) {
    StrCpyS (Title, sizeof (Title) / sizeof (CHAR16), F->Vol.Label);
  } else {
    StrCpyS (Title, sizeof (Title) / sizeof (CHAR16), L"File system");
  }

  SizeStr (VTotal, sizeof (VTotal), F->Vol.TotalBytes);
  UnicodeSPrint (Sub, sizeof (Sub), L"%s  \x2022  %s  \x2022  %s", F->Alias, F->Vol.FsType, VTotal);

  UiTextOut (Px, W, H, X0, Y + 14, Title, &gFontUiMd, T->TextPrimary);
  UiTextOutClipped (Px, W, H, X0, Y + 24, PW, Sub, &gFontUiSm, T->TextSecondary, FALSE, 16);
  Y += 52;

  //
  // Capacity card.
  //
  CardH = 108;
  UiFillRound (Px, W, H, X0, Y, PW, CardH, 8, T->CardBg, 255);
  UiStrokeRound (Px, W, H, X0, Y, PW, CardH, 8, T->ControlBorder, 255);
  UiTextOut (Px, W, H, X0 + 16, Y + 24, L"Capacity", &gFontUiSm, T->TextSecondary);

  Bx = X0 + 16;
  By = Y + 34;
  Bw = PW - 32;
  Bh = 34;
  UiFillRound (Px, W, H, Bx, By, Bw, Bh, 6, T->Dark ? UI_RGB (40, 44, 54) : UI_RGB (210, 216, 226), 255);

  if (F->Vol.TotalBytes > 0) {
    Used   = F->Vol.TotalBytes - F->Vol.FreeBytes;
    UsedW  = DivU64x64Remainder (MultU64x32 (Used, (UINT32)Bw), F->Vol.TotalBytes, NULL);
    if ((Used > 0) && (UsedW < 2)) {
      UsedW = 2;
    }

    if (UsedW > (UINT64)Bw) {
      UsedW = (UINT64)Bw;
    }

    UiFillRound (Px, W, H, Bx, By, (INT32)UsedW, Bh, 6, mPartPal[CL_DATA], 255);
    UiStrokeRound (Px, W, H, Bx, By, Bw, Bh, 6, T->ControlBorder, 255);

    SizeStr (VFree, sizeof (VFree), F->Vol.FreeBytes);
    {
      CHAR16  VUsed[24];

      SizeStr (VUsed, sizeof (VUsed), Used);
      UnicodeSPrint (
        Txt,
        sizeof (Txt),
        L"%s used of %s  \x2022  %s free",
        VUsed,
        VTotal,
        VFree
        );
    }

    UiTextOut (Px, W, H, Bx, By + Bh + 22, Txt, &gFontUiSm, T->TextSecondary);
  } else {
    UiStrokeRound (Px, W, H, Bx, By, Bw, Bh, 6, T->ControlBorder, 255);
    UiTextOut (Px, W, H, Bx + 8, By + (Bh / 2) + 5, L"Size reported as zero", &gFontUiSm, T->TextDisabled);
  }

  Y += CardH + 16;

  //
  // Volume details card.
  //
  UnicodeSPrint (VBlock, sizeof (VBlock), L"%u bytes", F->Vol.FsBlockSize);
  StrCpyS (VAccess, sizeof (VAccess) / sizeof (CHAR16), L"Read / write");

  K       = 0;
  Labels[K] = L"File system";
  Values[K] = F->Vol.FsType;
  K++;
  Labels[K] = L"Volume label";
  Values[K] = (F->Vol.Label[0] != 0) ? F->Vol.Label : L"(none)";
  K++;
  Labels[K] = L"Alias";
  Values[K] = F->Alias;
  K++;
  Labels[K] = L"Block size";
  Values[K] = VBlock;
  K++;
  Labels[K] = L"Access";
  Values[K] = VAccess;
  K++;
  Labels[K] = L"Device path";
  Values[K] = F->PathText;
  K++;

  Y += PaintInfoCard (Px, W, H, T, X0, Y, PW, L"Volume details", Labels, Values, K) + 8;

  mMaxScrollR = (Y + mScrollR > mPaneY + mPaneH) ? (Y + mScrollR - mPaneY - mPaneH) : 0;
  (void)Tw;
}

// ---------------------------------------------------------------------------
// Paint
// ---------------------------------------------------------------------------

STATIC
VOID
Paint (
  IN GOOD_EFI_UI_WINDOW  Window
  )
{
  UINT32           *Px;
  UINT32           W;
  UINT32           H;
  CONST UI_THEME   *T;

  if (EFI_ERROR (UiGetBuffer (Window, &Px, &W, &H))) {
    return;
  }

  mWinW = W;
  T = UiThemeRef ();

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  PaintTopBar (Px, W, H, T);
  PaintList (Px, W, H, T);

  //
  // Right pane.
  //
  mPaneX = DmListW () + 1;
  mPaneY = TOP_H + 1;
  mPaneW = (INT32)W - DmListW () - 1;
  mPaneH = (INT32)H - TOP_H - 1 - UI_STATUS_H;

  UiFillRect (Px, W, H, mPaneX, mPaneY, mPaneW, mPaneH, T->WindowBg);
  mScrollR = ClampI (mScrollR, 0, mMaxScrollR);

  UiSetClip (mPaneX, mPaneY, mPaneW, mPaneH);
  mBarValid = FALSE;

  if ((mSel >= 0) && ((UINTN)mSel < mDiskCount)) {
    PaintDiskView (Px, W, H, T, (UINTN)mSel);
  } else if (mSel >= (INT32)mDiskCount) {
    PaintVolView (Px, W, H, T, (UINTN)mSel - mDiskCount);
  } else {
    UiTextOut (Px, W, H, mPaneX + mPaneW / 2 - 120, mPaneY + mPaneH / 2, L"No disks found", &gFontUiMd, T->TextSecondary);
    UiTextOut (
      Px, W, H,
      mPaneX + mPaneW / 2 - 168, mPaneY + mPaneH / 2 + 26,
      L"Attach a disk image to the emulator and press Refresh.",
      &gFontUiSm, T->TextDisabled
      );
  }

  if (mBarValid && (mHoverSeg >= 0) && (mMouseX >= 0) && ((UINTN)mSel < mDiskCount)) {
    PaintTooltip (Px, W, H, T, &mDisks[mSel], (UINTN)mHoverSeg);
  }

  UiSetClip (0, 0, 0, 0);

  UiScrollBar (
    Px, W, H,
    (INT32)W - 8, mPaneY + 4, mPaneH - 8,
    (UINT32)mScrollR,
    (UINT32)(mMaxScrollR + mPaneH),
    (UINT32)mPaneH
    );

  if (mFocus == FOCUS_PANE) {
    UiStrokeRound (Px, W, H, mPaneX, mPaneY, mPaneW - 1, mPaneH - 1, 0, T->Accent, 160);
  }

  //
  // Status strip: what is selected, and the keyboard contract.
  //
  {
    CHAR16   Status[128];
    CHAR16   SizeTxt[24];
    FS_INFO  *Fs;

    Status[0] = 0;
    if ((mSel >= 0) && ((UINTN)mSel < mDiskCount)) {
      SizeStr (SizeTxt, sizeof (SizeTxt), mDisks[mSel].LbaCount * mDisks[mSel].BlockSize);
      UnicodeSPrint (
        Status, sizeof (Status),
        L"Disk %u - %s - %s", (UINT32)mSel, mDisks[mSel].Style, SizeTxt
        );
    } else if ((mSel >= (INT32)mDiskCount) && ((UINTN)mSel < (UINTN)(mDiskCount + mVolCount))) {
      Fs = &mVols[mSel - mDiskCount];
      SizeStr (SizeTxt, sizeof (SizeTxt), Fs->Vol.TotalBytes);
      UnicodeSPrint (
        Status, sizeof (Status),
        L"%s - %s - %s",
        (Fs->Vol.Label[0] != 0) ? Fs->Vol.Label : L"File system",
        Fs->Vol.FsType,
        SizeTxt
        );
    } else if ((mDiskCount + mVolCount) == 0) {
      StrCpyS (Status, ARRAY_SIZE (Status), L"No devices found");
    }

    UiStatusBar (
      Px, W, H, T, Status,
      (mFocus == FOCUS_LIST)
        ? L"Tab pane  \x2022  Up/Dn select  \x2022  F5 refresh  \x2022  F10 exit"
        : L"Tab list  \x2022  Up/Dn scroll  \x2022  F5 refresh  \x2022  F10 exit"
      );
  }
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
DmWndProc (
  IN     GOOD_EFI_UI_WINDOW  Window,
  IN     VOID             *Context,
  IN OUT GOOD_EFI_UI_EVENT   *Event
  )
{
  UINT32  Wd;
  UINT32  Ht;
  INT32   Bx;
  INT32   By;
  INT32   Row;
  INT32   Seg;
  INT32   Rows;
  INT32   Before;
  UINTN   I;
  BOOLEAN Dirty;

  (void)Context;
  Wd = 960;
  Ht = 640;

  switch (Event->Type) {
    case WM_PAINT:
      Paint (Window);
      break;

    case WM_SIZE:
      mMaxScrollL = 0;
      mMaxScrollR = 0;
      UiInvalidateAll (Window);
      break;

    case WM_MOUSE_MOVE:
      Wd = 0;
      Ht = 0;
      UiGetGeometry (Window, NULL, NULL, &Wd, &Ht, NULL);
      mMouseX = Event->X;
      mMouseY = Event->Y;

      Dirty = FALSE;

      RefreshRect (Wd, &Bx, &By);
      if (mHoverRefresh != UiPtInRect (Event->X, Event->Y, Bx, By, BTN_W, BTN_H)) {
        mHoverRefresh = !mHoverRefresh;
        Dirty         = TRUE;
      }

      Row = ListRowAt (Event->X, Event->Y);
      if (Row != mHoverRow) {
        mHoverRow = Row;
        Dirty     = TRUE;
      }

      Seg = -1;
      if (mBarValid &&
          ((UINTN)mSel < mDiskCount) &&
          (Event->X >= mBarX) && (Event->X < mBarX + mBarW) &&
          (Event->Y >= mBarY) && (Event->Y < mBarY + mBarH))
      {
        for (I = 0; I < mBarSegCount; I++) {
          if ((Event->X >= mBarSegX[I]) && (Event->X < mBarSegX[I] + mBarSegW[I])) {
            Seg = (INT32)I;
            break;
          }
        }
      }

      if (Seg != mHoverSeg) {
        mHoverSeg = Seg;
        Dirty     = TRUE;
      }

      if (Dirty) {
        UiInvalidateAll (Window);
      }

      break;

    case WM_MOUSE_LEAVE:
      if (mHoverRefresh || (mHoverRow != -1) || (mHoverSeg != -1)) {
        mHoverRefresh = FALSE;
        mHoverRow     = -1;
        mHoverSeg     = -1;
        mMouseX       = -1;
        UiInvalidateAll (Window);
      }

      break;

    case WM_MOUSE_DOWN:
      Wd = 0;
      Ht = 0;
      UiGetGeometry (Window, NULL, NULL, &Wd, &Ht, NULL);

      RefreshRect (Wd, &Bx, &By);
      if (UiPtInRect (Event->X, Event->Y, Bx, By, BTN_W, BTN_H)) {
        Rescan ();
        UiInvalidateAll (Window);
        break;
      }

      Row = ListRowAt (Event->X, Event->Y);
      if (Row >= 0) {
        mSel     = Row;
        mScrollR = 0;
        mFocus   = FOCUS_LIST;
        UiInvalidateAll (Window);
        break;
      }

      //
      // Clicking the detail pane gives it the keyboard focus (arrow keys
      // then scroll the pane instead of the list).
      //
      if ((Event->X >= DmListW ()) && (Event->Y >= TOP_H) && (mFocus != FOCUS_PANE)) {
        mFocus = FOCUS_PANE;
        UiInvalidateAll (Window);
      }

      break;

    case WM_MOUSE_WHEEL:
      if (Event->X < DmListW ()) {
        mScrollL = ClampI (mScrollL - (Event->Wheel * 48), 0, mMaxScrollL);
      } else {
        mScrollR = ClampI (mScrollR - (Event->Wheel * 64), 0, mMaxScrollR);
      }

      UiInvalidateAll (Window);
      break;

    case WM_KEY_DOWN:
      Wd = 0;
      Ht = 0;
      UiGetGeometry (Window, NULL, NULL, &Wd, &Ht, NULL);

      //
      // Tab (or Enter) moves the keyboard focus between the list and the
      // detail pane; F5 rescans the system; F10 closes the app.
      //
      if ((Event->Char == CHAR_TAB) || (Event->Char == CHAR_CARRIAGE_RETURN)) {
        mFocus = (mFocus == FOCUS_LIST) ? FOCUS_PANE : FOCUS_LIST;
        UiInvalidateAll (Window);
        break;
      }

      if (Event->Scan == SCAN_F5) {
        Rescan ();
        UiInvalidateAll (Window);
        break;
      }

      if (Event->Scan == SCAN_F10) {
        UiClose ();
        break;
      }

      if (mFocus == FOCUS_LIST) {
        //
        // Arrow keys walk the disk/volume list; the detail pane is reset
        // to its top whenever a new row is highlighted.
        //
        Rows = (INT32)(mDiskCount + mVolCount);
        if (Rows == 0) {
          break;
        }

        Before = mSel;
        switch (Event->Scan) {
          case SCAN_UP:
            mSel = (mSel <= 0) ? 0 : (mSel - 1);
            break;
          case SCAN_DOWN:
            mSel = (mSel + 1 >= Rows) ? (Rows - 1) : (mSel + 1);
            break;
          case SCAN_HOME:
            mSel = 0;
            break;
          case SCAN_END:
            mSel = Rows - 1;
            break;
          case SCAN_PAGE_UP:
            mSel -= (INT32)(((INT32)Ht - TOP_H - UI_STATUS_H - 10) / ITEM_H);
            if (mSel < 0) {
              mSel = 0;
            }

            break;
          case SCAN_PAGE_DOWN:
            mSel += (INT32)(((INT32)Ht - TOP_H - UI_STATUS_H - 10) / ITEM_H);
            if (mSel > Rows - 1) {
              mSel = Rows - 1;
            }

            break;
          default:
            break;
        }

        if (mSel != Before) {
          mScrollR = 0;
          EnsureSelVisible ((INT32)Ht);
          UiInvalidateAll (Window);
        }
      } else {
        Before        = mScrollR;
        switch (Event->Scan) {
          case SCAN_UP:
            mScrollR -= 48;
            break;
          case SCAN_DOWN:
            mScrollR += 48;
            break;
          case SCAN_PAGE_UP:
            mScrollR -= ((mPaneH - 60) > 40) ? (mPaneH - 60) : 40;
            break;
          case SCAN_PAGE_DOWN:
            mScrollR += ((mPaneH - 60) > 40) ? (mPaneH - 60) : 40;
            break;
          case SCAN_HOME:
            mScrollR = 0;
            break;
          case SCAN_END:
            mScrollR = mMaxScrollR;
            break;
          default:
            break;
        }

        mScrollR = ClampI (mScrollR, 0, mMaxScrollR);
        if (mScrollR != Before) {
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
  Rescan ();

  return UiRun (
           ImageHandle,
           L"Disk Management",
           960,
           640,
           GOOD_EFI_WS_RESIZABLE,
           DmWndProc,
           NULL
           );
}
