/** @file
  EfiInfo - read-only firmware information viewer for the GoodEfiShell desktop.

  Eight pages:

  Boot        - Timeout / BootNext / BootCurrent plus every Boot####, SysPrep####
                and Driver#### load option in its order list (state, attributes,
                optional data size and pretty-printed file path), including
                Boot#### variables that no order list references.
  Variables   - every variable the runtime service GetNextVariableName() walks
                (name, vendor GUID, attributes, data size), sorted by name;
                well-known vendor GUIDs are named.
  Protocols   - a curated matrix of well-known EFI protocols with the number
                of handles each one is installed on and, per handle, a device
                path or loaded-image description.
  Drivers     - every image the firmware loaded (EFI_LOADED_IMAGE_PROTOCOL on
                any handle): readable driver name from the Component Name
                protocols, origin file path or firmware volume, image base
                and size, memory type (application, DXE driver, runtime
                driver), parent image, load options and whether the handle
                also carries a Driver Binding protocol.
  SecureBoot  - SecureBoot / SetupMode / AuditMode / DeployedMode state and a
                parsed dump of the PK, KEK, db, dbx, dbt and dbr signature
                databases: X.509 certificates (subject, issuer, validity) and
                hash entries, exactly as stored in EFI_SIGNATURE_LIST form.
  SMBIOS      - all records from EFI_SMBIOS_PROTOCOL (config-table entry point
                fallback): type names, handles, key formatted fields and the
                unformatted string area of every record.
  ACPI        - the root system description pointer (RSDP) found through the
                ACPI 1.0/2.0 GUID config-table entries (or by scanning all
                configuration tables for the "RSD PTR " signature), followed
                by the RSDT/XSDT and every table they reference: signature,
                friendly name, OEM strings, revision, length, checksum state
                and a per-signature description; MADT and MCFG additionally
                get a parsed summary.  F6 or the Export button writes
                RSDP.bin, INDEX.txt and one .bin file per table into the
                \acpi directory of the volume the application runs from.
  DeviceTree  - the flattened device tree (FDT) published through the FDT
                config table, rendered as an indented node/property tree;
                when the firmware publishes none, the raw configuration table
                entries are listed instead.

  The application never writes a variable and never changes firmware state;
  the only output is the optional ACPI table export file set.

  Keys: Left/Right switch page, Up/Down select, PgUp/PgDn jump, Home/End,
  mouse wheel selects in the list / scrolls the detail panel, F5 rescans,
  F6 exports the ACPI tables to \acpi, F10 / Esc quit.  Typing starts a
  live filter matched against the row name
  and - on the Variables page - the vendor GUID (with or without dashes);
  Backspace edits the filter, Esc clears it first and quits only when the
  filter is already empty.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Pi/PiFirmwareVolume.h>            // EFI_FVB_ATTRIBUTES_2 (FirmwareVolumeBlock.h needs it first)
#include <Pi/PiMultiPhase.h>                // EFI_AP_PROCEDURE for MpService.h
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <Protocol/DevicePath.h>
#include <Protocol/DevicePathToText.h>
#include <Protocol/ComponentName.h>         // EFI_COMPONENT_NAME_PROTOCOL
#include <Protocol/ComponentName2.h>        // EFI_COMPONENT_NAME2_PROTOCOL
#include <Protocol/DriverBinding.h>         // gEfiDriverBindingProtocolGuid
#include <Protocol/DevicePathFromText.h>     // gEfiDevicePathFromTextProtocolGuid
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileSystemInfo.h>            // EFI_FILE_SYSTEM_INFO for export
#include <Protocol/BlockIo.h>
#include <Protocol/DiskInfo.h>
#include <Protocol/PciIo.h>
#include <Protocol/PciRootBridgeIo.h>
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
#include <Protocol/MpService.h>              // gEfiMpServiceProtocolGuid
#include <Protocol/Variable.h>               // gEfiVariableArchProtocolGuid
#include <Protocol/VariableWrite.h>          // gEfiVariableWriteArchProtocolGuid
#include <Protocol/UnicodeCollation.h>       // gEfiUnicodeCollation2ProtocolGuid
#include <Protocol/Decompress.h>             // gEfiDecompressProtocolGuid
#include <Guid/GlobalVariable.h>            // gEfiGlobalVariableGuid
#include <Guid/ImageAuthentication.h>       // EFI_SIGNATURE_LIST, cert GUIDs
#include <Guid/SmBios.h>                    // gEfiSmbiosTableGuid / gEfiSmbios3TableGuid
#include <Guid/Fdt.h>                       // gFdtTableGuid
#include <Guid/Acpi.h>                      // gEfiAcpi20TableGuid / gEfiAcpi10TableGuid
#include <IndustryStandard/SmBios.h>        // SMBIOS_TABLE_TYPE0..19
#include <IndustryStandard/Acpi.h>          // EFI_ACPI_DESCRIPTION_HEADER, RSDP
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
// gEfiSecureBootEnableDisableGuid from SecurityPkg; spelled out locally so
// this application keeps depending on MdePkg only.
//
STATIC CONST EFI_GUID  mSecureBootEnableGuid = {
  0xf0a30bc7, 0xaf08, 0x4556, { 0x99, 0xc4, 0x0, 0x10, 0x9, 0xc9, 0x3a, 0x44 }
};

//
// Geometry
//
#define EFII_CHIP_H    38
#define EFII_STATUS_H  UI_STATUS_H
#define EFII_ROW_H     30
#define EFII_INFO_LH   20         // detail panel text line height

#define EFII_BOOT_MAX    48
#define EFII_VARS_MAX    400
#define EFII_PROTO_MAX   48
#define EFII_DRV_MAX     256
#define EFII_SEC_MAX     72
#define EFII_SMBIOS_MAX  96
#define EFII_ACPI_MAX    128
#define EFII_DT_MAX      320

//
// Export button at the right end of the chip strip (ACPI page only).
//
#define EFII_BTN_W     104
#define EFII_BTN_H     30

//
// Live search filter and the biggest list it can ever shrink.
//
#define EFII_FILTER    72
#define EFII_FIELD_W   300
#define EFII_VIS_MAX   400
#define EFII_GUIDTXT   40

//
// Fixed header size of a load option (Attributes + FilePathListLength;
// EFI_LOAD_OPTION is byte packed and has no Description member).
//
#define EFII_LO_HDR  (OFFSET_OF (EFI_LOAD_OPTION, FilePathListLength) + sizeof (UINT16))

//
// One list row on any page.
//
typedef struct {
  CHAR16    Name[72];       // list caption
  CHAR16    Value[96];      // right-aligned value / state
  CHAR16    Info[512];      // wrapped detail text
  UINT32    Num;            // Boot#### number, record type, row kind ...
  UINT32    Attr;           // variable attributes (Boot page)
  UINTN     Size;           // raw data size when relevant
  BOOLEAN   Active;         // enabled / installed / enrolled
} EFII_ITEM;

typedef struct {
  CONST CHAR16  *Label;
  UINTN         Max;
  UINTN         Count;
  EFII_ITEM     *Item;      // pool of Max entries
} EFII_TAB;

typedef enum {
  EFII_BOOT = 0,
  EFII_VARS,
  EFII_PROTO,
  EFII_DRV,
  EFII_SEC,
  EFII_SMBIOS,
  EFII_ACPI,
  EFII_DT,
  EFII_TAB_COUNT
} EFII_TAB_ID;

STATIC EFII_TAB  mTab[EFII_TAB_COUNT] = {
  { L"Boot",       EFII_BOOT_MAX,    0, NULL },
  { L"Variables",  EFII_VARS_MAX,    0, NULL },
  { L"Protocols",  EFII_PROTO_MAX,   0, NULL },
  { L"Drivers",    EFII_DRV_MAX,     0, NULL },
  { L"SecureBoot", EFII_SEC_MAX,     0, NULL },
  { L"SMBIOS",     EFII_SMBIOS_MAX,  0, NULL },
  { L"ACPI",       EFII_ACPI_MAX,    0, NULL },
  { L"DeviceTree", EFII_DT_MAX,      0, NULL }
};

STATIC UINTN           mCur     = EFII_BOOT;
STATIC UINTN           mSel     = 0;
STATIC UINTN           mSelLast = (UINTN)-1;  // row the detail panel shows
STATIC UINTN           mTop     = 0;          // list scroll
STATIC INTN            mScroll  = 0;          // detail panel scroll (lines)
STATIC BOOLEAN         mQuit    = FALSE;
STATIC UINTN           mHoverChip = 0xFFFFFFFF;
STATIC CHAR16          mStatus[160];
STATIC GOOD_EFI_UI_WINDOW mWin;
STATIC EFI_DEVICE_PATH_TO_TEXT_PROTOCOL  *mDpText = NULL;

//
// Live filter typed by the user; matched against the row name and, for the
// Variables page, the parallel mVarGuidTxt[] vendor-GUID text.  mVis[] maps
// visible row -> item index for the current page (identity when no filter).
//
STATIC CHAR16  mFilter[EFII_FILTER];
STATIC UINTN   mVis[EFII_VIS_MAX];
STATIC UINTN   mVisCount = 0;
STATIC CHAR16  mVarGuidTxt[EFII_VARS_MAX][EFII_GUIDTXT];

//
// ACPI state cached by EfScanAcpi; the export walks these instead of the
// (possibly filtered) display rows.  mWinW remembers the window width from
// the last paint so the mouse handlers can hit-test the Export button.
//
STATIC CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *mAcpiRsdp = NULL;
STATIC BOOLEAN      mAcpiRsdpIs20  = FALSE;
STATIC CONST UINT8  *mAcpiRoot     = NULL;   // RSDT / XSDT image
STATIC BOOLEAN      mAcpiRootIsXsdt = FALSE;
STATIC UINTN        mAcpiRootCount = 0;
STATIC UINT32       mWinW     = 0;
STATIC UINTN        mHoverBtn = 0xFFFFFFFF;

//
// List | detail split: a proportion of the client width (about a third)
// with a floor, so the rail scales with the window instead of staying a
// fixed 340 px. Hit-testing derives the same border from the width the
// paint pass cached in mWinW.
//
STATIC
INT32
EfListW (
  VOID
  )
{
  return MAX ((INT32)(mWinW * 35 / 100), 240);
}

// ---------------------------------------------------------------------------
// Logging / status line
// ---------------------------------------------------------------------------

#define EFII  "EFII: "

STATIC
VOID
EfSay (
  IN CONST CHAR16  *Msg
  )
{
  StrCpyS (mStatus, ARRAY_SIZE (mStatus), Msg);
  DEBUG ((DEBUG_ERROR, EFII "%s\n", Msg));
}

STATIC
VOID
EfSayF (
  IN CONST CHAR16  *Fmt,
  ...
  )
{
  VA_LIST  Args;

  VA_START (Args, Fmt);
  UnicodeVSPrint (mStatus, sizeof (mStatus), Fmt, Args);
  VA_END (Args);
  DEBUG ((DEBUG_ERROR, EFII "%s\n", mStatus));
}

STATIC
VOID
EfLog (
  IN CONST CHAR8  *Fmt,
  ...
  )
{
  CHAR8    Buf[512];
  UINTN    Pre;
  VA_LIST  Args;

  Pre = AsciiStrLen (EFII);
  CopyMem (Buf, EFII, Pre);

  VA_START (Args, Fmt);
  AsciiVSPrint (Buf + Pre, sizeof (Buf) - Pre, Fmt, Args);
  VA_END (Args);

  DEBUG ((DEBUG_ERROR, "%a", Buf));
}

// ---------------------------------------------------------------------------
// Variable / string helpers
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EfVarGet (
  IN  CONST CHAR16  *Name,
  IN  EFI_GUID      *Guid,
  OUT UINT32        *Attr OPTIONAL,
  OUT VOID          **Data,
  OUT UINTN         *Size
  )
{
  EFI_STATUS  Status;
  UINTN       S;
  VOID        *Buf;
  UINT8       Probe[16];

  if (Attr != NULL) {
    *Attr = 0;
  }

  *Data = NULL;
  *Size = 0;

  //
  // Probe with a real buffer first: some variable drivers answer a zero
  // length request without ever reporting the size (see EfiMenu notes).
  //
  S = sizeof (Probe);
  Status = gRT->GetVariable ((CHAR16 *)Name, Guid, Attr, &S, Probe);

  if ((Status != EFI_SUCCESS) && (Status != EFI_BUFFER_TOO_SMALL)) {
    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  Buf = AllocatePool ((S > 0) ? S : 1);

  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (Status == EFI_SUCCESS) {
    CopyMem (Buf, Probe, S);
  } else {
    Status = gRT->GetVariable ((CHAR16 *)Name, Guid, Attr, &S, Buf);

    if (EFI_ERROR (Status)) {
      FreePool (Buf);
      return Status;
    }
  }

  *Data = Buf;
  *Size = S;
  return EFI_SUCCESS;
}

STATIC
VOID
EfGuidText (
  OUT CHAR16         *Buf,
  IN  UINTN          BufSize,
  IN  CONST EFI_GUID *G
  )
{
  UnicodeSPrint (
    Buf, BufSize, L"%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
    G->Data1, G->Data2, G->Data3, G->Data4[0], G->Data4[1], G->Data4[2],
    G->Data4[3], G->Data4[4], G->Data4[5], G->Data4[6], G->Data4[7]
    );
}

STATIC
EFII_ITEM *
EfAdd (
  IN EFII_TAB_ID     Tab,
  IN CONST CHAR16    *NameFmt,
  ...
  )
{
  VA_LIST    Args;
  EFII_TAB   *T;
  EFII_ITEM  *I;

  if (Tab >= EFII_TAB_COUNT) {
    return NULL;
  }

  T = &mTab[Tab];

  if ((T->Item == NULL) || (T->Count >= T->Max)) {
    return NULL;
  }

  I = &T->Item[T->Count++];
  ZeroMem (I, sizeof (*I));

  VA_START (Args, NameFmt);
  UnicodeVSPrint (I->Name, sizeof (I->Name), NameFmt, Args);
  VA_END (Args);

  return I;
}

//
// ASCII (Latin-1) to CHAR16 copy with bounds; returns chars written.
//
STATIC
UINTN
EfA2W (
  OUT CHAR16       *Dst,
  IN  UINTN        DstChars,
  IN  CONST CHAR8  *Src,
  IN  UINTN        MaxBytes
  )
{
  UINTN  I;

  I = 0;

  while ((I + 1 < DstChars) && (I < MaxBytes) && (Src[I] != 0)) {
    Dst[I] = (CHAR16)(UINT8)Src[I];
    I++;
  }

  Dst[I] = 0;
  return I;
}

//
// Append one wrapped "Label: value" style line built by UnicodeSPrint to an
// Info buffer if there is room.
//
STATIC
VOID
EfInfoF (
  IN OUT CHAR16     *Info,
  IN     UINTN      InfoBytes,
  IN     CONST CHAR16  *Fmt,
  ...
  )
{
  CHAR16   Tmp[240];
  VA_LIST  Args;

  VA_START (Args, Fmt);
  UnicodeVSPrint (Tmp, sizeof (Tmp), Fmt, Args);
  VA_END (Args);
  StrCatS (Info, InfoBytes, Tmp);
}

// ---------------------------------------------------------------------------
// Live search: case-insensitive match of the typed filter against a row name
// and, on the Variables page, the vendor GUID (with or without dashes).
// ---------------------------------------------------------------------------

STATIC
CHAR16
EfUp16 (
  IN CHAR16  C
  )
{
  return (CHAR16)(((C >= L'a') && (C <= L'z')) ? (UINT16)(C - (L'a' - L'A')) : C);
}

STATIC
BOOLEAN
EfContainsI (
  IN CONST CHAR16  *Haystack,
  IN CONST CHAR16  *Needle
  )
{
  UINTN  I;
  UINTN  J;

  if (Needle[0] == 0) {
    return TRUE;
  }

  for (I = 0; Haystack[I] != 0; I++) {
    J = 0;

    while (TRUE) {
      if (Needle[J] == 0) {
        return TRUE;
      }

      if (EfUp16 (Haystack[I + J]) != EfUp16 (Needle[J])) {
        break;
      }

      J++;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
EfGuidMatches (
  IN CONST CHAR16  *Gtxt,
  IN CONST CHAR16  *Filter
  )
{
  CHAR16  FlatG[EFII_GUIDTXT];
  CHAR16  FlatF[EFII_GUIDTXT];
  UINTN   I;
  UINTN   N;

  BOOLEAN  HadDash;

  if (EfContainsI (Gtxt, Filter)) {
    return TRUE;
  }

  //
  // A dash-free filter is then matched against a dash-free copy of the GUID,
  // so "8be4df61-09d3-4120..." and "8be4df6109d34120..." both find the
  // EFI global variable GUID.  Short filters stay a name-only affair.
  //
  HadDash = FALSE;

  for (I = 0; Filter[I] != 0; I++) {
    if (Filter[I] == L'-') {
      HadDash = TRUE;
      break;
    }
  }

  if ((StrLen (Filter) < 4) || HadDash) {
    return FALSE;
  }

  N = 0;

  for (I = 0; (Filter[I] != 0) && (N < EFII_GUIDTXT - 1); I++) {
    if (Filter[I] != L'-') {
      FlatF[N++] = Filter[I];
    }
  }

  FlatF[N] = 0;

  N = 0;

  for (I = 0; (Gtxt[I] != 0) && (N < EFII_GUIDTXT - 1); I++) {
    if (Gtxt[I] != L'-') {
      FlatG[N++] = Gtxt[I];
    }
  }

  FlatG[N] = 0;

  return EfContainsI (FlatG, FlatF);
}

STATIC
BOOLEAN
EfRowMatches (
  IN UINTN  ItemIdx
  )
{
  if (mFilter[0] == 0) {
    return TRUE;
  }

  if (EfContainsI (mTab[mCur].Item[ItemIdx].Name, mFilter)) {
    return TRUE;
  }

  if ((mCur == EFII_VARS) && (ItemIdx < mTab[EFII_VARS].Count)) {
    return EfGuidMatches (mVarGuidTxt[ItemIdx], mFilter);
  }

  return FALSE;
}

//
// Recompute the visible-row list of the current page from the filter and
// keep the selection / scroll legal.
//
STATIC
VOID
EfRebuildVis (
  VOID
  )
{
  UINTN  I;
  UINTN  Count;

  Count = mTab[mCur].Count;

  if (Count > EFII_VIS_MAX) {
    Count = EFII_VIS_MAX;
  }

  mVisCount = 0;

  for (I = 0; I < Count; I++) {
    if (EfRowMatches (I)) {
      mVis[mVisCount++] = I;
    }
  }

  if (mSel >= mVisCount) {
    mSel = (mVisCount > 0) ? (mVisCount - 1) : 0;
  }

  if (mTop >= mVisCount) {
    mTop = 0;
  }
}

// ---------------------------------------------------------------------------
// Boot page: load options
// ---------------------------------------------------------------------------

STATIC
VOID
EfPathText (
  IN  CONST UINT8  *Path,
  IN  UINTN        Len,
  OUT CHAR16       *Out,
  IN  UINTN        OutChars
  )
{
  VOID    *Copy;
  CHAR16  *Text;

  Out[0] = 0;

  if ((mDpText == NULL) || (Len < 4)) {
    StrCpyS (Out, OutChars, L"(no file path)");
    return;
  }

  //
  // Copy into an aligned buffer first: the load option blob is packed and
  // ConvertDevicePathToText() on an unaligned path can hang the converter.
  //
  Copy = AllocateZeroPool (Len + 8);

  if (Copy == NULL) {
    return;
  }

  CopyMem (Copy, Path, Len);
  Text = mDpText->ConvertDevicePathToText ((EFI_DEVICE_PATH_PROTOCOL *)Copy, FALSE, TRUE);
  FreePool (Copy);

  if (Text == NULL) {
    StrCpyS (Out, OutChars, L"(path text failed)");
    return;
  }

  StrnCpyS (Out, OutChars, Text, OutChars - 1);
  Out[OutChars - 1] = 0;
  FreePool (Text);
}

STATIC
BOOLEAN
EfHex4 (
  IN CONST CHAR16  *S,
  OUT UINT16       *Val
  )
{
  UINTN    I;
  UINTN    V;
  CHAR16   C;

  V = 0;

  for (I = 0; I < 4; I++) {
    C = S[I];

    if ((C >= L'0') && (C <= L'9')) {
      C -= L'0';
    } else if ((C >= L'a') && (C <= L'f')) {
      C = (CHAR16)(C - L'a' + 10);
    } else if ((C >= L'A') && (C <= L'F')) {
      C = (CHAR16)(C - L'A' + 10);
    } else {
      return FALSE;
    }

    V = (V << 4) | C;
  }

  *Val = (UINT16)V;
  return TRUE;
}

//
// One "<Prefix>####" load option -> one list row.
//
STATIC
VOID
EfAddBootOpt (
  IN CONST CHAR16  *VarName,
  IN UINT16        Num,
  IN INTN          OrderPos       // -1 = not referenced by any order list
  )
{
  EFI_STATUS      St;
  VOID            *Data;
  UINTN           Size;
  UINT32          Attr;
  EFI_LOAD_OPTION *Lo;
  EFII_ITEM       *I;
  CHAR16          *Desc;
  UINTN           MaxChars;
  UINTN           Ld;
  UINTN           Off;
  UINTN           OptData;
  CHAR16          Path[256];

  Data = NULL;
  St   = EfVarGet (VarName, &gEfiGlobalVariableGuid, &Attr, &Data, &Size);

  if (EFI_ERROR (St) || (Data == NULL)) {
    I = EfAdd (EFII_BOOT, L"%s", VarName);

    if (I != NULL) {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"(unreadable)");
      EfSayF (L"%s: %r", VarName, St);
    }

    return;
  }

  if (Size < EFII_LO_HDR) {
    FreePool (Data);
    return;
  }

  Lo = (EFI_LOAD_OPTION *)Data;

  //
  // Description that follows the packed header.
  //
  Desc     = (CHAR16 *)((UINT8 *)Data + EFII_LO_HDR);
  MaxChars = (Size - EFII_LO_HDR) / sizeof (CHAR16);
  Ld       = 0;

  while ((Ld < MaxChars) && (Desc[Ld] != 0)) {
    Ld++;
  }

  I = NULL;

  if ((Ld > 0) && (Ld < MaxChars)) {
    I = EfAdd (EFII_BOOT, L"%s", Desc);
  }

  if (I == NULL) {
    I = EfAdd (EFII_BOOT, L"%s", VarName);
  }

  if (I == NULL) {
    FreePool (Data);
    return;
  }

  I->Num    = Num;
  I->Attr   = Attr;
  I->Size   = Size;
  I->Active = (Lo->Attributes & LOAD_OPTION_ACTIVE) != 0;

  StrCpyS (
    I->Value,
    ARRAY_SIZE (I->Value),
    I->Active ? L"enabled" : L"disabled"
    );

  if (OrderPos >= 0) {
    EfInfoF (I->Info, sizeof (I->Info), L"Order position %d. ", (INT32)OrderPos + 1);
  } else {
    EfInfoF (I->Info, sizeof (I->Info), L"Not referenced by any order list. ");
  }

  EfInfoF (
    I->Info,
    sizeof (I->Info),
    L"Variable %s, %u bytes, attrs 0x%08x. ",
    VarName, (UINT32)Size, Attr
    );

  if ((Lo->Attributes & LOAD_OPTION_HIDDEN) != 0) {
    EfInfoF (I->Info, sizeof (I->Info), L"HIDDEN. ");
  }

  if ((Lo->Attributes & LOAD_OPTION_FORCE_RECONNECT) != 0) {
    EfInfoF (I->Info, sizeof (I->Info), L"FORCE-RECONNECT. ");
  }

  switch (Lo->Attributes & LOAD_OPTION_CATEGORY) {
    case LOAD_OPTION_CATEGORY_BOOT:     EfInfoF (I->Info, sizeof (I->Info), L"Category BOOT. "); break;
    case LOAD_OPTION_CATEGORY_APP:      EfInfoF (I->Info, sizeof (I->Info), L"Category APPLICATION. "); break;
    default:                            EfInfoF (I->Info, sizeof (I->Info), L"Category 0x%x. ", (UINT32)((Lo->Attributes & LOAD_OPTION_CATEGORY) >> 8)); break;
  }

  //
  // File path: after the description's null terminator. Optional data, if
  // any, follows the file path list.
  //
  Path[0]  = 0;
  OptData  = 0;
  Off      = EFII_LO_HDR + (Ld + 1) * sizeof (CHAR16);

  if ((Ld < MaxChars) && ((Off + 4) <= Size) &&
      ((Off + Lo->FilePathListLength) <= Size))
  {
    EfPathText ((UINT8 *)Data + Off, Lo->FilePathListLength, Path, ARRAY_SIZE (Path));
    OptData = Size - Off - Lo->FilePathListLength;
  } else {
    StrCpyS (Path, ARRAY_SIZE (Path), L"(malformed file path)");
  }

  EfInfoF (I->Info, sizeof (I->Info), L"Optional data %u bytes. ", (UINT32)OptData);
  EfInfoF (I->Info, sizeof (I->Info), L"File path: %s", Path);

  FreePool (Data);
}

STATIC
VOID
EfScanBoot (
  VOID
  )
{
  typedef struct {
    CONST CHAR16  *Order;     // order variable name
    CONST CHAR16  *Prefix;    // entry variable prefix
  } BOOT_ORDERS;

  STATIC CONST BOOT_ORDERS  mOrders[] = {
    { L"BootOrder",    L"Boot"    },
    { L"SysPrepOrder", L"SysPrep" },
    { L"DriverOrder",  L"Driver"  }
  };

  EFI_STATUS  St;
  VOID        *Data;
  UINTN       Size;
  EFII_ITEM   *I;
  UINTN       P;
  UINTN       K;
  UINT16      Known[EFII_BOOT_MAX];
  UINTN       KnownCount;

  mTab[EFII_BOOT].Count = 0;
  KnownCount            = 0;

  //
  // Timeout.
  //
  I = EfAdd (EFII_BOOT, L"Timeout");

  if (I != NULL) {
    Data = NULL;
    St   = EfVarGet (L"Timeout", &gEfiGlobalVariableGuid, NULL, &Data, &Size);

    if (!EFI_ERROR (St) && (Data != NULL) && (Size >= sizeof (UINT16))) {
      UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%u second(s)", (UINT32)*(UINT16 *)Data);
      StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16),
               L"BDS boot menu timeout (Timeout NV variable). The boot menu is "
               L"shown for this many seconds before the first enabled entry runs.");
      I->Active = (*(UINT16 *)Data) > 0;
    } else {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not set");
      StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16),
               L"The Timeout NV variable is not present; the firmware uses its "
               L"built-in default.");
    }

    if (Data != NULL) {
      FreePool (Data);
    }
  }

  //
  // BootNext / BootCurrent.
  //
  {
    typedef struct { CONST CHAR16 *Var; CONST CHAR16 *What; } NEXT_ROW;
    STATIC NEXT_ROW  Nexts[] = {
      { L"BootNext",
        L"One-shot override: forces this Boot#### entry on the next reboot; "
        L"the BDS consumes the variable when it acts on it." },
      { L"BootCurrent",
        L"The Boot#### load option that was used to boot the running system." }
    };
    UINTN  J;

    for (J = 0; J < ARRAY_SIZE (Nexts); J++) {
      I = EfAdd (EFII_BOOT, L"%s", Nexts[J].Var);

      if (I == NULL) {
        continue;
      }

      Data = NULL;
      St   = EfVarGet (Nexts[J].Var, &gEfiGlobalVariableGuid, NULL, &Data, &Size);

      if (!EFI_ERROR (St) && (Data != NULL) && (Size >= sizeof (UINT16))) {
        UINT16  N = *(UINT16 *)Data;

        I->Num = N;
        UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"Boot%04x", (UINT32)N);
        StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), Nexts[J].What);
        I->Active = TRUE;
      } else {
        StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not set");
        StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), Nexts[J].What);
      }

      if (Data != NULL) {
        FreePool (Data);
      }
    }
  }

  //
  // Every order list with its entries.
  //
  for (P = 0; P < ARRAY_SIZE (mOrders); P++) {
    UINT16  *Order;
    UINTN   N;

    I = EfAdd (EFII_BOOT, L"%s", mOrders[P].Order);

    if (I == NULL) {
      continue;
    }

    Data = NULL;
    St   = EfVarGet ((CHAR16 *)mOrders[P].Order, &gEfiGlobalVariableGuid, NULL, &Data, &Size);

    if (EFI_ERROR (St) || (Data == NULL)) {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not set");
      UnicodeSPrint (
        I->Info, sizeof (I->Info),
        L"The %s variable does not exist, so no %s#### options are processed.",
        mOrders[P].Order, mOrders[P].Prefix
        );
      continue;
    }

    Order = (UINT16 *)Data;
    N     = Size / sizeof (UINT16);
    I->Num    = (UINT32)N;
    I->Size   = Size;
    I->Active = N > 0;
    UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%u entries", (UINT32)N);

    I->Info[0] = 0;
    EfInfoF (I->Info, sizeof (I->Info), L"Order: ");

    for (K = 0; K < N; K++) {
      if ((StrLen (I->Info) + 6) < (sizeof (I->Info) / sizeof (CHAR16))) {
        EfInfoF (I->Info, sizeof (I->Info), L"%04x ", (UINT32)Order[K]);
      }
    }

    for (K = 0; K < N; K++) {
      CHAR16  Vn[16];

      UnicodeSPrint (Vn, sizeof (Vn), L"%s%04x", mOrders[P].Prefix, (UINT32)Order[K]);
      EfAddBootOpt (Vn, Order[K], (INTN)K);

      if ((P == 0) && (KnownCount < ARRAY_SIZE (Known))) {
        Known[KnownCount++] = Order[K];
      }
    }

    FreePool (Data);
  }

  //
  // Boot#### variables that no BootOrder entry references.
  //
  {
    CHAR16     Nm[256];
    UINTN      Ns;
    EFI_GUID   G;
    UINTN      Added;
    UINT16     Num;
    BOOLEAN    KnownFlag;
    UINTN      J;

    Added = 0;
    Nm[0] = 0;
    Ns    = sizeof (Nm);

    for (;;) {
      //
      // GetNextVariableName takes the name returned by the previous call;
      // only the buffer size has to be restored. Resetting Nm[0] every pass
      // would return the first variable forever.
      //
      Ns = sizeof (Nm);
      St = gRT->GetNextVariableName (&Ns, Nm, &G);

      if (EFI_ERROR (St) || (Added >= 16)) {
        break;
      }

      if ((StrLen (Nm) != 8) || (StrnCmp (Nm, L"Boot", 4) != 0) ||
          !EfHex4 (Nm + 4, &Num))
      {
        continue;
      }

      KnownFlag = FALSE;

      for (J = 0; J < KnownCount; J++) {
        if (Known[J] == Num) {
          KnownFlag = TRUE;
          break;
        }
      }

      if (!KnownFlag) {
        EfAddBootOpt (Nm, Num, -1);
        Added++;
      }
    }
  }

  EfLog ("boot scan: %u rows\n", (UINT32)mTab[EFII_BOOT].Count);
}

// ---------------------------------------------------------------------------
// Variables page: every variable GetNextVariableName() walks
// ---------------------------------------------------------------------------

STATIC
VOID
EfAttrText (
  OUT CHAR16  *Buf,
  IN  UINTN   BufSize,
  IN  UINT32  Attr
  )
{
  typedef struct { UINT32  Bit; CONST CHAR16  *Name; } ATTR_NAME;

  STATIC CONST ATTR_NAME  Attrs[] = {
    { EFI_VARIABLE_NON_VOLATILE,                          L"NV"     },
    { EFI_VARIABLE_BOOTSERVICE_ACCESS,                    L"BS"     },
    { EFI_VARIABLE_RUNTIME_ACCESS,                        L"RT"     },
    { EFI_VARIABLE_HARDWARE_ERROR_RECORD,                 L"HWE"    },
    { EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS, L"AUTH"   },
    { EFI_VARIABLE_APPEND_WRITE,                          L"APPEND" }
  };

  UINTN  I;

  Buf[0] = 0;

  for (I = 0; I < ARRAY_SIZE (Attrs); I++) {
    if ((Attr & Attrs[I].Bit) != 0) {
      if (Buf[0] != 0) {
        StrCatS (Buf, BufSize, L"+");
      }

      StrCatS (Buf, BufSize, Attrs[I].Name);
    }
  }

  if (Buf[0] == 0) {
    StrCpyS (Buf, BufSize, L"none");
  }
}

//
// Human name for the vendor GUIDs that show up on every machine; NULL for a
// vendor-specific one.
//
STATIC
CONST CHAR16 *
EfGuidOwner (
  IN CONST EFI_GUID  *G
  )
{
  if (CompareGuid (G, &gEfiGlobalVariableGuid)) {
    return L"EFI system variables (EFI_GLOBAL_VARIABLE)";
  }

  if (CompareGuid (G, &gEfiImageSecurityDatabaseGuid)) {
    return L"secure-boot signature database (PKI ISSUEE)";
  }

  if (CompareGuid (G, &mSecureBootEnableGuid)) {
    return L"SecureBootEnable toggle";
  }

  return NULL;
}

STATIC
BOOLEAN
EfVarLess (
  IN CONST EFII_ITEM  *A,
  IN CONST CHAR16     *AGuid,
  IN CONST EFII_ITEM  *B,
  IN CONST CHAR16     *BGuid
  )
{
  UINTN   I;
  CHAR16  Ca;
  CHAR16  Cb;

  for (I = 0; ; I++) {
    Ca = EfUp16 (A->Name[I]);
    Cb = EfUp16 (B->Name[I]);

    if (Ca != Cb) {
      return Ca < Cb;
    }

    if (Ca == 0) {
      break;
    }
  }

  for (I = 0; ; I++) {
    Ca = EfUp16 (AGuid[I]);
    Cb = EfUp16 (BGuid[I]);

    if (Ca != Cb) {
      return Ca < Cb;
    }

    if (Ca == 0) {
      return FALSE;
    }
  }
}

STATIC
VOID
EfSortVars (
  VOID
  )
{
  EFII_ITEM  Saved;
  CHAR16     SavedGuid[EFII_GUIDTXT];
  UINTN      I;
  UINTN      J;

  for (I = 1; I < mTab[EFII_VARS].Count; I++) {
    CopyMem (&Saved, &mTab[EFII_VARS].Item[I], sizeof (Saved));
    CopyMem (SavedGuid, mVarGuidTxt[I], sizeof (SavedGuid));

    J = I;

    while ((J > 0) &&
           EfVarLess (&Saved, SavedGuid, &mTab[EFII_VARS].Item[J - 1], mVarGuidTxt[J - 1]))
    {
      CopyMem (&mTab[EFII_VARS].Item[J], &mTab[EFII_VARS].Item[J - 1], sizeof (EFII_ITEM));
      CopyMem (mVarGuidTxt[J], mVarGuidTxt[J - 1], sizeof (mVarGuidTxt[J]));
      J--;
    }

    CopyMem (&mTab[EFII_VARS].Item[J], &Saved, sizeof (Saved));
    CopyMem (mVarGuidTxt[J], SavedGuid, sizeof (SavedGuid));
  }
}

STATIC
VOID
EfScanVars (
  VOID
  )
{
  CHAR16          Nm[256];
  CHAR16          Gt[EFII_GUIDTXT];
  CHAR16          At[64];
  UINTN           Ns;
  EFI_GUID        G;
  EFI_STATUS      St;
  UINT32          Attr;
  VOID            *Data;
  UINTN           Size;
  EFII_ITEM       *I;
  UINTN           Idx;
  BOOLEAN         Overflow;
  CONST CHAR16    *Owner;

  mTab[EFII_VARS].Count = 0;
  Overflow              = FALSE;
  Nm[0]                 = 0;

  for (Idx = 0; ; Idx++) {
    //
    // GetNextVariableName chains on the name the previous call returned;
    // only the buffer size is restored between calls.
    //
    Ns = sizeof (Nm);
    St = gRT->GetNextVariableName (&Ns, Nm, &G);

    if (EFI_ERROR (St)) {
      break;
    }

    if (Idx >= EFII_VARS_MAX) {
      Overflow = TRUE;
      break;
    }

    EfGuidText (Gt, sizeof (Gt), &G);
    StrCpyS (mVarGuidTxt[Idx], EFII_GUIDTXT, Gt);

    I = EfAdd (EFII_VARS, L"%s", Nm);

    if (I == NULL) {
      Overflow = TRUE;
      break;
    }

    Attr = 0;
    Data = NULL;
    Size = 0;
    St   = EfVarGet (Nm, &G, &Attr, &Data, &Size);

    if (Data != NULL) {
      FreePool (Data);
    }

    Owner   = EfGuidOwner (&G);
    I->Size = Size;

    if (!EFI_ERROR (St)) {
      EfAttrText (At, sizeof (At), Attr);
      UnicodeSPrint (
        I->Value, ARRAY_SIZE (I->Value), L"%u B  %s",
        (UINT32)Size, At
        );
      I->Active = (Attr & EFI_VARIABLE_NON_VOLATILE) != 0;

      I->Info[0] = 0;
      EfInfoF (I->Info, sizeof (I->Info), L"Vendor GUID: %s\n", Gt);

      if (Owner != NULL) {
        EfInfoF (I->Info, sizeof (I->Info), L"Owner: %s\n", Owner);
      }

      EfInfoF (I->Info, sizeof (I->Info), L"Attributes: %s (0x%08x)\n", At, Attr);
      EfInfoF (I->Info, sizeof (I->Info), L"Data size: %u bytes.\n", (UINT32)Size);
    } else {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"(cannot read)");

      I->Info[0] = 0;
      EfInfoF (I->Info, sizeof (I->Info), L"Vendor GUID: %s\n", Gt);

      if (Owner != NULL) {
        EfInfoF (I->Info, sizeof (I->Info), L"Owner: %s\n", Owner);
      }

      EfInfoF (I->Info, sizeof (I->Info), L"The variable exists but GetVariable() refused the read (%r).\n", St);
    }
  }

  EfSortVars ();

  if (Overflow) {
    I = EfAdd (EFII_VARS, L"(more variables not shown)");

    if (I != NULL) {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"display limit");
      StrCpyS (
        I->Info, sizeof (I->Info),
        L"The firmware reports more variables than this viewer holds; use the "
        L"search filter to narrow the list down."
        );
    }
  }

  EfLog ("variable scan: %u rows\n", (UINT32)mTab[EFII_VARS].Count);
}

// ---------------------------------------------------------------------------
// ACPI page: RSDP discovery, RSDT/XSDT walk, per-table descriptions and the
// file export (F6 / Export button).
// ---------------------------------------------------------------------------

#define EFII_ACPI_HDR     sizeof (EFI_ACPI_DESCRIPTION_HEADER)  // 36 bytes
#define EFII_ACPI_MAXLEN  0x04000000u    // sanity cap: 64 MiB per table
#define EFII_MADT_BODY    44             // first MADT entry (header + 2 x UINT32)
#define EFII_MCFG_BODY    44             // first MCFG entry (header + UINT64)

//
// Curated signature -> plain-language name.  Unknown signatures still get a
// row; they are just called "ACPI table".
//
STATIC CONST struct {
  UINT32        Sig;
  CONST CHAR16  *Name;
} mAcpiSigs[] = {
  { SIGNATURE_32('A','P','I','C'),  L"Multiple APIC Description Table"             },
  { SIGNATURE_32('B','E','R','T'),  L"Boot Error Record Table"                     },
  { SIGNATURE_32('B','G','R','T'),  L"Boot Graphics Resource Table"                },
  { SIGNATURE_32('B','O','O','T'),  L"Simple Boot Flag Table"                      },
  { SIGNATURE_32('C','C','E','L'),  L"Canonical Event Log Table"                   },
  { SIGNATURE_32('C','D','I','T'),  L"Coordinated Debug Interface Table"           },
  { SIGNATURE_32('C','S','R','T'),  L"Asynchronous Stall Report Table"             },
  { SIGNATURE_32('D','B','G','2'),  L"Debug Port Table 2"                          },
  { SIGNATURE_32('D','B','G','P'),  L"Debug Port Table"                            },
  { SIGNATURE_32('D','R','T','M'),  L"Dynamic Root of Trust for Measurement Table" },
  { SIGNATURE_32('D','S','D','T'),  L"Differentiated System Description Table"     },
  { SIGNATURE_32('E','I','N','J'),  L"Error Injection Table"                       },
  { SIGNATURE_32('E','R','S','T'),  L"Error Record Serialization Table"            },
  { SIGNATURE_32('F','A','C','S'),  L"Firmware ACPI Control Structure"             },
  { SIGNATURE_32('F','A','D','T'),  L"Fixed ACPI Description Table"                },
  { SIGNATURE_32('F','I','D','T'),  L"Feature ID Table"                            },
  { SIGNATURE_32('F','P','D','T'),  L"Firmware Performance Data Table"             },
  { SIGNATURE_32('G','T','D','T'),  L"Generic Timer Description Table"             },
  { SIGNATURE_32('H','E','S','T'),  L"Hardware Error Source Table"                 },
  { SIGNATURE_32('H','P','E','T'),  L"High Precision Event Timer Table"            },
  { SIGNATURE_32('I','O','R','T'),  L"I/O Remapping Table"                         },
  { SIGNATURE_32('L','P','I','T'),  L"Low Power Sleep Table"                       },
  { SIGNATURE_32('M','C','F','G'),  L"PCI Express MMCONFIG Table"                  },
  { SIGNATURE_32('M','P','A','M'),  L"Memory System Resource Access Monitor Table" },
  { SIGNATURE_32('M','S','D','M'),  L"Microsoft Data Management Table (AKM)"       },
  { SIGNATURE_32('N','H','L','T'),  L"Non-HDAudio Link Table"                      },
  { SIGNATURE_32('P','C','C','T'),  L"Platform Communications Channel Table"       },
  { SIGNATURE_32('P','M','T','T'),  L"Platform Memory Topology Table"              },
  { SIGNATURE_32('P','P','T','T'),  L"Processor Properties Topology Table"         },
  { SIGNATURE_32('P','R','M','T'),  L"Platform Runtime Firmware Module Table"      },
  { SIGNATURE_32('R','S','D','T'),  L"Root System Description Table"               },
  { SIGNATURE_32('S','B','S','T'),  L"Smart Battery Table"                         },
  { SIGNATURE_32('S','L','I','T'),  L"System Locality Information Table"           },
  { SIGNATURE_32('S','L','I','C'),  L"Software Licensing Description Table"        },
  { SIGNATURE_32('S','P','C','R'),  L"Serial Port Console Redirection Table"       },
  { SIGNATURE_32('S','P','M','T'),  L"System Power Management Table"               },
  { SIGNATURE_32('S','R','A','T'),  L"System Resource Affinity Table"              },
  { SIGNATURE_32('S','R','I','S'),  L"SCSI Root Interface Structure"               },
  { SIGNATURE_32('S','S','D','T'),  L"Secondary System Description Table"          },
  { SIGNATURE_32('T','C','P','A'),  L"Trusted Computing Platform Alliance Table"   },
  { SIGNATURE_32('T','I','M','E'),  L"Timer Table"                                 },
  { SIGNATURE_32('T','P','M','2'),  L"Trusted Platform Module 2.0 Table"           },
  { SIGNATURE_32('U','E','F','I'),  L"UEFI Firmware Data Environment Table"        },
  { SIGNATURE_32('W','D','R','T'),  L"Watchdog Resource Table"                     },
  { SIGNATURE_32('W','S','M','T'),  L"Windows SMM Security Mitigation Table"       },
  { SIGNATURE_32('X','S','D','T'),  L"Extended System Description Table"           }
};

STATIC
CONST CHAR16 *
EfAcpiSigName (
  IN UINT32  Sig
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_SIZE (mAcpiSigs); I++) {
    if (mAcpiSigs[I].Sig == Sig) {
      return mAcpiSigs[I].Name;
    }
  }

  return NULL;
}

//
// FourCC of a table signature for display; non-printable bytes become '.'.
//
STATIC
VOID
EfFourCc (
  OUT CHAR16  *Out,
  IN  UINTN   OutChars,
  IN  UINT32  Sig
  )
{
  CHAR8  B[4];
  UINTN  I;
  UINT8  C;

  CopyMem (B, &Sig, 4);

  for (I = 0; (I < 4) && (I + 1 < OutChars); I++) {
    C      = (UINT8)B[I];
    Out[I] = ((C >= 0x20) && (C < 0x7F)) ? (CHAR16)C : L'.';
  }

  Out[I] = 0;
}

//
// Whole-table ACPI checksum: the sum of all Length bytes must be zero.
// Returns 1 ok, 0 bad, -1 not verified (absurd length, don't touch memory).
//
STATIC
INT32
EfAcpiCks (
  IN CONST VOID  *Table,
  IN UINT32      Length
  )
{
  CONST UINT8  *P;
  UINT32       I;
  UINT8        Sum;

  if ((Length < 20) || (Length > EFII_ACPI_MAXLEN)) {
    return -1;
  }

  P   = (const UINT8 *)Table;
  Sum = 0;

  for (I = 0; I < Length; I++) {
    Sum = (UINT8)(Sum + P[I]);
  }

  return (Sum == 0) ? 1 : 0;
}

STATIC
CONST CHAR16 *
EfAcpiCksShort (
  IN INT32  Result
  )
{
  return (Result > 0) ? L"ck ok" : ((Result < 0) ? L"ck ?" : L"ck BAD");
}

STATIC
CONST CHAR16 *
EfAcpiCksLong (
  IN INT32  Result
  )
{
  return (Result > 0) ? L"ok - the byte sum of the whole table is zero"
         : ((Result < 0) ? L"not verified (length outside 20 .. 64 MiB)"
                         : L"BAD - the byte sum of the table is not zero");
}

//
// Sum of the first Len bytes must be zero (RSDP checks).
//
STATIC
BOOLEAN
EfRsdpCks (
  IN CONST VOID  *Table,
  IN UINTN       Len
  )
{
  CONST UINT8  *P;
  UINTN        I;
  UINT8        Sum;

  P   = (const UINT8 *)Table;
  Sum = 0;

  for (I = 0; I < Len; I++) {
    Sum = (UINT8)(Sum + P[I]);
  }

  return (Sum == 0);
}

//
// Locate the RSDP: ACPI 2.0 GUID config entry first, then the ACPI 1.0 GUID
// entry, then any config-table entry whose first 8 bytes are "RSD PTR ".
//
STATIC
EFI_STATUS
EfFindRsdp (
  OUT CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  **Rsdp,
  OUT BOOLEAN       *IsAcpi20,
  OUT CONST CHAR16  **Source
  )
{
  UINTN  I;

  *Rsdp     = NULL;
  *IsAcpi20 = FALSE;
  *Source   = L"nothing";

  for (I = 0; I < gST->NumberOfTableEntries; I++) {
    CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *R;

    if (!CompareGuid (&gST->ConfigurationTable[I].VendorGuid, &gEfiAcpi20TableGuid)) {
      continue;
    }

    R = (CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)gST->ConfigurationTable[I].VendorTable;

    if ((R != NULL) && (R->Signature == EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE)) {
      *Rsdp     = R;
      *IsAcpi20 = TRUE;
      *Source   = L"the ACPI 2.0+ GUID configuration-table entry";
      return EFI_SUCCESS;
    }
  }

  for (I = 0; I < gST->NumberOfTableEntries; I++) {
    CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *R;

    if (!CompareGuid (&gST->ConfigurationTable[I].VendorGuid, &gEfiAcpi10TableGuid)) {
      continue;
    }

    R = (CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)gST->ConfigurationTable[I].VendorTable;

    if ((R != NULL) && (R->Signature == EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE)) {
      *Rsdp     = R;
      *IsAcpi20 = FALSE;
      *Source   = L"the ACPI 1.0 GUID configuration-table entry";
      return EFI_SUCCESS;
    }
  }

  //
  // Firmware that publishes an RSDP under an unexpected GUID is still found
  // by its signature.
  //
  for (I = 0; I < gST->NumberOfTableEntries; I++) {
    CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *R;

    R = (CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)gST->ConfigurationTable[I].VendorTable;

    if ((R != NULL) && (R->Signature == EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE)) {
      *Rsdp     = R;
      *IsAcpi20 = TRUE;    // the revision field below decides what is valid
      *Source   = L"a signature scan of the configuration tables";
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

//
// Pick the root table the RSDP points at: XSDT when the RSDP is revision 2+
// and the XSDT address carries an "XSDT" signature, otherwise the RSDT.
//
STATIC
EFI_STATUS
EfAcpiRoot (
  IN  CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp,
  IN      BOOLEAN       IsAcpi20,
  OUT     CONST UINT8   **Root,
  OUT     BOOLEAN       *IsXsdt,
  OUT     UINTN         *Count
  )
{
  EFI_ACPI_DESCRIPTION_HEADER  H;
  CONST UINT8                  *T;
  BOOLEAN                      Xsdt;

  *Root   = NULL;
  *IsXsdt = FALSE;
  *Count  = 0;

  Xsdt = FALSE;
  T    = NULL;

  if (IsAcpi20 && (Rsdp->Revision >= 2) && (Rsdp->XsdtAddress != 0)) {
    T = (CONST UINT8 *)(UINTN)Rsdp->XsdtAddress;
    CopyMem (&H, T, sizeof (H));

    if (H.Signature == SIGNATURE_32('X','S','D','T')) {
      Xsdt = TRUE;
    } else {
      T = NULL;
    }
  }

  if ((T == NULL) && (Rsdp->RsdtAddress != 0)) {
    T = (CONST UINT8 *)(UINTN)Rsdp->RsdtAddress;
    CopyMem (&H, T, sizeof (H));

    if (H.Signature != SIGNATURE_32('R','S','D','T')) {
      return EFI_NOT_FOUND;
    }
  }

  if (T == NULL) {
    return EFI_NOT_FOUND;
  }

  if ((H.Length < (UINT32)EFII_ACPI_HDR) || (H.Length > EFII_ACPI_MAXLEN)) {
    return EFI_UNSUPPORTED;
  }

  *Count = (UINTN)((H.Length - (UINT32)EFII_ACPI_HDR) / (Xsdt ? sizeof (UINT64) : sizeof (UINT32)));

  if (*Count > 512) {
    *Count = 512;
  }

  *Root   = T;
  *IsXsdt = Xsdt;
  return EFI_SUCCESS;
}

//
// Entry I of the root table; CopyMem because the slots may be unaligned.
//
STATIC
UINT64
EfAcpiEntry (
  IN  CONST UINT8  *Root,
  IN      BOOLEAN  IsXsdt,
  IN      UINTN    Index
  )
{
  UINT32  Lo32;
  UINT64  Addr;

  if (IsXsdt) {
    CopyMem (&Addr, Root + EFII_ACPI_HDR + (Index * sizeof (UINT64)), sizeof (Addr));
    return Addr;
  }

  CopyMem (&Lo32, Root + EFII_ACPI_HDR + (Index * sizeof (UINT32)), sizeof (Lo32));
  return Lo32;
}

//
// Per-signature parsed summary appended to the detail text.  Only MADT and
// MCFG are walked; everything else relies on the header fields alone.
//
STATIC
VOID
EfAcpiExtras (
  IN OUT CHAR16                           *Info,
  IN     UINTN                            InfoBytes,
  IN     CONST UINT8                      *Tbl,
  IN     CONST EFI_ACPI_DESCRIPTION_HEADER  *H
  )
{
  if (H->Signature == SIGNATURE_32('A','P','I','C')) {
    CONST UINT8  *P;
    CONST UINT8  *End;
    UINTN        Enabled = 0;
    UINTN        IoApics = 0;

    if (H->Length > EFII_MADT_BODY) {
      P   = Tbl + EFII_MADT_BODY;
      End = Tbl + H->Length;

      while ((P + 2) <= End) {
        UINT8  Type = P[0];
        UINT8  Len  = P[1];

        if (Len < 2) {
          break;
        }

        if ((Type == 0x00) || (Type == 0x05)) {
          //
          // Local (x2)APIC entry: bit0 enabled, bit1 online-capable.
          //
          UINT32  Flags;

          if ((Len >= 8) && ((P + 8) <= End)) {
            CopyMem (&Flags, P + 4, sizeof (Flags));

            if ((Flags & 0x3) != 0) {
              Enabled++;
            }
          } else {
            Enabled++;
          }
        } else if (Type == 0x01) {
          IoApics++;
        }

        P += Len;
      }
    }

    EfInfoF (
      Info, InfoBytes,
      L"Parsed: %u enabled CPUs, %u I/O APICs.\n",
      (UINT32)Enabled, (UINT32)IoApics
      );
  } else if (H->Signature == SIGNATURE_32('M','C','F','G')) {
    if (H->Length >= EFII_MCFG_BODY) {
      UINTN  Total;
      UINTN  Listed;
      UINTN  K;

      Total  = ((UINTN)H->Length - EFII_MCFG_BODY) / 16;
      Listed = MIN (Total, 4);
      EfInfoF (Info, InfoBytes, L"Parsed: %u PCIe config segment(s).\n", (UINT32)Total);

      for (K = 0; K < Listed; K++) {
        CONST UINT8  *E;
        UINT64       Base;
        UINT16       Seg;

        E = Tbl + EFII_MCFG_BODY + (K * 16);
        CopyMem (&Base, E, sizeof (Base));
        CopyMem (&Seg, E + 8, sizeof (Seg));
        EfInfoF (
          Info, InfoBytes,
          L"  segment %u, bus %u-%u at 0x%lx\n",
          (UINT32)Seg, (UINT32)E[10], (UINT32)E[11], Base
          );
      }
    }
  }
}

STATIC
VOID
EfScanAcpi (
  VOID
  )
{
  EFII_ITEM  *Head;
  EFII_ITEM  *R;
  CONST EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER  H;
  CONST UINT8  *Root;
  CONST UINT8  *Tbl;
  CONST CHAR16  *Source;
  CONST CHAR16  *Desc;
  BOOLEAN  Is20;
  BOOLEAN  IsXsdt;
  BOOLEAN  Has20Fields;
  UINTN    Count;
  UINTN    I;
  UINT64   Addr;
  INT32    Cks;
  CHAR16   SigTxt[8];
  CHAR16   Oem[8];
  CHAR16   Tid[12];
  CHAR16   Cr[8];

  mTab[EFII_ACPI].Count = 0;
  mAcpiRsdp      = NULL;
  mAcpiRsdpIs20  = FALSE;
  mAcpiRoot      = NULL;
  mAcpiRootIsXsdt = FALSE;
  mAcpiRootCount = 0;

  if (EFI_ERROR (EfFindRsdp (&Rsdp, &Is20, &Source))) {
    Head = EfAdd (EFII_ACPI, L"ACPI tables");

    if (Head != NULL) {
      StrCpyS (Head->Value, ARRAY_SIZE (Head->Value), L"not published");
      StrCpyS (
        Head->Info, sizeof (Head->Info),
        L"This firmware publishes no ACPI root pointer: no ACPI 1.0/2.0 GUID "
        L"configuration-table entry and no \"RSD PTR \" signature anywhere in "
        L"the configuration table list. Device-tree firmware and emulators "
        L"often have no ACPI at all - there is nothing to export."
        );
    }

    EfLog ("acpi: no RSDP found\n");
    return;
  }

  mAcpiRsdp     = Rsdp;
  mAcpiRsdpIs20 = Is20;

  Head = EfAdd (EFII_ACPI, L"ACPI tables");

  if (Head != NULL) {
    StrCpyS (
      Head->Info, sizeof (Head->Info),
      L"ACPI tables describe the hardware to the operating system (interrupt "
      L"model, AML methods, PCIe config windows). Press F6 or Export to "
      L"write RSDP.bin, INDEX.txt and one .bin per table into \\acpi."
      );
  }

  //
  // RSDP row.
  //
  Has20Fields = Is20 && (Rsdp->Revision >= 2);

  R = EfAdd (EFII_ACPI, L"RSDP  root pointer");

  if (R != NULL) {
    EfA2W (Oem, ARRAY_SIZE (Oem), (CONST CHAR8 *)Rsdp->OemId, 6);

    UnicodeSPrint (
      R->Value, ARRAY_SIZE (R->Value), L"rev %u  ACPI %s",
      (UINT32)Rsdp->Revision,
      (Rsdp->Revision >= 3) ? L"3.0 or newer" : ((Rsdp->Revision == 2) ? L"2.0" : L"1.0")
      );

    R->Info[0] = 0;
    EfInfoF (R->Info, sizeof (R->Info), L"Found through %s.\n", Source);
    EfInfoF (
      R->Info, sizeof (R->Info),
      L"Address 0x%lx, %u bytes long, OEM ID: %s.\n",
      (UINT64)(UINTN)Rsdp, Has20Fields ? Rsdp->Length : 20u, Oem
      );
    EfInfoF (R->Info, sizeof (R->Info), L"RsdtAddress: 0x%lx.\n", (UINT64)Rsdp->RsdtAddress);

    if (Has20Fields) {
      EfInfoF (R->Info, sizeof (R->Info), L"XsdtAddress: 0x%lx.\n", Rsdp->XsdtAddress);
      EfInfoF (
        R->Info, sizeof (R->Info),
        L"Checksum %s over the first 20 bytes, extended checksum %s over %u.\n",
        EfRsdpCks (Rsdp, 20) ? L"ok" : L"BAD",
        ((Rsdp->Length >= 20) && (Rsdp->Length <= EFII_ACPI_MAXLEN) &&
         EfRsdpCks (Rsdp, (UINTN)Rsdp->Length)) ? L"ok" : L"BAD",
        Rsdp->Length
        );
    } else {
      EfInfoF (
        R->Info, sizeof (R->Info), L"Checksum %s over the first 20 bytes.\n",
        EfRsdpCks (Rsdp, 20) ? L"ok" : L"BAD"
        );
    }

    EfInfoF (
      R->Info, sizeof (R->Info),
      L"F6 or the Export button saves the raw tables to \\acpi.\n"
      );
  }

  //
  // Root table row + one row per referenced table.
  //
  if (EFI_ERROR (EfAcpiRoot (Rsdp, Is20, &Root, &IsXsdt, &Count))) {
    R = EfAdd (EFII_ACPI, Is20 ? L"RSDT / XSDT" : L"RSDT");

    if (R != NULL) {
      StrCpyS (R->Value, ARRAY_SIZE (R->Value), L"(unreadable)");
      StrCpyS (
        R->Info, sizeof (R->Info),
        L"The RSDP points at an RSDT/XSDT address that does not carry a "
        L"valid root-table signature, so the table list cannot be read."
        );
    }

    EfLog ("acpi: root table unreadable\n");
    return;
  }

  mAcpiRoot      = Root;
  mAcpiRootIsXsdt = IsXsdt;
  mAcpiRootCount = Count;

  CopyMem (&H, Root, sizeof (H));
  Cks = EfAcpiCks (Root, H.Length);

  R = EfAdd (EFII_ACPI, IsXsdt ? L"XSDT  root table" : L"RSDT  root table");

  if (R != NULL) {
    EfA2W (Oem, ARRAY_SIZE (Oem), (CONST CHAR8 *)H.OemId, 6);
    EfA2W (Tid, ARRAY_SIZE (Tid), (CONST CHAR8 *)&H.OemTableId, 8);
    EfA2W (Cr,  ARRAY_SIZE (Cr),  (CONST CHAR8 *)&H.CreatorId, 4);

    UnicodeSPrint (
      R->Value, ARRAY_SIZE (R->Value), L"%u entries  %s",
      (UINT32)Count, EfAcpiCksShort (Cks)
      );

    R->Info[0] = 0;
    EfInfoF (
      R->Info, sizeof (R->Info),
      L"%s: lists every ACPI table address, %u entries of %u bytes.\n",
      IsXsdt ? L"Extended System Description Table" : L"Root System Description Table",
      (UINT32)Count, IsXsdt ? 8u : 4u
      );
    EfInfoF (R->Info, sizeof (R->Info), L"OEM: %s, table ID: %s.\n", Oem, Tid);
    EfInfoF (
      R->Info, sizeof (R->Info),
      L"Revision %u, creator %s rev %u, %u bytes at 0x%lx.\n",
      (UINT32)H.Revision, Cr, H.CreatorRevision, H.Length, (UINT64)(UINTN)Root
      );
    EfInfoF (R->Info, sizeof (R->Info), L"Checksum: %s.\n", EfAcpiCksLong (Cks));
  }

  for (I = 0; (I < Count) && (mTab[EFII_ACPI].Count < (EFII_ACPI_MAX - 1)); I++) {
    Addr = EfAcpiEntry (Root, IsXsdt, I);

    if (Addr == 0) {
      continue;
    }

    Tbl = (CONST UINT8 *)(UINTN)Addr;
    CopyMem (&H, Tbl, sizeof (H));

    SigTxt[0] = 0;
    EfFourCc (SigTxt, ARRAY_SIZE (SigTxt), H.Signature);
    Desc = EfAcpiSigName (H.Signature);
    Cks  = EfAcpiCks (Tbl, H.Length);

    R = EfAdd (
          EFII_ACPI, L"[%02u] %s  %s",
          (UINT32)I, SigTxt, (Desc != NULL) ? Desc : L"ACPI table"
          );

    if (R == NULL) {
      break;
    }

    R->Num = (UINT32)I;

    UnicodeSPrint (
      R->Value, ARRAY_SIZE (R->Value), L"rev %u  %u B  %s",
      (UINT32)H.Revision, H.Length, EfAcpiCksShort (Cks)
      );

    EfA2W (Oem, ARRAY_SIZE (Oem), (CONST CHAR8 *)H.OemId, 6);
    EfA2W (Tid, ARRAY_SIZE (Tid), (CONST CHAR8 *)&H.OemTableId, 8);
    EfA2W (Cr,  ARRAY_SIZE (Cr),  (CONST CHAR8 *)&H.CreatorId, 4);

    R->Info[0] = 0;

    if (Desc != NULL) {
      EfInfoF (R->Info, sizeof (R->Info), L"%s.\n", Desc);
    }

    EfInfoF (R->Info, sizeof (R->Info), L"OEM: %s, table ID: %s.\n", Oem, Tid);
    EfInfoF (
      R->Info, sizeof (R->Info),
      L"Revision %u, creator %s rev %u, %u bytes at 0x%lx.\n",
      (UINT32)H.Revision, Cr, H.CreatorRevision, H.Length, Addr
      );
    EfInfoF (R->Info, sizeof (R->Info), L"Checksum: %s.\n", EfAcpiCksLong (Cks));

    if ((H.Signature == SIGNATURE_32('D','S','D','T')) ||
        (H.Signature == SIGNATURE_32('S','S','D','T')))
    {
      EfInfoF (R->Info, sizeof (R->Info), L"AML bytecode interpreted by the OS ACPI driver.\n");
    }

    if ((H.Signature == SIGNATURE_32('F','A','C','S')) && (Cks == 0)) {
      EfInfoF (
        R->Info, sizeof (R->Info),
        L"FACS checksums are frequently left at zero by firmware.\n"
        );
    }

    EfAcpiExtras (R->Info, sizeof (R->Info), Tbl, &H);
  }

  if ((I < Count) && (Head != NULL)) {
    EfLog ("acpi: display limit reached at %u of %u entries\n", (UINT32)I, (UINT32)Count);
  }

  if (Head != NULL) {
    UnicodeSPrint (
      Head->Value, ARRAY_SIZE (Head->Value),
      L"%u tables - RSDP rev %u", (UINT32)Count, (UINT32)Rsdp->Revision
      );
    Head->Num = (UINT32)Count;
  }

  EfLog ("acpi scan: %u tables (%a)\n", (UINT32)Count, IsXsdt ? "XSDT" : "RSDT");
}

//
// File helpers: write a blob / a UTF-16 string / create-and-write one file.
//
STATIC
EFI_STATUS
EfFileBlob (
  IN EFI_FILE_PROTOCOL  *File,
  IN CONST VOID         *Data,
  IN UINTN              Size
  )
{
  return File->Write (File, &Size, (VOID *)Data);
}

STATIC
EFI_STATUS
EfFileStr (
  IN EFI_FILE_PROTOCOL  *File,
  IN CONST CHAR16       *Text
  )
{
  UINTN  Size;

  Size = StrLen (Text) * sizeof (CHAR16);
  return File->Write (File, &Size, (VOID *)Text);
}

STATIC
EFI_STATUS
EfFileWriteNew (
  IN EFI_FILE_PROTOCOL  *Dir,
  IN CONST CHAR16       *Name,
  IN CONST VOID         *Data,
  IN UINTN              Size
  )
{
  EFI_STATUS         St;
  EFI_FILE_PROTOCOL  *File;

  File = NULL;
  St   = Dir->Open (
              Dir, &File, (CHAR16 *)Name,
              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0
              );

  if (EFI_ERROR (St)) {
    return St;
  }

  St = EfFileBlob (File, Data, Size);

  if (!EFI_ERROR (St)) {
    File->Flush (File);
  }

  File->Close (File);
  return St;
}

//
// Open the volume this application was loaded from (falling back to the
// first SimpleFileSystem volume in the system) and read its label.
//
STATIC
EFI_STATUS
EfVolForExport (
  OUT EFI_FILE_PROTOCOL  **Root,
  OUT CHAR16             *Label,
  IN  UINTN              LabelChars
  )
{
  EFI_STATUS                       St;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs;
  EFI_LOADED_IMAGE_PROTOCOL        *Img;
  EFI_HANDLE                       *Handles;
  EFI_FILE_SYSTEM_INFO             *Info;
  UINTN                            Num;
  UINTN                            InfoSize;

  Sfs = NULL;

  St = gBS->HandleProtocol (
              gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Img
              );

  if (!EFI_ERROR (St) && (Img->DeviceHandle != NULL)) {
    St = gBS->HandleProtocol (
                Img->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs
                );

    if (EFI_ERROR (St)) {
      Sfs = NULL;
    }
  }

  if (Sfs == NULL) {
    Handles = NULL;
    Num     = 0;
    St      = gBS->LocateHandleBuffer (
                    ByProtocol, &gEfiSimpleFileSystemProtocolGuid,
                    NULL, &Num, &Handles
                    );

    if (!EFI_ERROR (St)) {
      if (Num > 0) {
        St = gBS->HandleProtocol (
                    Handles[0], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs
                    );
      } else {
        St = EFI_NOT_FOUND;
      }

      FreePool (Handles);
    }
  }

  if ((Sfs == NULL) || EFI_ERROR (St)) {
    return EFI_NOT_FOUND;
  }

  Label[0] = 0;
  St       = Sfs->OpenVolume (Sfs, Root);

  if (EFI_ERROR (St)) {
    return St;
  }

  InfoSize = sizeof (EFI_FILE_SYSTEM_INFO) + 512;
  Info     = AllocatePool (InfoSize);

  if (Info != NULL) {
    if (!EFI_ERROR ((*Root)->GetInfo (*Root, &gEfiFileSystemInfoGuid, &InfoSize, Info))) {
      StrCpyS (Label, LabelChars, Info->VolumeLabel);
    }

    FreePool (Info);
  }

  return EFI_SUCCESS;
}

//
// File-name base of a table signature: upper-case letters and digits,
// everything else becomes '_'.
//
STATIC
VOID
EfAcpiFileBase (
  OUT CHAR16  *Name,
  IN  UINT32  Sig
  )
{
  CHAR8  B[4];
  UINTN  I;
  UINT8  C;

  CopyMem (B, &Sig, 4);

  for (I = 0; I < 4; I++) {
    C = (UINT8)B[I];

    if ((C >= (UINT8)'a') && (C <= (UINT8)'z')) {
      C = (UINT8)(C - ((UINT8)'a' - (UINT8)'A'));
    }

    Name[I] = (((C >= (UINT8)'A') && (C <= (UINT8)'Z')) ||
               ((C >= (UINT8)'0') && (C <= (UINT8)'9'))) ? (CHAR16)C : L'_';
  }

  Name[4] = 0;
}

//
// Write RSDP.bin, INDEX.txt and one .bin file per table into \acpi.
//
STATIC
VOID
EfExportAcpi (
  VOID
  )
{
  EFI_STATUS                   St;
  EFI_FILE_PROTOCOL            *Root;
  EFI_FILE_PROTOCOL            *Dir;
  EFI_FILE_PROTOCOL            *Idx;
  EFI_ACPI_DESCRIPTION_HEADER  H;
  CONST UINT8                  *Tbl;
  UINT32                       Seen[EFII_ACPI_MAX];
  CHAR16                       Name[24];
  CHAR16                       Line[200];
  CHAR16                       Label[64];
  CHAR16                       SigTxt[8];
  UINTN                        SeenCount;
  UINTN                        Dup;
  UINTN                        J;
  UINTN                        I;
  UINTN                        Written;
  UINTN                        RsdpLen;
  UINT64                       Addr;
  UINT16                       Bom;

  if (mAcpiRsdp == NULL) {
    EfSay (L"Nothing to export - this firmware publishes no ACPI RSDP");
    return;
  }

  Root = NULL;
  Dir  = NULL;

  St = EfVolForExport (&Root, Label, ARRAY_SIZE (Label));

  if (EFI_ERROR (St)) {
    EfSay (L"ACPI export failed - no file system volume found");
    return;
  }

  St = Root->Open (
             Root, &Dir, L"\\acpi",
             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
             EFI_FILE_DIRECTORY
             );

  if (EFI_ERROR (St)) {
    Root->Close (Root);
    EfSayF (L"ACPI export failed - cannot open \\acpi (%r)", St);
    return;
  }

  Written = 0;

  RsdpLen = (mAcpiRsdpIs20 && (mAcpiRsdp->Revision >= 2))
            ? sizeof (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER)
            : 20;

  if (!EFI_ERROR (EfFileWriteNew (Dir, L"RSDP.bin", (CONST VOID *)mAcpiRsdp, RsdpLen))) {
    Written++;
  }

  Idx = NULL;
  St  = Dir->Open (
            Dir, &Idx, L"INDEX.txt",
            EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0
            );

  if (!EFI_ERROR (St)) {
    Bom = 0xFEFF;
    EfFileBlob (Idx, &Bom, sizeof (Bom));
    EfFileStr (Idx, L"ACPI table export - EfiInfo (GoodEfiShell)\r\n");

    UnicodeSPrint (
      Line, sizeof (Line),
      L"RSDP rev %u at 0x%lx, %u bytes -> RSDP.bin\r\n",
      (UINT32)mAcpiRsdp->Revision, (UINT64)(UINTN)mAcpiRsdp, (UINT32)RsdpLen
      );
    EfFileStr (Idx, Line);
  }

  if (mAcpiRoot != NULL) {
    CopyMem (&H, mAcpiRoot, sizeof (H));

    UnicodeSPrint (
      Name, sizeof (Name), L"%s.bin", mAcpiRootIsXsdt ? L"XSDT" : L"RSDT"
      );

    if ((H.Length >= (UINT32)EFII_ACPI_HDR) && (H.Length <= EFII_ACPI_MAXLEN) &&
        !EFI_ERROR (EfFileWriteNew (Dir, Name, mAcpiRoot, (UINTN)H.Length)))
    {
      Written++;

      if (Idx != NULL) {
        UnicodeSPrint (
          Line, sizeof (Line),
          L"Root table %s rev %u, %u bytes, %u entries -> %s\r\n",
          mAcpiRootIsXsdt ? L"XSDT" : L"RSDT", (UINT32)H.Revision,
          H.Length, (UINT32)mAcpiRootCount, Name
          );
        EfFileStr (Idx, Line);
      }
    }

    SeenCount = 0;

    for (I = 0; I < mAcpiRootCount; I++) {
      Addr = EfAcpiEntry (mAcpiRoot, mAcpiRootIsXsdt, I);

      if (Addr == 0) {
        continue;
      }

      Tbl = (CONST UINT8 *)(UINTN)Addr;
      CopyMem (&H, Tbl, sizeof (H));

      EfFourCc (SigTxt, ARRAY_SIZE (SigTxt), H.Signature);

      if ((H.Length < (UINT32)EFII_ACPI_HDR) || (H.Length > EFII_ACPI_MAXLEN)) {
        if (Idx != NULL) {
          UnicodeSPrint (
            Line, sizeof (Line),
            L"[%02u] %s at 0x%lx - length %u rejected, not exported\r\n",
            (UINT32)I, SigTxt, Addr, H.Length
            );
          EfFileStr (Idx, Line);
        }

        continue;
      }

      //
      // Repeated signatures (SSDT, ...) get _2, _3, ... file suffixes.
      //
      Dup = 0;

      for (J = 0; J < SeenCount; J++) {
        if (Seen[J] == H.Signature) {
          Dup++;
        }
      }

      if (SeenCount < EFII_ACPI_MAX) {
        Seen[SeenCount++] = H.Signature;
      }

      EfAcpiFileBase (Name, H.Signature);

      if (Dup > 0) {
        UnicodeSPrint (
          Name + 4, sizeof (Name) - (4 * sizeof (CHAR16)),
          L"_%u", (UINT32)(Dup + 1)
          );
      }

      StrCatS (Name, ARRAY_SIZE (Name), L".bin");

      St = EfFileWriteNew (Dir, Name, Tbl, (UINTN)H.Length);

      if (!EFI_ERROR (St)) {
        Written++;
      }

      if (Idx != NULL) {
        if (!EFI_ERROR (St)) {
          UnicodeSPrint (
            Line, sizeof (Line),
            L"[%02u] %s  rev %u  %u bytes  0x%lx -> %s\r\n",
            (UINT32)I, SigTxt, (UINT32)H.Revision, H.Length, Addr, Name
            );
        } else {
          UnicodeSPrint (
            Line, sizeof (Line),
            L"[%02u] %s at 0x%lx - write failed (%r)\r\n",
            (UINT32)I, SigTxt, Addr, St
            );
        }

        EfFileStr (Idx, Line);
      }
    }
  }

  if (Idx != NULL) {
    Idx->Flush (Idx);
    Idx->Close (Idx);
  }

  Dir->Close (Dir);
  Root->Close (Root);

  if (Written > 0) {
    if (Label[0] != 0) {
      EfSayF (L"Exported %u ACPI files to \\acpi on %s", (UINT32)Written, Label);
    } else {
      EfSayF (L"Exported %u ACPI files to \\acpi", (UINT32)Written);
    }
  } else {
    EfSay (L"ACPI export failed - no files could be written");
  }

  EfLog ("acpi export: %u files written\n", (UINT32)Written);
}

// ---------------------------------------------------------------------------
// Protocols page: curated GUID matrix + handle counts
// ---------------------------------------------------------------------------

//
// UEFI gives no way to enumerate "every protocol name in the system": GUIDs
// are only discovered through notifications. A curated list of well-known
// protocol GUIDs with LocateHandleBuffer counts is what firmware tools do.
//
typedef struct {
  EFI_GUID        *Guid;
  CONST CHAR16    *Name;
  UINTN           Count;
  EFI_HANDLE      *Handles;   // kept from the scan for descriptions
} EFII_PROTODESC;

STATIC EFII_PROTODESC  mProto[] = {
  { &gEfiDevicePathProtocolGuid,               L"DevicePath",           0, NULL },
  { &gEfiDevicePathToTextProtocolGuid,         L"DevicePathToText",     0, NULL },
  { &gEfiDevicePathFromTextProtocolGuid,       L"DevicePathFromText",   0, NULL },
  { &gEfiLoadedImageProtocolGuid,              L"LoadedImage",          0, NULL },
  { &gEfiLoadedImageDevicePathProtocolGuid,    L"LoadedImageDevicePath", 0, NULL },
  { &gEfiDriverBindingProtocolGuid,            L"DriverBinding",        0, NULL },
  { &gEfiComponentName2ProtocolGuid,           L"ComponentName2",       0, NULL },
  { &gEfiFirmwareVolumeBlockProtocolGuid,      L"FirmwareVolumeBlock",  0, NULL },
  { &gEfiSimpleFileSystemProtocolGuid,         L"SimpleFileSystem",     0, NULL },
  { &gEfiBlockIoProtocolGuid,                  L"BlockIo",              0, NULL },
  { &gEfiDiskInfoProtocolGuid,                 L"DiskInfo",             0, NULL },
  { &gEfiPciIoProtocolGuid,                    L"PciIo",                0, NULL },
  { &gEfiPciRootBridgeIoProtocolGuid,          L"PciRootBridgeIo",      0, NULL },
  { &gEfiUsbIoProtocolGuid,                    L"UsbIo",                0, NULL },
  { &gEfiGraphicsOutputProtocolGuid,           L"GraphicsOutput",       0, NULL },
  { &gEfiSimpleNetworkProtocolGuid,            L"SimpleNetwork",        0, NULL },
  { &gEfiIp4Config2ProtocolGuid,               L"Ip4Config2",           0, NULL },
  { &gEfiSimpleTextInProtocolGuid,             L"SimpleTextInput",      0, NULL },
  { &gEfiSimpleTextInputExProtocolGuid,        L"TextInputEx",          0, NULL },
  { &gEfiSimplePointerProtocolGuid,            L"SimplePointer",        0, NULL },
  { &gEfiAbsolutePointerProtocolGuid,          L"AbsolutePointer",      0, NULL },
  { &gEfiSerialIoProtocolGuid,                 L"SerialIo",             0, NULL },
  { &gEfiRealTimeClockArchProtocolGuid,        L"RealTimeClock",        0, NULL },
  { &gEfiWatchdogTimerArchProtocolGuid,        L"WatchdogTimer",        0, NULL },
  { &gEfiResetArchProtocolGuid,                L"Reset",                0, NULL },
  { &gEfiMetronomeArchProtocolGuid,            L"Metronome",            0, NULL },
  { &gEfiTimerArchProtocolGuid,                L"Timer",                0, NULL },
  { &gEfiCpuArchProtocolGuid,                  L"Cpu",                  0, NULL },
  { &gEfiCpuIo2ProtocolGuid,                   L"CpuIo2",               0, NULL },
  { &gEfiMpServiceProtocolGuid,                L"MpService",            0, NULL },
  { &gEfiVariableArchProtocolGuid,             L"VariableRead",         0, NULL },
  { &gEfiVariableWriteArchProtocolGuid,        L"VariableWrite",        0, NULL },
  { &gEfiSmbiosProtocolGuid,                   L"Smbios",               0, NULL },
  { &gEfiUnicodeCollation2ProtocolGuid,        L"UnicodeCollation2",    0, NULL },
  { &gEfiDecompressProtocolGuid,               L"Decompress",           0, NULL },
  { &gGoodEfiUiProtocolGuid,                     L"GoodEfiUi",              0, NULL }
};

#define EFII_PROTO_COUNT  (sizeof (mProto) / sizeof (mProto[0]))

STATIC
VOID
EfFreeProtoHandles (
  VOID
  )
{
  UINTN  I;

  for (I = 0; I < EFII_PROTO_COUNT; I++) {
    if (mProto[I].Handles != NULL) {
      FreePool (mProto[I].Handles);
      mProto[I].Handles = NULL;
    }

    mProto[I].Count = 0;
  }
}

//
// Short description of what lives on one handle.
//
STATIC
VOID
EfProtoDescribe (
  IN  EFI_HANDLE  H,
  OUT CHAR16      *Out,
  IN  UINTN       OutChars
  )
{
  EFI_STATUS                 St;
  EFI_DEVICE_PATH_PROTOCOL   *Dp;
  EFI_LOADED_IMAGE_PROTOCOL  *Li;

  Dp = NULL;
  St = gBS->HandleProtocol (H, &gEfiDevicePathProtocolGuid, (VOID **)&Dp);

  if (!EFI_ERROR (St) && (Dp != NULL) && (mDpText != NULL)) {
    CHAR16  *Txt;

    Txt = mDpText->ConvertDevicePathToText (Dp, FALSE, TRUE);

    if (Txt != NULL) {
      StrnCpyS (Out, OutChars, Txt, OutChars - 1);
      Out[OutChars - 1] = 0;
      FreePool (Txt);
      return;
    }
  }

  Li = NULL;
  St = gBS->HandleProtocol (H, &gEfiLoadedImageProtocolGuid, (VOID **)&Li);

  if (!EFI_ERROR (St) && (Li != NULL)) {
    if ((Li->FilePath != NULL) && (mDpText != NULL)) {
      CHAR16  *Txt;

      Txt = mDpText->ConvertDevicePathToText (Li->FilePath, FALSE, TRUE);

      if (Txt != NULL) {
        StrnCpyS (Out, OutChars, Txt, OutChars - 1);
        Out[OutChars - 1] = 0;
        FreePool (Txt);
        return;
      }
    }

    UnicodeSPrint (Out, OutChars, L"loaded image %p", Li->ImageBase);
    return;
  }

  UnicodeSPrint (Out, OutChars, L"handle %p", H);
}

STATIC
VOID
EfScanProtocols (
  VOID
  )
{
  EFII_ITEM  *I;
  UINTN      J;
  UINTN      K;
  UINTN      Installed;
  UINTN      Total;

  mTab[EFII_PROTO].Count = 0;
  EfFreeProtoHandles ();

  Installed = 0;

  for (J = 0; J < EFII_PROTO_COUNT; J++) {
    EFI_STATUS  St;
    EFI_HANDLE  *Handles;
    UINTN       Count;

    Handles = NULL;
    Count   = 0;
    St      = gBS->LocateHandleBuffer (
                      ByProtocol, mProto[J].Guid, NULL,
                      &Count, &Handles
                      );

    if (!EFI_ERROR (St)) {
      mProto[J].Count   = Count;
      mProto[J].Handles = Handles;

      if (Count > 0) {
        Installed++;
      }
    }
  }

  Total = Installed;

  I = EfAdd (EFII_PROTO, L"Protocol matrix");

  if (I != NULL) {
    UnicodeSPrint (
      I->Value, ARRAY_SIZE (I->Value),
      L"%u of %u installed", (UINT32)Total, (UINT32)EFII_PROTO_COUNT
      );
    StrCpyS (
      I->Info, sizeof (I->Info),
      L"UEFI does not expose a registry of protocol names - GUIDs are only "
      L"known to whoever asks for them. This page checks a curated set of "
      L"well-known protocol GUIDs with LocateHandleBuffer(); select a row to "
      L"see per-handle device paths. F5 recounts after drivers load or unload."
      );
    I->Active = Total > 0;
  }

  for (J = 0; J < EFII_PROTO_COUNT; J++) {
    I = EfAdd (EFII_PROTO, L"%s", mProto[J].Name);

    if (I == NULL) {
      break;
    }

    {
      CHAR16  Gt[64];

      EfGuidText (Gt, ARRAY_SIZE (Gt), mProto[J].Guid);
      EfInfoF (I->Info, sizeof (I->Info), L"GUID %s. ", Gt);
    }

    I->Active = mProto[J].Count > 0;
    UnicodeSPrint (
      I->Value, ARRAY_SIZE (I->Value),
      mProto[J].Count > 0 ? L"%u handle(s)" : L"not installed",
      (UINT32)mProto[J].Count
      );

    for (K = 0; (K < mProto[J].Count) && (K < 6); K++) {
      CHAR16  D[120];

      EfProtoDescribe (mProto[J].Handles[K], D, ARRAY_SIZE (D));
      EfInfoF (I->Info, sizeof (I->Info), L"#%u %s  ", (UINT32)(K + 1), D);
    }

    if (mProto[J].Count > 6) {
      EfInfoF (
        I->Info, sizeof (I->Info),
        L"... %u more handles", (UINT32)(mProto[J].Count - 6)
        );
    }
  }

  EfLog ("protocol scan: %u/%u installed\n", (UINT32)Installed, (UINT32)EFII_PROTO_COUNT);
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Drivers page: every loaded image (LoadImage/StartImage result) found by
// walking the EFI_LOADED_IMAGE_PROTOCOL handle database.
// ---------------------------------------------------------------------------

//
// Total length of a device path blob including its end tag.
//
STATIC
UINTN
EfDpTotalLen (
  IN CONST EFI_DEVICE_PATH_PROTOCOL  *Dp
  )
{
  UINTN  Len;

  Len = 0;

  while ((Dp->Type != END_DEVICE_PATH_TYPE) ||
         (Dp->SubType != END_ENTIRE_DEVICE_PATH_SUBTYPE))
  {
    UINTN  Node = ((UINTN)Dp->Length[0] << 8) | (UINTN)Dp->Length[1];

    if (Node < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      break;                      // malformed node: stop instead of running wild
    }

    Len += Node;
    Dp   = (CONST EFI_DEVICE_PATH_PROTOCOL *)((CONST UINT8 *)Dp + Node);

    if (Len > 0x8000) {
      break;
    }
  }

  return Len + sizeof (EFI_DEVICE_PATH_PROTOCOL);
}

//
// User-readable driver name through the Component Name 2 protocol, falling
// back to the 1.0 protocol.  Language codes are three bytes each; English
// wins when offered.  The returned strings belong to the driver, they are
// copied out and never freed.
//
STATIC
BOOLEAN
EfDrvName (
  IN  EFI_HANDLE  Handle,
  OUT CHAR16      *Out,
  IN  UINTN       Chars
  )
{
  EFI_COMPONENT_NAME2_PROTOCOL  *Cn2;
  EFI_COMPONENT_NAME_PROTOCOL   *Cn1;
  CONST CHAR8                   *Langs;
  CHAR8                         Lang[4];
  UINTN                         I;
  CHAR16                        *Name;
  EFI_STATUS                    St;

  Out[0] = 0;
  Cn2    = NULL;
  Cn1    = NULL;

  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiComponentName2ProtocolGuid, (VOID **)&Cn2))) {
    Cn2 = NULL;
  }

  if ((Cn2 == NULL) || (Cn2->SupportedLanguages == NULL)) {
    if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiComponentNameProtocolGuid, (VOID **)&Cn1))) {
      Cn1 = NULL;
    }
  }

  Langs = (Cn2 != NULL) ? Cn2->SupportedLanguages
                        : ((Cn1 != NULL) ? Cn1->SupportedLanguages : NULL);

  if ((Langs == NULL) || (Langs[0] == 0)) {
    return FALSE;
  }

  Lang[0] = Langs[0];
  Lang[1] = Langs[1];
  Lang[2] = Langs[2];
  Lang[3] = 0;

  for (I = 0; (Langs[I] != 0) && (Langs[I + 1] != 0) && (Langs[I + 2] != 0); I += 3) {
    if ((Langs[I] == 'e') && (Langs[I + 1] == 'n') && (Langs[I + 2] == 'g')) {
      Lang[0] = 'e';
      Lang[1] = 'n';
      Lang[2] = 'g';
      break;
    }
  }

  Name = NULL;

  if (Cn2 != NULL) {
    St = Cn2->GetDriverName (Cn2, Lang, &Name);
  } else if (Cn1 != NULL) {
    St = Cn1->GetDriverName (Cn1, Lang, &Name);
  } else {
    return FALSE;
  }

  if (EFI_ERROR (St) || (Name == NULL) || (Name[0] == 0)) {
    return FALSE;
  }

  StrnCpyS (Out, Chars, Name, Chars - 1);
  Out[Chars - 1] = 0;
  return TRUE;
}

STATIC
CONST CHAR16 *
EfImageTypeText (
  IN EFI_MEMORY_TYPE  CodeType
  )
{
  switch (CodeType) {
    case EfiLoaderCode:          return L"application";
    case EfiLoaderData:          return L"application";
    case EfiBootServicesCode:    return L"DXE driver";
    case EfiBootServicesData:    return L"DXE data";
    case EfiRuntimeServicesCode: return L"runtime driver";
    case EfiRuntimeServicesData: return L"runtime data";
    case EfiACPIReclaimMemory:   return L"ACPI reclaim";
    case EfiACPIMemoryNVS:       return L"ACPI NVS";
    default:                     return L"image";
  }
}

//
// Last path component after the final '\\' or '/'.
//
STATIC
VOID
EfBaseName (
  OUT CHAR16        *Out,
  IN  UINTN         Chars,
  IN  CONST CHAR16  *Path
  )
{
  CONST CHAR16  *Best;
  CONST CHAR16  *P;

  Best = Path;

  for (P = Path; *P != 0; P++) {
    if ((*P == L'\\') || (*P == L'/')) {
      Best = P + 1;
    }
  }

  StrnCpyS (Out, Chars, Best, Chars - 1);
  Out[Chars - 1] = 0;
}

//
// Case-insensitive "A sorts before B" for the Drivers list.
//
STATIC
BOOLEAN
EfNameLess (
  IN CONST CHAR16  *A,
  IN CONST CHAR16  *B
  )
{
  CHAR16  Ca;
  CHAR16  Cb;

  while ((*A != 0) && (*B != 0)) {
    Ca = ((*A >= L'A') && (*A <= L'Z')) ? (CHAR16)(*A + 32) : *A;
    Cb = ((*B >= L'A') && (*B <= L'Z')) ? (CHAR16)(*B + 32) : *B;

    if (Ca != Cb) {
      return Ca < Cb;
    }

    A++;
    B++;
  }

  return *B != 0;
}

STATIC
VOID
EfSortDrv (
  VOID
  )
{
  EFII_ITEM  Saved;
  UINTN      I;
  UINTN      J;

  for (I = 1; I < mTab[EFII_DRV].Count; I++) {
    CopyMem (&Saved, &mTab[EFII_DRV].Item[I], sizeof (Saved));

    J = I;

    while ((J > 0) && EfNameLess (Saved.Name, mTab[EFII_DRV].Item[J - 1].Name)) {
      CopyMem (&mTab[EFII_DRV].Item[J], &mTab[EFII_DRV].Item[J - 1], sizeof (EFII_ITEM));
      J--;
    }

    CopyMem (&mTab[EFII_DRV].Item[J], &Saved, sizeof (Saved));
  }
}

STATIC
VOID
EfScanDrivers (
  VOID
  )
{
  EFI_STATUS                 St;
  EFI_HANDLE                 *Handles;
  EFI_LOADED_IMAGE_PROTOCOL  *Img;
  EFI_DRIVER_BINDING_PROTOCOL  *Db;
  EFII_ITEM                  *Head;
  EFII_ITEM                  *Row;
  UINTN                      Num;
  UINTN                      I;
  UINTN                      NApps;
  UINTN                      NDrv;
  UINTN                      NRun;
  UINTN                      OptLen;
  BOOLEAN                    Named;
  CHAR16                     Path[160];
  CHAR16                     Base[80];
  CHAR16                     DrvName[80];
  CHAR8                      Opt[160];
  CHAR16                     OptW[160];
  CONST CHAR16               *TypeTxt;

  mTab[EFII_DRV].Count = 0;

  Head = EfAdd (EFII_DRV, L"Loaded images");

  if (Head != NULL) {
    StrCpyS (
      Head->Info, sizeof (Head->Info),
      L"Every image the firmware loaded: DXE core drivers, firmware volume\n"
      L"modules and applications. The list comes from all handles carrying\n"
      L"the EFI_LOADED_IMAGE_PROTOCOL."
      );
  }

  Handles = NULL;
  Num     = 0;

  St = gBS->LocateHandleBuffer (
             ByProtocol, &gEfiLoadedImageProtocolGuid, NULL, &Num, &Handles
             );

  if (EFI_ERROR (St)) {
    if (Head != NULL) {
      UnicodeSPrint (Head->Value, ARRAY_SIZE (Head->Value), L"(none)");
      EfInfoF (
        Head->Info, sizeof (Head->Info),
        L"LocateHandleBuffer() for the loaded image protocol failed (%r).\n",
        St
        );
    }

    EfLog ("driver scan: no loaded images (%r)\n", St);
    return;
  }

  NApps = 0;
  NDrv  = 0;
  NRun  = 0;

  for (I = 0; (I < Num) && (mTab[EFII_DRV].Count < (EFII_DRV_MAX - 1)); I++) {
    Img = NULL;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiLoadedImageProtocolGuid, (VOID **)&Img)) ||
        (Img == NULL))
    {
      continue;
    }

    //
    // Text form of the origin path; empty for firmware-volume images that
    // carry no file path.
    //
    Path[0] = 0;
    Base[0] = 0;

    if (Img->FilePath != NULL) {
      EfPathText (
        (CONST UINT8 *)Img->FilePath, EfDpTotalLen (Img->FilePath),
        Path, ARRAY_SIZE (Path)
        );
      EfBaseName (Base, ARRAY_SIZE (Base), Path);
    }

    Named = EfDrvName (Handles[I], DrvName, ARRAY_SIZE (DrvName));

    if (Base[0] != 0) {
      Row = EfAdd (EFII_DRV, L"%s", Base);
    } else if (Named) {
      Row = EfAdd (EFII_DRV, L"%s", DrvName);
    } else {
      Row = EfAdd (EFII_DRV, L"image @0x%lx", (UINT64)(UINTN)Img->ImageBase);
    }

    if (Row == NULL) {
      break;
    }

    TypeTxt = EfImageTypeText (Img->ImageCodeType);

    if ((Img->ImageCodeType == EfiLoaderCode) || (Img->ImageCodeType == EfiLoaderData)) {
      NApps++;
    } else {
      NDrv++;
    }

    if ((Img->ImageCodeType == EfiRuntimeServicesCode) ||
        (Img->ImageCodeType == EfiRuntimeServicesData))
    {
      NRun++;
    }

    UnicodeSPrint (
      Row->Value, ARRAY_SIZE (Row->Value), L"%s  %u KB",
      TypeTxt, (UINT32)((Img->ImageSize + 1023) / 1024)
      );

    Row->Active = (Img->ImageCodeType == EfiBootServicesCode) ||
                  (Img->ImageCodeType == EfiRuntimeServicesCode);

    Row->Info[0] = 0;

    if (Named) {
      EfInfoF (Row->Info, sizeof (Row->Info), L"Driver name: %s.\n", DrvName);
    }

    if (Path[0] != 0) {
      EfInfoF (Row->Info, sizeof (Row->Info), L"Loaded from: %s\n", Path);
    } else {
      EfInfoF (
        Row->Info, sizeof (Row->Info),
        L"Loaded from a firmware volume (the image carries no file path).\n"
        );
    }

    EfInfoF (
      Row->Info, sizeof (Row->Info),
      L"Image base 0x%lx, %lu bytes, code type %u, data type %u (%s).\n",
      (UINT64)(UINTN)Img->ImageBase, Img->ImageSize,
      (UINT32)Img->ImageCodeType, (UINT32)Img->ImageDataType, TypeTxt
      );

    if ((Img->LoadOptions != NULL) && (Img->LoadOptionsSize > 1)) {
      OptLen = Img->LoadOptionsSize - 1;      // drop a trailing NUL if any

      if (OptLen > (ARRAY_SIZE (Opt) - 1)) {
        OptLen = ARRAY_SIZE (Opt) - 1;
      }

      CopyMem (Opt, Img->LoadOptions, OptLen);
      Opt[OptLen] = 0;
      AsciiStrToUnicodeStrS (Opt, OptW, ARRAY_SIZE (OptW));
      EfInfoF (Row->Info, sizeof (Row->Info), L"Load options: %s\n", OptW);
    }

    Db = NULL;

    if (!EFI_ERROR (gBS->HandleProtocol (
                       Handles[I], &gEfiDriverBindingProtocolGuid, (VOID **)&Db
                       )))
    {
      EfInfoF (
        Row->Info, sizeof (Row->Info),
        L"Carries EFI_DRIVER_BINDING_PROTOCOL: a Start/Stop device driver.\n"
        );
    }

    EfInfoF (
      Row->Info, sizeof (Row->Info),
      L"Loaded by handle %p.\n",
      Img->ParentHandle
      );
  }

  FreePool (Handles);

  EfSortDrv ();

  if (Head != NULL) {
    UnicodeSPrint (
      Head->Value, ARRAY_SIZE (Head->Value),
      L"%u images - %u drivers, %u runtime", (UINT32)Num, (UINT32)NDrv, (UINT32)NRun
      );
    Head->Num = (UINT32)Num;

    if ((Num + 1) > mTab[EFII_DRV].Count) {
      EfInfoF (
        Head->Info, sizeof (Head->Info),
        L"Only the first %u images are shown.", (UINT32)(mTab[EFII_DRV].Count - 1)
        );
    }
  }

  EfLog ("driver scan: %u images, %u drivers, %u runtime\n",
         (UINT32)Num, (UINT32)NDrv, (UINT32)NRun);
}

// ---------------------------------------------------------------------------
// SecureBoot page: state variables + signature databases
// ---------------------------------------------------------------------------

STATIC
CONST CHAR16 *
EfSecTypeName (
  IN EFI_GUID  *G
  )
{
  if (CompareGuid (G, &gEfiCertX509Guid))           { return L"X.509"; }
  if (CompareGuid (G, &gEfiCertSha256Guid))         { return L"SHA-256"; }
  if (CompareGuid (G, &gEfiCertSha1Guid))           { return L"SHA-1"; }
  if (CompareGuid (G, &gEfiCertSha224Guid))         { return L"SHA-224"; }
  if (CompareGuid (G, &gEfiCertSha384Guid))         { return L"SHA-384"; }
  if (CompareGuid (G, &gEfiCertSha512Guid))         { return L"SHA-512"; }
  if (CompareGuid (G, &gEfiCertRsa2048Guid))        { return L"RSA-2048"; }
  if (CompareGuid (G, &gEfiCertRsa2048Sha256Guid))  { return L"RSA-2048/SHA-256"; }
  if (CompareGuid (G, &gEfiCertRsa2048Sha1Guid))    { return L"RSA-2048/SHA-1"; }
  if (CompareGuid (G, &gEfiCertX509Sha256Guid))     { return L"X509+SHA-256"; }
  if (CompareGuid (G, &gEfiCertX509Sha384Guid))     { return L"X509+SHA-384"; }
  if (CompareGuid (G, &gEfiCertX509Sha512Guid))     { return L"X509+SHA-512"; }
  if (CompareGuid (G, &gEfiCertPkcs7Guid))          { return L"PKCS#7"; }
  return L"other";
}

//
// "ab cd ef 01" style hex of the first N bytes.
//
STATIC
VOID
EfHexBytes (
  IN  CONST UINT8  *D,
  IN  UINTN        N,
  OUT CHAR16       *Out,
  IN  UINTN        OutChars
  )
{
  UINTN  I;
  UINTN  Pos;

  Pos    = 0;
  Out[0] = 0;

  for (I = 0; (I < N) && ((Pos + 3) < OutChars); I++) {
    UnicodeSPrint (Out + Pos, (OutChars - Pos) * sizeof (CHAR16), L"%02x", (UINT32)D[I]);
    Pos += 2;

    if ((I + 1 < N) && ((Pos + 1) < OutChars)) {
      Out[Pos++] = L' ';
    }
  }

  Out[Pos] = 0;
}

//
// Minimal DER (ASN.1 TLV) reader: enough to walk an X.509 certificate
// without pulling in a crypto library.
//
STATIC
BOOLEAN
EfDerTlv (
  IN  CONST UINT8  *P,
  IN  UINTN        Len,
  OUT UINT8        *Tag,
  OUT CONST UINT8  **Val,
  OUT UINTN        *ValLen,
  OUT UINTN        *Used
  )
{
  UINT8   TagB;
  UINT8   Lb;
  UINTN   I;
  UINTN   N;
  UINTN   Cnt;

  if (Len < 2) {
    return FALSE;
  }

  TagB = P[0];
  I    = 1;

  if ((TagB & 0x1F) == 0x1F) {
    //
    // High-tag-number form: continuation bytes with bit7 set.
    //
    do {
      if (I >= Len) {
        return FALSE;
      }
    } while ((P[I++] & 0x80) != 0);
  }

  if (I >= Len) {
    return FALSE;
  }

  Lb = P[I++];

  if ((Lb & 0x80) != 0) {
    Cnt = Lb & 0x7F;

    if ((Cnt == 0) || (Cnt > 4) || ((I + Cnt) > Len)) {
      return FALSE;
    }

    N = 0;

    while (Cnt-- > 0) {
      N = (N << 8) | P[I++];
    }
  } else {
    N = Lb;
  }

  if ((I + N) > Len) {
    return FALSE;
  }

  *Tag    = TagB;
  *Val    = P + I;
  *ValLen = N;
  *Used   = I + N;
  return TRUE;
}

//
// Read the next child TLV inside [*Cur, End) and advance *Cur.
//
STATIC
BOOLEAN
EfDerNext (
  IN OUT CONST UINT8  **Cur,
  IN     CONST UINT8  *End,
  OUT    UINT8        *Tag,
  OUT    CONST UINT8  **Val,
  OUT    UINTN        *ValLen
  )
{
  UINTN  Used;

  if (*Cur >= End) {
    return FALSE;
  }

  if (!EfDerTlv (*Cur, (UINTN)(End - *Cur), Tag, Val, ValLen, &Used)) {
    return FALSE;
  }

  *Cur += Used;
  return TRUE;
}

STATIC
BOOLEAN
EfDerOidIs (
  IN CONST UINT8  *Val,
  IN UINTN        Len,
  IN CONST UINT8  *Oid,
  IN UINTN        OidLen
  )
{
  return (Len == OidLen) && (CompareMem (Val, Oid, OidLen) == 0);
}

//
// Render one DER Name (SEQUENCE of SET of AttributeTypeAndValue) as
// "CN=...  O=...  C=...". Val points at the Name SEQUENCE's value bytes.
//
STATIC
VOID
EfDerNameText (
  IN  CONST UINT8  *Name,
  IN  UINTN        NameLen,
  OUT CHAR16       *Out,
  IN  UINTN        OutChars
  )
{
  STATIC CONST UINT8  OidCn[] = { 0x55, 0x04, 0x03 };
  STATIC CONST UINT8  OidOu[] = { 0x55, 0x04, 0x0B };
  STATIC CONST UINT8  OidOc[] = { 0x55, 0x04, 0x0A };
  STATIC CONST UINT8  OidCc[] = { 0x55, 0x04, 0x06 };
  STATIC CONST UINT8  OidEm[] = { 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x09, 0x01 };

  CONST UINT8  *Set;
  CONST UINT8  *SetEnd;
  CONST UINT8  *Atv;
  CONST UINT8  *AtvEnd;
  CONST UINT8  *Seq;
  CONST UINT8  *SeqEnd;
  CONST UINT8  *Walk;
  CONST UINT8  *Oid;
  CONST UINT8  *Val;
  UINTN        SeqLen;
  UINTN        OidLen;
  UINTN        ValLen;
  UINTN        I;
  UINT8        Tag;
  CONST CHAR16 *Lbl;
  CHAR16       V[96];

  Out[0] = 0;
  Set    = Name;
  SetEnd = Name + NameLen;

  while (EfDerNext (&Set, SetEnd, &Tag, &Val, &ValLen)) {
    if ((Tag != 0x31) || (ValLen == 0)) {       // SET OF
      continue;
    }

    Atv    = Val;
    AtvEnd = Val + ValLen;

    if (!EfDerNext (&Atv, AtvEnd, &Tag, &Seq, &SeqLen) || (Tag != 0x30)) {
      continue;                                   // AttributeTypeAndValue
    }

    Walk   = Seq;
    SeqEnd = Seq + SeqLen;

    if (!EfDerNext (&Walk, SeqEnd, &Tag, &Oid, &OidLen) || (Tag != 0x06)) {
      continue;                                   // attribute type OID
    }

    if (!EfDerNext (&Walk, SeqEnd, &Tag, &Val, &ValLen)) {
      continue;                                   // attribute value string
    }

    Lbl = NULL;

    if (EfDerOidIs (Oid, OidLen, OidCn, sizeof (OidCn))) {
      Lbl = L"CN";
    } else if (EfDerOidIs (Oid, OidLen, OidOc, sizeof (OidOc))) {
      Lbl = L"O";
    } else if (EfDerOidIs (Oid, OidLen, OidOu, sizeof (OidOu))) {
      Lbl = L"OU";
    } else if (EfDerOidIs (Oid, OidLen, OidCc, sizeof (OidCc))) {
      Lbl = L"C";
    } else if (EfDerOidIs (Oid, OidLen, OidEm, sizeof (OidEm))) {
      Lbl = L"E";
    }

    if ((Lbl == NULL) || (ValLen == 0)) {
      continue;
    }

    if (Tag == 0x1E) {
      //
      // BMPString: big-endian UTF-16.
      //
      for (I = 0; (I < (ValLen / 2)) && ((I + 1) < ARRAY_SIZE (V)); I++) {
        V[I] = (CHAR16)(((UINT16)Val[2 * I] << 8) | Val[2 * I + 1]);
      }

      V[I] = 0;
    } else {
      EfA2W (V, ARRAY_SIZE (V), (CONST CHAR8 *)Val, ValLen);
    }

    if ((StrLen (Out) + StrLen (Lbl) + StrLen (V) + 4) < OutChars) {
      StrCatS (Out, OutChars, Lbl);
      StrCatS (Out, OutChars, L"=");
      StrCatS (Out, OutChars, V);
      StrCatS (Out, OutChars, L"  ");
    }
  }
}

//
// Summarise one DER X.509 certificate: serial, subject, issuer, validity.
//
STATIC
VOID
EfDerCertText (
  IN  CONST UINT8  *Der,
  IN  UINTN        Len,
  OUT CHAR16       *Out,
  IN  UINTN        OutChars
  )
{
  CONST UINT8  *Outer;
  CONST UINT8  *OuterEnd;
  CONST UINT8  *Tbs;
  CONST UINT8  *TbsEnd;
  CONST UINT8  *Child;
  CONST UINT8  *Cur;
  CONST UINT8  *Valid;
  CONST UINT8  *ValidEnd;
  UINTN        OuterLen;
  UINTN        Used;
  UINTN        ChildLen;
  UINTN        TbsLen;
  UINTN        ValidLen;
  UINT8        Tag;
  CHAR16       Issuer[140];
  CHAR16       Subject[140];
  CHAR16       Nb[24];
  CHAR16       Na[24];
  CHAR16       Serial[32];

  Out[0]     = 0;
  Issuer[0]  = 0;
  Subject[0] = 0;
  Nb[0]      = 0;
  Na[0]      = 0;
  Serial[0]  = 0;

  //
  // Certificate ::= SEQUENCE { tbsCertificate, signatureAlgorithm, signature }
  //
  if (!EfDerTlv (Der, Len, &Tag, &Outer, &OuterLen, &Used) || (Tag != 0x30)) {
    StrCpyS (Out, OutChars, L"(not a DER SEQUENCE)");
    return;
  }

  OuterEnd = Outer + OuterLen;
  Cur      = Outer;

  if (!EfDerNext (&Cur, OuterEnd, &Tag, &Tbs, &TbsLen) || (Tag != 0x30)) {
    StrCpyS (Out, OutChars, L"(no tbsCertificate)");
    return;
  }

  TbsEnd = Tbs + TbsLen;
  Cur    = Tbs;

  //
  // [0] version (optional), serialNumber, signature, issuer, validity, subject
  //
  if (!EfDerNext (&Cur, TbsEnd, &Tag, &Child, &ChildLen)) {
    return;
  }

  if (Tag == 0xA0) {
    if (!EfDerNext (&Cur, TbsEnd, &Tag, &Child, &ChildLen)) {
      return;
    }
  }

  if (Tag == 0x02) {                                        // serialNumber
    EfHexBytes (Child, MIN (ChildLen, (UINTN)8), Serial, ARRAY_SIZE (Serial));
  }

  if (!EfDerNext (&Cur, TbsEnd, &Tag, &Child, &ChildLen)) { // signature alg
    return;
  }

  if (!EfDerNext (&Cur, TbsEnd, &Tag, &Child, &ChildLen) || (Tag != 0x30)) {
    return;                                                 // issuer Name
  }

  EfDerNameText (Child, ChildLen, Issuer, ARRAY_SIZE (Issuer));

  if (!EfDerNext (&Cur, TbsEnd, &Tag, &Child, &ChildLen) || (Tag != 0x30)) {
    return;                                                 // Validity
  }

  Valid    = Child;
  ValidEnd = Child + ChildLen;

  if (EfDerNext (&Valid, ValidEnd, &Tag, &Child, &ValidLen) &&
      ((Tag == 0x17) || (Tag == 0x18)))
  {
    EfA2W (Nb, ARRAY_SIZE (Nb), (CONST CHAR8 *)Child, ValidLen);
  }

  if (EfDerNext (&Valid, ValidEnd, &Tag, &Child, &ValidLen) &&
      ((Tag == 0x17) || (Tag == 0x18)))
  {
    EfA2W (Na, ARRAY_SIZE (Na), (CONST CHAR8 *)Child, ValidLen);
  }

  if (EfDerNext (&Cur, TbsEnd, &Tag, &Child, &ChildLen) && (Tag == 0x30)) {
    EfDerNameText (Child, ChildLen, Subject, ARRAY_SIZE (Subject));
  }

  if (Serial[0] != 0) {
    EfInfoF (Out, OutChars * sizeof (CHAR16), L"serial %s  ", Serial);
  }

  if (Subject[0] != 0) {
    EfInfoF (Out, OutChars * sizeof (CHAR16), L"subject: %s ", Subject);
  } else {
    EfInfoF (Out, OutChars * sizeof (CHAR16), L"subject: (unreadable) ");
  }

  if (Issuer[0] != 0) {
    EfInfoF (Out, OutChars * sizeof (CHAR16), L"issuer: %s ", Issuer);
  }

  if ((Nb[0] != 0) || (Na[0] != 0)) {
    EfInfoF (Out, OutChars * sizeof (CHAR16), L"valid %s .. %s", Nb, Na);
  }
}

STATIC
VOID
EfScanSecure (
  VOID
  )
{
  typedef struct {
    CONST CHAR16  *Var;
    CONST CHAR16  *What;
    CONST CHAR16  *On;
    CONST CHAR16  *Off;
  } SEC_STATE;

  typedef struct {
    CONST CHAR16  *Var;
    CONST CHAR16  *What;
  } SEC_DB;

  STATIC CONST SEC_STATE  States[] = {
    { L"SecureBoot",
      L"1 while Secure Boot enforces signature checks on boot images; 0 when "
      L"verification is off. Read-only runtime variable.",
      L"Enabled", L"Disabled" },
    { L"SetupMode",
      L"1 while the platform accepts unsigned PK enrollment (setup mode); 0 "
      L"once a PK has been installed (user mode).",
      L"Setup mode", L"User mode" },
    { L"AuditMode",
      L"Secure Boot audit mode: images are checked but not enforced.",
      L"Audit mode", L"Audit off" },
    { L"DeployedMode",
      L"1 once the platform has been deployed: keys are installed and no more "
      L"unsigned enrollment is allowed.",
      L"Deployed", L"Not deployed" }
  };

  STATIC CONST SEC_DB  Dbs[] = {
    { L"PK",  L"Platform Key: the single key that owns key management on this machine." },
    { L"KEK", L"Key Exchange Keys: keys allowed to sign db/dbx updates." },
    { L"db",  L"Allowed signature database (permitted signers and hashes)." },
    { L"dbx", L"Forbidden signature database (revoked signers and hashes)." },
    { L"dbt", L"Timestamp signature database (allowed timestamp signers)." },
    { L"dbr", L"Image recovery database (signed recovery/rollback images)." }
  };

  EFI_STATUS  St;
  EFII_ITEM   *I;
  UINTN       J;
  UINTN       CertRows;
  VOID        *Data;
  UINTN       Size;
  UINT32      Attr;

  mTab[EFII_SEC].Count = 0;
  CertRows             = 0;

  for (J = 0; J < ARRAY_SIZE (States); J++) {
    I = EfAdd (EFII_SEC, L"%s", States[J].Var);

    if (I == NULL) {
      continue;
    }

    Data = NULL;
    St   = EfVarGet ((CHAR16 *)States[J].Var, &gEfiGlobalVariableGuid, NULL, &Data, &Size);

    if (!EFI_ERROR (St) && (Data != NULL) && (Size >= 1)) {
      UINT8  V = *(UINT8 *)Data;

      StrCpyS (I->Value, ARRAY_SIZE (I->Value), (V != 0) ? States[J].On : States[J].Off);
      I->Active = V != 0;
    } else {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not set");
    }

    StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), States[J].What);

    if (Data != NULL) {
      FreePool (Data);
    }
  }

  for (J = 0; J < ARRAY_SIZE (Dbs); J++) {
    EFI_SIGNATURE_LIST  *L;
    UINTN               Off;
    UINTN               Lists;
    UINTN               Sigs;
    CHAR16              Summary[128];

    I = EfAdd (EFII_SEC, L"%s", Dbs[J].Var);

    if (I == NULL) {
      break;
    }

    Data = NULL;
    St   = EfVarGet ((CHAR16 *)Dbs[J].Var, &gEfiImageSecurityDatabaseGuid, &Attr, &Data, &Size);

    if (EFI_ERROR (St) || (Data == NULL) || (Size == 0)) {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not enrolled");
      UnicodeSPrint (
        I->Info, sizeof (I->Info),
        L"%s The %s variable does not exist. %s",
        L"Not enrolled.", Dbs[J].Var, Dbs[J].What
        );
      continue;
    }

    I->Size   = Size;
    I->Attr   = Attr;
    I->Active = TRUE;

    Summary[0] = 0;
    Lists      = 0;
    Sigs       = 0;
    Off        = 0;
    L          = (EFI_SIGNATURE_LIST *)Data;

    while (((Off + sizeof (EFI_SIGNATURE_LIST)) <= Size) && (Lists < 32)) {
      UINT32  ListSz;
      UINT32  HdrSz;
      UINT32  SigSz;
      UINTN   Cnt;
      UINTN   En;

      ListSz = L->SignatureListSize;
      HdrSz  = L->SignatureHeaderSize;
      SigSz  = L->SignatureSize;

      if ((ListSz < (sizeof (EFI_SIGNATURE_LIST) + HdrSz)) ||
          (ListSz > (Size - Off)) ||
          (SigSz <= OFFSET_OF (EFI_SIGNATURE_DATA, SignatureData)))
      {
        break;
      }

      Cnt = (ListSz - sizeof (EFI_SIGNATURE_LIST) - HdrSz) / SigSz;
      Lists++;
      Sigs += Cnt;

      if ((StrLen (Summary) + 16) < ARRAY_SIZE (Summary)) {
        UINTN  N = StrLen (Summary);

        UnicodeSPrint (
          Summary + N,
          (ARRAY_SIZE (Summary) - N) * sizeof (CHAR16),
          L"%u x %s ", (UINT32)Cnt, EfSecTypeName (&L->SignatureType)
          );
      }

      //
      // Individual signature rows.
      //
      for (En = 0; (En < Cnt) && (CertRows < 32); En++) {
        UINT8     *Sd;
        EFI_GUID  SigType;
        UINT8     *Payload;
        UINTN     PayloadLen;
        EFII_ITEM *S;
        CHAR16    OwnerTxt[48];

        Sd = (UINT8 *)L + sizeof (EFI_SIGNATURE_LIST) + HdrSz + En * SigSz;
        CopyMem (&SigType, Sd, sizeof (EFI_GUID));
        Payload    = Sd + OFFSET_OF (EFI_SIGNATURE_DATA, SignatureData);
        PayloadLen = SigSz - OFFSET_OF (EFI_SIGNATURE_DATA, SignatureData);

        S = EfAdd (EFII_SEC, L"  %s #%u", Dbs[J].Var, (UINT32)(En + 1));

        if (S == NULL) {
          break;
        }

        CertRows++;
        S->Active = TRUE;
        S->Size   = PayloadLen;
        StrCpyS (S->Value, ARRAY_SIZE (S->Value), EfSecTypeName (&SigType));

        EfGuidText (OwnerTxt, ARRAY_SIZE (OwnerTxt), (EFI_GUID *)Sd);

        if (CompareGuid (&SigType, &gEfiCertX509Guid)) {
          CHAR16  Cert[384];

          EfDerCertText (Payload, PayloadLen, Cert, ARRAY_SIZE (Cert));
          EfInfoF (S->Info, sizeof (S->Info), L"owner %s  %s", OwnerTxt, Cert);
        } else if (PayloadLen <= 64) {
          CHAR16  Hx[160];

          EfHexBytes (Payload, PayloadLen, Hx, ARRAY_SIZE (Hx));
          EfInfoF (
            S->Info, sizeof (S->Info),
            L"owner %s  %u byte payload: %s", OwnerTxt, (UINT32)PayloadLen, Hx
            );
        } else {
          EfInfoF (
            S->Info, sizeof (S->Info),
            L"owner %s  %u byte payload", OwnerTxt, (UINT32)PayloadLen
            );
        }
      }

      Off += ListSz;
      L    = (EFI_SIGNATURE_LIST *)((UINT8 *)Data + Off);
    }

    UnicodeSPrint (
      I->Value, ARRAY_SIZE (I->Value),
      L"%u signature(s)", (UINT32)Sigs
      );
    I->Num = (UINT32)Lists;

    I->Info[0] = 0;
    EfInfoF (I->Info, sizeof (I->Info), L"%s ", Dbs[J].What);
    EfInfoF (
      I->Info, sizeof (I->Info),
      L"Variable %u bytes, %u signature list(s), attrs 0x%08x. ",
      (UINT32)Size, (UINT32)Lists, Attr
      );

    if (Summary[0] != 0) {
      EfInfoF (I->Info, sizeof (I->Info), L"Types: %s", Summary);
    }

    FreePool (Data);
  }

  EfLog ("secure scan: %u rows\n", (UINT32)mTab[EFII_SEC].Count);
}

// ---------------------------------------------------------------------------
// SMBIOS page
// ---------------------------------------------------------------------------

STATIC
CONST CHAR16 *
EfSmbiosTypeName (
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

//
// Unformatted string area: string index 1..N live after the formatted area.
//
STATIC
BOOLEAN
EfSmbStr (
  IN  EFI_SMBIOS_TABLE_HEADER  *Rec,
  IN  UINTN                    Idx,
  OUT CHAR16                   *Out,
  IN  UINTN                    OutChars
  )
{
  CHAR8  *Str;
  CHAR8  *End;

  Out[0] = 0;
  Str    = (CHAR8 *)Rec + Rec->Length;
  End    = Str + 4096;            // runaway guard for malformed records

  while ((Idx > 1) && (Str < End) && (*Str != 0)) {
    while ((Str < End) && (*Str != 0)) {
      Str++;
    }

    Str++;
    Idx--;
  }

  if ((Idx != 1) || (Str >= End) || (*Str == 0)) {
    return FALSE;
  }

  EfA2W (Out, OutChars, Str, 96);
  return TRUE;
}

#define SMB_STR(Struct, Field)  \
  (EfSmbStr (Rec, ((CONST Struct *)(CONST VOID *)Rec)->Field, Sb, ARRAY_SIZE (Sb)))

//
// Key formatted fields of the common record types, then the raw strings.
//
STATIC
VOID
EfSmbAddRecord (
  IN EFI_SMBIOS_TABLE_HEADER  *Rec
  )
{
  EFII_ITEM  *I;
  CHAR16     Sb[96];

  I = EfAdd (EFII_SMBIOS, L"T%u %s", (UINT32)Rec->Type, EfSmbiosTypeName (Rec->Type));

  if (I == NULL) {
    return;
  }

  I->Num    = Rec->Type;
  I->Active = TRUE;
  I->Size   = Rec->Length;
  UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"handle 0x%04x", (UINT32)Rec->Handle);

  switch (Rec->Type) {
    case 0:
      if (Rec->Length >= 8) {
        CONST SMBIOS_TABLE_TYPE0  *T = (CONST VOID *)Rec;

        if (SMB_STR (SMBIOS_TABLE_TYPE0, Vendor)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Vendor: %s\n", Sb);
        }

        if (SMB_STR (SMBIOS_TABLE_TYPE0, BiosVersion)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Version: %s\n", Sb);
        }

        if (SMB_STR (SMBIOS_TABLE_TYPE0, BiosReleaseDate)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Release date: %s\n", Sb);
        }

        if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE0, BiosSize) + 1) {
          EfInfoF (
            I->Info, sizeof (I->Info),
            L"ROM size: %u KiB (encoded 0x%02x)\n",
            (UINT32)(T->BiosSize + 1) * 64u, (UINT32)T->BiosSize
            );
        }
      }

      break;

    case 1:
      if (Rec->Length >= 8) {
        CONST SMBIOS_TABLE_TYPE1  *T = (CONST VOID *)Rec;

        if (SMB_STR (SMBIOS_TABLE_TYPE1, Manufacturer)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Manufacturer: %s\n", Sb);
        }

        if (SMB_STR (SMBIOS_TABLE_TYPE1, ProductName)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Product name: %s\n", Sb);
        }

        if ((Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE1, Version) + 1) &&
            SMB_STR (SMBIOS_TABLE_TYPE1, Version))
        {
          EfInfoF (I->Info, sizeof (I->Info), L"Version: %s\n", Sb);
        }

        if ((Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE1, SerialNumber) + 1) &&
            SMB_STR (SMBIOS_TABLE_TYPE1, SerialNumber))
        {
          EfInfoF (I->Info, sizeof (I->Info), L"Serial number: %s\n", Sb);
        }

        if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE1, Uuid) + 16) {
          EFI_GUID  Uuid;

          CopyMem (&Uuid, &T->Uuid, sizeof (Uuid));
          EfInfoF (I->Info, sizeof (I->Info), L"UUID: ");

          {
            CHAR16  Gt[48];

            EfGuidText (Gt, ARRAY_SIZE (Gt), &Uuid);
            EfInfoF (I->Info, sizeof (I->Info), L"%s\n", Gt);
          }
        }
      }

      break;

    case 2:
      if (Rec->Length >= 8) {
        if (SMB_STR (SMBIOS_TABLE_TYPE2, Manufacturer)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Manufacturer: %s\n", Sb);
        }

        if (SMB_STR (SMBIOS_TABLE_TYPE2, ProductName)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Product: %s\n", Sb);
        }

        if ((Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE2, Version) + 1) &&
            SMB_STR (SMBIOS_TABLE_TYPE2, Version))
        {
          EfInfoF (I->Info, sizeof (I->Info), L"Version: %s\n", Sb);
        }

        if ((Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE2, SerialNumber) + 1) &&
            SMB_STR (SMBIOS_TABLE_TYPE2, SerialNumber))
        {
          EfInfoF (I->Info, sizeof (I->Info), L"Serial number: %s\n", Sb);
        }
      }

      break;

    case 3:
      if (Rec->Length >= 6) {
        if (SMB_STR (SMBIOS_TABLE_TYPE3, Manufacturer)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Manufacturer: %s\n", Sb);
        }

        if (SMB_STR (SMBIOS_TABLE_TYPE3, Version)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Version: %s\n", Sb);
        }

        if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE3, SerialNumber)) {
          if (SMB_STR (SMBIOS_TABLE_TYPE3, SerialNumber)) {
            EfInfoF (I->Info, sizeof (I->Info), L"Serial number: %s\n", Sb);
          }
        }
      }

      break;

    case 4:
      if (Rec->Length >= 16) {
        CONST SMBIOS_TABLE_TYPE4  *T = (CONST VOID *)Rec;

        if (SMB_STR (SMBIOS_TABLE_TYPE4, Socket)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Socket: %s\n", Sb);
        }

        if (SMB_STR (SMBIOS_TABLE_TYPE4, ProcessorVersion)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Processor: %s\n", Sb);
        }

        EfInfoF (
          I->Info, sizeof (I->Info),
          L"Speed: max %u MHz, current %u MHz\n",
          (UINT32)T->MaxSpeed, (UINT32)T->CurrentSpeed
          );

        if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE4, ThreadCount) + 1) {
          EfInfoF (
            I->Info, sizeof (I->Info),
            L"Cores: %u enabled, %u threads\n",
            (UINT32)T->EnabledCoreCount, (UINT32)T->ThreadCount
            );
        }
      }

      break;

    case 16:
      if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE16, NumberOfMemoryDevices) + 2) {
        CONST SMBIOS_TABLE_TYPE16  *T = (CONST VOID *)Rec;
        UINT64                     Cap;

        Cap = T->MaximumCapacity;

        if ((T->MaximumCapacity == 0x7FFFFFFF) &&
            (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE16, ExtendedMaximumCapacity) + 8))
        {
          Cap = T->ExtendedMaximumCapacity;
        }

        EfInfoF (
          I->Info, sizeof (I->Info),
          L"Max capacity: %Lu bytes\nDevices: %u\n",
          Cap, (UINT32)T->NumberOfMemoryDevices
          );
      }

      break;

    case 17:
      if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE17, DeviceLocator)) {
        CONST SMBIOS_TABLE_TYPE17  *T = (CONST VOID *)Rec;

        if (SMB_STR (SMBIOS_TABLE_TYPE17, DeviceLocator)) {
          EfInfoF (I->Info, sizeof (I->Info), L"Locator: %s\n", Sb);
        }

        if ((Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE17, Manufacturer)) &&
            SMB_STR (SMBIOS_TABLE_TYPE17, Manufacturer))
        {
          EfInfoF (I->Info, sizeof (I->Info), L"Manufacturer: %s\n", Sb);
        }

        if (T->Size == 0xFFFF) {
          EfInfoF (I->Info, sizeof (I->Info), L"Size: unknown\n");
        } else if ((T->Size & 0x8000) != 0) {
          //
          // Bit 15 set: the low 15 bits carry the size in kilobytes.
          //
          EfInfoF (
            I->Info, sizeof (I->Info), L"Size: %u KiB\n",
            (UINT32)(T->Size & 0x7FFF)
            );
        } else {
          EfInfoF (
            I->Info, sizeof (I->Info), L"Size: %u MiB\n",
            (UINT32)T->Size
            );
        }

        if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE17, Speed) + sizeof (UINT16)) {
          EfInfoF (
            I->Info, sizeof (I->Info),
            L"Speed: %u MT/s, width %u/%u bits\n",
            (UINT32)T->Speed, (UINT32)T->DataWidth, (UINT32)T->TotalWidth
            );
        }
      }

      break;

    case 19:
      if (Rec->Length >= OFFSET_OF (SMBIOS_TABLE_TYPE19, EndingAddress) + sizeof (UINT32)) {
        CONST SMBIOS_TABLE_TYPE19  *T = (CONST VOID *)Rec;

        EfInfoF (
          I->Info, sizeof (I->Info),
          L"Range: 0x%08lx - 0x%08lx (%Lu MiB)\n",
          (UINT64)T->StartingAddress,
          (UINT64)T->EndingAddress,
          (((UINT64)T->EndingAddress - (UINT64)T->StartingAddress + 1) / (1024u * 1024u))
          );
      }

      break;

    default:
      break;
  }

  //
  // Raw string area (index 1..N).
  //
  {
    UINTN  Si;

    Si = 1;

    while ((Si <= 24) && EfSmbStr (Rec, Si, Sb, ARRAY_SIZE (Sb))) {
      if ((StrLen (I->Info) + StrLen (Sb) + 8) < (sizeof (I->Info) / sizeof (CHAR16))) {
        EfInfoF (I->Info, sizeof (I->Info), L"  s%u: %s\n", (UINT32)Si, Sb);
      }

      Si++;
    }
  }
}

STATIC
VOID
EfScanSmbios (
  VOID
  )
{
  EFI_STATUS               Status;
  EFI_SMBIOS_PROTOCOL      *Smbios;
  EFI_SMBIOS_HANDLE        SmbHandle;
  EFI_SMBIOS_TABLE_HEADER  *Rec;
  EFI_HANDLE               Producer;
  EFII_ITEM                *Head;
  UINTN                    Count;
  UINTN                    I;
  CONST CHAR16             *Source;

  mTab[EFII_SMBIOS].Count = 0;
  Count                   = 0;
  Source                  = L"EFI_SMBIOS_PROTOCOL";
  Smbios                  = NULL;

  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&Smbios);

  Head = EfAdd (EFII_SMBIOS, L"SMBIOS records");

  if (Head != NULL) {
    StrCpyS (Head->Value, ARRAY_SIZE (Head->Value), L"scanning ...");
    StrCpyS (
      Head->Info, sizeof (Head->Info),
      L"SMBIOS (DMI) records describe the board, BIOS, CPU and memory. This "
      L"viewer reads them through the SMBIOS protocol, falling back to the "
      L"configuration table entry point."
      );
  }

  if (!EFI_ERROR (Status) && (Smbios != NULL)) {
    SmbHandle = SMBIOS_HANDLE_PI_RESERVED;

    while (mTab[EFII_SMBIOS].Count < (EFII_SMBIOS_MAX - 1)) {
      Status = Smbios->GetNext (Smbios, &SmbHandle, NULL, &Rec, &Producer);

      if (EFI_ERROR (Status) || (Rec == NULL)) {
        break;
      }

      EfSmbAddRecord (Rec);
      Count++;
    }

    if (Head != NULL) {
      UnicodeSPrint (
        Head->Value, ARRAY_SIZE (Head->Value),
        L"%u record(s) v%u.%u",
        (UINT32)Count, (UINT32)Smbios->MajorVersion, (UINT32)Smbios->MinorVersion
        );
      Head->Active = Count > 0;
    }
  } else {
    //
    // Config table fallback: locate the SMBIOS(3) entry point and walk the
    // raw record area.
    //
    BOOLEAN  Found;

    Found = FALSE;

    for (I = 0; I < gST->NumberOfTableEntries; I++) {
      CONST EFI_CONFIGURATION_TABLE  *Ct = &gST->ConfigurationTable[I];
      UINT8                          Hdr[32];
      UINT8                          *Tables;
      UINTN                          TablesLen;

      Tables     = NULL;
      TablesLen  = 0;

      if (CompareGuid (&Ct->VendorGuid, &gEfiSmbios3TableGuid)) {
        if (Ct->VendorTable == NULL) {
          continue;
        }

        CopyMem (Hdr, Ct->VendorTable, sizeof (Hdr));

        if (CompareMem (Hdr, "_SM3_", 5) != 0) {
          continue;
        }

        CopyMem (&Tables, Hdr + 16, sizeof (UINT64));
        CopyMem (&TablesLen, Hdr + 24, sizeof (UINT32));
        Source = L"SMBIOS3 config table entry point";
        Found  = TRUE;
      } else if (CompareGuid (&Ct->VendorGuid, &gEfiSmbiosTableGuid)) {
        UINT32  Addr32;

        if (Ct->VendorTable == NULL) {
          continue;
        }

        CopyMem (Hdr, Ct->VendorTable, sizeof (Hdr));

        if (CompareMem (Hdr, "_SM_", 4) != 0) {
          continue;
        }

        Addr32 = 0;
        CopyMem (&Addr32, Hdr + 0x18, sizeof (UINT32));
        Tables = (UINT8 *)(UINTN)Addr32;
        CopyMem (&TablesLen, Hdr + 0x1C, sizeof (UINT32));
        Source = L"SMBIOS config table entry point";
        Found  = TRUE;
      } else {
        continue;
      }

      if ((Tables == NULL) || (TablesLen == 0) || (TablesLen > (16u * 1024u * 1024u))) {
        continue;
      }

      {
        UINT8  *Area      = Tables;
        UINT8  *AreaEnd   = Tables + TablesLen;

        while ((Area + sizeof (EFI_SMBIOS_TABLE_HEADER)) <= AreaEnd) {
          EFI_SMBIOS_TABLE_HEADER  *R;
          UINT8                    *Q;

          R = (EFI_SMBIOS_TABLE_HEADER *)Area;

          if ((R->Length < sizeof (EFI_SMBIOS_TABLE_HEADER)) ||
              ((Area + R->Length) > AreaEnd))
          {
            break;
          }

          EfSmbAddRecord (R);
          Count++;

          //
          // Skip the string area: terminated by a double NUL.
          //
          Q = Area + R->Length;

          while ((Q + 1) < AreaEnd) {
            if ((Q[0] == 0) && (Q[1] == 0)) {
              break;
            }

            Q++;
          }

          if ((Q + 2) > AreaEnd) {
            break;
          }

          Area = Q + 2;

          if (mTab[EFII_SMBIOS].Count >= (EFII_SMBIOS_MAX - 1)) {
            break;
          }
        }
      }

      break;
    }

    if (Head != NULL) {
      if (Found) {
        UnicodeSPrint (
          Head->Value, ARRAY_SIZE (Head->Value),
          L"%u record(s)", (UINT32)Count
          );
      } else {
        StrCpyS (Head->Value, ARRAY_SIZE (Head->Value), L"not available");
      }

      Head->Active = Count > 0;
    }
  }

  if ((Head != NULL) && (Count == 0)) {
    StrCatS (
      Head->Info, sizeof (Head->Info),
      L" This platform exposes no SMBIOS records."
      );
  }

  EfLog ("smbios scan: %u records via %a\n", (UINT32)Count, "protocol/table");
  (void)Source;
}

// ---------------------------------------------------------------------------
// DeviceTree page: FDT (flattened device tree) or configuration-table list
// ---------------------------------------------------------------------------

#define FDT_MAGIC        0xd00dfeedu
#define FDT_BEGIN_NODE   1u
#define FDT_END_NODE     2u
#define FDT_PROP         3u
#define FDT_END          9u

#define FDT_HDR_SIZE     40

STATIC
UINT32
EfFdt32 (
  IN CONST UINT8  *P
  )
{
  return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) | ((UINT32)P[2] << 8) | P[3];
}

//
// Printable-ASCII payload (allowing a trailing NUL pad) is shown as text,
// everything else as bytes / big-endian integers.
//
STATIC
BOOLEAN
EfIsPrintable (
  IN CONST UINT8  *D,
  IN UINTN        Len
  )
{
  UINTN  I;

  if (Len == 0) {
    return FALSE;
  }

  for (I = 0; I < Len; I++) {
    UINT8  C;

    C = D[I];

    if (C == 0) {
      //
      // Only trailing NUL padding is tolerated.
      //
      while (I < Len) {
        if (D[I] != 0) {
          return FALSE;
        }

        I++;
      }

      break;
    }

    if ((C < 0x20) && (C != '\t') && (C != '\n') && (C != '\r')) {
      return FALSE;
    }
  }

  return TRUE;
}

STATIC
VOID
EfFdtValueText (
  IN CONST UINT8  *D,
  IN UINTN        Len,
  OUT CHAR16      *Out,
  IN UINTN        OutChars
  )
{
  CHAR16  Hx[72];

  if (Len == 0) {
    StrCpyS (Out, OutChars, L"(empty)");
    return;
  }

  if (EfIsPrintable (D, Len)) {
    UINTN  I;

    I = 0;

    while ((I < Len) && (D[I] != 0) && ((I + 1) < OutChars)) {
      Out[I] = (CHAR16)(UINT8)D[I];
      I++;
    }

    Out[I] = 0;
    return;
  }

  if (Len == 4) {
    UnicodeSPrint (Out, OutChars, L"%u (0x%08x)", EfFdt32 (D), EfFdt32 (D));
    return;
  }

  if (Len == 8) {
    UINT64  V;

    V = ((UINT64)EfFdt32 (D) << 32) | EfFdt32 (D + 4);
    UnicodeSPrint (Out, OutChars, L"%Lu (0x%016lx)", V, V);
    return;
  }

  EfHexBytes (D, MIN (Len, (UINTN)24), Hx, ARRAY_SIZE (Hx));

  if (Len > 24) {
    UnicodeSPrint (Out, OutChars, L"%u bytes: %s ...", (UINT32)Len, Hx);
  } else {
    UnicodeSPrint (Out, OutChars, L"%u bytes: %s", (UINT32)Len, Hx);
  }
}

STATIC
VOID
EfScanDeviceTree (
  VOID
  )
{
  UINTN          I;
  UINT8          *Fdt;
  UINT32         TotalSize;
  UINT32         OffStruct;
  UINT32         OffStrings;
  UINT32         NumStruct;
  UINT32         Version;
  CONST UINT8    *P;
  CONST UINT8    *End;
  CONST UINT8    *Strs;
  CONST UINT8    *StrsEnd;
  UINTN          Depth;
  CHAR16         Path[8][80];
  CONST CHAR16   *Cur;
  EFII_ITEM      *Head;
  UINTN          NodeRows;

  mTab[EFII_DT].Count = 0;
  Fdt                 = NULL;

  for (I = 0; I < gST->NumberOfTableEntries; I++) {
    if (CompareGuid (&gST->ConfigurationTable[I].VendorGuid, &gFdtTableGuid)) {
      Fdt = (UINT8 *)gST->ConfigurationTable[I].VendorTable;
      break;
    }
  }

  if ((Fdt != NULL) && ((UINTN)Fdt >= 4096u)) {
    TotalSize  = EfFdt32 (Fdt + 4);
    OffStruct  = EfFdt32 (Fdt + 8);
    OffStrings = EfFdt32 (Fdt + 12);
    NumStruct  = EfFdt32 (Fdt + 16);

    if ((EfFdt32 (Fdt) == FDT_MAGIC) &&
        (TotalSize >= FDT_HDR_SIZE) && (TotalSize <= (32u * 1024u * 1024u)) &&
        (OffStruct >= FDT_HDR_SIZE) && (OffStruct < TotalSize) &&
        (OffStrings >= FDT_HDR_SIZE) && (OffStrings < TotalSize))
    {
      Version = EfFdt32 (Fdt + 28);

      if ((Version == 0) || (Version > 99)) {
        Version = 17;
      }

      Head = EfAdd (EFII_DT, L"Flattened Device Tree");

      if (Head != NULL) {
        UnicodeSPrint (
          Head->Value, ARRAY_SIZE (Head->Value),
          L"v%u, %u nodes", Version, NumStruct
          );
        UnicodeSPrint (
          Head->Info, sizeof (Head->Info),
          L"The firmware publishes a flattened device tree: an FDT blob "
          L"(magic d00dfeed) in the EFI configuration table. Select any node "
          L"or property row to read it. Blob %u bytes, structure block at "
          L"offset %u, strings at offset %u.",
          TotalSize, OffStruct, OffStrings
          );
        Head->Active = TRUE;
      }

      P       = Fdt + OffStruct;
      End     = Fdt + TotalSize;
      Strs    = Fdt + OffStrings;
      StrsEnd = Fdt + TotalSize;
      Depth   = 0;
      NodeRows = 0;
      ZeroMem (Path, sizeof (Path));
      Cur = L"/";

      while ((P + 4) <= End) {
        UINT32  Token;

        Token = EfFdt32 (P);
        P    += 4;

        if (Token == FDT_END) {
          break;
        }

        if (Token == FDT_BEGIN_NODE) {
          UINTN      NameLen;
          CHAR16     Nm[96];
          CHAR16     Full[320];
          EFII_ITEM  *R;

          NameLen = 0;

          while ((P + NameLen < End) && (P[NameLen] != 0)) {
            NameLen++;
          }

          EfA2W (Nm, ARRAY_SIZE (Nm), (CONST CHAR8 *)P, MIN (NameLen, (UINTN)90));
          P += (NameLen + 1 + 3) & ~(UINTN)3;

          if (Nm[0] == 0) {
            //
            // Root node has an empty name.
            //
            StrCpyS (Nm, ARRAY_SIZE (Nm), L"/");
            StrCpyS (Full, ARRAY_SIZE (Full), L"/");
          } else if ((Cur[0] == L'/') && (Cur[1] == 0)) {
            UnicodeSPrint (Full, ARRAY_SIZE (Full), L"/%s", Nm);
          } else {
            UnicodeSPrint (Full, ARRAY_SIZE (Full), L"%s/%s", Cur, Nm);
          }

          R = EfAdd (EFII_DT, L"%*s%s", (INT32)(Depth * 2), L"", Nm);

          if (R != NULL) {
            R->Active = TRUE;
            StrCpyS (R->Value, ARRAY_SIZE (R->Value), L"node");
            UnicodeSPrint (
              R->Info, sizeof (R->Info),
              L"Device tree node '%s' at depth %u. Its child nodes and "
              L"properties are listed below it in declaration order.",
              Full, (UINT32)Depth
              );
          }

          NodeRows++;

          if (Depth < ARRAY_SIZE (Path)) {
            StrnCpyS (Path[Depth], ARRAY_SIZE (Path[Depth]), Full, ARRAY_SIZE (Path[Depth]) - 1);
          }

          if (Depth + 1 < ARRAY_SIZE (Path)) {
            Depth++;
            Cur = Path[Depth - 1];
          }

          continue;
        }

        if (Token == FDT_END_NODE) {
          if (Depth > 0) {
            Depth--;
            Cur = (Depth > 0) ? Path[Depth - 1] : L"/";
          }

          continue;
        }

        if (Token == FDT_PROP) {
          UINT32       PropSize;
          UINT32       NameOff;
          UINTN        NameLen;
          CHAR16       Nm[96];
          CHAR16       ValTxt[192];
          EFII_ITEM    *R;

          if ((P + 8) > End) {
            break;
          }

          PropSize = EfFdt32 (P);
          NameOff  = EfFdt32 (P + 4);
          P       += 8;

          if ((P + PropSize) > End) {
            break;
          }

          Nm[0] = 0;

          if ((Strs + NameOff) < StrsEnd) {
            CONST UINT8  *S;

            S       = Strs + NameOff;
            NameLen = 0;

            while ((S + NameLen < StrsEnd) && (S[NameLen] != 0)) {
              NameLen++;
            }

            EfA2W (Nm, ARRAY_SIZE (Nm), (CONST CHAR8 *)S, MIN (NameLen, (UINTN)90));
          }

          if (Nm[0] == 0) {
            StrCpyS (Nm, ARRAY_SIZE (Nm), L"(unnamed property)");
          }

          EfFdtValueText (P, PropSize, ValTxt, ARRAY_SIZE (ValTxt));
          P += (PropSize + 3) & ~(UINTN)3;

          R = EfAdd (EFII_DT, L"%*s%s", (INT32)(Depth * 2 + 2), L"", Nm);

          if (R != NULL) {
            R->Size = PropSize;
            StrnCpyS (R->Value, ARRAY_SIZE (R->Value), ValTxt, ARRAY_SIZE (R->Value) - 1);
            UnicodeSPrint (
              R->Info, sizeof (R->Info),
              L"Property '%s' of node '%s': %u bytes. Value: %s",
              Nm, Cur, (UINT32)PropSize, ValTxt
              );
          }

          continue;
        }

        break;        // unknown token: stop the walk
      }

      EfLog (
        "devicetree scan: %u node(s), %u rows total\n",
        (UINT32)NodeRows, (UINT32)mTab[EFII_DT].Count
        );
      return;
    }
  }

  //
  // No device tree published: be honest and list the configuration tables.
  //
  Head = EfAdd (EFII_DT, L"DeviceTree");

  if (Head != NULL) {
    StrCpyS (Head->Value, ARRAY_SIZE (Head->Value), L"not published");
    StrCpyS (
      Head->Info, sizeof (Head->Info),
      L"This firmware does not publish a flattened device tree (no FDT "
      L"configuration table entry). Device trees are used by ARM platforms "
      L"and by x86 firmware booting device-tree-mode operating systems. "
      L"Below are the EFI configuration table entries the firmware does "
      L"expose, each with its GUID and address."
      );
  }

  EfLog ("devicetree absent: listing %u config tables\n", (UINT32)gST->NumberOfTableEntries);

  for (I = 0; I < gST->NumberOfTableEntries; I++) {
    CONST EFI_CONFIGURATION_TABLE  *Ct;
    EFII_ITEM                      *R;
    CHAR16                         Gt[48];
    CONST CHAR16                   *Friendly;

    Ct = &gST->ConfigurationTable[I];

    Friendly = NULL;

    if (CompareGuid (&Ct->VendorGuid, &gEfiAcpi20TableGuid)) {
      Friendly = L"ACPI 2.0 RSDP";
    } else if (CompareGuid (&Ct->VendorGuid, &gEfiAcpi10TableGuid)) {
      Friendly = L"ACPI 1.0 RSDP";
    } else if (CompareGuid (&Ct->VendorGuid, &gEfiSmbios3TableGuid)) {
      Friendly = L"SMBIOS3 entry point";
    } else if (CompareGuid (&Ct->VendorGuid, &gEfiSmbiosTableGuid)) {
      Friendly = L"SMBIOS entry point";
    } else if (CompareGuid (&Ct->VendorGuid, &gEfiDxeServicesTableGuid)) {
      Friendly = L"DXE services table";
    } else if (CompareGuid (&Ct->VendorGuid, &gFdtTableGuid)) {
      Friendly = L"Flattened device tree";
    }

    EfGuidText (Gt, ARRAY_SIZE (Gt), &Ct->VendorGuid);

    R = EfAdd (EFII_DT, L"  [%02u] %s", (UINT32)I, Friendly != NULL ? Friendly : Gt);

    if (R == NULL) {
      break;
    }

    UnicodeSPrint (R->Value, ARRAY_SIZE (R->Value), L"%p", Ct->VendorTable);

    if (Friendly != NULL) {
      UnicodeSPrint (
        R->Info, sizeof (R->Info),
        L"Configuration table entry %u: known table '%s', GUID %s, address %p.",
        (UINT32)I, Friendly, Gt, Ct->VendorTable
        );
    } else {
      UnicodeSPrint (
        R->Info, sizeof (R->Info),
        L"Configuration table entry %u: GUID %s at address %p.",
        (UINT32)I, Gt, Ct->VendorTable
        );
    }
  }
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC UINTN  mChipPad = 22;

STATIC
VOID
EfChipLayout (
  IN UINTN  ClientW
  )
{
  UINTN  I;
  UINTN  Text;

  for (I = 0, Text = 0; I < EFII_TAB_COUNT; I++) {
    Text += UiTextWidth (&gFontUiSm, mTab[I].Label);
  }

  if ((10 + Text + EFII_TAB_COUNT * 22) <= ClientW) {
    mChipPad = 22;
  } else {
    mChipPad = (ClientW > (20 + Text)) ? MAX ((UINTN)10, ((ClientW - 20 - Text) / EFII_TAB_COUNT)) : 10;
  }
}

STATIC
VOID
EfChipRect (
  IN  UINTN     Index,
  OUT UI_RECTI  *R
  )
{
  INT32  X;
  UINTN  I;

  X = 10;

  for (I = 0; I < Index; I++) {
    X += (INT32)(UiTextWidth (&gFontUiSm, mTab[I].Label) + mChipPad);
  }

  R->X = X;
  R->Y = 7;
  R->W = (INT32)(UiTextWidth (&gFontUiSm, mTab[Index].Label) + mChipPad);
  R->H = EFII_CHIP_H - 14;
}

STATIC
INTN
EfChipHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  UI_RECTI  R;
  UINTN     I;

  for (I = 0; I < EFII_TAB_COUNT; I++) {
    EfChipRect (I, &R);

    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return (INTN)I;
    }
  }

  return -1;
}

//
// Export button, drawn at the right end of the chip strip on the ACPI page
// only.  Mouse events carry no window size, so the width cached by EfPaint
// (mWinW) is used for hit-testing.
//
STATIC
VOID
EfBtnRect (
  IN  INT32     WinW,
  OUT UI_RECTI  *R
  )
{
  R->X = WinW - 12 - EFII_BTN_W;
  R->Y = (EFII_CHIP_H - EFII_BTN_H) / 2;
  R->W = EFII_BTN_W;
  R->H = EFII_BTN_H;
}

STATIC
INTN
EfBtnHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  UI_RECTI  R;

  if ((mCur != EFII_ACPI) || (mWinW == 0)) {
    return -1;
  }

  EfBtnRect ((INT32)mWinW, &R);

  return UiPtInRect (X, Y, R.X, R.Y, R.W, R.H) ? 0 : -1;
}

//
// Word-wrapped text with explicit '\n' line breaks. Lines before SkipLines
// are counted but not drawn (detail scrolling). Returns the y below the last
// drawn line; *TotalLines receives the total line count when the text was
// fully walked, or -1 when drawing stopped at the panel bottom first.
//
// CountOnly walks the text without touching the framebuffer, which is how the
// caller learns the line count before deciding how far the panel may scroll.
//
STATIC
INT32
EfWrapDraw (
  IN OUT UINT32        *Px,
  IN     UINT32        BufW,
  IN     UINT32        BufH,
  IN     INT32         X,
  IN     INT32         Y,
  IN     INT32         MaxW,
  IN     INT32         LineH,
  IN     CONST CHAR16  *Text,
  IN     CONST UI_FONT *Font,
  IN     UINT32        Color,
  IN     INTN          SkipLines,
  OUT    INTN          *TotalLines  OPTIONAL,
  IN     BOOLEAN       CountOnly
  )
{
  CHAR16  Line[200];
  CHAR16  Word[200];
  UINTN   LLen;
  UINTN   I;
  INT32   Yc;
  INTN    LineNo;
  BOOLEAN Complete;
  BOOLEAN Draw;

  LLen    = 0;
  Line[0] = 0;
  I       = 0;
  Yc      = Y;
  LineNo  = 0;
  Complete = TRUE;
  Draw     = !CountOnly;

  while ((Text[I] != 0) && (CountOnly || (Yc + LineH < (INT32)BufH - EFII_STATUS_H - 4))) {
    UINTN   J;
    UINTN   Wl;
    UINT32  Ww;
    UINT32  Cw;

    while (Text[I] == L' ') {
      I++;
    }

    if (Text[I] == L'\n') {
      //
      // Forced break.
      //
      if (LLen > 0) {
        if ((INTN)LineNo >= SkipLines) {
          if (Draw) {
            UiTextOutClipped (Px, BufW, BufH, X, Yc, MaxW, Line, Font, Color, FALSE, LineH);
          }

          Yc += LineH;
        }

        LineNo++;
        LLen     = 0;
        Line[0]  = 0;
      } else {
        if ((INTN)LineNo >= SkipLines) {
          Yc += LineH;
        }

        LineNo++;
      }

      I++;
      continue;
    }

    J  = I;
    Wl = 0;

    while ((Text[J] != 0) && (Text[J] != L' ') && (Text[J] != L'\n') && (Wl < ARRAY_SIZE (Word) - 1)) {
      Word[Wl++] = Text[J++];
    }

    Word[Wl] = 0;

    if (Wl == 0) {
      break;
    }

    Ww = UiTextWidth (Font, Word);
    Cw = (LLen > 0) ? UiTextWidth (Font, Line) : 0;

    if ((LLen > 0) && ((INT32)(Cw + Ww) > MaxW)) {
      if ((INTN)LineNo >= SkipLines) {
        if (Draw) {
          UiTextOutClipped (Px, BufW, BufH, X, Yc, MaxW, Line, Font, Color, FALSE, LineH);
        }

        Yc += LineH;
      }

      LineNo++;
      LLen    = 0;
      Line[0] = 0;
    }

    if (LLen > 0) {
      Line[LLen++] = L' ';
    }

    CopyMem (Line + LLen, Word, Wl * sizeof (CHAR16));
    LLen       += Wl;
    Line[LLen]  = 0;
    I           = J;
  }

  if (Text[I] != 0) {
    Complete = FALSE;
  }

  if ((LLen > 0) && (CountOnly || (Yc + LineH < (INT32)BufH - EFII_STATUS_H - 4))) {
    if ((INTN)LineNo >= SkipLines) {
      if (Draw) {
        UiTextOutClipped (Px, BufW, BufH, X, Yc, MaxW, Line, Font, Color, FALSE, LineH);
      }

      Yc += LineH;
    }

    LineNo++;
  }

  if (TotalLines != NULL) {
    *TotalLines = Complete ? LineNo : -1;
  }

  return Yc;
}

STATIC
VOID
EfClamp (
  IN UINT32  WinH
  )
{
  UINTN  Count;
  UINTN  Rows;

  Count = mVisCount;

  if (Count == 0) {
    mSel = 0;
  } else if (mSel >= Count) {
    mSel = Count - 1;
  }

  if (mSel != mSelLast) {
    mSelLast = mSel;
    mScroll  = 0;
  }

  Rows = (WinH > (EFII_CHIP_H + EFII_STATUS_H))
         ? ((WinH - EFII_CHIP_H - EFII_STATUS_H) / EFII_ROW_H)
         : 0;

  if (Rows > 0) {
    if (mSel < mTop) {
      mTop = mSel;
    }

    if (mSel >= mTop + Rows) {
      mTop = mSel - Rows + 1;
    }

    if (mTop > Count) {
      mTop = 0;
    }
  } else {
    mTop = 0;
  }

  if (mScroll < 0) {
    mScroll = 0;
  }
}

STATIC
VOID
EfPaint (
  VOID
  )
{
  EFI_STATUS      Status;
  UINT32          *Px;
  UINT32          W;
  UINT32          H;
  CONST UI_THEME  *T;
  UI_RECTI        R;
  UINTN           I;
  INT32           y;
  INT32           ListH;
  INT32           Lw;
  UINTN           Count;
  EFII_ITEM       *Sel;
  EFII_TAB        *Tab;
  CHAR16          Buf[200];
  INT32           Dx;
  INT32           Dw;
  INT32           Tw;
  CONST CHAR16    *Title;
  INTN            Total;
  INTN            Vis;
  INTN            MaxScroll;

  Px     = NULL;
  Status = UiGetBuffer (mWin, &Px, &W, &H);

  if (EFI_ERROR (Status) || (Px == NULL)) {
    return;
  }

  T = UiThemeRef ();
  EfClamp (H);
  mWinW = W;

  Tab   = &mTab[mCur];
  Count = mVisCount;
  Sel   = NULL;

  if ((Count > 0) && (mSel < Count)) {
    Sel = &Tab->Item[mVis[mSel]];
  }

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  //
  // Page chips.
  //
  EfChipLayout (W);

  for (I = 0; I < EFII_TAB_COUNT; I++) {
    EfChipRect (I, &R);

    UiFillRound (
      Px, W, H, R.X, R.Y, R.W, R.H, 12,
      (I == mCur) ? T->Accent : ((I == mHoverChip) ? T->ControlBgHover : T->ControlBg),
      255
      );
    UiTextOutClipped (
      Px, W, H, R.X + (INT32)(mChipPad / 2), R.Y,
      R.W - (INT32)mChipPad, mTab[I].Label, &gFontUiSm,
      (I == mCur) ? T->AccentText : T->TextPrimary, FALSE, R.H
      );
  }

  UiFillRect (Px, W, H, 0, EFII_CHIP_H - 1, (INT32)W, 1, T->Divider);

  //
  // Export button at the right end of the chip strip (ACPI page only).
  //
  if (mCur == EFII_ACPI) {
    EfBtnRect ((INT32)W, &R);

    UiFillRound (
      Px, W, H, R.X, R.Y, R.W, R.H, 12,
      (mHoverBtn == 0) ? T->Accent : T->ControlBg,
      255
      );

    Tw = (INT32)UiTextWidth (&gFontUiSm, L"Export");
    UiTextOutClipped (
      Px, W, H, R.X + ((R.W - Tw) / 2), R.Y, Tw + 4, L"Export", &gFontUiSm,
      (mHoverBtn == 0) ? T->AccentText : T->TextPrimary, TRUE, R.H
      );
  }

  //
  // Search field at the right of the chip strip: always visible so the live
  // filter is discoverable. Any printable key appends to it, Esc clears. The
  // Variables page also searches the vendor GUID. Shifted left on the ACPI
  // page to stay clear of the Export button.
  //
  {
    INT32        Fx;
    const CHAR16 *Txt;
    UINT32       C;

    Fx = (INT32)W - EFII_FIELD_W - 12 -
         ((mCur == EFII_ACPI) ? (EFII_BTN_W + 10) : 0);

    UiFillRound (Px, W, H, Fx, 6, EFII_FIELD_W, 26, 13, T->ControlBg, 255);

    if (mFilter[0] != 0) {
      UnicodeSPrint (Buf, sizeof (Buf), L"%s", mFilter);
      Txt = Buf;
      C   = T->Accent;
    } else {
      Txt = (mCur == EFII_VARS) ? L"Type to search (name or GUID)" : L"Type to search";
      C   = T->TextDisabled;
    }

    UiTextOutClipped (
      Px, W, H, Fx + 12, 6, EFII_FIELD_W - 24, Txt,
      &gFontUiSm, C, FALSE, 26
      );
  }

  ListH = (INT32)H - EFII_CHIP_H - EFII_STATUS_H;
  Lw    = EfListW ();

  //
  // Item list.
  //
  for (I = mTop; I < Count; I++) {
    EFII_ITEM       *It;
    CONST CHAR16    *Nm;
    CONST CHAR16    *Vl;

    It = &Tab->Item[mVis[I]];
    Nm = It->Name;
    Vl = It->Value;

    y = EFII_CHIP_H + (INT32)((I - mTop) * EFII_ROW_H);

    if (y + EFII_ROW_H > EFII_CHIP_H + ListH) {
      break;
    }

    if (I == mSel) {
      UiFillRect (Px, W, H, 2, y, Lw - 4, EFII_ROW_H, T->Accent);
    } else if ((I & 1) != 0) {
      UiFillRect (Px, W, H, 2, y, Lw - 4, EFII_ROW_H, T->WindowBgAlt);
    }

    UiTextOutClipped (
      Px, W, H, 12, y + 6, Lw - 130, Nm, &gFontUiSm,
      (I == mSel) ? T->AccentText : T->TextPrimary, FALSE, EFII_ROW_H - 12
      );

    if ((Vl[0] != 0) && (Lw - 20 - (INT32)UiTextWidth (&gFontUiSm, Vl) > (Lw / 2) + 30)) {
      UiTextOutClipped (
        Px, W, H, Lw - 12 - (INT32)UiTextWidth (&gFontUiSm, Vl), y + 6,
        Lw / 2 - 10, Vl, &gFontUiSm,
        (I == mSel) ? T->AccentText : T->TextSecondary, FALSE, EFII_ROW_H - 12
        );
    }
  }

  if (Count == 0) {
    UiTextOutClipped (
      Px, W, H, 12, EFII_CHIP_H + 12, Lw - 24,
      L"(no data)", &gFontUiSm, T->TextDisabled, FALSE, 20
      );
  }

  UiFillRect (Px, W, H, Lw, EFII_CHIP_H, 1, ListH, T->Divider);

  //
  // Overlay scrollbar for the item list - the same shared helper every app
  // uses, placed at the list's right edge. It reflects the scroll that
  // follows the selection (mTop); hidden when the list fits.
  //
  UiScrollBar (
    Px, W, H,
    Lw - 9,
    EFII_CHIP_H,
    ListH,
    (UINT32)mTop, (UINT32)Count, (UINT32)(ListH / EFII_ROW_H)
    );

  //
  // Detail panel: title, value, wrapped info with line scrolling.
  //
  Dx = Lw + 20;
  Dw = (INT32)W - Dx - 20;
  y  = EFII_CHIP_H + 12;

  if (Sel == NULL) {
    UiTextOutClipped (
      Px, W, H, Dx, y, Dw, mTab[mCur].Label, &gFontUiMd,
      T->TextPrimary, FALSE, 24
      );
    y += 30;
    UiTextOutClipped (
      Px, W, H, Dx, y, Dw, L"Select a row to read its details.",
      &gFontUiSm, T->TextSecondary, FALSE, 22
      );
    goto Status;
  }

  Title = Sel->Name;

  while ((Title[0] == L' ') && (Title[1] != 0)) {
    Title++;
  }

  UiTextOutClipped (Px, W, H, Dx, y, Dw, Title, &gFontUiMd, T->TextPrimary, FALSE, 24);
  y += 30;

  if (Sel->Value[0] != 0) {
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Sel->Value, &gFontUiSm, T->Accent, FALSE, 22);
    y += 26;
  }

  if (Sel->Info[0] != 0) {
    //
    // Count the wrapped lines first, then clamp: scrolling must stop at the
    // last page instead of blanking the panel.
    //
    Total = 0;
    EfWrapDraw (
      Px, W, H, Dx, y, Dw, EFII_INFO_LH, Sel->Info, &gFontUiSm,
      T->TextSecondary, 0, &Total, TRUE
      );

    Vis = ((INT32)H - EFII_STATUS_H - 4 - y) / EFII_INFO_LH;

    if (Vis < 1) {
      Vis = 1;
    }

    MaxScroll = Total - Vis;

    if (MaxScroll < 0) {
      MaxScroll = 0;
    }

    if (mScroll > MaxScroll) {
      mScroll = MaxScroll;
    }

    y = EfWrapDraw (
          Px, W, H, Dx, y, Dw, EFII_INFO_LH, Sel->Info, &gFontUiSm,
          T->TextSecondary, mScroll, NULL, FALSE
          );
    y += 12;

    //
    // Scrollbar: only drawn when there is text hidden above or below.
    //
    UiScrollBar (
      Px, W, H,
      (INT32)W - 9,
      (INT32)EFII_CHIP_H + 12,
      (INT32)H - EFII_STATUS_H - 10 - ((INT32)EFII_CHIP_H + 12),
      (UINT32)mScroll, (UINT32)Total, (UINT32)Vis
      );
  }

Status:
  //
  // Status bar.
  //
  if (mCur == EFII_ACPI) {
    UnicodeSPrint (
      Buf, sizeof (Buf), L"%s %u/%u - %u items - F6 Export - F10 Exit",
      mTab[mCur].Label, (UINT32)(mCur + 1),
      (UINT32)EFII_TAB_COUNT, (UINT32)Count
      );
  } else {
    UnicodeSPrint (
      Buf, sizeof (Buf), L"%s %u/%u - %u items - F5 Refresh - F10 Exit",
      mTab[mCur].Label, (UINT32)(mCur + 1),
      (UINT32)EFII_TAB_COUNT, (UINT32)Count
      );
  }

  UiStatusBar (Px, W, H, T, mStatus, Buf);
}

// ---------------------------------------------------------------------------
// Input handling
// ---------------------------------------------------------------------------

STATIC
VOID
EfGotoTab (
  IN UINTN  Tab
  )
{
  if (Tab >= EFII_TAB_COUNT) {
    return;
  }

  mCur    = Tab;
  mSel    = 0;
  mTop    = 0;
  mScroll = 0;
  EfRebuildVis ();
  EfSayF (L"%s page%s%s", mTab[Tab].Label,
          (mFilter[0] != 0) ? L" - filter " : L"",
          (mFilter[0] != 0) ? mFilter : L"");
}

STATIC
VOID
EfScanAll (
  VOID
  )
{
  EfScanBoot ();
  EfScanVars ();
  EfScanProtocols ();
  EfScanDrivers ();
  EfScanSecure ();
  EfScanSmbios ();
  EfScanAcpi ();
  EfScanDeviceTree ();
  EfRebuildVis ();
}

STATIC
BOOLEAN
EfKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINTN  Count;

  Count = mVisCount;

  DEBUG ((
    DEBUG_ERROR,
    EFII "key Ch=%x Scan=%x page=%u\n",
    Ev->Char, Ev->Scan, (UINT32)mCur
    ));

  switch (Ev->Scan) {
    case SCAN_UP:
      if (mSel > 0) {
        mSel--;
      }

      break;

    case SCAN_DOWN:
      if ((mSel + 1) < Count) {
        mSel++;
      }

      break;

    case SCAN_HOME:
      mSel = 0;
      break;

    case SCAN_END:
      mSel = (Count > 0) ? (Count - 1) : 0;
      break;

    case SCAN_LEFT:
      if (mCur > 0) {
        EfGotoTab (mCur - 1);
      }

      break;

    case SCAN_RIGHT:
      if ((mCur + 1) < EFII_TAB_COUNT) {
        EfGotoTab (mCur + 1);
      }

      break;

    case SCAN_PAGE_UP:
      mSel = (mSel > 7) ? (mSel - 8) : 0;
      break;

    case SCAN_PAGE_DOWN:
      if (Count > 0) {
        mSel = MIN (mSel + 8, Count - 1);
      }

      break;

    case SCAN_F5:
      EfScanAll ();
      EfSay (L"All pages scanned again");
      break;

    case SCAN_F6:
      EfExportAcpi ();
      break;

    case SCAN_ESC:
      //
      // Esc first clears a live filter; it only quits when nothing is left
      // to undo.
      //
      if (mFilter[0] != 0) {
        mFilter[0] = 0;
        EfRebuildVis ();
        EfSay (L"Search cleared");
        return FALSE;
      }

      return TRUE;

    case SCAN_F10:
      return TRUE;

    default:
      break;
  }

  //
  // Backspace edits the live filter (the console reports it as DEL scan /
  // 0x08 character).
  //
  if ((Ev->Scan == SCAN_DELETE) || (Ev->Char == CHAR_BACKSPACE)) {
    UINTN  Len = StrLen (mFilter);

    if (Len > 0) {
      mFilter[Len - 1] = 0;
      EfRebuildVis ();
      EfSayF (L"Search \"%s\": %u of %u rows", mFilter,
              (UINT32)mVisCount, (UINT32)mTab[mCur].Count);
    }

    return FALSE;
  }

  //
  // Detail panel scrolling for pointers without a wheel: ',' and '.',
  // '[' and ']' as alternates. EfClamp / EfPaint keep the offset in range.
  //
  if ((Ev->Char == L',') || (Ev->Char == L'[')) {
    mScroll -= 3;
  } else if ((Ev->Char == L'.') || (Ev->Char == L']')) {
    mScroll += 3;
  }

  //
  // Enter arrives as character 0x0D, not as a scan code.
  //
  if (Ev->Char == CHAR_CARRIAGE_RETURN) {
    if ((mScroll != 0) || (Count > 0)) {
      EfSay (L"EfiInfo is read-only - scroll the detail panel with the wheel or with '.' and ','");
    }

    return FALSE;
  }

  //
  // Any other printable character extends the live filter.  The scrolling
  // keys ',' '.' '[' ']' deliberately stay scroll-only and never type.
  //
  if ((Ev->Char >= 0x20) && (Ev->Char <= 0x7E) &&
      (Ev->Char != L',') && (Ev->Char != L'.') &&
      (Ev->Char != L'[') && (Ev->Char != L']'))
  {
    UINTN  Len = StrLen (mFilter);

    if ((Len + 2) < EFII_FILTER) {
      mFilter[Len]     = (CHAR16)Ev->Char;
      mFilter[Len + 1] = 0;
      EfRebuildVis ();
      EfSayF (L"Search \"%s\": %u of %u rows", mFilter,
              (UINT32)mVisCount, (UINT32)mTab[mCur].Count);
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
EfMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  INTN  Chip;
  INTN  Btn;

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Chip = EfChipHit (Ev->X, Ev->Y);
      Btn  = EfBtnHit (Ev->X, Ev->Y);

      if ((UINTN)Chip != mHoverChip) {
        mHoverChip = (UINTN)Chip;
        UiInvalidateAll (mWin);
      }

      if ((UINTN)Btn != mHoverBtn) {
        mHoverBtn = (UINTN)Btn;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Ev->Buttons & GOOD_EFI_MB_LEFT) == 0) {
        break;
      }

      if (EfBtnHit (Ev->X, Ev->Y) == 0) {
        EfExportAcpi ();
        UiInvalidateAll (mWin);
        break;
      }

      Chip = EfChipHit (Ev->X, Ev->Y);

      if (Chip >= 0) {
        if ((UINTN)Chip != mCur) {
          EfGotoTab ((UINTN)Chip);
          UiInvalidateAll (mWin);
        }

        break;
      }

      if ((Ev->X < EfListW ()) && (Ev->Y >= EFII_CHIP_H)) {
        INTN  Row;

        Row = (Ev->Y - EFII_CHIP_H) / EFII_ROW_H;

        if ((Row >= 0) && ((mTop + (UINTN)Row) < mVisCount)) {
          mSel    = mTop + (UINTN)Row;
          mScroll = 0;
          UiInvalidateAll (mWin);
        }
      }

      break;

    case WM_MOUSE_WHEEL:
      if (Ev->X >= EfListW ()) {
        //
        // Scroll the detail panel text.
        //
        mScroll += (Ev->Wheel > 0) ? -3 : 3;

        if (mScroll < 0) {
          mScroll = 0;
        }
      } else {
        UINTN  Count = mVisCount;

        if (Ev->Wheel > 0) {
          mSel = (mSel > 2) ? (mSel - 3) : 0;
        } else if ((mSel + 3) < Count) {
          mSel += 3;
        } else if (Count > 0) {
          mSel = Count - 1;
        }

        mScroll = 0;
      }

      UiInvalidateAll (mWin);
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
  UINTN           I;

  DEBUG ((DEBUG_ERROR, EFII "app started\n"));

  for (I = 0; I < EFII_TAB_COUNT; I++) {
    mTab[I].Item = AllocateZeroPool (sizeof (EFII_ITEM) * mTab[I].Max);

    if (mTab[I].Item == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }

  Status = UiConnect ();

  if (EFI_ERROR (Status) || (Ui () == NULL)) {
    DEBUG ((DEBUG_ERROR, EFII "no shell UI (%r) - exiting\n", Status));
    return EFI_UNSUPPORTED;
  }

  //
  // Optional: pretty-printed device paths.
  //
  Status = gBS->LocateProtocol (
                  &gEfiDevicePathToTextProtocolGuid, NULL, (VOID **)&mDpText
                  );

  if (EFI_ERROR (Status)) {
    mDpText = NULL;
  }

  StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Scanning firmware information ...");

  Status = Ui ()->CreateWindow (
                   Ui (), L"EfiInfo", 980, 620,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &mWin
                   );

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, EFII "CreateWindow failed %r\n", Status));
    return Status;
  }

  EfScanAll ();
  EfSay (L"EfiInfo ready - type to search, F5 rescan, F6 export ACPI, F10 quit");
  UiInvalidateAll (mWin);

  while (!mQuit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, EFII "UiWait failed %r - exiting\n", Status));
      break;
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        EfPaint ();
        break;

      case WM_KEY_DOWN:
        if (EfKey (&Ev)) {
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
        EfMouse (&Ev);
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        DEBUG ((DEBUG_ERROR, EFII "quit on event T=%x\n", Ev.Type));
        mQuit = TRUE;
        break;

      default:
        break;
    }
  }

  DEBUG ((DEBUG_ERROR, EFII "main loop done (quit=%d)\n", (INT32)mQuit));
  Ui ()->DestroyWindow (Ui (), mWin);

  EfFreeProtoHandles ();

  for (I = 0; I < EFII_TAB_COUNT; I++) {
    if (mTab[I].Item != NULL) {
      FreePool (mTab[I].Item);
      mTab[I].Item = NULL;
    }
  }

  return EFI_SUCCESS;
}
