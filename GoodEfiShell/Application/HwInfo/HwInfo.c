/** @file
  HwInfo - device inspector for the GoodEfiShell desktop.

  Enumerates what the UEFI environment exposes through its installed
  protocols: PCI functions (EFI_PCI_IO_PROTOCOL config space + BAR sizes),
  USB functions (EFI_USB_IO_PROTOCOL descriptors and strings), block
  devices (EFI_BLOCK_IO_PROTOCOL / EFI_DISK_INFO_PROTOCOL), file system
  volumes, graphics output (GOP), network interfaces (SNP), input devices,
  platform services (RTC, watchdog, reset, serial, firmware volumes),
  SMBIOS records, the firmware/CPU/memory-map "Platform" page and a raw
  "all handles + installed protocols" view.

  Layout: category chips on top, device list on the left, scrollable
  property panel on the right, status bar on the bottom.
  Keys: Up/Down select device, Left/Right switch category, PgUp/PgDn and
  the mouse wheel scroll the detail panel, F5 rescans, F2 writes a text
  report to fs0:\HwInfo.txt, F10 / Esc quit.
  The PCI page carries a raw config-space viewer and byte editor: Enter or
  double-click on a function opens it; arrows move the cursor, two typed
  hex digits write that byte through PciIo and re-read the row so the
  display shows what the hardware kept, R reloads, Esc closes.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Pi/PiFirmwareVolume.h>            // EFI_FVB_ATTRIBUTES_2 (FirmwareVolumeBlock.h needs it first)
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <Protocol/DevicePath.h>
#include <Protocol/DevicePathToText.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskInfo.h>
#include <Protocol/PciIo.h>
#include <Protocol/UsbIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleNetwork.h>
#include <Protocol/Ip4Config2.h>
#include <Protocol/SimpleTextInEx.h>
#include <Protocol/SimplePointer.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/SerialIo.h>
#include <Protocol/RealTimeClock.h>
#include <Protocol/WatchdogTimer.h>
#include <Protocol/Reset.h>
#include <Protocol/Metronome.h>
#include <Protocol/FirmwareVolumeBlock.h>
#include <Protocol/Smbios.h>
#include <Protocol/Cpu.h>
#include <Protocol/CpuIo2.h>
#include <Protocol/Timer.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DriverBinding.h>
#include <Protocol/ComponentName2.h>
#include <Guid/FileSystemInfo.h>
#include <IndustryStandard/SmBios.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <UiLib.h>
#include <Protocol/GoodEfiUiProtocol.h>

//
// Geometry
//
#define HW_CHIP_H      38
#define HW_STATUS_H    UI_STATUS_H
#define HW_ROW_H       36     // device list row
#define HW_INFO_ROW_H  24     // detail row

//
// Model sizes. The static table is a few MB of BSS; the loader maps it
// lazily and the pages stay untouched for categories never scanned.
//
#define HW_MAX_DEV     72
#define HW_MAX_ROWS    18
#define HW_KEY_W       24
#define HW_VAL_W       96

typedef struct {
  CHAR16  Key[HW_KEY_W];
  CHAR16  Val[HW_VAL_W];
} HW_ROW;

typedef struct {
  CHAR16  Title[72];
  CHAR16  Sub[HW_VAL_W];
  UINTN   RowCount;
  HW_ROW  Rows[HW_MAX_ROWS];
} HW_DEV;

typedef struct {
  CONST CHAR16  *Name;
  UINTN         Count;
  HW_DEV        Dev[HW_MAX_DEV];
} HW_CAT;

typedef enum {
  HW_PLAT = 0,
  HW_MEM,
  HW_PCI,
  HW_USB,
  HW_BLOCK,
  HW_FS,
  HW_VIDEO,
  HW_NET,
  HW_INPUT,
  HW_SERV,
  HW_SMBIOS,
  HW_HANDLES,
  HW_CAT_COUNT
} HW_CAT_ID;

//
// The device model lives in runtime-allocated memory: the static form
// would bloat the .data section past 3 MB and the image loader on some
// hosts refuses such images.
//
STATIC HW_CAT     *mCat = NULL;

//
// Chip / report labels for each category.
//
STATIC CONST CHAR16  *mChipName[HW_CAT_COUNT] = {
  L"Platform", L"Memory", L"PCI", L"USB", L"Block", L"File Sys", L"Video",
  L"Network", L"Input", L"Services", L"SMBIOS", L"Handles"
};
STATIC UINTN      mCur     = HW_PLAT;
STATIC UINTN      mSel     = 0;
STATIC INTN       mScroll  = 0;
STATIC BOOLEAN    mQuit    = FALSE;
STATIC BOOLEAN    mBusy    = FALSE;
STATIC UINTN      mListTop = 0;
STATIC GOOD_EFI_UI_WINDOW  mWin;
STATIC CHAR16     mStatus[128];
STATIC CHAR16     mStatusBase[128];
STATIC CHAR16     mReportMsg[128];

//
// PciIo handles behind the PCI page list.  mPciN stays in sync with the
// device count, so a row index is also the mPciH index for the config
// space editor.
//
STATIC EFI_HANDLE  mPciH[HW_MAX_DEV];
STATIC UINTN       mPciN = 0;

//
// Curated protocol-GUID matrix used by the Handles page and the
// "Protocols" row of every device.
//
typedef struct {
  EFI_GUID          *Guid;
  CONST CHAR16      *Name;
  UINTN             Count;
  EFI_HANDLE        *Handles;
} HW_GENTRY;

STATIC HW_GENTRY  mGens[] = {
  { &gEfiDevicePathProtocolGuid,             L"DevicePath",          0, NULL },
  { &gEfiFirmwareVolumeBlockProtocolGuid,    L"FirmwareVolumeBlock", 0, NULL },
  { &gEfiSimpleFileSystemProtocolGuid,       L"SimpleFileSystem",    0, NULL },
  { &gEfiBlockIoProtocolGuid,                L"BlockIo",             0, NULL },
  { &gEfiDiskInfoProtocolGuid,               L"DiskInfo",            0, NULL },
  { &gEfiPciIoProtocolGuid,                  L"PciIo",               0, NULL },
  { &gEfiUsbIoProtocolGuid,                  L"UsbIo",               0, NULL },
  { &gEfiGraphicsOutputProtocolGuid,         L"GraphicsOutput",      0, NULL },
  { &gEfiSimpleNetworkProtocolGuid,          L"SimpleNetwork",       0, NULL },
  { &gEfiIp4Config2ProtocolGuid,             L"Ip4Config2",          0, NULL },
  { &gEfiSimpleTextInProtocolGuid,           L"SimpleTextInput",     0, NULL },
  { &gEfiSimpleTextInputExProtocolGuid,      L"TextInputEx",         0, NULL },
  { &gEfiSimplePointerProtocolGuid,          L"SimplePointer",       0, NULL },
  { &gEfiAbsolutePointerProtocolGuid,        L"AbsolutePointer",     0, NULL },
  { &gEfiSerialIoProtocolGuid,               L"SerialIo",            0, NULL },
  { &gEfiRealTimeClockArchProtocolGuid,      L"RealTimeClock",       0, NULL },
  { &gEfiWatchdogTimerArchProtocolGuid,      L"WatchdogTimer",       0, NULL },
  { &gEfiResetArchProtocolGuid,              L"Reset",               0, NULL },
  { &gEfiMetronomeArchProtocolGuid,          L"Metronome",           0, NULL },
  { &gEfiSmbiosProtocolGuid,                 L"Smbios",              0, NULL },
  { &gEfiCpuArchProtocolGuid,                L"Cpu",                 0, NULL },
  { &gEfiCpuIo2ProtocolGuid,                 L"CpuIo2",              0, NULL },
  { &gEfiTimerArchProtocolGuid,              L"Timer",               0, NULL },
  { &gEfiLoadedImageProtocolGuid,            L"LoadedImage",         0, NULL },
  { &gEfiDriverBindingProtocolGuid,          L"DriverBinding",       0, NULL },
  { &gEfiComponentName2ProtocolGuid,         L"ComponentName2",      0, NULL },
  { &gGoodEfiUiProtocolGuid,                   L"GoodEfiUi",             0, NULL },
};

#define HW_GEN_COUNT  (sizeof (mGens) / sizeof (mGens[0]))

// ---------------------------------------------------------------------------
// Model helpers
// ---------------------------------------------------------------------------

STATIC
HW_DEV *
HwAddDev (
  IN HW_CAT_ID  Cat,
  IN CONST CHAR16  *TitleFmt OPTIONAL,
  ...
  )
{
  HW_CAT  *C;
  HW_DEV  *D;
  VA_LIST Args;

  if ((mCat == NULL) || (Cat >= HW_CAT_COUNT)) {
    return NULL;
  }

  C = &mCat[Cat];

  if (C->Count >= HW_MAX_DEV) {
    return NULL;
  }

  D = &C->Dev[C->Count++];
  ZeroMem (D, sizeof (*D));

  if (TitleFmt != NULL) {
    VA_START (Args, TitleFmt);
    UnicodeVSPrint (D->Title, sizeof (D->Title), TitleFmt, Args);
    VA_END (Args);
  }

  return D;
}

STATIC
VOID
HwRow (
  IN HW_DEV        *D,
  IN CONST CHAR16  *Key,
  IN CONST CHAR16  *Fmt,
  ...
  )
{
  VA_LIST  Args;

  if ((D == NULL) || (D->RowCount >= HW_MAX_ROWS)) {
    return;
  }

  UnicodeSPrint (D->Rows[D->RowCount].Key, HW_KEY_W * sizeof (CHAR16), L"%s", Key);
  VA_START (Args, Fmt);
  UnicodeVSPrint (D->Rows[D->RowCount].Val, HW_VAL_W * sizeof (CHAR16), Fmt, Args);
  VA_END (Args);
  D->RowCount++;
}

/// Split a long string into "Prefix n" value rows of up to 90 chars.
STATIC
VOID
HwSplitRows (
  IN HW_DEV        *D,
  IN CONST CHAR16  *Prefix,
  IN CONST CHAR16  *Text
  )
{
  UINTN   I;
  UINTN   N;
  UINTN   Part;

  if ((D == NULL) || (Text == NULL)) {
    return;
  }

  N    = StrLen (Text);
  Part = 0;

  for (I = 0; (I < N) && (D->RowCount < HW_MAX_ROWS); I += 90) {
    UINTN  Len = MIN (90, N - I);

    UnicodeSPrint (D->Rows[D->RowCount].Key, HW_KEY_W * sizeof (CHAR16), L"%s %u", Prefix, (UINT32)Part);
    CopyMem (D->Rows[D->RowCount].Val, Text + I, Len * sizeof (CHAR16));
    D->Rows[D->RowCount].Val[Len] = 0;
    D->RowCount++;
    Part++;
  }
}

/// Add the text device path of a handle as "Path 0..n" rows and use the
/// first 40 characters as the list-line subtitle.
STATIC
VOID
HwPathRows (
  IN HW_DEV        *D,
  IN EFI_HANDLE    Handle
  )
{
  VOID    *Dp;
  CHAR16  *Txt;

  if ((D == NULL) ||
      (gBS->HandleProtocol (Handle, &gEfiDevicePathProtocolGuid, &Dp) != EFI_SUCCESS))
  {
    return;
  }

  Txt = ConvertDevicePathToText (Dp, TRUE, FALSE);

  if (Txt != NULL) {
    UINTN  N = StrLen (Txt);

    if (N > 44) {
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"..%s", Txt + N - 42);
    } else {
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s", Txt);
    }

    HwSplitRows (D, L"Path", Txt);
    FreePool (Txt);
  }
}

/// List the matrix protocols installed on a handle.
STATIC
VOID
HwProtocolRows (
  IN HW_DEV        *D,
  IN EFI_HANDLE    Handle
  )
{
  UINTN  G;
  UINTN  I;

  for (G = 0; G < HW_GEN_COUNT; G++) {
    for (I = 0; I < mGens[G].Count; I++) {
      if (mGens[G].Handles[I] == Handle) {
        HwRow (D, mGens[G].Name, L"yes");
        break;
      }
    }
  }
}

STATIC
EFI_DEVICE_PATH_PROTOCOL *
HwDevPath (
  IN EFI_HANDLE  Handle
  )
{
  VOID  *Dp;

  if (gBS->HandleProtocol (Handle, &gEfiDevicePathProtocolGuid, &Dp) != EFI_SUCCESS) {
    return NULL;
  }

  return Dp;
}

STATIC
CONST CHAR16 *
HwDiskIfaceName (
  IN EFI_GUID  *Guid
  )
{
  if (CompareGuid (Guid, &gEfiDiskInfoIdeInterfaceGuid)) {
    return L"IDE";
  }

  if (CompareGuid (Guid, &gEfiDiskInfoScsiInterfaceGuid)) {
    return L"SCSI";
  }

  if (CompareGuid (Guid, &gEfiDiskInfoUsbInterfaceGuid)) {
    return L"USB";
  }

  if (CompareGuid (Guid, &gEfiDiskInfoAhciInterfaceGuid)) {
    return L"AHCI";
  }

  if (CompareGuid (Guid, &gEfiDiskInfoNvmeInterfaceGuid)) {
    return L"NVMe";
  }

  if (CompareGuid (Guid, &gEfiDiskInfoUfsInterfaceGuid)) {
    return L"UFS";
  }

  if (CompareGuid (Guid, &gEfiDiskInfoSdMmcInterfaceGuid)) {
    return L"SD/MMC";
  }

  return L"Unknown";
}

STATIC
VOID
HwMac (
  OUT CHAR16  *Buf,
  IN  UINTN   BufSize,
  IN  UINT8   *Mac,
  IN  UINTN   Len
  )
{
  UINTN  I;
  UINTN  Pos;

  Pos = 0;

  for (I = 0; (I < Len) && (Pos + 3 < BufSize / sizeof (CHAR16)); I++) {
    Pos += UnicodeSPrint (Buf + Pos, (BufSize / sizeof (CHAR16)) - Pos,
                          (I == 0) ? L"%02x" : L":%02x", Mac[I]);
  }
}

// ---------------------------------------------------------------------------
// Scanners
// ---------------------------------------------------------------------------

STATIC
VOID
HwScanPlatform (
  VOID
  )
{
  HW_DEV  *D;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  MaxLeaf;
  UINT32  MaxExt;
  CHAR16  Vendor[16];
  CHAR16  Brand[64];
  CHAR16  Feat[HW_VAL_W * sizeof (CHAR16)];
  UINTN   I;

  D = HwAddDev (HW_PLAT, L"Firmware");
  if (D != NULL) {
    HwRow (D, L"Vendor", L"%s", gST->FirmwareVendor);
    HwRow (D, L"Revision", L"0x%04x", gST->FirmwareRevision);
    HwRow (D, L"Sys table", L"rev %u.%u at %p",
           gST->Hdr.Revision >> 16, gST->Hdr.Revision & 0xFFFF, gST);
    HwRow (D, L"Config tables", L"%u", gST->NumberOfTableEntries);

    for (I = 0; (I < gST->NumberOfTableEntries) && (I < 8); I++) {
      HwRow (D, L"Table", L"%g", &gST->ConfigurationTable[I].VendorGuid);
    }
  }

  //
  // CPU
  //
  ZeroMem (Vendor, sizeof (Vendor));
  ZeroMem (Brand, sizeof (Brand));
  AsmCpuid (0, &MaxLeaf, &Ebx, &Ecx, &Edx);
  CopyMem (Vendor, &Ebx, 4);
  CopyMem ((CHAR8 *)Vendor + 4, &Edx, 4);
  CopyMem ((CHAR8 *)Vendor + 8, &Ecx, 4);

  D = HwAddDev (HW_PLAT, L"Processor");
  if (D == NULL) {
    return;
  }

  HwRow (D, L"Vendor", L"%s", Vendor);
  HwRow (D, L"Max leaf", L"0x%08x", MaxLeaf);

  if (MaxLeaf >= 1) {
    UINT32  Family;
    UINT32  Model;

    AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
    Family = ((Eax >> 8) & 0xF) + ((Eax >> 20) & 0xFF);
    Model  = ((Eax >> 4) & 0xF) | (((Eax >> 16) & 0xF) << 4);
    HwRow (D, L"Signature", L"F%u M%u S%u", Family, Model, Eax & 0xF);
    HwRow (D, L"APIC id", L"0x%02x", (Ebx >> 24) & 0xFF);

    Feat[0] = 0;

    {
      struct {
        UINT32       Bits;
        struct {
          UINT32       Bit;
          CONST CHAR16  *Name;
        } F[6];
      } Grp[2];
      UINTN  G;
      UINTN  K;

      Grp[0].Bits = Edx;
      Grp[0].F[0].Bit = BIT15;  Grp[0].F[0].Name = L"CMOV ";
      Grp[0].F[1].Bit = BIT23;  Grp[0].F[1].Name = L"MMX ";
      Grp[0].F[2].Bit = BIT25;  Grp[0].F[2].Name = L"SSE ";
      Grp[0].F[3].Bit = BIT26;  Grp[0].F[3].Name = L"SSE2 ";
      Grp[0].F[4].Bit = BIT9;   Grp[0].F[4].Name = L"APIC ";
      Grp[0].F[5].Bit = BIT0;   Grp[0].F[5].Name = NULL;

      Grp[1].Bits = Ecx;
      Grp[1].F[0].Bit = BIT0;   Grp[1].F[0].Name = L"SSE3 ";
      Grp[1].F[1].Bit = BIT19;  Grp[1].F[1].Name = L"SSE4.1 ";
      Grp[1].F[2].Bit = BIT20;  Grp[1].F[2].Name = L"SSE4.2 ";
      Grp[1].F[3].Bit = BIT27;  Grp[1].F[3].Name = L"X2APIC ";
      Grp[1].F[4].Bit = BIT28;  Grp[1].F[4].Name = L"AVX ";
      Grp[1].F[5].Bit = BIT0;   Grp[1].F[5].Name = NULL;

      for (G = 0; G < 2; G++) {
        for (K = 0; K < 5; K++) {
          if ((Grp[G].Bits & Grp[G].F[K].Bit) != 0) {
            UnicodeSPrint (
                            Feat + StrLen (Feat),
                            (ARRAY_SIZE (Feat) - StrLen (Feat)) * sizeof (CHAR16),
                            L"%s",
                            Grp[G].F[K].Name
                            );
          }
        }
      }
    }

    AsmCpuid (0x80000001, &Eax, &Ebx, &Ecx, &Edx);

    {
      struct {
        UINT32       Bit;
        CONST CHAR16  *Name;
      } X[] = {
        { BIT11, L"NX " },
        { BIT26, L"1GB page " },
        { BIT29, L"LongMode " },
      };
      UINTN  K;

      for (K = 0; K < ARRAY_SIZE (X); K++) {
        if ((Edx & X[K].Bit) != 0) {
          UnicodeSPrint (
                          Feat + StrLen (Feat),
                          (ARRAY_SIZE (Feat) - StrLen (Feat)) * sizeof (CHAR16),
                          L"%s",
                          X[K].Name
                          );
        }
      }
    }

    HwRow (D, L"Features", L"%s", Feat);
  }

  AsmCpuid (0x80000000, &MaxExt, &Ebx, &Ecx, &Edx);

  if (MaxExt >= 0x80000004) {
    UINT32  *B = (UINT32 *)Brand;

    AsmCpuid (0x80000002, B, B + 1, B + 2, B + 3);
    AsmCpuid (0x80000003, B + 4, B + 5, B + 6, B + 7);
    AsmCpuid (0x80000004, B + 8, B + 9, B + 10, B + 11);
    HwRow (D, L"Brand", L"%s", Brand);
  }

}

// ---------------------------------------------------------------------------
// Memory + SPD
// ---------------------------------------------------------------------------

///
/// Human readable size: B / KB / MB / GB with one decimal digit.
///
STATIC
VOID
HwSizeText (
  OUT CHAR16  *Buf,
  IN  UINTN   Chars,
  IN  UINT64  Bytes
  )
{
  UINT64  Mb;
  UINT64  Gb;
  UINT32  Frac;

  if (Bytes >= SIZE_1GB) {
    Mb   = RShiftU64 (Bytes, 20);
    Gb   = RShiftU64 (Mb, 10);
    Frac = (UINT32)DivU64x32 (MultU64x32 (Mb & 0x3FF, 10), 1024);
    UnicodeSPrint (Buf, Chars, L"%ld.%01u GB", Gb, Frac);
  } else if (Bytes >= SIZE_1MB) {
    UnicodeSPrint (Buf, Chars, L"%ld MB", RShiftU64 (Bytes, 20));
  } else if (Bytes >= SIZE_1KB) {
    UnicodeSPrint (Buf, Chars, L"%ld KB", RShiftU64 (Bytes, 10));
  } else {
    UnicodeSPrint (Buf, Chars, L"%ld B", Bytes);
  }
}

///
/// Copy the Index-th (1 based) SMBIOS string of the record whose string
/// area starts at StrArea. "(n/a)" when the index runs off the area.
///
STATIC
VOID
HwSmbiosStr (
  IN  CONST CHAR8          *StrArea,
  IN  SMBIOS_TABLE_STRING  Index,
  OUT CHAR16               *Buf,
  IN  UINTN                BufChars
  )
{
  CHAR8  *S;
  UINTN  Scanned;
  UINTN  I;

  Buf[0] = 0;

  if ((StrArea == NULL) || (Index == 0)) {
    return;
  }

  S       = (CHAR8 *)StrArea;
  Scanned = 0;

  while (Index > 1) {
    while ((*S != 0) && (Scanned < 4096)) {
      S++;
      Scanned++;
    }

    if (*S != 0) {
      return;                    // malformed area
    }

    S++;
    Scanned++;

    if (*S == 0) {
      return;                    // ran past the double-NUL terminator
    }

    Index--;
  }

  for (I = 0; (I < (BufChars - 1)) && (S[I] != 0); I++) {
    Buf[I] = (CHAR16)(UINT8)S[I];
  }

  Buf[I] = 0;
}

STATIC
CONST CHAR16 *
HwMemLocationName (
  IN UINT8  Value
  )
{
  switch (Value) {
    case 0x01: return L"System board";
    case 0x02: return L"Add-on card";
    case 0x03: return L"PCI-X card";
    case 0x04: return L"PCI Riser card";
    case 0x05: return L"RIM Riser card";
    case 0x06: return L"ABR Riser card";
    case 0x07: return L"CMO";
    default:   return L"Unknown";
  }
}

STATIC
CONST CHAR16 *
HwMemUseName (
  IN UINT8  Value
  )
{
  switch (Value) {
    case 0x01: return L"Hardware reserved";
    case 0x02: return L"System memory";
    case 0x03: return L"Cache memory";
    case 0x04: return L"Memory for slideshow";
    case 0x05: return L"Flash memory";
    case 0x06: return L"Non-volatile RAM";
    case 0x07: return L"Cache memory";
    default:   return L"Unknown";
  }
}

STATIC
CONST CHAR16 *
HwMemEccName (
  IN UINT8  Value
  )
{
  switch (Value) {
    case 0x01: return L"Other";
    case 0x02: return L"Unknown";
    case 0x03: return L"None";
    case 0x04: return L"Parity";
    case 0x05: return L"Single-bit ECC";
    case 0x06: return L"Multi-bit ECC";
    case 0x07: return L"CRC";
    default:   return L"Unknown";
  }
}

STATIC
CONST CHAR16 *
HwMemFormFactorName (
  IN UINT8  Value
  )
{
  switch (Value) {
    case 0x01: return L"Other";
    case 0x02: return L"Unknown";
    case 0x03: return L"SIMM";
    case 0x04: return L"SIP";
    case 0x05: return L"Chip";
    case 0x06: return L"DIP";
    case 0x07: return L"ZIP";
    case 0x08: return L"Proprietary card";
    case 0x09: return L"DIMM";
    case 0x0A: return L"TSOP";
    case 0x0B: return L"Row of chips";
    case 0x0C: return L"RIMM";
    case 0x0D: return L"SODIMM";
    case 0x0E: return L"SRIMM";
    case 0x0F: return L"FB-DIMM";
    case 0x10: return L"Die";
    case 0x11: return L"CAMM";
    case 0x12: return L"CUDIMM";
    case 0x13: return L"CSODIMM";
    default:   return L"Unknown";
  }
}

STATIC
CONST CHAR16 *
HwMemTypeName (
  IN UINT8  Value
  )
{
  switch (Value) {
    case 0x01: return L"Other";
    case 0x02: return L"Unknown";
    case 0x03: return L"DRAM";
    case 0x04: return L"EDRAM";
    case 0x05: return L"VRAM";
    case 0x06: return L"SRAM";
    case 0x07: return L"RAM";
    case 0x08: return L"ROM";
    case 0x09: return L"Flash";
    case 0x0A: return L"EEPROM";
    case 0x0B: return L"FEPROM";
    case 0x0C: return L"EPROM";
    case 0x0D: return L"CDRAM";
    case 0x0E: return L"3DRAM";
    case 0x0F: return L"SDRAM";
    case 0x10: return L"SGRAM";
    case 0x11: return L"RDRAM";
    case 0x12: return L"DDR";
    case 0x13: return L"DDR2";
    case 0x14: return L"DDR2 FB-DIMM";
    case 0x18: return L"DDR3";
    case 0x19: return L"FBD2";
    case 0x1A: return L"DDR4";
    case 0x1B: return L"LPDDR";
    case 0x1C: return L"LPDDR2";
    case 0x1D: return L"LPDDR3";
    case 0x1E: return L"LPDDR4";
    case 0x1F: return L"Logical non-volatile";
    case 0x20: return L"HBM";
    case 0x21: return L"HBM2";
    case 0x22: return L"DDR5";
    case 0x23: return L"LPDDR5";
    case 0x24: return L"HBM3";
    case 0x25: return L"MRDIMM";
    case 0x26: return L"LPDDR6";
    default:   return L"Unknown";
  }
}

///
/// Populated capacity of an SMBIOS type 17 device. Size semantics:
/// 0 = unknown, 0xFFFF = empty slot, bit15 selects KB vs MB, 0x7FFF means
/// the real value lives in ExtendedSize (MB).
///
STATIC
BOOLEAN
HwDimmSize (
  IN  SMBIOS_TABLE_TYPE17  *T17,
  OUT UINT64               *Bytes
  )
{
  if ((T17->Size == 0) || (T17->Size == 0xFFFF)) {
    return FALSE;
  }

  if ((T17->Size == 0x7FFF) &&
      (T17->Hdr.Length >= (UINT8)(OFFSET_OF (SMBIOS_TABLE_TYPE17, ExtendedSize) + sizeof (UINT32))))
  {
    *Bytes = MultU64x32 (T17->ExtendedSize, SIZE_1MB);
    return *Bytes != 0;
  }

  if ((T17->Size & 0x8000) != 0) {
    *Bytes = MultU64x32 ((UINT32)(T17->Size & 0x7FFF), SIZE_1KB);
  } else {
    *Bytes = MultU64x32 ((UINT32)T17->Size, SIZE_1MB);
  }

  return TRUE;
}

STATIC
VOID
HwScanMemory (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_SMBIOS_PROTOCOL        *Smbios;
  EFI_SMBIOS_HANDLE          SmbHandle;
  EFI_SMBIOS_TABLE_HEADER    *Rec;
  SMBIOS_TABLE_TYPE16        *T16;
  SMBIOS_TABLE_TYPE17        *T17;
  SMBIOS_TABLE_TYPE19        *T19;
  HW_DEV                     *D;
  HW_DEV                     *MapDev;
  UINT8                      *Map;
  UINTN                      MapSize;
  UINTN                      MdSize;
  UINTN                      Key;
  UINTN                      Desc;
  UINT32                     Attr;
  UINTN                      Count;
  EFI_MEMORY_DESCRIPTOR      *Md;
  UINT64                     Bytes;
  UINT64                     Total;
  UINT64                     Free;
  UINT64                     Loader;
  UINT64                     Rt;
  UINT64                     Acr;
  UINT64                     Nvs;
  UINT64                     Rsv;
  UINT64                     Mmio;
  UINT64                     PMem;
  UINT64                     DimmTotal;
  UINTN                      DimmCount;
  UINTN                      PopCount;
  UINT16                     MaxSpeed;
  UINT32                     Speed;
  UINT64                     StartA;
  UINT64                     EndA;
  CHAR16                     Sz[32];
  CHAR16                     Str[HW_VAL_W];
  CHAR16                     Loc[48];
  CHAR16                     Det[HW_VAL_W];

  //
  // EFI memory map summary: what the address space looks like right now.
  //
  Total = 0;
  Free  = 0;
  Map   = NULL;
  Count = 0;

  gBS->GetMemoryMap (&MapSize, NULL, NULL, NULL, NULL);
  Map = AllocatePool (MapSize + 2 * SIZE_4KB);

  MapDev = NULL;

  if (Map != NULL) {
    Loader = 0;
    Rt     = 0;
    Acr    = 0;
    Nvs    = 0;
    Rsv    = 0;
    Mmio   = 0;
    PMem   = 0;
    Key    = 0;
    MdSize = MapSize + 2 * SIZE_4KB;
    Desc   = 0;
    Attr   = 0;

    if (!EFI_ERROR (gBS->GetMemoryMap (&MdSize, (EFI_MEMORY_DESCRIPTOR *)Map, &Key, &Desc, &Attr)) &&
        (Desc > 0))
    {
      for (Count = 0; (Count * Desc) < MdSize; Count++) {
        Md    = (EFI_MEMORY_DESCRIPTOR *)(Map + (Count * Desc));
        Bytes = LShiftU64 (Md->NumberOfPages, 12);
        Total += Bytes;

        switch (Md->Type) {
          case EfiConventionalMemory:       Free   += Bytes; break;
          case EfiLoaderCode:
          case EfiLoaderData:               Loader += Bytes; break;
          case EfiRuntimeServicesCode:
          case EfiRuntimeServicesData:      Rt     += Bytes; break;
          case EfiACPIReclaimMemory:        Acr    += Bytes; break;
          case EfiACPIMemoryNVS:            Nvs    += Bytes; break;
          case EfiMemoryMappedIO:
          case EfiMemoryMappedIOPortSpace:
          case EfiPalCode:                  Mmio   += Bytes; break;
          case EfiPersistentMemory:         PMem   += Bytes; break;
          default:                          Rsv    += Bytes; break;
        }
      }

      D = HwAddDev (HW_MEM, L"System Memory");
      if (D != NULL) {
        MapDev = D;
        HwSizeText (Sz, sizeof (Sz), Total);
        UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s addressable", Sz);
        HwRow (D, L"Address space", L"%s", Sz);
        HwRow (D, L"Descriptors", L"%u", (UINT32)Count);
        HwSizeText (Sz, sizeof (Sz), Free);
        HwRow (D, L"Free (usable)", L"%s", Sz);
        HwSizeText (Sz, sizeof (Sz), Loader);
        HwRow (D, L"Loader", L"%s", Sz);
        HwSizeText (Sz, sizeof (Sz), Rt);
        HwRow (D, L"Runtime services", L"%s", Sz);
        HwSizeText (Sz, sizeof (Sz), Acr);
        HwRow (D, L"ACPI reclaimable", L"%s", Sz);
        HwSizeText (Sz, sizeof (Sz), Nvs);
        HwRow (D, L"ACPI NVS", L"%s", Sz);
        HwSizeText (Sz, sizeof (Sz), Rsv);
        HwRow (D, L"Reserved", L"%s", Sz);
        HwSizeText (Sz, sizeof (Sz), Mmio);
        HwRow (D, L"MMIO / ports", L"%s", Sz);

        if (PMem != 0) {
          HwSizeText (Sz, sizeof (Sz), PMem);
          HwRow (D, L"Persistent", L"%s", Sz);
        }
      }
    }

    FreePool (Map);
  }

  //
  // DIMM / SPD data: SMBIOS types 16 (array), 17 (device) and 19 (address
  // map) are what firmware parses from the module SPD EEPROMs at boot.
  //
  Smbios = NULL;
  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&Smbios);

  if (EFI_ERROR (Status) || (Smbios == NULL)) {
    D = HwAddDev (HW_MEM, L"DIMM / SPD");
    if (D != NULL) {
      HwRow (D, L"Source", L"EFI_SMBIOS_PROTOCOL %r", Status);
      HwRow (D, L"Info", L"no SPD data: this firmware publishes no SMBIOS tables");
    }

    return;
  }

  //
  // Pre-pass: totals over the populated modules.
  //
  DimmTotal = 0;
  DimmCount = 0;
  PopCount  = 0;
  MaxSpeed  = 0;

  SmbHandle = SMBIOS_HANDLE_PI_RESERVED;

  for ( ; ; ) {
    Status = Smbios->GetNext (Smbios, &SmbHandle, NULL, &Rec, NULL);

    if (EFI_ERROR (Status) || (Rec == NULL)) {
      break;
    }

    if ((Rec->Type != SMBIOS_TYPE_MEMORY_DEVICE) || (Rec->Length < 24)) {
      continue;
    }

    T17 = (SMBIOS_TABLE_TYPE17 *)Rec;
    DimmCount++;

    if (HwDimmSize (T17, &Bytes)) {
      PopCount++;
      DimmTotal += Bytes;
    }

    if ((T17->Speed != 0) && (T17->Speed != 0xFFFF) && (T17->Speed > MaxSpeed)) {
      MaxSpeed = T17->Speed;
    }
  }

  if ((MapDev != NULL) && (DimmCount > 0)) {
    HwSizeText (Sz, sizeof (Sz), DimmTotal);
    HwRow (MapDev, L"Modules", L"%u populated, %s total", (UINT32)PopCount, Sz);

    if (MaxSpeed != 0) {
      HwRow (MapDev, L"Module speed", L"%u MT/s", MaxSpeed);
    }
  } else if (MapDev != NULL) {
    HwRow (MapDev, L"SPD", L"no memory device records");
  }

  //
  // Detail pass: one device per array, module and address map record.
  //
  SmbHandle = SMBIOS_HANDLE_PI_RESERVED;

  while (mCat[HW_MEM].Count < (HW_MAX_DEV - 2)) {
    Status = Smbios->GetNext (Smbios, &SmbHandle, NULL, &Rec, NULL);

    if (EFI_ERROR (Status) || (Rec == NULL)) {
      break;
    }

    if (Rec->Type == SMBIOS_TYPE_PHYSICAL_MEMORY_ARRAY) {
      if (Rec->Length < OFFSET_OF (SMBIOS_TABLE_TYPE16, ExtendedMaximumCapacity)) {
        continue;
      }

      T16 = (SMBIOS_TABLE_TYPE16 *)Rec;
      D   = HwAddDev (HW_MEM, L"Memory Array 0x%04x", Rec->Handle);

      if (D == NULL) {
        break;
      }

      if (T16->MaximumCapacity == 0xFFFFFFFF) {
        Bytes = 0;    // "unknown"
      } else if ((T16->MaximumCapacity == 0x80000000) &&
                 (Rec->Length >= (UINT8)(OFFSET_OF (SMBIOS_TABLE_TYPE16, ExtendedMaximumCapacity) + sizeof (UINT64))))
      {
        Bytes = T16->ExtendedMaximumCapacity;
      } else if (T16->MaximumCapacity != 0x80000000) {
        Bytes = MultU64x32 (T16->MaximumCapacity, SIZE_1MB);
      } else {
        Bytes = 0;
      }

      if ((Bytes == 0) || (Bytes >= LShiftU64 (1, 50))) {
        //
        // Some firmwares (EmulatorPkg) put an "infinite" sentinel like
        // 0x3FFF... into ExtendedMaximumCapacity. Anything at or above
        // 1 PB of RAM is a sentinel, not a real memory array.
        //
        StrCpyS (Sz, ARRAY_SIZE (Sz), L"Unknown");
      } else {
        HwSizeText (Sz, sizeof (Sz), Bytes);
      }
      UnicodeSPrint (
                     D->Sub, sizeof (D->Sub), L"%s max, %u slots",
                     Sz, T16->NumberOfMemoryDevices
                     );
      HwRow (D, L"Location", L"%s", HwMemLocationName (T16->Location));
      HwRow (D, L"Use", L"%s", HwMemUseName (T16->Use));
      HwRow (D, L"ECC", L"%s", HwMemEccName (T16->MemoryErrorCorrection));
      HwRow (D, L"Max capacity", L"%s", Sz);
      HwRow (D, L"Slots", L"%u", T16->NumberOfMemoryDevices);
      continue;
    }

    if (Rec->Type == SMBIOS_TYPE_MEMORY_DEVICE) {
      if (Rec->Length < 24) {
        continue;
      }

      T17 = (SMBIOS_TABLE_TYPE17 *)Rec;
      HwSmbiosStr ((CHAR8 *)Rec + Rec->Length, T17->DeviceLocator, Loc, sizeof (Loc));

      if (Loc[0] != 0) {
        D = HwAddDev (HW_MEM, L"DIMM %s", Loc);
      } else {
        D = HwAddDev (HW_MEM, L"Memory Device 0x%04x", Rec->Handle);
      }

      if (D == NULL) {
        break;
      }

      if (HwDimmSize (T17, &Bytes)) {
        HwSizeText (Sz, sizeof (Sz), Bytes);
      } else if (T17->Size == 0xFFFF) {
        StrCpyS (Sz, ARRAY_SIZE (Sz), L"Empty");
      } else {
        StrCpyS (Sz, ARRAY_SIZE (Sz), L"Unknown");
      }

      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s %s", Sz, HwMemTypeName (T17->MemoryType));
      HwRow (D, L"Size", L"%s", Sz);
      HwRow (D, L"Form factor", L"%s", HwMemFormFactorName (T17->FormFactor));
      HwRow (D, L"Memory type", L"%s", HwMemTypeName (T17->MemoryType));
      HwRow (D, L"Total width", L"%u bits", T17->TotalWidth);

      if ((T17->DataWidth != 0) && (T17->TotalWidth > T17->DataWidth)) {
        HwRow (D, L"Data width", L"%u bits (ECC)", T17->DataWidth);
      } else {
        HwRow (D, L"Data width", L"%u bits", T17->DataWidth);
      }

      Speed = T17->Speed;

      if ((Speed == 0xFFFF) &&
          (Rec->Length >= (UINT8)(OFFSET_OF (SMBIOS_TABLE_TYPE17, ExtendedSpeed) + sizeof (UINT32))))
      {
        HwRow (D, L"Max speed", L"%u MT/s", T17->ExtendedSpeed);
      } else if ((Speed != 0) && (Speed != 0xFFFF)) {
        HwRow (D, L"Max speed", L"%u MT/s", Speed);
      }

      if ((Rec->Length >= (UINT8)(OFFSET_OF (SMBIOS_TABLE_TYPE17, ConfiguredMemoryClockSpeed) + sizeof (UINT16))) &&
          (T17->ConfiguredMemoryClockSpeed != 0))
      {
        HwRow (D, L"Running at", L"%u MT/s", T17->ConfiguredMemoryClockSpeed);
      }

      Det[0] = 0;

      if (T17->TypeDetail.Synchronous) {
        StrCatS (Det, ARRAY_SIZE (Det), L"Synchronous ");
      }

      if (T17->TypeDetail.Registered) {
        StrCatS (Det, ARRAY_SIZE (Det), L"Registered ");
      }

      if (T17->TypeDetail.Unbuffered) {
        StrCatS (Det, ARRAY_SIZE (Det), L"Unbuffered ");
      }

      if (T17->TypeDetail.Nonvolatile) {
        StrCatS (Det, ARRAY_SIZE (Det), L"Non-volatile ");
      }

      if (Det[0] != 0) {
        HwRow (D, L"Type detail", L"%s", Det);
      }

      HwSmbiosStr ((CHAR8 *)Rec + Rec->Length, T17->BankLocator, Str, sizeof (Str));

      if (Str[0] != 0) {
        HwRow (D, L"Bank", L"%s", Str);
      }

      HwSmbiosStr ((CHAR8 *)Rec + Rec->Length, T17->Manufacturer, Str, sizeof (Str));

      if (Str[0] != 0) {
        HwRow (D, L"Manufacturer", L"%s", Str);
      }

      HwSmbiosStr ((CHAR8 *)Rec + Rec->Length, T17->PartNumber, Str, sizeof (Str));

      if (Str[0] != 0) {
        HwRow (D, L"Part number", L"%s", Str);
      }

      HwSmbiosStr ((CHAR8 *)Rec + Rec->Length, T17->SerialNumber, Str, sizeof (Str));

      if (Str[0] != 0) {
        HwRow (D, L"Serial", L"%s", Str);
      }

      HwSmbiosStr ((CHAR8 *)Rec + Rec->Length, T17->AssetTag, Str, sizeof (Str));

      if (Str[0] != 0) {
        HwRow (D, L"Asset tag", L"%s", Str);
      }

      continue;
    }

    if (Rec->Type == SMBIOS_TYPE_MEMORY_ARRAY_MAPPED_ADDRESS) {
      if (Rec->Length < (OFFSET_OF (SMBIOS_TABLE_TYPE19, PartitionWidth) + sizeof (UINT8))) {
        continue;
      }

      T19 = (SMBIOS_TABLE_TYPE19 *)Rec;

      if ((T19->StartingAddress == 0xFFFFFFFF) &&
          (Rec->Length >= (UINT8)(OFFSET_OF (SMBIOS_TABLE_TYPE19, ExtendedEndingAddress) + sizeof (UINT64))))
      {
        StartA = T19->ExtendedStartingAddress;
        EndA   = T19->ExtendedEndingAddress;
      } else {
        StartA = MultU64x32 (T19->StartingAddress, SIZE_1KB);
        EndA   = MultU64x32 ((UINT64)T19->EndingAddress + 1, SIZE_1KB);
      }

      D = HwAddDev (HW_MEM, L"Address map 0x%04x", Rec->Handle);

      if (D == NULL) {
        break;
      }

      HwSizeText (Sz, sizeof (Sz), EndA - StartA);
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s @ 0x%lx", Sz, StartA);
      UnicodeSPrint (Str, sizeof (Str), L"0x%lx - 0x%lx", StartA, EndA);
      HwRow (D, L"Range", L"%s", Str);
      HwRow (D, L"Size", L"%s", Sz);
      HwRow (D, L"Array handle", L"0x%04x", T19->MemoryArrayHandle);

      if (T19->PartitionWidth != 0) {
        HwRow (D, L"Partition width", L"%u", T19->PartitionWidth);
      }
    }
  }
}

//
// PCI
//
STATIC
CONST CHAR16 *
HwPciClass (
  IN UINT16  Class
  )
{
  switch (Class >> 8) {
    case 0x00: return L"Unclassified";
    case 0x01: return L"Mass storage";
    case 0x02: return L"Network";
    case 0x03: return L"Display";
    case 0x04: return L"Multimedia";
    case 0x05: return L"Memory ctrl";
    case 0x06: return L"Bridge";
    case 0x07: return L"Simple comm";
    case 0x08: return L"Base system";
    case 0x09: return L"Input";
    case 0x0A: return L"Docking";
    case 0x0B: return L"Processor";
    case 0x0C: return L"Serial bus";
    case 0x0D: return L"Wireless";
    case 0x0E: return L"Intel ISP";
    case 0x0F: return L"Satellite";
    case 0x10: return L"Encryption";
    case 0x11: return L"Signal proc";
    case 0x12: return L"Accelerator";
    case 0x13: return L"IOAPIC";
    default:   return L"Device";
  }
}

STATIC
VOID
HwScanPci (
  VOID
  )
{
  EFI_STATUS   Status;
  UINTN        Count = 0;
  EFI_HANDLE   *Handles = NULL;
  UINTN        I;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles
                  );

  mPciN = 0;   // keeps the config-space editor aligned with the device list

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_PCI, L"No PCI functions");
    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_PCI_IO_PROTOCOL: %r", Status);
    }

    return;
  }

  for (I = 0; I < Count; I++) {
    EFI_PCI_IO_PROTOCOL  *Pci;
    UINTN                Seg = 0;
    UINTN                Bus = 0;
    UINTN                DevNum = 0;
    UINTN                Func = 0;
    UINT16               Ven;
    UINT16              Dev;
    UINT16              Class;
    UINT8               Rev;
    UINT8               HdrType;
    UINT16              Cmd;
    UINT16              Sts;
    HW_DEV              *D;
    UINTN               B;

    Pci = NULL;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiPciIoProtocolGuid, (VOID **)&Pci))) {
      continue;
    }

    if (EFI_ERROR (Pci->GetLocation (Pci, &Seg, &Bus, &DevNum, &Func))) {
      continue;
    }

    Ven = 0xFFFF;
    Dev = 0xFFFF;
    Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x00, 1, &Ven);
    Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x02, 1, &Dev);

    if ((Ven == 0xFFFF) || (Ven == 0x0000)) {
      continue;   // absent function
    }

    Class = 0;
    Rev   = 0;
    Cmd   = 0;
    Sts   = 0;
    HdrType = 0;
    Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x0A, 1, &Class);
    Pci->Pci.Read (Pci, EfiPciIoWidthUint8, 0x08, 1, &Rev);
    Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x04, 1, &Cmd);
    Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x06, 1, &Sts);
    Pci->Pci.Read (Pci, EfiPciIoWidthUint8, 0x0E, 1, &HdrType);

    D = HwAddDev (
         HW_PCI, L"%04x:%04x  %s", Ven, Dev, HwPciClass (Class)
         );

    if (D == NULL) {
      break;
    }

    if (mPciN < HW_MAX_DEV) {
      mPciH[mPciN++] = Handles[I];
    }

    UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%04x:%02x:%02x.%u", Seg, Bus, DevNum, Func);
    HwRow (D, L"Location", L"%04x:%02x:%02x.%u", Seg, Bus, DevNum, Func);
    HwRow (D, L"Class", L"0x%04x %s", Class, HwPciClass (Class));
    HwRow (D, L"Revision", L"0x%02x", Rev);
    HwRow (D, L"Prog IF", L"0x%02x", Class & 0xFF);
    HwRow (D, L"Command", L"0x%04x", Cmd);
    HwRow (D, L"Status", L"0x%04x", Sts);
    HwRow (D, L"Hdr type", L"0x%02x", HdrType);

    if ((HdrType & 0x7F) == 0x00) {
      UINT16  SsVen = 0;
      UINT16  SsDev = 0;

      Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x2C, 1, &SsVen);
      Pci->Pci.Read (Pci, EfiPciIoWidthUint16, 0x2E, 1, &SsDev);
      HwRow (D, L"Subsystem", L"%04x:%04x", SsVen, SsDev);

      for (B = 0; B < 6; B++) {
        UINT32  Orig = 0;
        UINT32  Size = 0;
        UINT32  Test;

        Pci->Pci.Read (Pci, EfiPciIoWidthUint32, 0x10 + (UINT32)(B * 4), 1, &Orig);
        Pci->Pci.Write (Pci, EfiPciIoWidthUint32, 0x10 + (UINT32)(B * 4), 1, (VOID *)&Orig);
        Test = 0xFFFFFFFF;
        Pci->Pci.Write (Pci, EfiPciIoWidthUint32, 0x10 + (UINT32)(B * 4), 1, &Test);
        Pci->Pci.Read (Pci, EfiPciIoWidthUint32, 0x10 + (UINT32)(B * 4), 1, &Size);
        Pci->Pci.Write (Pci, EfiPciIoWidthUint32, 0x10 + (UINT32)(B * 4), 1, &Orig);

        if (Size == 0) {
          continue;   // BAR not implemented
        }

        if ((Size & 1) != 0) {
          HwRow (D, L"BAR", L"I/O 0x%x size %u", Orig & ~1U, ~(Size & ~1U) + 1);
        } else {
          HwRow (D, L"BAR", L"MEM 0x%x size %u%s",
                 Orig & 0xFFFFFFF0U, ~(Size & 0xFFFFFFF0U) + 1,
                 (((Orig >> 1) & 3) == 2) ? L" 64-bit" : L"");
        }
      }
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  FreePool (Handles);
}

// ---------------------------------------------------------------------------
// PCI config space viewer and byte editor.
//
// Enter or double-click on a PCI function dumps its raw configuration space
// as read through EFI_PCI_IO_PROTOCOL: 16 bytes per row with offset and
// ASCII columns, a live header decode on the right and a two-digit hex
// editor.  Typing a byte value writes it with Pci->Pci.Write and reloads
// the row, so what stays on screen is what the hardware actually kept.
// ---------------------------------------------------------------------------

#define HW_CFG_BYTES  4096
#define HW_CFG_COLS   16

STATIC BOOLEAN     mCfgOpen    = FALSE;
STATIC EFI_HANDLE  mCfgHandle  = NULL;
STATIC UINT8       mCfgBuf[HW_CFG_BYTES];
STATIC UINTN       mCfgSize    = 0;      // 0 until loaded, then 256 or 4096
STATIC UINTN       mCfgOff     = 0;      // cursor byte
STATIC UINTN       mCfgTop     = 0;      // first visible byte, 16-aligned
STATIC INTN        mCfgPend    = -1;     // pending high nibble while typing
STATIC UINTN       mCfgVisRows = 12;     // cached from paint for key math
STATIC CHAR16      mCfgNote[128];
STATIC CHAR16      mCfgTitle[72];
STATIC CHAR16      mCfgSub[96];

STATIC
BOOLEAN
HwCfgPci (
  OUT EFI_PCI_IO_PROTOCOL  **Pci
  )
{
  if (!mCfgOpen || (mCfgHandle == NULL)) {
    return FALSE;
  }

  *Pci = NULL;

  return !EFI_ERROR (gBS->HandleProtocol (mCfgHandle, &gEfiPciIoProtocolGuid, (VOID **)Pci));
}

//
// Little-endian reads out of the buffer; safe for unaligned header fields.
//
STATIC
UINT16
HwCfg16 (
  IN UINTN  Off
  )
{
  UINT16  V;

  V = 0xFFFF;

  if ((Off + 2) <= mCfgSize) {
    CopyMem (&V, &mCfgBuf[Off], 2);
  }

  return V;
}

STATIC
UINT32
HwCfg32 (
  IN UINTN  Off
  )
{
  UINT32  V;

  V = 0xFFFFFFFF;

  if ((Off + 4) <= mCfgSize) {
    CopyMem (&V, &mCfgBuf[Off], 4);
  }

  return V;
}

STATIC
VOID
HwCfgLoad (
  VOID
  )
{
  EFI_PCI_IO_PROTOCOL  *Pci;
  EFI_STATUS           St;
  UINTN                I;

  SetMem (mCfgBuf, sizeof (mCfgBuf), 0xFF);
  mCfgSize = 0;

  if (!HwCfgPci (&Pci)) {
    UnicodeSPrint (mCfgNote, sizeof (mCfgNote), L"PciIo protocol is gone.");
    return;
  }

  //
  // One big dword read for PCIe (ECAM gives 4096 bytes); fall back to the
  // legacy 256-byte page and finally to byte reads for picky bridges.
  //
  St = Pci->Pci.Read (Pci, EfiPciIoWidthUint32, 0, HW_CFG_BYTES / 4, mCfgBuf);

  if (!EFI_ERROR (St)) {
    mCfgSize = HW_CFG_BYTES;
  } else {
    St = Pci->Pci.Read (Pci, EfiPciIoWidthUint32, 0, 64, mCfgBuf);

    if (!EFI_ERROR (St)) {
      mCfgSize = 256;
    } else {
      for (I = 0; I < 256; I++) {
        if (EFI_ERROR (Pci->Pci.Read (Pci, EfiPciIoWidthUint8, (UINT32)I, 1, &mCfgBuf[I]))) {
          break;
        }
      }

      mCfgSize = (I >= 256) ? 256 : 0;
    }
  }

  if (mCfgSize == 0) {
    UnicodeSPrint (mCfgNote, sizeof (mCfgNote), L"Config space read failed (%r).", St);
  } else {
    UnicodeSPrint (
                   mCfgNote, sizeof (mCfgNote),
                   L"Config space loaded: %u bytes.", (UINT32)mCfgSize
                   );
  }

  if (mCfgOff >= mCfgSize) {
    mCfgOff = 0;
  }

  mCfgPend = -1;
  mCfgTop  = (mCfgOff / HW_CFG_COLS) * HW_CFG_COLS;
}

STATIC
VOID
HwCfgOpenDev (
  IN UINTN  DevIndex
  )
{
  HW_DEV  *D;

  if (DevIndex >= mPciN) {
    return;
  }

  D = &mCat[HW_PCI].Dev[DevIndex];

  mCfgHandle = mPciH[DevIndex];
  mCfgOff    = 0;
  mCfgTop    = 0;
  mCfgPend   = -1;
  mCfgNote[0] = 0;
  mCfgOpen   = TRUE;

  StrCpyS (mCfgTitle, sizeof (mCfgTitle) / sizeof (CHAR16), D->Title);
  StrCpyS (mCfgSub, sizeof (mCfgSub) / sizeof (CHAR16), D->Sub);

  HwCfgLoad ();

  DEBUG ((DEBUG_ERROR, "HW: cfg open size=%u\n", (UINT32)mCfgSize));
}

STATIC
VOID
HwCfgReloadRow (
  IN UINTN  Off
  )
{
  EFI_PCI_IO_PROTOCOL  *Pci;
  UINTN                Row;

  if (!HwCfgPci (&Pci)) {
    return;
  }

  Row = (Off / HW_CFG_COLS) * HW_CFG_COLS;

  if ((Row + HW_CFG_COLS) <= mCfgSize) {
    Pci->Pci.Read (Pci, EfiPciIoWidthUint8, (UINT32)Row, HW_CFG_COLS, &mCfgBuf[Row]);
  }
}

STATIC
VOID
HwCfgWriteByte (
  IN UINTN  Off,
  IN UINT8  Val
  )
{
  EFI_PCI_IO_PROTOCOL  *Pci;
  EFI_STATUS           St;
  UINT8                Back;

  if (!HwCfgPci (&Pci) || (Off >= mCfgSize)) {
    return;
  }

  St = Pci->Pci.Write (Pci, EfiPciIoWidthUint8, (UINT32)Off, 1, &Val);

  HwCfgReloadRow (Off);
  Back = mCfgBuf[Off];

  if (EFI_ERROR (St)) {
    UnicodeSPrint (
                   mCfgNote, sizeof (mCfgNote),
                   L"Write %02x @ 0x%03x failed (%r).", Val, (UINT32)Off, St
                   );
  } else if (Back != Val) {
    UnicodeSPrint (
                   mCfgNote, sizeof (mCfgNote),
                   L"Wrote %02x @ 0x%03x - reads back %02x (wired bits).",
                   Val, (UINT32)Off, Back
                   );
  } else {
    UnicodeSPrint (
                   mCfgNote, sizeof (mCfgNote),
                   L"Wrote %02x @ 0x%03x.", Val, (UINT32)Off
                   );
  }

  DEBUG ((
    DEBUG_ERROR,
    "HW: cfg write %a off 0x%x val 0x%x -> 0x%x\n",
    EFI_ERROR (St) ? "err" : "ok",
    (UINT32)Off, Val, Back
    ));
}

STATIC
VOID
HwCfgMove (
  IN INTN  Delta
  )
{
  UINTN  Row;
  UINTN  TopRow;
  INTN   N;

  if (mCfgSize == 0) {
    return;
  }

  N = (INTN)mCfgOff + Delta;

  if (N < 0) {
    N = 0;
  }

  if (N >= (INTN)mCfgSize) {
    N = (INTN)mCfgSize - 1;
  }

  mCfgOff  = (UINTN)N;
  mCfgPend = -1;

  Row    = mCfgOff / HW_CFG_COLS;
  TopRow = mCfgTop / HW_CFG_COLS;

  if (Row < TopRow) {
    mCfgTop = Row * HW_CFG_COLS;
  } else if (Row >= (TopRow + mCfgVisRows)) {
    mCfgTop = (Row - mCfgVisRows + 1) * HW_CFG_COLS;
  }
}

STATIC
UINTN
HwHexNibble (
  IN UINT32  Ch
  )
{
  if ((Ch >= L'0') && (Ch <= L'9')) {
    return (UINTN)(Ch - L'0');
  }

  if ((Ch >= L'a') && (Ch <= L'f')) {
    return (UINTN)(Ch - L'a' + 10);
  }

  if ((Ch >= L'A') && (Ch <= L'F')) {
    return (UINTN)(Ch - L'A' + 10);
  }

  return 0xFF;
}

//
// True = quit the whole app.  Every other key stays inside the editor.
//
STATIC
BOOLEAN
HwCfgKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINTN  Nib;

  switch (Ev->Scan) {
    case SCAN_ESC:
      mCfgOpen = FALSE;
      mCfgPend = -1;
      return FALSE;

    case SCAN_F10:
      return TRUE;

    case SCAN_LEFT:
      HwCfgMove (-1);
      return FALSE;

    case SCAN_RIGHT:
      HwCfgMove (1);
      return FALSE;

    case SCAN_UP:
      HwCfgMove (-16);
      return FALSE;

    case SCAN_DOWN:
      HwCfgMove (16);
      return FALSE;

    case SCAN_HOME:
      HwCfgMove (-(INTN)mCfgOff);
      return FALSE;

    case SCAN_END:
      HwCfgMove ((INTN)mCfgSize);
      return FALSE;

    case SCAN_PAGE_UP:
      HwCfgMove (-64);
      return FALSE;

    case SCAN_PAGE_DOWN:
      HwCfgMove (64);
      return FALSE;

    case SCAN_DELETE:
      mCfgPend = -1;
      return FALSE;

    default:
      break;
  }

  if (Ev->Char == CHAR_BACKSPACE) {
    mCfgPend = -1;
    return FALSE;
  }

  Nib = HwHexNibble (Ev->Char);

  if (Nib != 0xFF) {
    if (mCfgPend < 0) {
      mCfgPend = (INTN)Nib;
    } else {
      HwCfgWriteByte (mCfgOff, (UINT8)(((mCfgPend << 4) | (INTN)Nib)));
      mCfgPend = -1;
      HwCfgMove (1);
    }

    return FALSE;
  }

  if ((Ev->Char == L'r') || (Ev->Char == L'R')) {
    HwCfgLoad ();
    return FALSE;
  }

  return FALSE;
}

STATIC
VOID
HwCmdBits (
  IN  UINT16   Cmd,
  OUT CHAR16   *Out,
  IN  UINTN    Chars
  )
{
  Out[0] = 0;

  if ((Cmd & BIT0)  != 0) {
    StrCatS (Out, Chars, L"IO ");
  }

  if ((Cmd & BIT1)  != 0) {
    StrCatS (Out, Chars, L"Mem ");
  }

  if ((Cmd & BIT2)  != 0) {
    StrCatS (Out, Chars, L"BusMaster ");
  }

  if ((Cmd & BIT6)  != 0) {
    StrCatS (Out, Chars, L"PERR+ ");
  }

  if ((Cmd & BIT7)  != 0) {
    StrCatS (Out, Chars, L"SERR+ ");
  }

  if ((Cmd & BIT10) != 0) {
    StrCatS (Out, Chars, L"noINTx ");
  }

  if (Out[0] == 0) {
    StrCpyS (Out, Chars, L"(all off)");
  }
}

//
// Shared geometry so the paint and the mouse hit-test never disagree.
//
STATIC
VOID
HwCfgGeom (
  OUT INT32  *X0,
  OUT INT32  *Y0,
  OUT INT32  *Bw,
  OUT INT32  *Gap,
  OUT INT32  *OffW,
  OUT INT32  *RowH
  )
{
  *X0   = 16;
  *Y0   = 64;
  *Bw   = (INT32)UiTextWidth (&gFontMono, L"00");
  *Gap  = 8;
  *OffW = 58;
  *RowH = (INT32)gFontMono.LineHeight + 4;
}

STATIC
INTN
HwCfgHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  INT32  X0;
  INT32  Y0;
  INT32  Bw;
  INT32  Gap;
  INT32  OffW;
  INT32  RowH;
  INT32  Dy;
  INT32  Dx;
  INT32  C;
  UINTN  Off;

  HwCfgGeom (&X0, &Y0, &Bw, &Gap, &OffW, &RowH);

  Dy = Y - Y0;

  if ((Dy < 0) || ((UINTN)(Dy / RowH) >= mCfgVisRows)) {
    return -1;
  }

  Dx = X - X0 - OffW;

  if (Dx < 0) {
    return -1;
  }

  for (C = 0; C < HW_CFG_COLS; C++) {
    INT32  Cx;

    Cx = C * (Bw + Gap) + ((C >= 8) ? Gap : 0);

    if ((Dx >= Cx) && (Dx < (Cx + Bw))) {
      Off = ((mCfgTop / HW_CFG_COLS) + (UINTN)(Dy / RowH)) * HW_CFG_COLS + (UINTN)C;

      return (Off < mCfgSize) ? (INTN)Off : -1;
    }
  }

  return -1;
}

STATIC
VOID
HwCfgLine (
  IN  UINT32           *Px,
  IN  UINT32           W,
  IN  UINT32           H,
  IN  INT32            X,
  IN  INT32            Y,
  IN  INT32            ClipW,
  IN  CONST UI_THEME   *T,
  IN  CONST CHAR16     *Key,
  IN  CONST CHAR16     *Val
  )
{
  UiTextOutClipped (Px, W, H, X, Y, 130, Key, &gFontUiSm, T->TextSecondary, FALSE, 15);
  UiTextOutClipped (Px, W, H, X + 138, Y, ClipW - 144, Val, &gFontMono, T->TextPrimary, FALSE, 15);
}

STATIC
VOID
HwCfgPaintDecode (
  IN  UINT32           *Px,
  IN  UINT32           W,
  IN  UINT32           H,
  IN  INT32            X,
  IN  INT32            Y,
  IN  INT32            ClipW,
  IN  CONST UI_THEME   *T
  )
{
  CHAR16  V[96];
  CHAR16  B[96];
  UINT8   Hdr;
  UINT16  Cmd;
  UINT16  Cls;
  INT32   y;
  UINTN   I;

  Hdr = (mCfgSize > 0x0E) ? mCfgBuf[0x0E] : 0;
  Cmd = HwCfg16 (0x04);
  Cls = HwCfg16 (0x0A);

  y = Y;

  UiTextOutClipped (Px, W, H, X, y, ClipW, L"Header decode", &gFontUiSm, T->TextPrimary, TRUE, 15);
  y += 20;
  UiTextOutClipped (
                    Px, W, H, X, y, ClipW,
                    L"Typed bytes write live via PciIo", &gFontUiSm, T->TextSecondary, FALSE, 14
                    );
  y += 22;

  HwCmdBits (Cmd, B, sizeof (B));

  UnicodeSPrint (V, sizeof (V), L"%04x", HwCfg16 (0x00));
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Vendor", V);
  y += 19;

  UnicodeSPrint (V, sizeof (V), L"%04x", HwCfg16 (0x02));
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Device", V);
  y += 19;

  UnicodeSPrint (V, sizeof (V), L"0x%04x  %s", Cmd, B);
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Command", V);
  y += 19;

  UnicodeSPrint (V, sizeof (V), L"0x%04x", HwCfg16 (0x06));
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Status", V);
  y += 19;

  UnicodeSPrint (V, sizeof (V), L"0x%04x %s", Cls, HwPciClass (Cls));
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Class", V);
  y += 19;

  UnicodeSPrint (V, sizeof (V), L"rev 0x%02x  progif 0x%02x", mCfgBuf[8], mCfgBuf[9]);
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Revision", V);
  y += 19;

  UnicodeSPrint (
                 V, sizeof (V), L"0x%02x %s", Hdr,
                 ((Hdr & 0x7F) == 0x01) ? L"bridge" : (((Hdr & 0x7F) == 0x02) ? L"cardbus" : L"device")
                 );
  HwCfgLine (Px, W, H, X, y, ClipW, T, L"Header", V);
  y += 19;

  if ((Hdr & 0x7F) == 0x01) {
    UnicodeSPrint (
                   V, sizeof (V), L"prim %02x sec %02x sub %02x",
                   mCfgBuf[0x18], mCfgBuf[0x19], mCfgBuf[0x1A]
                   );
    HwCfgLine (Px, W, H, X, y, ClipW, T, L"Buses", V);
    y += 19;

    UnicodeSPrint (V, sizeof (V), L"0x%08x", HwCfg32 (0x20) & 0xFFF00000U);
    HwCfgLine (Px, W, H, X, y, ClipW, T, L"Mem base", V);
    y += 19;

    UnicodeSPrint (V, sizeof (V), L"0x%04x", (UINT16)(HwCfg16 (0x1C) & 0xF000));
    HwCfgLine (Px, W, H, X, y, ClipW, T, L"IO base", V);
    y += 19;
  } else {
    UnicodeSPrint (V, sizeof (V), L"%04x:%04x", HwCfg16 (0x2C), HwCfg16 (0x2E));
    HwCfgLine (Px, W, H, X, y, ClipW, T, L"Subsystem", V);
    y += 19;

    for (I = 0; (I < 6) && (y < ((INT32)H - HW_STATUS_H - 30)); I++) {
      UINT32  Bar;

      Bar = HwCfg32 (0x10 + (I * 4));

      if ((Bar & 1) != 0) {
        UnicodeSPrint (V, sizeof (V), L"I/O  0x%x", Bar & ~1U);
      } else if (((Bar >> 1) & 3) == 2) {
        UnicodeSPrint (V, sizeof (V), L"MEM64 0x%x", Bar & 0xFFFFFFF0U);
      } else if (Bar == 0) {
        UnicodeSPrint (V, sizeof (V), L"(unused)");
      } else {
        UnicodeSPrint (V, sizeof (V), L"MEM32 0x%x", Bar & 0xFFFFFFF0U);
      }

      {
        CHAR16  Key[8];

        UnicodeSPrint (Key, sizeof (Key), L"BAR%u", (UINT32)I);
        HwCfgLine (Px, W, H, X, y, ClipW, T, Key, V);
      }

      y += 19;
    }
  }

  if (y < ((INT32)H - HW_STATUS_H - 30)) {
    UnicodeSPrint (
                   V, sizeof (V), L"line 0x%02x  pin %u",
                   mCfgBuf[0x3C], mCfgBuf[0x3D]
                   );
    HwCfgLine (Px, W, H, X, y, ClipW, T, L"Interrupt", V);
    y += 19;
  }

  if (y < ((INT32)H - HW_STATUS_H - 30)) {
    UnicodeSPrint (V, sizeof (V), L"0x%02x / 0x%02x", mCfgBuf[0x0C], mCfgBuf[0x0D]);
    HwCfgLine (Px, W, H, X, y, ClipW, T, L"CLine/Lat", V);
  }
}

STATIC
VOID
HwCfgPaint (
  VOID
  )
{
  EFI_STATUS        Status;
  UINT32            *Px;
  UINT32            W;
  UINT32            H;
  CONST UI_THEME    *T;
  CHAR16            Txt[32];
  CHAR16            Asc[20];
  INT32             X0;
  INT32             Y0;
  INT32             Bw;
  INT32             Gap;
  INT32             OffW;
  INT32             RowH;
  INT32             MaxRows;
  UINTN             MaxTopRow;
  INT32             AscX;
  INT32             DecX;
  INT32             y;
  UINTN             R;
  UINTN             C;

  Px     = NULL;
  Status = UiGetBuffer (mWin, &Px, &W, &H);

  if (EFI_ERROR (Status) || (Px == NULL)) {
    return;
  }

  T = UiThemeRef ();

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  HwCfgGeom (&X0, &Y0, &Bw, &Gap, &OffW, &RowH);

  //
  // Title
  //
  UiTextOutClipped (
                    Px, W, H, 16, 8, (INT32)W - 32,
                    L"PCI config space", &gFontUiMd, T->TextPrimary, TRUE, 20
                    );
  UiTextOutClipped (
                    Px, W, H, 16, 34, (INT32)W - 32,
                    mCfgSub, &gFontUiSm, T->TextSecondary, FALSE, 14
                    );
  UiTextOutClipped (
                    Px, W, H, (INT32)W - 220, 34, 200,
                    mCfgTitle, &gFontUiSm, T->TextSecondary, FALSE, 14
                    );

  MaxRows = ((INT32)H - HW_STATUS_H - Y0 - 8) / RowH;

  if (MaxRows < 1) {
    MaxRows = 1;
  }

  mCfgVisRows = (UINTN)MaxRows;

  MaxTopRow = ((mCfgSize / HW_CFG_COLS) > (UINTN)MaxRows)
                ? ((mCfgSize / HW_CFG_COLS) - (UINTN)MaxRows)
                : 0;

  if ((mCfgTop / HW_CFG_COLS) > MaxTopRow) {
    mCfgTop = MaxTopRow * HW_CFG_COLS;
  }

  AscX = X0 + OffW + (HW_CFG_COLS * (Bw + Gap)) + Gap + 10;

  for (R = 0; R < (UINTN)MaxRows; R++) {
    UINTN  Base;

    Base = mCfgTop + (R * HW_CFG_COLS);

    if (Base >= mCfgSize) {
      break;
    }

    y    = Y0 + (INT32)(R * (UINTN)RowH);
    Asc[0] = 0;

    UnicodeSPrint (Txt, sizeof (Txt), L"0x%03x", (UINT32)Base);
    UiTextOutClipped (Px, W, H, X0, y + 2, OffW - 6, Txt, &gFontMono, T->TextSecondary, FALSE, RowH - 4);

    for (C = 0; C < HW_CFG_COLS; C++) {
      UINTN  Off;
      INT32  Cx;
      UINTN  Show;
      BOOLEAN On;

      Off = Base + C;
      Cx  = X0 + OffW + (INT32)(C * (UINTN)(Bw + Gap)) + ((C >= 8) ? Gap : 0);
      On  = (Off == mCfgOff);

      if (On) {
        UiFillRound (
                     Px, W, H, Cx - 3, y - 1, Bw + 6, RowH - 2, 4,
                     (mCfgPend >= 0) ? 0x00A06400 : T->Accent, 255
                     );
      }

      Show = mCfgBuf[Off];

      if (On && (mCfgPend >= 0)) {
        Show = (((UINTN)mCfgPend << 4) | (mCfgBuf[Off] & 0x0FU));
      }

      UnicodeSPrint (Txt, sizeof (Txt), L"%02x", (UINT32)Show & 0xFF);
      UiTextOutClipped (
                        Px, W, H, Cx, y + 2, Bw + 4, Txt, &gFontMono,
                        On ? T->AccentText : T->TextPrimary, FALSE, RowH - 4
                        );

      {
        CHAR16  Ch;

        Ch = (CHAR16)(mCfgBuf[Off] & 0xFF);
        Asc[C] = ((Ch >= L' ') && (Ch < 127)) ? Ch : L'.';
        Asc[C + 1] = 0;
      }
    }

    UiTextOutClipped (
                      Px, W, H, AscX, y + 2, (INT32)(16 * (UINTN)Bw), Asc, &gFontMono,
                      T->TextSecondary, FALSE, RowH - 4
                      );
  }

  //
  // Header decode panel, right of the hex grid.
  //
  DecX = AscX + (INT32)(16 * (UINTN)Bw) + 26;

  if ((DecX + 250) < ((INT32)W - 8)) {
    HwCfgPaintDecode (Px, W, H, DecX, Y0, (INT32)W - DecX - 12, T);
  }

  //
  // Bottom bar: last write result or the editing hint.
  //
  UiFillRect (Px, W, H, 0, (INT32)H - HW_STATUS_H, (INT32)W, HW_STATUS_H, T->WindowBgAlt);
  UiFillRect (Px, W, H, 0, (INT32)H - HW_STATUS_H, (INT32)W, 1, T->Divider);
  UiTextOutClipped (
                    Px, W, H, 12, (INT32)H - HW_STATUS_H + 5, (INT32)W - 24,
                    (mCfgNote[0] != 0) ? mCfgNote
                      : L"Arrows move - type two hex digits to write - R reload - PgUp/PgDn jump - Esc close",
                    &gFontUiSm,
                    (mCfgNote[0] != 0) ? T->TextPrimary : T->TextSecondary,
                    FALSE, 15
                    );
}

STATIC
VOID
HwRefreshStatus (
  VOID
  )
{
  if ((mCur == HW_PCI) && (mCat[HW_PCI].Count > 0)) {
    UnicodeSPrint (
                   mStatus, sizeof (mStatus),
                   L"%u PCI functions - Enter or double-click edits config space",
                   (UINT32)mCat[HW_PCI].Count
                   );
  } else {
    StrCpyS (mStatus, sizeof (mStatus) / sizeof (CHAR16), mStatusBase);
  }
}

//
// USB
//
STATIC
EFI_STATUS
HwUsbString (
  IN  EFI_USB_IO_PROTOCOL  *Usb,
  IN  UINT16               LangId,
  IN  UINT8                StringId,
  OUT CHAR16               *Buf,
  IN  UINTN                BufSize
  )
{
  CHAR16  *Str = NULL;
  UINTN   I;

  Buf[0] = 0;

  if ((StringId == 0) || (BufSize < 8)) {
    return EFI_NOT_FOUND;
  }

  if (EFI_ERROR (Usb->UsbGetStringDescriptor (Usb, LangId, StringId, &Str)) || (Str == NULL)) {
    return EFI_NOT_FOUND;
  }

  for (I = 0; (I + 1 < BufSize / sizeof (CHAR16)); I++) {
    Buf[I] = Str[I];

    if (Str[I] == 0) {
      break;
    }
  }

  Buf[I] = 0;
  FreePool (Str);
  return EFI_SUCCESS;
}

STATIC
VOID
HwScanUsb (
  VOID
  )
{
  EFI_STATUS           Status;
  UINTN                Count = 0;
  EFI_HANDLE           *Handles = NULL;
  UINTN                I;
  UINTN                Found = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol, &gEfiUsbIoProtocolGuid, NULL, &Count, &Handles
                  );

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_USB, L"No USB functions");

    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_USB_IO_PROTOCOL: %r", Status);
      HwRow (D, L"Note", L"The emulator has no USB host stack");
    }

    return;
  }

  for (I = 0; I < Count; I++) {
    EFI_USB_IO_PROTOCOL       *Usb = NULL;
    USB_DEVICE_DESCRIPTOR     Dev;
    USB_INTERFACE_DESCRIPTOR  Iface;
    UINT16                    LangId = 0x409;
    UINT16                    *Langs = NULL;
    UINT16                    LangSize = 0;
    CHAR16                    Mfg[64];
    CHAR16                    Prod[64];
    CHAR16                    Ser[64];
    HW_DEV                    *D;

    ZeroMem (&Dev, sizeof (Dev));
    ZeroMem (&Iface, sizeof (Iface));
    Mfg[0] = 0;
    Prod[0] = 0;
    Ser[0] = 0;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiUsbIoProtocolGuid, (VOID **)&Usb))) {
      continue;
    }

    if (EFI_ERROR (Usb->UsbGetDeviceDescriptor (Usb, &Dev))) {
      continue;
    }

    //
    // UsbBusDxe returns a pointer into its own device structure here, not an
    // allocated buffer.  Read the first language id, but never free it:
    // FreePool() on that pointer corrupts the DXE pool allocator.
    //
    if (!EFI_ERROR (Usb->UsbGetSupportedLanguages (Usb, &Langs, &LangSize)) &&
        (Langs != NULL) && (LangSize >= 2))
    {
      LangId = Langs[0];
    }

    HwUsbString (Usb, LangId, Dev.StrManufacturer, Mfg, sizeof (Mfg));
    HwUsbString (Usb, LangId, Dev.StrProduct, Prod, sizeof (Prod));
    HwUsbString (Usb, LangId, Dev.StrSerialNumber, Ser, sizeof (Ser));
    Usb->UsbGetInterfaceDescriptor (Usb, &Iface);

    D = HwAddDev (
         HW_USB, L"%s%s%s",
         (Prod[0] != 0) ? Prod : L"USB device",
         (Mfg[0] != 0) ? L" (" : L"",
         (Mfg[0] != 0) ? Mfg : L""
         );

    if (D == NULL) {
      break;
    }

    Found++;
    UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%04x:%04x", Dev.IdVendor, Dev.IdProduct);
    HwRow (D, L"VID:PID", L"%04x:%04x", Dev.IdVendor, Dev.IdProduct);
    HwRow (D, L"USB spec", L"%x.%02x", Dev.BcdUSB >> 8, Dev.BcdUSB & 0xFF);
    HwRow (D, L"Class", L"%u/%u/%u", Dev.DeviceClass, Dev.DeviceSubClass, Dev.DeviceProtocol);
    HwRow (D, L"MaxPacket0", L"%u", Dev.MaxPacketSize0);
    HwRow (D, L"Configs", L"%u", Dev.NumConfigurations);
    HwRow (D, L"Device rev", L"%x.%02x", Dev.BcdDevice >> 8, Dev.BcdDevice & 0xFF);
    HwRow (D, L"Interface", L"%u alt %u  %u/%u/%u ep %u",
           Iface.InterfaceNumber, Iface.AlternateSetting,
           Iface.InterfaceClass, Iface.InterfaceSubClass,
           Iface.InterfaceProtocol, Iface.NumEndpoints);

    if (Mfg[0] != 0) {
      HwRow (D, L"Manufacturer", L"%s", Mfg);
    }

    if (Prod[0] != 0) {
      HwRow (D, L"Product", L"%s", Prod);
    }

    if (Ser[0] != 0) {
      HwRow (D, L"Serial", L"%s", Ser);
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  if ((Found == 0) && (mCat[HW_USB].Count == 0)) {
    HW_DEV  *D = HwAddDev (HW_USB, L"No USB functions");

    if (D != NULL) {
      HwRow (D, L"Handles", L"%u", Count);
    }
  }

  FreePool (Handles);
}

//
// Block devices
//
STATIC
VOID
HwScanBlock (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Count = 0;
  EFI_HANDLE  *Handles = NULL;
  UINTN       I;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles
                  );

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_BLOCK, L"No block devices");

    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_BLOCK_IO_PROTOCOL: %r", Status);
    }

    return;
  }

  for (I = 0; I < Count; I++) {
    EFI_BLOCK_IO_PROTOCOL  *Bio = NULL;
    EFI_DISK_INFO_PROTOCOL *Di;
    HW_DEV                 *D;
    UINT64                 Bytes;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiBlockIoProtocolGuid, (VOID **)&Bio))) {
      continue;
    }

    Bytes = (Bio->Media != NULL)
            ? ((Bio->Media->LastBlock + 1) * Bio->Media->BlockSize)
            : 0;

    D = HwAddDev (
         HW_BLOCK, L"Block %u  (%s)",
         (UINT32)I,
         (Bio->Media != NULL) ? ((Bio->Media->LogicalPartition) ? L"partition" : L"disk") : L"?"
         );

    if (D == NULL) {
      break;
    }

    if (Bio->Media != NULL) {
      CHAR16  Sz[32];

      UiSizeText (Sz, Bytes);
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s  %u B blk", Sz, Bio->Media->BlockSize);
      HwRow (D, L"Size", L"%s", Sz);
      HwRow (D, L"Size bytes", L"%ld", Bytes);
      HwRow (D, L"Block size", L"%u", Bio->Media->BlockSize);
      HwRow (D, L"Blocks", L"%ld", Bio->Media->LastBlock + 1);
      HwRow (D, L"MediaId", L"0x%08x", Bio->Media->MediaId);
      HwRow (D, L"Read only", Bio->Media->ReadOnly ? L"yes" : L"no");
      HwRow (D, L"Removable", Bio->Media->RemovableMedia ? L"yes" : L"no");
      HwRow (D, L"Partition", Bio->Media->LogicalPartition ? L"yes" : L"no");
      HwRow (D, L"Present", Bio->Media->MediaPresent ? L"yes" : L"no");
    }

    Di   = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiDiskInfoProtocolGuid, (VOID **)&Di)) &&
        (Di != NULL))
    {
      HwRow (D, L"Interface", L"%s", HwDiskIfaceName (&Di->Interface));
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  FreePool (Handles);
}

//
// File systems
//
STATIC
VOID
HwScanFs (
  VOID
  )
{
  EFI_STATUS                    Status;
  UINTN                         Count = 0;
  EFI_HANDLE                    *Handles = NULL;
  UINTN                         I;
  EFI_FILE_SYSTEM_INFO          *Fsi;
  UINTN                         FsiSize;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles
                  );

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_FS, L"No file systems");

    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_SIMPLE_FILE_SYSTEM_PROTOCOL: %r", Status);
    }

    return;
  }

  Fsi = AllocatePool (SIZE_OF_EFI_FILE_SYSTEM_INFO + 512);

  for (I = 0; I < Count; I++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs  = NULL;
    EFI_FILE                         *Root = NULL;
    HW_DEV                           *D;

    D = HwAddDev (HW_FS, L"Volume %u", (UINT32)I);

    if (D == NULL) {
      break;
    }

    if (EFI_ERROR (gBS->HandleProtocol (
                      Handles[I], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs)))
    {
      continue;
    }

    HwRow (D, L"Revision", L"0x%08x", Sfs->Revision);

    if (Fsi != NULL) {
      FsiSize = SIZE_OF_EFI_FILE_SYSTEM_INFO + 512;

      if (!EFI_ERROR (Sfs->OpenVolume (Sfs, &Root)) && (Root != NULL)) {
        if (!EFI_ERROR (Root->GetInfo (
                          Root, &gEfiFileSystemInfoGuid, &FsiSize, Fsi)))
        {
          CHAR16  Sz[32];
          CHAR16  Fr[32];

          UiSizeText (Sz, Fsi->VolumeSize);
          UiSizeText (Fr, Fsi->FreeSpace);
          UnicodeSPrint (D->Title, sizeof (D->Title), L"%s",
                         (Fsi->VolumeLabel[0] != 0) ? Fsi->VolumeLabel : L"Volume");
          UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s free of %s", Fr, Sz);
          HwRow (D, L"Label", L"%s", Fsi->VolumeLabel);
          HwRow (D, L"Volume size", L"%s  (%ld)", Sz, Fsi->VolumeSize);
          HwRow (D, L"Free space", L"%s  (%ld)", Fr, Fsi->FreeSpace);
          HwRow (D, L"Block size", L"%u", Fsi->BlockSize);
          HwRow (D, L"Read only", Fsi->ReadOnly ? L"yes" : L"no");
        }

        Root->Close (Root);
      }
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  if (Fsi != NULL) {
    FreePool (Fsi);
  }

  FreePool (Handles);
}

//
// Video / GOP
//
STATIC
CONST CHAR16 *
HwPixFmt (
  IN UINT32  Fmt
  )
{
  switch (Fmt) {
    case PixelRedGreenBlueReserved8BitPerColor: return L"BGRx? RGB8";
    case PixelBlueGreenRedReserved8BitPerColor: return L"BGRA8";
    case PixelBitMask:                          return L"BitMask";
    case PixelBltOnly:                          return L"BLT only";
    case PixelFormatMax:                        return L"Max";
    default:                                    return L"?";
  }
}

STATIC
VOID
HwScanVideo (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Count = 0;
  EFI_HANDLE  *Handles = NULL;
  UINTN       I;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles
                  );

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_VIDEO, L"No graphics output");

    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_GRAPHICS_OUTPUT_PROTOCOL: %r", Status);
    }

    return;
  }

  for (I = 0; I < Count; I++) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop = NULL;
    HW_DEV                        *D;
    UINT32                        M;

    if (EFI_ERROR (gBS->HandleProtocol (
                        Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop)))
    {
      continue;
    }

    if (Gop->Mode == NULL) {
      continue;
    }

    D = HwAddDev (
         HW_VIDEO, L"Display %ux%u",
         (Gop->Mode->Info != NULL) ? Gop->Mode->Info->HorizontalResolution : 0,
         (Gop->Mode->Info != NULL) ? Gop->Mode->Info->VerticalResolution : 0
         );

    if (D == NULL) {
      break;
    }

    if (Gop->Mode->Info != NULL) {
      CHAR16  Sz[32];

      UiSizeText (Sz, Gop->Mode->FrameBufferSize);
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"mode %u/%u  %s",
                     Gop->Mode->Mode, Gop->Mode->MaxMode,
                     HwPixFmt (Gop->Mode->Info->PixelFormat));
      HwRow (D, L"Current mode", L"%u of %u", Gop->Mode->Mode, Gop->Mode->MaxMode);
      HwRow (D, L"Resolution", L"%ux%u",
             Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution);
      HwRow (D, L"Pixels/line", L"%u", Gop->Mode->Info->PixelsPerScanLine);
      HwRow (D, L"Pixel format", L"%u (%s)",
             Gop->Mode->Info->PixelFormat, HwPixFmt (Gop->Mode->Info->PixelFormat));
      HwRow (D, L"FB size", L"%s", Sz);
      HwRow (D, L"FB base", L"0x%lx", Gop->Mode->FrameBufferBase);

      for (M = 0; (M < Gop->Mode->MaxMode) && (M < 4); M++) {
        UINTN                     SzOfInfo = 0;
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info = NULL;

        if (!EFI_ERROR (Gop->QueryMode (Gop, M, &SzOfInfo, &Info)) && (Info != NULL)) {
          HwRow (D, L"Mode", L"%u: %ux%u %s",
                 M, Info->HorizontalResolution, Info->VerticalResolution,
                 HwPixFmt (Info->PixelFormat));
        }
      }
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  FreePool (Handles);
}

//
// Network
//
STATIC
VOID
HwScanNet (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Count = 0;
  EFI_HANDLE  *Handles = NULL;
  UINTN       I;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol, &gEfiSimpleNetworkProtocolGuid, NULL, &Count, &Handles
                  );

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_NET, L"No network interfaces");

    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_SIMPLE_NETWORK_PROTOCOL: %r", Status);
    }

    return;
  }

  for (I = 0; I < Count; I++) {
    EFI_SIMPLE_NETWORK_PROTOCOL  *Snp = NULL;
    HW_DEV                       *D;
    CHAR16                       Mac[64];

    if (EFI_ERROR (gBS->HandleProtocol (
                        Handles[I], &gEfiSimpleNetworkProtocolGuid, (VOID **)&Snp)))
    {
      continue;
    }

    D = HwAddDev (HW_NET, L"Network interface %u", (UINT32)I);

    if (D == NULL) {
      break;
    }

    if (Snp->Mode != NULL) {
      HwMac (Mac, sizeof (Mac), Snp->Mode->CurrentAddress.Addr,
             MIN (Snp->Mode->HwAddressSize, 8));
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"%s  if %u", Mac, Snp->Mode->IfType);
      HwRow (D, L"MAC", L"%s", Mac);
      HwRow (D, L"State", L"%u", Snp->Mode->State);
      HwRow (D, L"If type", L"%u", Snp->Mode->IfType);
      HwRow (D, L"Max packet", L"%u", Snp->Mode->MaxPacketSize);
      HwRow (D, L"HW addr size", L"%u", Snp->Mode->HwAddressSize);
      HwRow (D, L"Media", Snp->Mode->MediaPresent ? L"present" : L"absent");
      HwRow (D, L"MAC changeable", Snp->Mode->MacAddressChangeable ? L"yes" : L"no");
      HwRow (D, L"Multi TX", Snp->Mode->MultipleTxSupported ? L"yes" : L"no");
    }

    {
      VOID  *Ip4 = NULL;

      if (!EFI_ERROR (gBS->HandleProtocol (
                          Handles[I], &gEfiIp4Config2ProtocolGuid, &Ip4)))
      {
        HwRow (D, L"Ip4Config2", L"yes");
      }
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  FreePool (Handles);
}

//
// Input devices
//
STATIC
VOID
HwScanInputOne (
  IN EFI_GUID    *Guid,
  IN CONST CHAR16  *Label
  )
{
  EFI_STATUS  Status;
  UINTN       Count = 0;
  EFI_HANDLE  *Handles = NULL;
  UINTN       I;

  Status = gBS->LocateHandleBuffer (ByProtocol, Guid, NULL, &Count, &Handles);

  if (EFI_ERROR (Status)) {
    return;
  }

  for (I = 0; I < Count; I++) {
    HW_DEV  *D = HwAddDev (HW_INPUT, L"%s %u", Label, (UINT32)I);

    if (D == NULL) {
      break;
    }

    if (Guid == &gEfiSimplePointerProtocolGuid) {
      EFI_SIMPLE_POINTER_PROTOCOL  *Sp = NULL;

      if (!EFI_ERROR (gBS->HandleProtocol (Handles[I], Guid, (VOID **)&Sp)) &&
          (Sp->Mode != NULL))
      {
        HwRow (D, L"Resolution X", L"%ld", Sp->Mode->ResolutionX);
        HwRow (D, L"Resolution Y", L"%ld", Sp->Mode->ResolutionY);
        HwRow (D, L"Left button", Sp->Mode->LeftButton ? L"yes" : L"no");
        HwRow (D, L"Right button", Sp->Mode->RightButton ? L"yes" : L"no");
      }
    } else if (Guid == &gEfiAbsolutePointerProtocolGuid) {
      EFI_ABSOLUTE_POINTER_PROTOCOL  *Ap = NULL;

      if (!EFI_ERROR (gBS->HandleProtocol (Handles[I], Guid, (VOID **)&Ap)) &&
          (Ap->Mode != NULL))
      {
        HwRow (D, L"Min", L"%ld x %ld", Ap->Mode->AbsoluteMinX, Ap->Mode->AbsoluteMinY);
        HwRow (D, L"Max", L"%ld x %ld", Ap->Mode->AbsoluteMaxX, Ap->Mode->AbsoluteMaxY);
        HwRow (D, L"Attributes", L"0x%08x", Ap->Mode->Attributes);
      }
    } else if (Guid == &gEfiSimpleTextInputExProtocolGuid) {
      HwRow (D, L"Support", L"special keys, key states");
    }

    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  FreePool (Handles);
}

STATIC
VOID
HwScanInput (
  VOID
  )
{
  HwScanInputOne (&gEfiSimpleTextInProtocolGuid, L"Text input");
  HwScanInputOne (&gEfiSimpleTextInputExProtocolGuid, L"Text input EX");
  HwScanInputOne (&gEfiSimplePointerProtocolGuid, L"Pointer");
  HwScanInputOne (&gEfiAbsolutePointerProtocolGuid, L"Abs pointer");

  if (mCat[HW_INPUT].Count == 0) {
    HW_DEV  *D = HwAddDev (HW_INPUT, L"No input protocols");

    if (D != NULL) {
      HwRow (D, L"Note", L"ConIn is consumed by the shell UI");
    }
  }
}

//
// Platform services
//
STATIC
VOID
HwScanServ (
  VOID
  )
{
  EFI_STATUS  Status;

  //
  // Real time clock: the arch protocol carries a NULL interface, so the
  // time comes straight from the runtime services.
  //
  {
    HW_DEV  *D = HwAddDev (HW_SERV, L"Real time clock");

    if (D == NULL) {
      return;
    }

    if (gRT == NULL) {
      HwRow (D, L"Status", L"no runtime services");
    } else {
      EFI_TIME               T;
      EFI_TIME_CAPABILITIES  Cap;

      ZeroMem (&T, sizeof (T));
      Status = gRT->GetTime (&T, &Cap);

      if (!EFI_ERROR (Status)) {
        HwRow (D, L"Date", L"%04u-%02u-%02u", T.Year, T.Month, T.Day);
        HwRow (D, L"Time", L"%02u:%02u:%02u", T.Hour, T.Minute, T.Second);
        HwRow (D, L"Nanosec", L"%u", T.Nanosecond);
        HwRow (D, L"TimeZone", L"%d", (INTN)T.TimeZone);
        HwRow (D, L"Resolution", L"%u", Cap.Resolution);
        HwRow (D, L"Accuracy", L"%u ppm", Cap.Accuracy);
      } else {
        HwRow (D, L"GetTime", L"%r", Status);
      }
    }
  }

  //
  // Architectural protocols (usually installed with a NULL interface, so
  // presence is checked through the handle database).
  //
  {
    struct {
      EFI_GUID      *Guid;
      CONST CHAR16  *Label;
    } Svc[] = {
      { &gEfiWatchdogTimerArchProtocolGuid,   L"Watchdog timer" },
      { &gEfiResetArchProtocolGuid,           L"Reset" },
      { &gEfiMetronomeArchProtocolGuid,       L"Metronome" },
      { &gEfiTimerArchProtocolGuid,           L"Timer" },
      { &gEfiCpuArchProtocolGuid,             L"CPU arch" },
      { &gEfiCpuIo2ProtocolGuid,              L"CPU I/O" },
    };
    UINTN  K;

    for (K = 0; K < ARRAY_SIZE (Svc); K++) {
      HW_DEV   *D = HwAddDev (HW_SERV, L"%s", Svc[K].Label);
      UINTN    Num = 0;

      if (D == NULL) {
        return;
      }

      Status = gBS->LocateHandle (
                      ByProtocol, Svc[K].Guid, NULL, &Num, NULL
                      );

      if (!EFI_ERROR (Status) && (Num > 0)) {
        HwRow (D, L"Status", L"installed (%u handles)", (UINT32)Num);
      } else {
        HwRow (D, L"Status", L"not present (%r)", Status);
      }
    }
  }

  //
  // Serial ports
  //
  {
    UINTN       Count = 0;
    EFI_HANDLE  *Handles = NULL;
    UINTN       I;

    if (!EFI_ERROR (gBS->LocateHandleBuffer (
                       ByProtocol, &gEfiSerialIoProtocolGuid, NULL, &Count, &Handles)))
    {
      for (I = 0; I < Count; I++) {
        EFI_SERIAL_IO_PROTOCOL  *Uart = NULL;
        HW_DEV                  *D;

        D = HwAddDev (HW_SERV, L"Serial port %u", (UINT32)I);

        if (D == NULL) {
          break;
        }

        if (!EFI_ERROR (gBS->HandleProtocol (
                          Handles[I], &gEfiSerialIoProtocolGuid, (VOID **)&Uart)) &&
            (Uart->Mode != NULL))
        {
          HwRow (D, L"Baud rate", L"%ld", Uart->Mode->BaudRate);
          HwRow (D, L"Data bits", L"%u", Uart->Mode->DataBits);
          HwRow (D, L"Parity", L"%u", Uart->Mode->Parity);
          HwRow (D, L"Stop bits", L"%u", Uart->Mode->StopBits);
          HwRow (D, L"Rx fifo", L"%u", Uart->Mode->ReceiveFifoDepth);
          HwRow (D, L"Timeout", L"%u us", Uart->Mode->Timeout);
        }

        HwPathRows (D, Handles[I]);
      }

      FreePool (Handles);
    } else if (mCat[HW_SERV].Count < HW_MAX_DEV) {
      HW_DEV  *D = HwAddDev (HW_SERV, L"Serial ports");

      if (D != NULL) {
        HwRow (D, L"Status", L"none found");
      }
    }
  }

  //
  // Firmware volumes
  //
  {
    UINTN       Count = 0;
    EFI_HANDLE  *Handles = NULL;
    UINTN       I;

    if (!EFI_ERROR (gBS->LocateHandleBuffer (
                       ByProtocol, &gEfiFirmwareVolumeBlockProtocolGuid, NULL, &Count, &Handles)))
    {
      for (I = 0; (I < Count) && (I < 8); I++) {
        EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *Fvb = NULL;
        HW_DEV                              *D;
        UINT64                              Phys = 0;
        UINT32                              Attr = 0;
        UINTN                               BlkSize = 0;
        UINTN                               NumBlocks = 0;

        D = HwAddDev (HW_SERV, L"Firmware volume %u", (UINT32)I);

        if (D == NULL) {
          break;
        }

        if (!EFI_ERROR (gBS->HandleProtocol (
                          Handles[I], &gEfiFirmwareVolumeBlockProtocolGuid, (VOID **)&Fvb)))
        {
          if (Fvb->GetPhysicalAddress != NULL) {
            Fvb->GetPhysicalAddress (Fvb, &Phys);
          }

          if (Fvb->GetAttributes != NULL) {
            Fvb->GetAttributes (Fvb, &Attr);
          }

          if (Fvb->GetBlockSize != NULL) {
            Fvb->GetBlockSize (Fvb, 0, &BlkSize, &NumBlocks);
          }

          HwRow (D, L"Base", L"0x%lx", Phys);
          HwRow (D, L"Attributes", L"0x%08x", Attr);
          HwRow (D, L"Block 0", L"%ld B x %ld", BlkSize, NumBlocks);
        }

        HwPathRows (D, Handles[I]);
      }

      if ((Count > 8) && (mCat[HW_SERV].Count < HW_MAX_DEV)) {
        HW_DEV  *D = HwAddDev (HW_SERV, L".. %u more volumes", (UINT32)(Count - 8));

        (void)D;
      }

      FreePool (Handles);
    }
  }
}

//
// SMBIOS
//
STATIC
CONST CHAR16 *
HwSmbiosTypeName (
  IN UINT8  Type
  )
{
  switch (Type) {
    case 0:  return L"BIOS";
    case 1:  return L"System";
    case 2:  return L"Baseboard";
    case 3:  return L"Enclosure";
    case 4:  return L"Processor";
    case 5:  return L"Memory ctrl";
    case 6:  return L"Memory module";
    case 7:  return L"Cache";
    case 8:  return L"Port connector";
    case 9:  return L"System slots";
    case 10: return L"Onboard device";
    case 11: return L"OEM strings";
    case 12: return L"System config";
    case 13: return L"BIOS language";
    case 16: return L"Memory array";
    case 17: return L"Memory device";
    case 19: return L"Memory map";
    case 32: return L"Boot info";
    case 38: return L"IPMI";
    case 39: return L"System power";
    case 43: return L"OEM type";
    default: return L"Record";
  }
}

STATIC
VOID
HwScanSmbios (
  VOID
  )
{
  EFI_STATUS         Status;
  EFI_SMBIOS_PROTOCOL  *Smbios = NULL;
  EFI_SMBIOS_HANDLE  Handle;
  EFI_SMBIOS_TABLE_HEADER  *Rec;
  EFI_HANDLE         Producer;
  UINTN              Count;

  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&Smbios);

  if (EFI_ERROR (Status) || (Smbios == NULL)) {
    HW_DEV  *D = HwAddDev (HW_SMBIOS, L"No SMBIOS");

    if (D != NULL) {
      HwRow (D, L"Info", L"EFI_SMBIOS_PROTOCOL: %r", Status);
    }

    return;
  }

  HwRow (
         HwAddDev (HW_SMBIOS, L"SMBIOS %u.%u", Smbios->MajorVersion, Smbios->MinorVersion),
         L"Spec", L"version %u.%u", Smbios->MajorVersion, Smbios->MinorVersion
         );

  Handle = SMBIOS_HANDLE_PI_RESERVED;
  Count  = 0;

  while (Count < HW_MAX_DEV - 1) {
    Status = Smbios->GetNext (Smbios, &Handle, NULL, &Rec, &Producer);

    if (EFI_ERROR (Status) || (Rec == NULL)) {
      break;
    }

    {
      HW_DEV   *D;
      CHAR8    *Str;
      UINTN    StrIdx;

      D = HwAddDev (
           HW_SMBIOS, L"T%u %s",
           Rec->Type, HwSmbiosTypeName (Rec->Type)
           );

      if (D == NULL) {
        break;
      }

      Count++;
      UnicodeSPrint (D->Sub, sizeof (D->Sub), L"handle 0x%04x  len %u",
                     Rec->Handle, Rec->Length);
      HwRow (D, L"Handle", L"0x%04x", Rec->Handle);
      HwRow (D, L"Length", L"%u", Rec->Length);

      //
      // Unformatted string area.
      //
      Str    = (CHAR8 *)Rec + Rec->Length;
      StrIdx = 1;

      while ((*Str != 0) && (D->RowCount < HW_MAX_ROWS - 1)) {
        CHAR16  Buf[HW_VAL_W];
        UINTN   J;

        for (J = 0; (Str[J] != 0) && (J < HW_VAL_W - 1); J++) {
          Buf[J] = (CHAR16)(UINT8)Str[J];
        }

        Buf[J] = 0;
        HwRow (D, L"String", L"%u: %s", (UINT32)StrIdx, Buf);
        Str += J + 1;
        StrIdx++;
      }
    }
  }

  if (Count == 0) {
    HW_DEV  *D = HwAddDev (HW_SMBIOS, L"SMBIOS empty");

    if (D != NULL) {
      HwRow (D, L"Info", L"no records published");
    }
  }
}

//
// All handles + protocol matrix
//
STATIC
VOID
HwFreeMatrix (
  VOID
  )
{
  UINTN  G;

  for (G = 0; G < HW_GEN_COUNT; G++) {
    if (mGens[G].Handles != NULL) {
      FreePool (mGens[G].Handles);
      mGens[G].Handles = NULL;
      mGens[G].Count   = 0;
    }
  }
}

STATIC
VOID
HwBuildMatrix (
  VOID
  )
{
  UINTN  G;

  for (G = 0; G < HW_GEN_COUNT; G++) {
    EFI_STATUS  Status;

    Status = gBS->LocateHandleBuffer (
                    ByProtocol, mGens[G].Guid, NULL,
                    &mGens[G].Count, &mGens[G].Handles
                    );

    if (EFI_ERROR (Status)) {
      mGens[G].Count   = 0;
      mGens[G].Handles = NULL;
    }
  }
}

STATIC
VOID
HwScanHandles (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Count = 0;
  EFI_HANDLE  *Handles = NULL;
  UINTN       I;
  UINTN       Added = 0;

  Status = gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &Count, &Handles);

  if (EFI_ERROR (Status)) {
    HW_DEV  *D = HwAddDev (HW_HANDLES, L"Handle scan failed");

    if (D != NULL) {
      HwRow (D, L"Info", L"%r", Status);
    }

    return;
  }

  {
    HW_DEV  *D = HwAddDev (HW_HANDLES, L"Summary");

    if (D != NULL) {
      UINTN  G;

      HwRow (D, L"Total handles", L"%u", Count);

      for (G = 0; G < HW_GEN_COUNT; G++) {
        if (mGens[G].Count > 0) {
          HwRow (D, mGens[G].Name, L"%u", mGens[G].Count);
        }
      }
    }
  }

  for (I = 0; (I < Count) && (Added < HW_MAX_DEV - 2); I++) {
    HW_DEV  *D;

    D = HwAddDev (HW_HANDLES, L"Handle 0x%016x", (UINT64)(UINTN)Handles[I]);

    if (D == NULL) {
      break;
    }

    Added++;
    HwProtocolRows (D, Handles[I]);
    HwPathRows (D, Handles[I]);
  }

  if (I < Count) {
    HW_DEV  *D = HwAddDev (HW_HANDLES, L".. %u more handles", (UINT32)(Count - I));

    (void)D;
  }

  FreePool (Handles);
}

// ---------------------------------------------------------------------------
// Rescan
// ---------------------------------------------------------------------------

STATIC CONST CHAR8  *mCatAscii[HW_CAT_COUNT] = {
  "platform", "memory", "pci", "usb", "block", "fs", "video", "net", "input", "serv", "smbios", "handles"
};

STATIC VOID
HwRescan (
  VOID
  )
{
  UINTN  C;
  UINTN  Total;

  mBusy    = TRUE;
  mCfgOpen = FALSE;
  UnicodeSPrint (mStatus, sizeof (mStatus), L"Scanning firmware protocols ...");
  UiInvalidateAll (mWin);

  for (C = 0; C < HW_CAT_COUNT; C++) {
    mCat[C].Count = 0;
  }

  HwFreeMatrix ();
  HwBuildMatrix ();

  HwScanPlatform ();
  HwScanMemory ();
  HwScanPci ();
  HwScanUsb ();
  HwScanBlock ();
  HwScanFs ();
  HwScanVideo ();
  HwScanNet ();
  HwScanInput ();
  HwScanServ ();
  HwScanSmbios ();
  HwScanHandles ();

  Total = 0;

  for (C = 0; C < HW_CAT_COUNT; C++) {
    Total += mCat[C].Count;
    DEBUG ((
      DEBUG_ERROR,
      "HW: cat %a -> %u devices\n",
      mCatAscii[C],
      (UINT32)mCat[C].Count
      ));
  }

  UnicodeSPrint (
                 mStatus, sizeof (mStatus),
                 L"%u devices - Up/Down select, PgUp/PgDn scroll, F5 rescan, F2 save, F10 quit",
                 (UINT32)Total
                 );
  StrCpyS (mStatusBase, sizeof (mStatusBase) / sizeof (CHAR16), mStatus);
  HwRefreshStatus ();
  mBusy = FALSE;
  DEBUG ((DEBUG_ERROR, "HW: scan done: %u devices\n", (UINT32)Total));
}

// ---------------------------------------------------------------------------
// Report file
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
HwFileStr (
  IN EFI_FILE  *File,
  IN CONST CHAR16  *Text
  )
{
  UINTN  Size = StrLen (Text) * sizeof (CHAR16);

  return File->Write (File, &Size, (VOID *)Text);
}

STATIC
VOID
HwSaveReport (
  VOID
  )
{
  EFI_STATUS      Status;
  EFI_STATUS      Err;
  UINTN           Count = 0;
  EFI_HANDLE      *Handles = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs = NULL;
  EFI_FILE        *Root = NULL;
  EFI_FILE        *Out = NULL;
  CHAR16          Buf[256];
  UINTN           C;
  UINTN           I;
  UINTN           R;
  UINTN           Devs = 0;

  Err = gBS->LocateHandleBuffer (
               ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles
               );

  if (EFI_ERROR (Err) || (Count == 0)) {
    UnicodeSPrint (mStatus, sizeof (mStatus), L"F2: no file system volume for the report");
    return;
  }

  Sfs  = NULL;
  Root = NULL;
  Out  = NULL;

  Err = gBS->HandleProtocol (Handles[0], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs);

  if (!EFI_ERROR (Err)) {
    Err = Sfs->OpenVolume (Sfs, &Root);
  }

  if (!EFI_ERROR (Err)) {
    Err = Root->Open (
                  Root, &Out, L"\\HwInfo.txt",
                  EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0
                  );
  }

  if (!EFI_ERROR (Err)) {
    CHAR16  Bom = 0xFEFF;

    HwFileStr (Out, &Bom);
    UnicodeSPrint (Buf, sizeof (Buf), L"HwInfo report - GoodEfiShell UEFI desktop\r\n\r\n");
    HwFileStr (Out, Buf);

    for (C = 0; C < HW_CAT_COUNT; C++) {
      UnicodeSPrint (
                     Buf, sizeof (Buf), L"== %s (%u) ==\r\n",
                     mChipName[C], (UINT32)mCat[C].Count
                     );
      HwFileStr (Out, Buf);

      for (I = 0; I < mCat[C].Count; I++) {
        HW_DEV  *D = &mCat[C].Dev[I];

        if (D->Sub[0] != L'\0') {
          UnicodeSPrint (Buf, sizeof (Buf), L"  [%s] %s\r\n", D->Sub, D->Title);
        } else {
          UnicodeSPrint (Buf, sizeof (Buf), L"  %s\r\n", D->Title);
        }

        HwFileStr (Out, Buf);

        for (R = 0; R < D->RowCount; R++) {
          UnicodeSPrint (
                         Buf, sizeof (Buf), L"      %-20s %s\r\n",
                         D->Rows[R].Key, D->Rows[R].Val
                         );
          HwFileStr (Out, Buf);
        }

        Devs++;
      }

      HwFileStr (Out, L"\r\n");
    }

    Out->Flush (Out);
    Out->Close (Out);
    Status = EFI_SUCCESS;
  } else {
    Status = Err;
  }

  if (Root != NULL) {
    Root->Close (Root);
  }

  FreePool (Handles);

  if (EFI_ERROR (Status)) {
    UnicodeSPrint (mStatus, sizeof (mStatus), L"F2: writing HwInfo.txt failed %r", Status);
  } else {
    UnicodeSPrint (
                   mStatus, sizeof (mStatus),
                   L"Report written to %s:\\HwInfo.txt (%u devices)",
                   L"fs0", (UINT32)Devs
                   );
  }

  DEBUG ((DEBUG_ERROR, "HW: report saved %r devices=%u\n", Status, (UINT32)Devs));
}

// ---------------------------------------------------------------------------
// Layout and painting
// ---------------------------------------------------------------------------

STATIC CONST CHAR16  *mChipNameSm[HW_CAT_COUNT] = {
  L"Plat", L"Mem", L"PCI", L"USB", L"Block", L"Files", L"Video",
  L"Net", L"Input", L"Svc", L"SMBIOS", L"Hand"
};

//
// The strip adapts to the client width: full labels first, then short
// labels, then tighter padding. Recomputed on every paint; hit-testing
// reuses the last layout.
//
STATIC UINTN    mChipPad   = 22;
STATIC BOOLEAN  mChipShort = FALSE;

//
// List | detail split: a proportion of the client width with a floor, so
// the rail grows with the window instead of staying a fixed 320 px. The
// width is cached by the paint pass; hit-testing derives the same border.
//
STATIC UINT32  mWinW = 980;

STATIC
INT32
HwListW (
  VOID
  )
{
  return MAX ((INT32)(mWinW * 34 / 100), 240);
}

STATIC
CONST CHAR16 *
HwChipLabel (
  IN UINTN  Index
  )
{
  return mChipShort ? mChipNameSm[Index] : mChipName[Index];
}

STATIC
VOID
HwChipLayout (
  IN UINTN  ClientW
  )
{
  UINTN   I;
  UINTN   Text;
  BOOLEAN Short;

  for (Short = FALSE; Short <= TRUE; Short++) {
    for (I = 0, Text = 0; I < HW_CAT_COUNT; I++) {
      Text += UiTextWidth (&gFontUiSm, Short ? mChipNameSm[I] : mChipName[I]);
    }

    // 10 px left margin + padding baked into each chip.
    //
    if ((10 + Text + HW_CAT_COUNT * 22) <= ((ClientW >= 30) ? ClientW - 20 : 0)) {
      mChipShort = Short;
      mChipPad   = 22;
      return;
    }

    if (Short) {
      mChipShort = TRUE;
      mChipPad   = (HW_CAT_COUNT > 0) && (ClientW > (20 + Text))
                     ? MAX (10, ((ClientW - 20 - Text) / HW_CAT_COUNT))
                     : 10;
      return;
    }
  }
}

STATIC UINTN  mHoverChip = HW_MAX_DEV;

STATIC
VOID
HwChipRect (
  IN  UINTN   Index,
  OUT UI_RECTI  *R
  )
{
  INT32  X;
  UINTN  I;

  X = 10;

  for (I = 0; I < Index; I++) {
    X += (INT32)(UiTextWidth (&gFontUiSm, HwChipLabel (I)) + mChipPad);
  }

  R->X = X;
  R->Y = 7;
  R->W = (INT32)(UiTextWidth (&gFontUiSm, HwChipLabel (Index)) + mChipPad);
  R->H = HW_CHIP_H - 14;
}

STATIC
INTN
HwChipHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  UI_RECTI  R;
  UINTN     I;

  for (I = 0; I < HW_CAT_COUNT; I++) {
    HwChipRect (I, &R);

    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return (INTN)I;
    }
  }

  return -1;
}

STATIC
UINTN
HwVisibleRows (
  IN UINT32  WinH
  )
{
  INTN  H;

  H  = (INTN)WinH - HW_CHIP_H - HW_STATUS_H - 58;
  H /= HW_INFO_ROW_H;

  return (UINTN)MAX (H, 1);
}

STATIC
VOID
HwClamp (
  IN UINT32  WinH
  )
{
  HW_CAT  *C = &mCat[mCur];
  UINTN   ListRows;
  UINTN   Vis;

  if (C->Count == 0) {
    mSel = 0;
  } else if (mSel >= C->Count) {
    mSel = C->Count - 1;
  }

  ListRows = (WinH - HW_CHIP_H - HW_STATUS_H) / HW_ROW_H;

  if (ListRows > 0) {
    if (mSel < mListTop) {
      mListTop = mSel;
    }

    if (mSel >= mListTop + ListRows) {
      mListTop = mSel - ListRows + 1;
    }

    if (mListTop > C->Count) {
      mListTop = 0;
    }
  } else {
    mListTop = 0;
  }

  Vis = HwVisibleRows (WinH);

  {
    HW_DEV  *D = (C->Count > 0 && mSel < C->Count) ? &C->Dev[mSel] : NULL;
    INTN    Max;

    Max = (D != NULL && D->RowCount > Vis) ? (INTN)(D->RowCount - Vis) : 0;

    if (mScroll > Max) {
      mScroll = Max;
    }

    if (mScroll < 0) {
      mScroll = 0;
    }
  }
}

STATIC
VOID
HwPaint (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      *Px;
  UINT32      W;
  UINT32      H;
  CONST UI_THEME  *T;
  HW_CAT      *C;
  HW_DEV      *Sel;
  UI_RECTI    R;
  UINTN       I;
  INT32       y;
  INT32       ListY;
  INT32       ListH;
  INT32       Lw;

  Px = NULL;
  Status = UiGetBuffer (mWin, &Px, &W, &H);

  if (EFI_ERROR (Status) || (Px == NULL)) {
    return;
  }

  T   = UiThemeRef ();
  mWinW = W;

  if (mCfgOpen) {
    HwCfgPaint ();
    return;
  }

  C   = &mCat[mCur];
  Sel = (mSel < C->Count) ? &C->Dev[mSel] : NULL;

  HwClamp (H);

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  //
  // Category chips
  //
  HwChipLayout (W);

  for (I = 0; I < HW_CAT_COUNT; I++) {
    HwChipRect (I, &R);

    UiFillRound (
                 Px, W, H, R.X, R.Y, R.W, R.H, 12,
                 (I == mCur) ? T->Accent
                              : ((I == mHoverChip) ? T->ControlBgHover : T->ControlBg),
                 255
                 );
    UiTextOutClipped (
                      Px, W, H, R.X + (INT32)(mChipPad / 2), R.Y + 4,
                      R.W - (INT32)mChipPad, HwChipLabel (I), &gFontUiSm,
                      (I == mCur) ? T->AccentText : T->TextPrimary, FALSE, R.H - 8
                      );
  }

  UiFillRect (Px, W, H, 0, HW_CHIP_H - 1, (INT32)W, 1, T->Divider);

  ListY = HW_CHIP_H;
  ListH = (INT32)H - HW_CHIP_H - HW_STATUS_H;
  Lw    = HwListW ();

  //
  // Device list
  //
  for (I = mListTop; I < C->Count; I++) {
    y = ListY + (INT32)((I - mListTop) * HW_ROW_H);

    if (y + HW_ROW_H > ListY + ListH) {
      break;
    }

    if (I == mSel) {
      UiFillRect (Px, W, H, 2, y, Lw - 4, HW_ROW_H, T->Accent);
    } else if ((I & 1) != 0) {
      UiFillRect (Px, W, H, 2, y, Lw - 4, HW_ROW_H, T->WindowBgAlt);
    }

    UiTextOutClipped (
                      Px, W, H, 10, y + 2, Lw - 20, C->Dev[I].Title, &gFontUiSm,
                      (I == mSel) ? T->AccentText : T->TextPrimary, TRUE, 15
                      );

    if (C->Dev[I].Sub[0] != 0) {
      UiTextOutClipped (
                        Px, W, H, 10, y + 19, Lw - 20, C->Dev[I].Sub, &gFontUiSm,
                        (I == mSel) ? T->AccentText : T->TextSecondary, FALSE, 13
                        );
    }
  }

  if (C->Count == 0) {
    UiTextOutClipped (
                      Px, W, H, 14, ListY + 20, Lw - 28, L"No devices", &gFontUiSm,
                      T->TextSecondary, FALSE, 16
                      );
  }

  UiFillRect (Px, W, H, Lw, ListY, 1, ListH, T->Divider);

  UiScrollBar (
    Px, W, H,
    Lw - 9,
    ListY,
    ListH,
    (UINT32)mListTop, (UINT32)C->Count, (UINT32)(ListH / HW_ROW_H)
    );

  //
  // Detail panel
  //
  {
    INT32  Dx;
    INT32  Dw;

    Dx = Lw + 18;
    Dw = (INT32)W - Dx - 14;

    if (Sel != NULL) {
      UiTextOutClipped (Px, W, H, Dx, ListY + 8, Dw, Sel->Title, &gFontUiMd, T->TextPrimary, TRUE, 20);

      if (Sel->Sub[0] != 0) {
        UiTextOutClipped (
                          Px, W, H, Dx, ListY + 32, Dw, Sel->Sub, &gFontUiSm,
                          T->TextSecondary, FALSE, 14
                          );
      }

      y = ListY + 58 - (INT32)(mScroll * HW_INFO_ROW_H);

      for (I = 0; I < Sel->RowCount; I++) {
        if ((y >= ListY + 52) && (y + HW_INFO_ROW_H <= (INT32)H - HW_STATUS_H)) {
          if ((I & 1) != 0) {
            UiFillRect (Px, W, H, Dx - 8, y, Dw + 16, HW_INFO_ROW_H, T->WindowBgAlt);
          }

          UiTextOutClipped (
                            Px, W, H, Dx, y + 4, 150, Sel->Rows[I].Key, &gFontUiSm,
                            T->TextSecondary, FALSE, HW_INFO_ROW_H - 8
                            );
          UiTextOutClipped (
                            Px, W, H, Dx + 164, y + 4, Dw - 170, Sel->Rows[I].Val, &gFontMono,
                            T->TextPrimary, FALSE, HW_INFO_ROW_H - 8
                            );
        }

        y += HW_INFO_ROW_H;
      }

      UiScrollBar (
        Px, W, H,
        (INT32)W - 9,
        ListY + 52,
        (INT32)H - HW_STATUS_H - (ListY + 52) - 4,
        (UINT32)mScroll, (UINT32)Sel->RowCount,
        (UINT32)(((INT32)H - HW_STATUS_H - (ListY + 52)) / HW_INFO_ROW_H)
        );
    } else {
      UiTextOutClipped (
                        Px, W, H, Dx, ListY + 10, Dw, L"Select a device", &gFontUiSm,
                        T->TextDisabled, FALSE, 16
                        );
    }
  }

  //
  // Status bar
  //
  UiFillRect (Px, W, H, 0, (INT32)H - HW_STATUS_H, (INT32)W, HW_STATUS_H, T->WindowBgAlt);
  UiFillRect (Px, W, H, 0, (INT32)H - HW_STATUS_H, (INT32)W, 1, T->Divider);
  UiTextOutClipped (
                    Px, W, H, 12, (INT32)H - HW_STATUS_H + 5, (INT32)W - 24, mStatus,
                    &gFontUiSm, T->TextSecondary, FALSE, 15
                    );
}

// ---------------------------------------------------------------------------
// Input handling
// ---------------------------------------------------------------------------

STATIC
VOID
HwSelectCat (
  IN UINTN  Cat
  )
{
  if (Cat >= HW_CAT_COUNT) {
    return;
  }

  mCfgOpen = FALSE;

  mCur     = Cat;
  mSel     = 0;
  mListTop = 0;
  mScroll  = 0;

  HwRefreshStatus ();

  if (mCur == HW_HANDLES) {
    DEBUG ((DEBUG_ERROR, "HW: handles page: %u devices\n", (UINT32)mCat[mCur].Count));
  }
}

STATIC
BOOLEAN
HwKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  HW_CAT  *C = &mCat[mCur];

  DEBUG ((
    DEBUG_ERROR,
    "HW: key Ch=%x Scan=%x SS=%x cat=%u\n",
    Ev->Char, Ev->Scan, Ev->ShiftState, (UINT32)mCur
    ));

  if (mCfgOpen) {
    return HwCfgKey (Ev);
  }

  if (((Ev->Char == CHAR_CARRIAGE_RETURN) || (Ev->Char == CHAR_LINEFEED)) &&
      (mCur == HW_PCI) && (mSel < mPciN))
  {
    HwCfgOpenDev (mSel);
    return FALSE;
  }

  switch (Ev->Scan) {
    case SCAN_UP:
      if (mSel > 0) {
        mSel--;
        mScroll = 0;
      }

      break;

    case SCAN_DOWN:
      if ((mSel + 1) < C->Count) {
        mSel++;
        mScroll = 0;
      }

      break;

    case SCAN_LEFT:
      if (mCur > 0) {
        HwSelectCat (mCur - 1);
      }

      break;

    case SCAN_RIGHT:
      if ((mCur + 1) < HW_CAT_COUNT) {
        HwSelectCat (mCur + 1);
      }

      break;

    case SCAN_HOME:
      mScroll = 0;
      break;

    case SCAN_END:
      mScroll = 100000;    // clamped in HwClamp
      break;

    case SCAN_PAGE_UP:
      mScroll -= 6;
      break;

    case SCAN_PAGE_DOWN:
      mScroll += 6;
      break;

    case SCAN_F2:
      HwSaveReport ();
      break;

    case SCAN_F5:
      HwRescan ();
      break;

    case SCAN_ESC:
    case SCAN_F10:
      return TRUE;

    default:
      break;
  }

  return FALSE;
}

STATIC
BOOLEAN
HwMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  INT32   Hit;
  INTN    Chip;
  HW_CAT  *C = &mCat[mCur];

  if (mCfgOpen) {
    INTN  Byte;

    if (Ev->Type == WM_MOUSE_DOWN) {
      Byte = ((Ev->Buttons & GOOD_EFI_MB_LEFT) != 0) ? HwCfgHit (Ev->X, Ev->Y) : -1;

      if (Byte >= 0) {
        mCfgOff  = (UINTN)Byte;
        mCfgPend = -1;
        UiInvalidateAll (mWin);
      }
    } else if (Ev->Type == WM_MOUSE_WHEEL) {
      if (Ev->Wheel != 0) {
        HwCfgMove ((Ev->Wheel > 0) ? -16 : 16);
        UiInvalidateAll (mWin);
      }
    }

    return FALSE;
  }

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Chip = HwChipHit (Ev->X, Ev->Y);

      if ((UINTN)Chip != mHoverChip) {
        mHoverChip = (UINTN)Chip;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Ev->Buttons & GOOD_EFI_MB_LEFT) == 0) {
        break;
      }

      Chip = HwChipHit (Ev->X, Ev->Y);

      if (Chip >= 0) {
        HwSelectCat ((UINTN)Chip);
        break;
      }

      if ((Ev->X < HwListW ()) && (Ev->Y >= HW_CHIP_H)) {
        INTN  Row;

        Row = (Ev->Y - HW_CHIP_H) / HW_ROW_H;

        if ((Row >= 0) && ((UINTN)(mListTop + Row) < C->Count)) {
          mSel = mListTop + Row;
          mScroll = 0;
          UiInvalidateAll (mWin);
        }
      }

      break;

    case WM_MOUSE_DBLCLICK:
      if ((mCur == HW_PCI) && (Ev->X < HwListW ()) && (Ev->Y >= HW_CHIP_H)) {
        INTN  Row;

        Row = (Ev->Y - HW_CHIP_H) / HW_ROW_H;

        if ((Row >= 0) &&
            ((UINTN)(mListTop + Row) < C->Count) &&
            ((UINTN)(mListTop + Row) < mPciN))
        {
          mSel = (UINTN)(mListTop + Row);
          HwCfgOpenDev (mSel);
        }
      }

      break;

    case WM_MOUSE_WHEEL:
      Hit = (Ev->Wheel < 0) ? -1 : ((Ev->Wheel > 0) ? 1 : 0);

      if (Hit != 0) {
        mScroll -= Hit * 3;
        UiInvalidateAll (mWin);
      }

      break;

    default:
      break;
  }

  return FALSE;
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
  EFI_STATUS      Status;
  GOOD_EFI_UI_EVENT  Ev;

  DEBUG ((DEBUG_ERROR, "HW: app started\n"));

  mCat = AllocateZeroPool (sizeof (HW_CAT) * HW_CAT_COUNT);

  if (mCat == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = UiConnect ();

  if (EFI_ERROR (Status) || (Ui () == NULL)) {
    return EFI_UNSUPPORTED;
  }

  UnicodeSPrint (mStatus, sizeof (mStatus), L"Scanning ...");

  Status = Ui ()->CreateWindow (
                   Ui (), L"HwInfo", 1000, 620,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &mWin
                   );

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "HW: CreateWindow failed %r\n", Status));
    return Status;
  }

  HwRescan ();
  UiInvalidateAll (mWin);

  while (!mQuit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "HW: UiWait failed %r - exiting\n", Status));
      break;
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        HwPaint ();
        break;

      case WM_KEY_DOWN:
        if (HwKey (&Ev)) {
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
        if (HwMouse (&Ev)) {
          mQuit = TRUE;
        }

        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        DEBUG ((DEBUG_ERROR, "HW: quit on event T=%x\n", Ev.Type));
        mQuit = TRUE;
        break;

      default:
        break;
    }
  }

  DEBUG ((DEBUG_ERROR, "HW: main loop done (quit=%d)\n", (INT32)mQuit));
  Ui ()->DestroyWindow (Ui (), mWin);
  HwFreeMatrix ();
  return EFI_SUCCESS;
}

