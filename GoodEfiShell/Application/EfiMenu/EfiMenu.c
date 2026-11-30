/** @file
  EfiMenu - UEFI Setup-style configuration utility for the GoodEfiShell desktop.

  A BIOS "Setup" look-alike built on runtime services:

  Main      - firmware, variable-store and memory overview (read only).
  Boot      - BootOrder editor: add boot options from .efi files found on
              fs0, enable/disable them (LOAD_OPTION_ACTIVE), reorder them
              (rewrites BootOrder), delete entries, edit the boot Timeout.
  Time      - read the real time clock and try to program a new value
              through RT->SetTime (honestly reports unsupported clocks).
  Security  - SecureBoot / SetupMode / PK / KEK / db / dbx enrollment state.
  Variables - full EFI variable browser: enumerate every variable with its
              GUID, attributes and size, hex-dump its contents, save any
              variable's data to FS0 as a raw .bin file (button or S key),
              delete any variable, create a demo NV variable (write-path
              exercise).
  Exit      - leave the app, cold reset or shut the machine down (Y-confirm).

  Keys: Left/Right switch page, Up/Down select, Enter activate, +/- adjust,
  PgUp/PgDn move boot entries or scroll the hex dump, N add boot option,
  C create demo variable, S save variable data to file, Del delete,
  F5 refresh, F10 / Esc quit.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <Protocol/DevicePath.h>
#include <Protocol/DevicePathToText.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/GlobalVariable.h>            // gEfiGlobalVariableGuid
#include <Guid/ImageAuthentication.h>       // gEfiImageSecurityDatabaseGuid
#include <Guid/FileInfo.h>                  // EFI_FILE_INFO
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
#define EM_CHIP_H    38
#define EM_STATUS_H  UI_STATUS_H
#define EM_LIST_MIN  240
#define EM_ROW_H     30
#define EM_ROW_H_M   16     // mono hex-dump row

#define EM_ORDER_MAX   32
#define EM_PICK_MAX    40
#define EM_HEX_MAX     512

//
// Fixed header size of a Boot#### load option (Attributes + FilePathListLength;
// EFI_LOAD_OPTION is byte packed and has no Description member).
//
#define EM_LO_HDR  (OFFSET_OF (EFI_LOAD_OPTION, FilePathListLength) + sizeof (UINT16))

//
// One list entry / one variable / one boot option.
//
typedef struct {
  CHAR16    Name[64];
  CHAR16    Value[80];
  CHAR16    Info[208];      // wrapped detail text (e.g. device path)
  UINT32    Num;            // Boot#### number or misc id
  UINT32    Attr;           // variable attributes
  UINTN     Size;           // variable data size
  BOOLEAN   Active;         // boot option active bit
  BOOLEAN   HasGuid;        // Guid valid (variable page)
  EFI_GUID  Guid;
} EM_ITEM;

typedef struct {
  CONST CHAR16  *Label;
  UINTN         Max;
  UINTN         Count;
  EM_ITEM       *Item;      // pool of Max entries
} EM_TAB;

typedef enum {
  EM_MAIN = 0,
  EM_BOOT,
  EM_TIME,
  EM_SEC,
  EM_VARS,
  EM_EXIT,
  EM_TAB_COUNT
} EM_TAB_ID;

//
// Boot page sub-modes and mutable state.
//
#define EM_BOOTHOME  ((UINTN)0)      // pseudo row 0 = Timeout editor

STATIC EM_TAB   mTab[EM_TAB_COUNT] = {
  { L"Main",      24,  0, NULL },
  { L"Boot",      28,  0, NULL },
  { L"Time",      16,  0, NULL },
  { L"Security",  16,  0, NULL },
  { L"Variables", 192, 0, NULL },
  { L"Exit",      8,   0, NULL }
};

STATIC UINTN    mCur    = EM_MAIN;
STATIC UINTN    mSel    = 0;
STATIC UINTN    mTop    = 0;      // list scroll
STATIC INTN     mScroll = 0;      // detail/hex scroll
STATIC BOOLEAN  mQuit   = FALSE;
STATIC BOOLEAN  mPicker = FALSE;  // boot page: picking a .efi on fs0
STATIC EM_ITEM  *mPick  = NULL;
STATIC UINTN    mPickCount = 0;

STATIC UINT16   *mOrder      = NULL;  // BootOrder mirror (Boot#### numbers)
STATIC UINTN    mOrderCount  = 0;
STATIC UINT16   mTimeout     = 0;
STATIC BOOLEAN  mTimeoutOk   = FALSE;

STATIC EFI_HANDLE  mSfsHandle = NULL; // first simple file system (fs0)

STATIC EFI_TIME   mTime;
STATIC BOOLEAN    mTimeOk  = FALSE;
STATIC UINTN      mTimeField = 0;     // 0..5 = Y M D H M S
STATIC EFI_STATUS mSetTimeResult = EFI_NOT_READY;

STATIC UINT8      *mHex    = NULL;    // selected variable data
STATIC UINTN      mHexLen  = 0;
STATIC UINTN      mHexShown = 0;

//
// "Save to file" button in the Variables page detail pane. EmPaint fills
// the rect (and mSaveBtnShown) whenever the button is drawn; EmMouse
// hit-tests the stored rect.
//
STATIC UI_RECTI   mSaveBtn;
STATIC BOOLEAN    mSaveBtnShown = FALSE;
STATIC BOOLEAN    mHoverSave    = FALSE;

STATIC UINTN      mDemoCnt  = 0;
STATIC UINTN      mConfirm  = 0;      // 1 = reset armed, 2 = shutdown armed
STATIC CHAR16     mStatus[160];
STATIC GOOD_EFI_UI_WINDOW  mWin;

// ---------------------------------------------------------------------------
// Logging / status line
// ---------------------------------------------------------------------------

#define EFIM  "EFIM: "

STATIC
VOID
EmSay (
  IN CONST CHAR16  *Msg
  )
{
  StrCpyS (mStatus, ARRAY_SIZE (mStatus), Msg);
  DEBUG ((DEBUG_ERROR, EFIM "%s\n", Msg));
}

STATIC
VOID
EmSayF (
  IN CONST CHAR16  *Fmt,
  ...
  )
{
  VA_LIST  Args;

  VA_START (Args, Fmt);
  UnicodeVSPrint (mStatus, sizeof (mStatus), Fmt, Args);
  VA_END (Args);
  DEBUG ((DEBUG_ERROR, EFIM "%s\n", mStatus));
}

STATIC
VOID
EmLog (
  IN CONST CHAR8  *Fmt,
  ...
  )
{
  CHAR8    Buf[512];
  UINTN    Pre;
  VA_LIST  Args;

  Pre = AsciiStrLen (EFIM);
  CopyMem (Buf, EFIM, Pre);

  VA_START (Args, Fmt);
  AsciiVSPrint (Buf + Pre, sizeof (Buf) - Pre, Fmt, Args);
  VA_END (Args);

  DEBUG ((DEBUG_ERROR, "%a", Buf));
}

// ---------------------------------------------------------------------------
// Variable helpers
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EmVarGet (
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

  *Data  = NULL;
  *Size  = 0;

  //
  // Probe with a real (stack) buffer: this variable driver answers a zero
  // length request with a 16 byte buffer with EFI_SUCCESS for small
  // variables and EFI_BUFFER_TOO_SMALL (carrying the size) for larger ones.
  // A NULL data pointer with size zero is treated as an existence check and
  // never reports the size, so it cannot be used here.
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
EFI_STATUS
EmVarSet (
  IN CONST CHAR16  *Name,
  IN EFI_GUID      *Guid,
  IN UINT32        Attr,
  IN VOID          *Data,
  IN UINTN         Size
  )
{
  return gRT->SetVariable ((CHAR16 *)Name, Guid, Attr, Size, Data);
}

STATIC
EFI_STATUS
EmVarDel (
  IN CONST CHAR16  *Name,
  IN EFI_GUID      *Guid
  )
{
  //
  // UEFI 2.x runtime services have no DeleteVariable entry point: a zero
  // length SetVariable with no attributes deletes the variable.
  //
  return gRT->SetVariable ((CHAR16 *)Name, Guid, 0, 0, NULL);
}

STATIC
VOID
EmGuidText (
  OUT CHAR16   *Buf,
  IN  UINTN    BufSize,
  IN  EFI_GUID *G
  )
{
  UnicodeSPrint (
    Buf, BufSize, L"%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
    G->Data1, G->Data2, G->Data3, G->Data4[0], G->Data4[1], G->Data4[2],
    G->Data4[3], G->Data4[4], G->Data4[5], G->Data4[6], G->Data4[7]
    );
}

STATIC
EM_ITEM *
EmAdd (
  IN EM_TAB_ID     Tab,
  IN CONST CHAR16  *NameFmt,
  ...
  )
{
  VA_LIST   Args;
  EM_TAB    *T;
  EM_ITEM   *I;

  if (Tab >= EM_TAB_COUNT) {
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

STATIC
VOID
EmBootName (
  OUT CHAR16  *Buf,
  IN  UINTN   BufSize,
  IN  UINT16  Num
  )
{
  UnicodeSPrint (Buf, BufSize, L"Boot%04x", Num);
}

// ---------------------------------------------------------------------------
// Scanners
// ---------------------------------------------------------------------------

STATIC EFI_DEVICE_PATH_TO_TEXT_PROTOCOL  *mDpText = NULL;

STATIC
VOID
EmScanMain (
  VOID
  )
{
  EM_ITEM  *I;
  VOID     *Data;
  UINTN    Size;
  UINT64   MaxStore;
  UINT64   Remaining;
  UINT64   MaxVar;
  UINTN    MapSize;
  UINTN    DescSize;
  UINT32   DescVer;
  UINTN    MapKey;
  EFI_STATUS  St;
  EFI_MEMORY_DESCRIPTOR  *Map;
  EFI_MEMORY_DESCRIPTOR  *D;
  UINTN    PageNum;
  UINTN    RtPages;
  UINTN    N;

  mTab[EM_MAIN].Count = 0;

  I = EmAdd (EM_MAIN, L"Firmware");
  if (I != NULL) {
    StrCpyS (I->Value, ARRAY_SIZE (I->Value), gST->FirmwareVendor);
    UnicodeSPrint (
      I->Info, sizeof (I->Info),
      L"Firmware %s revision 0x%04x, UEFI spec %u.%u.",
      gST->FirmwareVendor, gST->FirmwareRevision,
      (UINT32)(gST->Hdr.Revision >> 16), (UINT32)(gST->Hdr.Revision & 0xFFFF)
      );
  }

  MaxStore = 0; Remaining = 0; MaxVar = 0;

  St = gRT->QueryVariableInfo (
             EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
             EFI_VARIABLE_RUNTIME_ACCESS,
             &MaxStore, &Remaining, &MaxVar
             );

  if (!EFI_ERROR (St)) {
    I = EmAdd (EM_MAIN, L"Variable store");
    if (I != NULL) {
      UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%lu KB total", MaxStore / 1024);
      UnicodeSPrint (
        I->Info, sizeof (I->Info),
        L"Store %lu KB total, %lu KB in use, %lu KB free. Largest single variable "
        L"%lu bytes.",
        MaxStore / 1024, (MaxStore - Remaining) / 1024, Remaining / 1024, MaxVar
        );
    }
  }

  {
    STATIC CONST CHAR16  *Vn[] = { L"Lang", L"PlatformLang", L"Timeout" };
    UINTN                K;

    for (K = 0; K < ARRAY_SIZE (Vn); K++) {
      Data = NULL; Size = 0;

      if (!EFI_ERROR (EmVarGet (Vn[K], &gEfiGlobalVariableGuid, NULL, &Data, &Size)) &&
          (Data != NULL))
      {
        I = EmAdd (EM_MAIN, L"Variable \"%s\"", Vn[K]);

        if (I != NULL) {
          if (Size >= sizeof (CHAR16)) {
            UINTN  Cc = MIN ((Size / sizeof (CHAR16)) - 1, ARRAY_SIZE (I->Value) - 1);

            CopyMem (I->Value, Data, Cc * sizeof (CHAR16));
            I->Value[Cc] = 0;
          } else {
            UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%u raw bytes", (UINT32)Size);
          }
        }

        FreePool (Data);
      }
    }
  }

  MapSize = 0;
  St = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);

  if ((St == EFI_BUFFER_TOO_SMALL) && (MapSize > 0)) {
    MapSize += 4 * sizeof (EFI_MEMORY_DESCRIPTOR);
    Map = AllocatePool (MapSize);

    if (Map != NULL) {
      St = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);

      if (!EFI_ERROR (St)) {
        PageNum = 0;
        RtPages = 0;

        for (N = 0; N * DescSize < MapSize; N++) {
          D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + N * DescSize);
          PageNum += D->NumberOfPages;

          if ((D->Type == EfiRuntimeServicesCode) || (D->Type == EfiRuntimeServicesData)) {
            RtPages += D->NumberOfPages;
          }
        }

        I = EmAdd (EM_MAIN, L"Memory map");
        if (I != NULL) {
          UnicodeSPrint (
            I->Value, ARRAY_SIZE (I->Value), L"%lu MB addressable",
            (UINT64)PageNum * EFI_PAGE_SIZE / (1024 * 1024)
            );
          UnicodeSPrint (
            I->Info, sizeof (I->Info),
            L"%u descriptors (rev %u). Runtime services hold %lu MB, "
            L"page size %lu KB.",
            (UINT32)(MapSize / DescSize), (UINT32)DescVer,
            (UINT64)RtPages * EFI_PAGE_SIZE / (1024 * 1024),
            (UINT64)EFI_PAGE_SIZE / 1024
            );
        }
      }

      FreePool (Map);
    }
  }

  I = EmAdd (EM_MAIN, L"Config tables");
  if (I != NULL) {
    UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%u entries", (UINT32)gST->NumberOfTableEntries);
    StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), L"Firmware configuration tables passed to the OS loader.");
  }

  EmLog ("main page scanned\n");
}

STATIC
VOID
EmBootWriteOrder (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = EmVarSet (
             L"BootOrder", &gEfiGlobalVariableGuid,
             EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
             mOrder, mOrderCount * sizeof (UINT16)
             );

  EmLog ("BootOrder (%u entries) written: %r\n", (UINT32)mOrderCount, Status);

  if (EFI_ERROR (Status)) {
    EmSayF (L"BootOrder write failed: %r", Status);
  } else {
    EmSay (L"BootOrder saved to NV variable");
  }
}

STATIC
VOID
EmScanBoot (
  VOID
  )
{
  EM_ITEM  *I;
  UINTN    K;
  UINT16   *Order;
  UINTN    OrderBytes;
  UINT16   Num;
  CHAR16   Nm[10];
  VOID     *Data;
  UINTN    Size;
  UINT32   Attr;
  EFI_STATUS  St;

  mTab[EM_BOOT].Count = 0;

  //
  // Pseudo row 0: boot menu timeout editor.
  //
  I = EmAdd (EM_BOOT, L"Boot menu timeout");
  mTimeoutOk = FALSE;

  Data = NULL; Size = 0;

  St = EmVarGet (L"Timeout", &gEfiGlobalVariableGuid, NULL, &Data, &Size);

  if (!EFI_ERROR (St) && (Data != NULL) && (Size >= sizeof (UINT16)))
  {
    mTimeout   = *(UINT16 *)Data;
    mTimeoutOk = TRUE;
    FreePool (Data);
  }

  if (I != NULL) {
    if (mTimeoutOk) {
      UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%u s", mTimeout);
    } else {
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not set");
    }

    StrCpyS (
      I->Info, sizeof (I->Info),
      L"Seconds the firmware waits on the boot menu. Press + or - to adjust; "
      L"stored immediately in the Timeout NV variable (0 = boot straight away)."
      );
  }

  //
  // BootOrder array.
  //
  mOrderCount = 0;
  Order       = NULL;
  OrderBytes  = 0;

  St = EmVarGet (L"BootOrder", &gEfiGlobalVariableGuid, NULL, &Order, &OrderBytes);

  if (!EFI_ERROR (St) && (Order != NULL))
  {
    for (K = 0; (K + 1) < OrderBytes && mOrderCount < EM_ORDER_MAX; K += 2) {
      mOrder[mOrderCount++] = Order[K / 2];
    }

    FreePool (Order);
  }

  if (mOrderCount == 0) {
    //
    // No order yet: take Boot#### variables in firmware enumeration order.
    //
    CHAR16  Vn[128];
    UINTN   Vs;
    UINTN   L;
    UINTN   Guard;
    EFI_GUID  Gg;

    ZeroMem (&Gg, sizeof (Gg));
    Vs = sizeof (Vn);
    Vn[0] = 0;

    Guard = 0;

    while ((gRT->GetNextVariableName (&Vs, Vn, &Gg) == EFI_SUCCESS) && (Guard < 512)) {
      Guard++;
      Vs = sizeof (Vn);
      L  = StrLen (Vn);

      if ((L == 8) && (Vn[0] == L'B') && (Vn[1] == L'o') && (Vn[2] == L'o') && (Vn[3] == L't')) {
        UINTN  Dig;

        for (Dig = 4; Dig < 8; Dig++) {
          if (!((Vn[Dig] >= L'0' && Vn[Dig] <= L'9') ||
                (Vn[Dig] >= L'a' && Vn[Dig] <= L'f') ||
                (Vn[Dig] >= L'A' && Vn[Dig] <= L'F')))
          {
            break;
          }
        }

        if ((Dig == 8) && mOrderCount < EM_ORDER_MAX) {
          CHAR16  T[5];
          T[4] = 0;
          CopyMem (T, Vn + 4, 4 * sizeof (CHAR16));
          mOrder[mOrderCount++] = (UINT16)StrHexToUintn (T);
        }
      }
    }

    if (mOrderCount > 0) {
      EmBootWriteOrder ();
    }
  }

  //
  // One row per boot entry.
  //
  for (K = 0; K < mOrderCount; K++) {
    EFI_LOAD_OPTION  *Lo;

    Num = mOrder[K];
    EmBootName (Nm, sizeof (Nm), Num);

    I = EmAdd (EM_BOOT, L"%s", Nm);

    if (I == NULL) {
      break;
    }

    I->Num  = Num;
    I->Size = 0;

    Data = NULL; Size = 0; Attr = 0;

    St = EmVarGet (Nm, &gEfiGlobalVariableGuid, &Attr, &Data, &Size);

    if (EFI_ERROR (St) ||
        (Data == NULL) ||
        (Size < EM_LO_HDR + 2))
    {
      if (Data != NULL) {
        FreePool (Data);
      }

      StrCpyS (I->Name, ARRAY_SIZE (I->Name), Nm);
      StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"(unreadable)");
      continue;
    }

    Lo = Data;
    I->Attr  = Attr;
    I->Size  = Size;
    I->Active = (Lo->Attributes & LOAD_OPTION_ACTIVE) != 0;

    {
      CHAR16  *Desc;
      UINTN   MaxChars;
      UINTN   Ld;

      Desc     = (CHAR16 *)((UINT8 *)Data + EM_LO_HDR);
      MaxChars = (Size - EM_LO_HDR) / sizeof (CHAR16);
      Ld       = 0;

      while ((Ld < MaxChars) && (Desc[Ld] != 0)) {
        Ld++;
      }

      if ((Ld > 0) && (Ld < MaxChars)) {
        UINTN  Cp = MIN (Ld, ARRAY_SIZE (I->Name) - 1);

        CopyMem (I->Name, Desc, Cp * sizeof (CHAR16));
        I->Name[Cp] = 0;
      } else {
        StrCpyS (I->Name, ARRAY_SIZE (I->Name), Nm);
      }

      //
      // File path text (copy into an aligned buffer first). The device path
      // starts after the Description's null terminator.
      //
      {
        UINTN  Off = EM_LO_HDR + (Ld + 1) * sizeof (CHAR16);

        if ((Off + 4 <= Size) && ((Off + Lo->FilePathListLength) <= Size) && (mDpText != NULL)) {
          VOID    *Path;
          CHAR16  *Txt;

          Path = AllocateZeroPool (Lo->FilePathListLength + 4);

          if (Path != NULL) {
            EFI_DEVICE_PATH_PROTOCOL  *Node;
            BOOLEAN                   WellFormed;
            UINTN                     NodeGuard;
            UINTN                     Consumed;
            UINTN                     NodeLen;

            CopyMem (Path, (UINT8 *)Data + Off, Lo->FilePathListLength);

            //
            // Only hand well-formed paths to the conversion protocol: a
            // corrupted Boot#### variable must not spin its node walker.
            //
            WellFormed = FALSE;
            Node       = Path;
            Consumed   = 0;

            for (NodeGuard = 0; NodeGuard < 64; NodeGuard++) {
              if (IsDevicePathEnd (Node)) {
                WellFormed = TRUE;
                break;
              }

              NodeLen = DevicePathNodeLength (Node);

              if ((NodeLen < sizeof (EFI_DEVICE_PATH_PROTOCOL)) ||
                  ((Consumed + NodeLen) > (UINTN)Lo->FilePathListLength))
              {
                break;
              }

              Consumed += NodeLen;
              Node      = NextDevicePathNode (Node);
            }

            if (WellFormed) {
              Txt = mDpText->ConvertDevicePathToText (Path, TRUE, FALSE);

              if (Txt != NULL) {
                StrCpyS (I->Info, ARRAY_SIZE (I->Info), Txt);
                FreePool (Txt);
              }
            } else {
              UINT8  *Raw;

              Raw        = Path;
              EmLog ("boot: dp malformed fpl=%u off=%x bytes %02x %02x %02x %02x / %02x %02x %02x %02x\n",
                     (UINT32)Lo->FilePathListLength, (UINT32)Off,
                     Raw[0], Raw[1], Raw[2], Raw[3], Raw[4], Raw[5], Raw[6], Raw[7]);
              StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), L"(malformed device path)");
            }

            FreePool (Path);
          }
        }
      }
    }

    UnicodeSPrint (
      I->Value, ARRAY_SIZE (I->Value), L"%u B", (UINT32)Size
      );
    StrCatS (I->Value, ARRAY_SIZE (I->Value), I->Active ? L" active" : L" off");

    FreePool (Data);
  }

  if (mOrderCount == 0) {
    I = EmAdd (EM_BOOT, L"No boot options");

    if (I != NULL) {
      StrCpyS (
        I->Info, sizeof (I->Info),
        L"The firmware has no BootOrder/Boot#### variables yet. Press N to pick "
        L"an .efi file from fs0 and create the first boot option."
        );
    }
  }

  EmLog ("boot page scanned: %u entries, timeout %u\n", (UINT32)mOrderCount, mTimeout);
}

STATIC
VOID
EmScanTime (
  IN BOOLEAN  Reload
  )
{
  EM_ITEM  *I;
  UINTN    F;
  CONST CHAR16  *Fn[6] = { L"Year", L"Month", L"Day", L"Hour", L"Minute", L"Second" };
  UINT16   Val[6];

  mTab[EM_TIME].Count = 0;

  if (Reload || !mTimeOk) {
    mTimeOk = !EFI_ERROR (gRT->GetTime (&mTime, NULL));
  }

  if (!mTimeOk) {
    I = EmAdd (EM_TIME, L"Clock unavailable");

    if (I != NULL) {
      StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), L"RT->GetTime failed; this platform exposes no usable RTC.");
    }

    return;
  }

  Val[0] = mTime.Year;
  Val[1] = mTime.Month;
  Val[2] = mTime.Day;
  Val[3] = mTime.Hour;
  Val[4] = mTime.Minute;
  Val[5] = mTime.Second;

  for (F = 0; F < 6; F++) {
    I = EmAdd (EM_TIME, L"%s", Fn[F]);

    if (I != NULL) {
      if ((F == 0) || (F == 1)) {
        UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%04u", Val[F]);
      } else {
        UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%02u", Val[F]);
      }

      StrCpyS (
        I->Info, sizeof (I->Info),
        L"Select a field here, change it with + and -, then press Enter to "
        L"program the clock through RT->SetTime."
        );
    }
  }

  I = EmAdd (EM_TIME, L"Time zone");
  if (I != NULL) {
    UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%d", (INTN)mTime.TimeZone);
    StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), L"Minutes offset from UTC; -1 means firmware does not report a time zone.");
  }

  I = EmAdd (EM_TIME, L"Daylight");
  if (I != NULL) {
    UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"0x%02x", mTime.Daylight);
  }

  EmLog ("time page scanned\n");
}

STATIC
VOID
EmSecRow (
  IN CONST CHAR16  *Label,
  IN CONST CHAR16  *VarName,
  IN EFI_GUID      *Guid,
  IN CONST CHAR16  *Hint
  )
{
  EM_ITEM  *I;
  VOID     *Data;
  UINTN    Size;

  I = EmAdd (EM_SEC, L"%s", Label);

  if (I == NULL) {
    return;
  }

  StrCpyS (I->Info, sizeof (I->Info) / sizeof (CHAR16), Hint);

  Data = NULL; Size = 0;

  if (!EFI_ERROR (EmVarGet (VarName, Guid, &I->Attr, &Data, &Size))) {
    if (Size == 1) {
      UINT8  B = *(UINT8 *)Data;

      if (StrCmp (VarName, L"SecureBoot") == 0) {
        StrCpyS (I->Value, ARRAY_SIZE (I->Value), B ? L"Enabled" : L"Disabled");
      } else {
        StrCpyS (I->Value, ARRAY_SIZE (I->Value), B ? L"Setup mode" : L"Locked");
      }
    } else {
      UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"enrolled, %u B", (UINT32)Size);
    }

    I->Size  = Size;
    FreePool (Data);
  } else {
    StrCpyS (I->Value, ARRAY_SIZE (I->Value), L"not enrolled");
  }
}

STATIC
VOID
EmScanSec (
  VOID
  )
{
  mTab[EM_SEC].Count = 0;

  EmSecRow (
    L"Secure Boot", L"SecureBoot", &gEfiGlobalVariableGuid,
    L"Secure Boot checks signatures of boot loaders. Read-only status variable."
    );
  EmSecRow (
    L"Setup Mode", L"SetupMode", &gEfiGlobalVariableGuid,
    L"Setup mode means no platform key is installed and keys may be changed freely."
    );
  EmSecRow (
    L"Platform Key (PK)", L"PK", &gEfiGlobalVariableGuid,
    L"The platform key owns the key database. Absent = firmware is in setup mode."
    );
  EmSecRow (
    L"Key Exchange Key (KEK)", L"KEK", &gEfiGlobalVariableGuid,
    L"KEKs authorize updates of the signature databases."
    );
  EmSecRow (
    L"Signature DB", L"db", &gEfiImageSecurityDatabaseGuid,
    L"Allowed signers/certificates (authorized database)."
    );
  EmSecRow (
    L"Revocation DB", L"dbx", &gEfiImageSecurityDatabaseGuid,
    L"Revoked signatures/certificates (forbidden database)."
    );

  EmLog ("security page scanned\n");
}

STATIC
VOID
EmScanVars (
  VOID
  )
{
  EM_ITEM   *I;
  CHAR16    Nm[128];
  UINTN     Ns;
  EFI_GUID  G;
  UINT32    Attr;
  UINTN     Size;

  mTab[EM_VARS].Count = 0;
  Attr = 0;
  Ns = sizeof (Nm);
  Nm[0] = 0;

  while (mTab[EM_VARS].Count < mTab[EM_VARS].Max) {
    if (EFI_ERROR (gRT->GetNextVariableName (&Ns, Nm, &G))) {
      break;
    }

    I = EmAdd (EM_VARS, L"%s", Nm);

    if (I == NULL) {
      break;
    }

    I->HasGuid = TRUE;
    I->Guid    = G;
    I->Attr    = 0;
    Size       = 0;

    //
    // Data size: probe with a real buffer (a NULL pointer probe never
    // reports the size on this variable driver).
    //
    {
      UINT8       Tmp[16];
      UINTN       S      = sizeof (Tmp);
      EFI_STATUS  St;

      St = gRT->GetVariable (Nm, &G, &Attr, &S, Tmp);

      if ((St == EFI_BUFFER_TOO_SMALL) || (St == EFI_SUCCESS)) {
        Size = S;
      }
    }

    I->Attr = Attr;
    I->Size = Size;
    UnicodeSPrint (I->Value, ARRAY_SIZE (I->Value), L"%u B", (UINT32)Size);

    //
    // GetNextVariableName takes the name returned by the previous call; only
    // the buffer size has to be restored.
    //
    Ns = sizeof (Nm);
  }

  EmLog ("variables page: %u variables\n", (UINT32)mTab[EM_VARS].Count);
}

STATIC
VOID
EmScanExit (
  VOID
  )
{
  EM_ITEM  *I;

  mTab[EM_EXIT].Count = 0;

  I = EmAdd (EM_EXIT, L"Exit EfiMenu");
  if (I != NULL) {
    StrCpyS (
      I->Info, sizeof (I->Info),
      L"Leave the utility. Every edit on the other pages is written to firmware "
      L"variables immediately - there is nothing left to save."
      );
  }

  I = EmAdd (EM_EXIT, L"Cold reset the machine");
  if (I != NULL) {
    StrCpyS (
      I->Info, sizeof (I->Info),
      L"RT->ResetSystem(EfiResetCold). Restart the whole system. Press Enter, "
      L"then press Y within this screen to confirm."
      );
  }

  I = EmAdd (EM_EXIT, L"Shut the machine down");
  if (I != NULL) {
    StrCpyS (
      I->Info, sizeof (I->Info),
      L"RT->ResetSystem(EfiResetShutdown). Power off. Press Enter, then Y to confirm."
      );
  }
}

STATIC
VOID
EmScanAll (
  VOID
  )
{
  EmScanMain ();
  EmScanBoot ();
  EmScanTime (TRUE);
  EmScanSec ();
  EmScanVars ();
  EmScanExit ();
}

// ---------------------------------------------------------------------------
// Actions (all edits hit the firmware variables immediately)
// ---------------------------------------------------------------------------

STATIC
VOID
EmVarDetail (
  VOID
  );

//
// The selected row of the boot page (>= 1) maps to mOrder[pos], pos = mSel-1.
//
STATIC
INTN
EmBootPos (
  VOID
  )
{
  if ((mCur != EM_BOOT) || mPicker || (mSel < 1) || (mSel > mOrderCount)) {
    return -1;
  }

  return (INTN)(mSel - 1);
}

STATIC
VOID
EmBootToggle (
  VOID
  )
{
  INTN    Pos;
  UINT16  Num;
  CHAR16  Nm[10];
  VOID    *Data;
  UINTN   Size;
  UINT32  Attr;
  UINTN   OldAttr;

  Pos = EmBootPos ();

  if (Pos < 0) {
    return;
  }

  Num = mOrder[Pos];
  EmBootName (Nm, sizeof (Nm), Num);

  Data = NULL; Size = 0; Attr = 0;

  if (EFI_ERROR (EmVarGet (Nm, &gEfiGlobalVariableGuid, &Attr, &Data, &Size)) || (Data == NULL)) {
    EmSayF (L"Cannot read %s", Nm);
    return;
  }

  OldAttr = ((EFI_LOAD_OPTION *)Data)->Attributes;
  ((EFI_LOAD_OPTION *)Data)->Attributes ^= LOAD_OPTION_ACTIVE;

  {
    EFI_STATUS  St;

    St = EmVarSet (Nm, &gEfiGlobalVariableGuid, Attr, Data, Size);
    EmLog ("toggle %s %08x->%08x: %r\n", Nm, OldAttr, ((EFI_LOAD_OPTION *)Data)->Attributes, St);

    if (EFI_ERROR (St)) {
      EmSayF (L"%s update failed: %r", Nm, St);
    } else {
      EmSayF (
        L"%s now %s", Nm,
        (((EFI_LOAD_OPTION *)Data)->Attributes & LOAD_OPTION_ACTIVE) ? L"ENABLED" : L"DISABLED"
        );
    }
  }

  FreePool (Data);
  EmScanBoot ();
}

STATIC
VOID
EmBootMove (
  IN INTN  Delta
  )
{
  INTN   Pos;
  INTN   Dst;
  UINT16 Tmp;

  Pos = EmBootPos ();

  if (Pos < 0) {
    return;
  }

  Dst = Pos + Delta;

  if ((Dst < 0) || (Dst >= (INTN)mOrderCount)) {
    EmSay (L"Already at the edge of the boot order");
    return;
  }

  Tmp           = mOrder[Pos];
  mOrder[Pos]   = mOrder[Dst];
  mOrder[Dst]   = Tmp;

  EmBootWriteOrder ();
  EmScanBoot ();
  mSel = (UINTN)Dst + 1;
}

STATIC
VOID
EmBootDelete (
  VOID
  )
{
  INTN     Pos;
  UINT16   Num;
  CHAR16   Nm[10];
  UINTN    K;
  BOOLEAN  WasActive;

  Pos = EmBootPos ();

  if (Pos < 0) {
    return;
  }

  Num = mOrder[Pos];
  EmBootName (Nm, sizeof (Nm), Num);
  WasActive = FALSE;

  {
    VOID   *Data;
    UINTN  Size;

    Data = NULL; Size = 0;

    if (!EFI_ERROR (EmVarGet (Nm, &gEfiGlobalVariableGuid, NULL, &Data, &Size)) &&
        (Data != NULL) && (Size >= EM_LO_HDR + 2))
    {
      WasActive = (((EFI_LOAD_OPTION *)Data)->Attributes & LOAD_OPTION_ACTIVE) != 0;
    }

    if (Data != NULL) {
      FreePool (Data);
    }
  }

  {
    EFI_STATUS  St;

    St = EmVarDel (Nm, &gEfiGlobalVariableGuid);
    EmLog ("delete %s: %r (was %a)\n", Nm, St, WasActive ? "active" : "inactive");

    if (EFI_ERROR (St)) {
      EmSayF (L"Delete %s failed: %r", Nm, St);
      return;
    }
  }

  for (K = (UINTN)Pos; K + 1 < mOrderCount; K++) {
    mOrder[K] = mOrder[K + 1];
  }

  mOrderCount--;
  EmBootWriteOrder ();
  EmScanBoot ();

  if (mSel > mTab[EM_BOOT].Count) {
    mSel = mTab[EM_BOOT].Count;
  }
}

STATIC
VOID
EmTimeoutStep (
  IN INTN  Delta
  )
{
  INTN       New;
  UINT16     Val;
  EFI_STATUS St;

  New = (INTN)mTimeout + Delta;

  if (New < 0) {
    New = 0;
  }

  if (New > 65535) {
    New = 65535;
  }

  Val = (UINT16)New;

  St = EmVarSet (
         L"Timeout", &gEfiGlobalVariableGuid,
         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         &Val, sizeof (Val)
         );

  if (EFI_ERROR (St)) {
    EmSayF (L"Timeout write failed: %r", St);
    return;
  }

  mTimeout   = Val;
  mTimeoutOk = TRUE;
  EmSayF (L"Timeout = %u s (saved to NV variable)", Val);
  EmScanBoot ();
}

STATIC
INTN
EmTimeGetField (
  IN UINTN  Field
  )
{
  switch (Field) {
    case 0:  return (INTN)mTime.Year;
    case 1:  return (INTN)mTime.Month;
    case 2:  return (INTN)mTime.Day;
    case 3:  return (INTN)mTime.Hour;
    case 4:  return (INTN)mTime.Minute;
    default: return (INTN)mTime.Second;
  }
}

STATIC
VOID
EmTimeStep (
  IN INTN  Delta
  )
{
  INTN  V;

  if (!mTimeOk || (mTimeField > 5)) {
    return;
  }

  V = EmTimeGetField (mTimeField) + Delta;

  switch (mTimeField) {
    case 0:
      V = (V < 2000) ? 2099 : ((V > 2099) ? 2000 : V);
      mTime.Year = (UINT16)V;
      break;

    case 1:
      V = (V < 1) ? 12 : ((V > 12) ? 1 : V);
      mTime.Month = (UINT8)V;
      break;

    case 2:
      V = (V < 1) ? 31 : ((V > 31) ? 1 : V);
      mTime.Day = (UINT8)V;
      break;

    case 3:
      V = (V < 0) ? 23 : ((V > 23) ? 0 : V);
      mTime.Hour = (UINT8)V;
      break;

    case 4:
      V = (V < 0) ? 59 : ((V > 59) ? 0 : V);
      mTime.Minute = (UINT8)V;
      break;

    default:
      V = (V < 0) ? 59 : ((V > 59) ? 0 : V);
      mTime.Second = (UINT8)V;
      break;
  }

  EmScanTime (FALSE);
  EmSay (L"Field changed locally - press Enter to program the clock");
}

STATIC
VOID
EmTimeApply (
  VOID
  )
{
  EFI_STATUS  St;

  if (!mTimeOk) {
    return;
  }

  St = gRT->SetTime (&mTime);
  mSetTimeResult = St;
  EmLog ("SetTime %04u-%02u-%02u %02u:%02u:%02u: %r\n",
         mTime.Year, mTime.Month, mTime.Day, mTime.Hour, mTime.Minute, mTime.Second, St);

  if (EFI_ERROR (St)) {
    EmSayF (L"SetTime: %r - this firmware will not accept clock writes", St);
  } else {
    EmSay (L"Clock programmed successfully");
  }

  EmScanTime (TRUE);
}

//
// fs0 file picker for creating a new boot option.
//
STATIC
BOOLEAN
EmNameIsEfi (
  IN CONST CHAR16  *Nm
  )
{
  UINTN   L;
  UINTN   K;
  CHAR16  Ext[5];

  L = StrLen (Nm);

  if (L < 5) {
    return FALSE;
  }

  for (K = 0; K < 4; K++) {
    Ext[K] = Nm[L - 4 + K];

    if ((Ext[K] >= L'A') && (Ext[K] <= L'Z')) {
      Ext[K] = (CHAR16)(Ext[K] + 32);
    }
  }

  Ext[4] = 0;
  return StrCmp (Ext, L".efi") == 0;
}

STATIC
EFI_HANDLE
EmFirstVolume (
  VOID
  )
{
  EFI_STATUS  St;
  UINTN       Count;
  EFI_HANDLE  *Handles;

  if (mSfsHandle != NULL) {
    return mSfsHandle;
  }

  Count   = 0;
  Handles = NULL;
  St      = gBS->LocateHandleBuffer (
                   ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles
                   );

  if (!EFI_ERROR (St) && (Count > 0)) {
    mSfsHandle = Handles[0];
    FreePool (Handles);
  }

  return mSfsHandle;
}

STATIC
VOID
EmPickOpen (
  VOID
  )
{
  EFI_HANDLE  Vol;
  EFI_STATUS  St;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs;
  EFI_FILE    *Root;
  UINTN       BufSize;
  UINT8       InfoBuf[1024];
  EFI_FILE_INFO  *Info;

  mPickCount = 0;
  Vol        = EmFirstVolume ();

  if (Vol == NULL) {
    EmSay (L"No file system found to pick a boot file from");
    return;
  }

  Sfs  = NULL;
  Root = NULL;

  St = gBS->HandleProtocol (Vol, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs);

  if (EFI_ERROR (St)) {
    EmSayF (L"Volume open failed: %r", St);
    return;
  }

  St = Sfs->OpenVolume (Sfs, &Root);

  if (EFI_ERROR (St)) {
    EmSayF (L"OpenVolume failed: %r", St);
    return;
  }

  for ( ; ; ) {
    BufSize = sizeof (InfoBuf);
    Info    = (EFI_FILE_INFO *)InfoBuf;

    St = Root->Read (Root, &BufSize, Info);

    if (EFI_ERROR (St) || (BufSize == 0)) {
      break;
    }

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      continue;
    }

    if (!EmNameIsEfi (Info->FileName) || (mPickCount >= EM_PICK_MAX)) {
      continue;
    }

    if (EFI_ERROR (
         StrCpyS (mPick[mPickCount].Name, ARRAY_SIZE (mPick[mPickCount].Name), Info->FileName)
         ))
    {
      continue;   // name too long for the picker row
    }

    //
    // Use FileSize: some host file systems (EmulatorPkg) return the size of
    // the EFI_FILE_INFO record itself in Info->Size for directory reads.
    //
    UnicodeSPrint (
      mPick[mPickCount].Value, ARRAY_SIZE (mPick[mPickCount].Value),
      L"%lu B", Info->FileSize
      );
    mPickCount++;
  }

  Root->Close (Root);
  mPicker = TRUE;
  mSel    = 0;
  mTop    = 0;
  EmSayF (L"Pick an .efi on fs0 to add as boot option (%u files)", (UINT32)mPickCount);
}

STATIC
VOID
EmBootAddFile (
  IN CONST CHAR16  *FileName
  )
{
  EFI_HANDLE  Vol;
  EFI_STATUS  St;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  UINTN                     PathLen;
  UINTN                     DescLen;
  UINTN                     Total;
  EFI_LOAD_OPTION           *Lo;
  CHAR16                    Desc[64];
  CHAR16                    Nm[10];
  UINT16                    Num;
  UINTN                     K;
  BOOLEAN                   Found;

  if ((FileName == NULL) || (FileName[0] == 0)) {
    return;
  }

  Vol = EmFirstVolume ();

  if (Vol == NULL) {
    EmSay (L"No volume for FileDevicePath");
    return;
  }

  Path = FileDevicePath (Vol, FileName);

  if (Path == NULL) {
    EmSayF (L"Cannot build device path for %s", FileName);
    return;
  }

  {
    EFI_DEVICE_PATH_PROTOCOL  *Q;

    Q       = Path;
    PathLen = 0;

    while (!IsDevicePathEnd (Q)) {
      PathLen += DevicePathNodeLength (Q);
      Q        = NextDevicePathNode (Q);
    }

    PathLen += END_DEVICE_PATH_LENGTH;
  }

  //
  // Description = file name without the .efi suffix, no leading backslash.
  //
  {
    CONST CHAR16  *Base = FileName;
    UINTN         L;
    UINTN         J;

    while (*Base == L'\\') {
      Base++;
    }

    L = StrLen (Base);

    if ((L >= 4) && EmNameIsEfi (Base)) {
      L -= 4;
    }

    J = MIN (L, ARRAY_SIZE (Desc) - 1);
    CopyMem (Desc, Base, J * sizeof (CHAR16));
    Desc[J] = 0;
  }

  DescLen = (StrLen (Desc) + 1) * sizeof (CHAR16);
  Total   = EM_LO_HDR + DescLen + PathLen;

  Lo = AllocateZeroPool (Total);

  if (Lo == NULL) {
    FreePool (Path);
    return;
  }

  Lo->Attributes          = LOAD_OPTION_ACTIVE | LOAD_OPTION_CATEGORY_BOOT;
  Lo->FilePathListLength  = (UINT16)PathLen;
  StrCpyS ((CHAR16 *)((UINT8 *)Lo + EM_LO_HDR), DescLen / sizeof (CHAR16), Desc);
  CopyMem (
    (UINT8 *)Lo + EM_LO_HDR + DescLen,
    Path,
    PathLen
    );

  //
  // First free Boot#### number.
  //
  {
    UINTN  Zero = 0;

    Num   = 0;
    Found = FALSE;

    for (K = 0; K <= 0xFFFF; K++) {
      EmBootName (Nm, sizeof (Nm), (UINT16)K);
      Num = (UINT16)K;

      if (gRT->GetVariable (Nm, &gEfiGlobalVariableGuid, NULL, &Zero, NULL) == EFI_NOT_FOUND) {
        Found = TRUE;
        break;
      }

      Zero = 0;
    }
  }

  if (!Found) {
    EmSay (L"No free Boot#### number");
    FreePool (Lo);
    FreePool (Path);
    return;
  }

  EmBootName (Nm, sizeof (Nm), Num);

  St = EmVarSet (
         Nm, &gEfiGlobalVariableGuid,
         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         Lo, Total
         );

  FreePool (Lo);
  FreePool (Path);

  if (EFI_ERROR (St)) {
    EmSayF (L"Create %s failed: %r", Nm, St);
    return;
  }

  if (mOrderCount < EM_ORDER_MAX) {
    mOrder[mOrderCount++] = Num;
    EmBootWriteOrder ();
  }

  EmLog ("added boot option %s -> %s\n", Nm, FileName);
  EmSayF (L"Boot option %s (%s) created and appended to BootOrder", Nm, Desc);

  mPicker = FALSE;
  EmScanBoot ();
  mSel = mOrderCount;
}

STATIC
VOID
EmVarDeleteSelected (
  VOID
  )
{
  EM_TAB   *T;
  EM_ITEM  *I;
  CHAR16   Gt[48];

  T = &mTab[EM_VARS];

  if (mSel >= T->Count) {
    return;
  }

  I = &T->Item[mSel];
  EmGuidText (Gt, sizeof (Gt), &I->Guid);

  {
    EFI_STATUS  St;

    St = EmVarDel (I->Name, &I->Guid);
    EmLog ("delete variable %s %s: %r\n", I->Name, Gt, St);

    if (EFI_ERROR (St)) {
      EmSayF (L"Delete %s failed: %r", I->Name, St);
      return;
    }
  }

  EmSayF (L"Variable %s deleted", I->Name);
  EmScanVars ();

  if (mSel >= T->Count) {
    mSel = (T->Count > 0) ? T->Count - 1 : 0;
  }

  EmVarDetail ();
}

STATIC
VOID
EmVarCreateDemo (
  VOID
  )
{
  EFI_STATUS  St;
  UINTN       Val;

  mDemoCnt++;
  Val = mDemoCnt;

  //
  // A private vendor GUID: the platform variable checker rejects unknown
  // names inside the EFI global variable namespace.
  //
  St = EmVarSet (
         L"EfiMenuDemo", &gGoodEfiEfiMenuDemoGuid,
         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         &Val, sizeof (Val)
         );

  EmLog ("create EfiMenuDemo #%u: %r\n", (UINT32)mDemoCnt, St);

  if (EFI_ERROR (St)) {
    EmSayF (L"Create EfiMenuDemo failed: %r", St);
    return;
  }

  EmSayF (L"Variable EfiMenuDemo created (counter %u)", (UINT32)mDemoCnt);
  EmScanVars ();
  EmVarDetail ();
}

//
// Save the data of the selected variable as a raw binary file on the first
// file system (fs0): "<sanitized name>.bin" in the volume root, replacing
// an existing file of that name.
//
STATIC
VOID
EmVarSaveSelected (
  VOID
  )
{
  EM_TAB                            *T;
  EM_ITEM                           *I;
  EFI_HANDLE                        Vol;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL   *Sfs;
  EFI_FILE                          *Root;
  EFI_FILE                          *File;
  EFI_STATUS                        St;
  VOID                              *Data;
  UINTN                             Size;
  UINTN                             Written;
  UINTN                             K;
  CHAR16                            FileNm[80];

  T = &mTab[EM_VARS];

  if (mSel >= T->Count) {
    return;
  }

  I = &T->Item[mSel];

  Data = NULL;
  Size = 0;

  St = EmVarGet (I->Name, &I->Guid, NULL, &Data, &Size);

  if (EFI_ERROR (St) || (Data == NULL)) {
    EmSayF (L"Read %s failed: %r", I->Name, St);
    return;
  }

  //
  // FAT-friendly file name: keep letters, digits and '-', replace anything
  // else (some variables carry names with spaces or vendor text) with '_'.
  //
  for (K = 0; (I->Name[K] != L'\0') && (K < ARRAY_SIZE (FileNm) - 5); K++) {
    CHAR16  C;

    C = I->Name[K];

    if (((C >= L'a') && (C <= L'z')) ||
        ((C >= L'A') && (C <= L'Z')) ||
        ((C >= L'0') && (C <= L'9')) ||
        (C == L'-'))
    {
      FileNm[K] = C;
    } else {
      FileNm[K] = L'_';
    }
  }

  FileNm[K] = L'\0';

  if (K == 0) {
    StrCpyS (FileNm, ARRAY_SIZE (FileNm), L"variable");
  }

  StrCatS (FileNm, ARRAY_SIZE (FileNm), L".bin");

  Vol = EmFirstVolume ();

  if (Vol == NULL) {
    FreePool (Data);
    EmSay (L"No file system found to save to");
    return;
  }

  Sfs  = NULL;
  Root = NULL;
  File = NULL;

  St = gBS->HandleProtocol (Vol, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Sfs);

  if (!EFI_ERROR (St)) {
    St = Sfs->OpenVolume (Sfs, &Root);
  }

  if (!EFI_ERROR (St)) {
    St = Root->Open (
             Root,
             &File,
             FileNm,
             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
             0
             );
  }

  if (!EFI_ERROR (St)) {
    Written = Size;
    St      = File->Write (File, &Written, Data);
  }

  if (!EFI_ERROR (St)) {
    File->Flush (File);
  }

  if (File != NULL) {
    File->Close (File);
  }

  if (Root != NULL) {
    Root->Close (Root);
  }

  FreePool (Data);

  EmLog ("save %s -> FS0:\\%s (%u bytes): %r\n", I->Name, FileNm, (UINT32)Size, St);

  if (EFI_ERROR (St)) {
    EmSayF (L"Save %s failed: %r", I->Name, St);
  } else {
    EmSayF (L"Saved %s (%u bytes) to FS0:\\%s", I->Name, (UINT32)Size, FileNm);
  }
}

//
// Fetch the data of the selected variable for the hex dump.
//
STATIC
VOID
EmVarDetail (
  VOID
  )
{
  EM_TAB   *T;
  EM_ITEM  *I;
  VOID     *Data;
  UINTN    Size;

  if (mHex == NULL) {
    mHex = AllocatePool (EM_HEX_MAX);

    if (mHex == NULL) {
      return;
    }
  }

  mHexLen = 0;

  if (mCur != EM_VARS) {
    return;
  }

  T = &mTab[EM_VARS];

  if (mSel >= T->Count) {
    return;
  }

  I = &T->Item[mSel];

  if (!I->HasGuid) {
    return;
  }

  Data = NULL; Size = 0;

  if (!EFI_ERROR (EmVarGet (I->Name, &I->Guid, NULL, &Data, &Size)) && (Data != NULL)) {
    mHexLen = MIN (Size, (UINTN)EM_HEX_MAX);
    CopyMem (mHex, Data, mHexLen);
    mHexShown = Size;
    FreePool (Data);
  }

  mScroll = 0;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

STATIC UINTN  mChipPad   = 22;
STATIC UINTN  mHoverChip = 0xFFFFFFFF;

//
// List | detail split: a proportion of the client width (about a third)
// with a floor, so the rail scales with the window instead of staying a
// fixed 340 px. The paint pass caches the window width; hit-testing
// derives the same border from it.
//
STATIC UINT32  mWinW = 980;

STATIC
INT32
EmListW (
  VOID
  )
{
  return MAX ((INT32)(mWinW * 35 / 100), (INT32)EM_LIST_MIN);
}

STATIC
VOID
EmChipLayout (
  IN UINTN  ClientW
  )
{
  UINTN  I;
  UINTN  Text;

  for (I = 0, Text = 0; I < EM_TAB_COUNT; I++) {
    Text += UiTextWidth (&gFontUiSm, mTab[I].Label);
  }

  if ((10 + Text + EM_TAB_COUNT * 22) <= ClientW) {
    mChipPad = 22;
  } else {
    mChipPad = (ClientW > (20 + Text)) ? MAX ((UINTN)10, ((ClientW - 20 - Text) / EM_TAB_COUNT)) : 10;
  }
}

STATIC
VOID
EmChipRect (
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
  R->H = EM_CHIP_H - 14;
}

STATIC
INTN
EmChipHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  UI_RECTI  R;
  UINTN     I;

  for (I = 0; I < EM_TAB_COUNT; I++) {
    EmChipRect (I, &R);

    if (UiPtInRect (X, Y, R.X, R.Y, R.W, R.H)) {
      return (INTN)I;
    }
  }

  return -1;
}

//
// Word-wrapped text; returns the y below the last drawn line.
//
STATIC
INT32
EmWrapDraw (
  IN OUT UINT32        *Px,
  IN     UINT32        BufW,
  IN     UINT32        BufH,
  IN     INT32         X,
  IN     INT32         Y,
  IN     INT32         MaxW,
  IN     INT32         LineH,
  IN     CONST CHAR16  *Text,
  IN     CONST UI_FONT *Font,
  IN     UINT32        Color
  )
{
  CHAR16  Line[160];
  CHAR16  Word[160];
  UINTN   LLen;
  UINTN   I;
  INT32   Yc;

  LLen = 0;
  Line[0] = 0;
  I  = 0;
  Yc = Y;

  while ((Text[I] != 0) && (Yc + LineH < (INT32)BufH - EM_STATUS_H - 4)) {
    UINTN   J;
    UINTN   Wl;
    UINT32  Ww;
    UINT32  Cw;

    while (Text[I] == L' ') {
      I++;
    }

    J  = I;
    Wl = 0;

    while ((Text[J] != 0) && (Text[J] != L' ') && (Wl < ARRAY_SIZE (Word) - 1)) {
      Word[Wl++] = Text[J++];
    }

    Word[Wl] = 0;

    if (Wl == 0) {
      break;
    }

    Ww  = UiTextWidth (Font, Word);
    Cw  = (LLen > 0) ? UiTextWidth (Font, Line) : 0;

    if ((LLen > 0) && ((INT32)(Cw + Ww) > MaxW)) {
      UiTextOutClipped (Px, BufW, BufH, X, Yc, MaxW, Line, Font, Color, FALSE, LineH);
      Yc   += LineH;
      LLen  = 0;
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

  if ((LLen > 0) && (Yc + LineH < (INT32)BufH - EM_STATUS_H - 4)) {
    UiTextOutClipped (Px, BufW, BufH, X, Yc, MaxW, Line, Font, Color, FALSE, LineH);
    Yc += LineH;
  }

  return Yc;
}

STATIC
VOID
EmClamp (
  IN UINT32  WinH
  )
{
  UINTN  Count;
  UINTN  Rows;

  Count = mPicker ? mPickCount : mTab[mCur].Count;

  if (Count == 0) {
    mSel = 0;
  } else if (mSel >= Count) {
    mSel = Count - 1;
  }

  Rows = (WinH > (EM_CHIP_H + EM_STATUS_H))
         ? ((WinH - EM_CHIP_H - EM_STATUS_H) / EM_ROW_H)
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
EmAttrText (
  OUT CHAR16  *Buf,
  IN  UINTN   BufSize,
  IN  UINT32  Attr
  )
{
  StrCpyS (Buf, BufSize, L"");

  if ((Attr & EFI_VARIABLE_NON_VOLATILE) != 0) {
    StrCatS (Buf, BufSize, L"NV ");
  }

  if ((Attr & EFI_VARIABLE_BOOTSERVICE_ACCESS) != 0) {
    StrCatS (Buf, BufSize, L"BS ");
  }

  if ((Attr & EFI_VARIABLE_RUNTIME_ACCESS) != 0) {
    StrCatS (Buf, BufSize, L"RT ");
  }

  if ((Attr & EFI_VARIABLE_HARDWARE_ERROR_RECORD) != 0) {
    StrCatS (Buf, BufSize, L"HW-ERR ");
  }

  if ((Attr & EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS) != 0) {
    StrCatS (Buf, BufSize, L"AUTH ");
  }

  if ((Attr & EFI_VARIABLE_APPEND_WRITE) != 0) {
    StrCatS (Buf, BufSize, L"APPEND ");
  }

  if (Buf[0] == 0) {
    StrCpyS (Buf, BufSize, L"(none)");
  }
}

STATIC
VOID
EmPaintHex (
  IN OUT UINT32           *Px,
  IN     UINT32           BufW,
  IN     UINT32           BufH,
  IN     INT32            X,
  IN     INT32            Y,
  IN     CONST UI_THEME   *T
  )
{
  UINTN   TotalLines;
  UINTN   Vis;
  UINTN   L;
  UINTN   First;
  CHAR16  Row[128];
  CHAR16  Asc[20];

  TotalLines = (mHexLen + 15) / 16;
  Vis        = (UINTN)MAX (((INT32)BufH - Y - EM_STATUS_H - 8) / EM_ROW_H_M, 1);

  if (TotalLines > Vis) {
    if ((UINTN)mScroll > (TotalLines - Vis)) {
      mScroll = (INTN)(TotalLines - Vis);
    }
  } else {
    mScroll = 0;
  }

  First = (UINTN)mScroll;

  for (L = First; (L < TotalLines) && (L < First + Vis); L++) {
    UINTN   B;
    INT32   Yc;
    UINTN   Off;
    UINTN   P;

    Off = L * 16;
    P   = 0;
    P  += (UINTN)UnicodeSPrint (Row, sizeof (Row), L"%04x  ", (UINT32)Off);

    for (B = 0; B < 16; B++) {
      UINT8  Byte;

      Byte = (Off + B < mHexLen) ? mHex[Off + B] : 0;
      P   += (UINTN)UnicodeSPrint (Row + P, sizeof (Row) - P * sizeof (CHAR16), L"%02x ", Byte);
    }

    Asc[0] = L' ';
    Asc[1] = L' ';

    for (B = 0; B < 16; B++) {
      UINT8  Byte;

      Byte = (Off + B < mHexLen) ? mHex[Off + B] : 0;
      Asc[2 + B] = ((Byte >= 0x20) && (Byte < 0x7F)) ? (CHAR16)Byte : L'.';
    }

    Asc[18] = 0;
    StrCatS (Row, ARRAY_SIZE (Row), Asc);

    Yc = Y + (INT32)((L - First) * EM_ROW_H_M);
    UiTextOutClipped (
      Px, BufW, BufH, X, Yc, (INT32)BufW - X - 12, Row, &gFontMono,
      T->TextSecondary, FALSE, EM_ROW_H_M
      );
  }

  UiScrollBar (
    Px, BufW, BufH,
    (INT32)BufW - 9,
    Y,
    (INT32)(Vis * EM_ROW_H_M),
    (UINT32)First, (UINT32)TotalLines, (UINT32)Vis
    );

  if (TotalLines == 0) {
    UiTextOutClipped (
      Px, BufW, BufH, X, Y, (INT32)BufW - X - 12, L"(empty)", &gFontMono,
      T->TextDisabled, FALSE, EM_ROW_H_M
      );
  }
}

STATIC
VOID
EmPaint (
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
  EM_ITEM         *Sel;
  EM_TAB          *Tab;
  CHAR16          Buf[160];
  CHAR16          Gt[48];
  INT32           Dx;
  INT32           Dw;

  Px = NULL;
  Status = UiGetBuffer (mWin, &Px, &W, &H);

  if (EFI_ERROR (Status) || (Px == NULL)) {
    return;
  }

  T = UiThemeRef ();
  mWinW = W;
  EmClamp (H);

  Tab   = &mTab[mCur];
  Count = mPicker ? mPickCount : Tab->Count;
  Sel   = NULL;

  if (!mPicker && (Count > 0) && (mSel < Count)) {
    Sel = &Tab->Item[mSel];
  }

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  mSaveBtnShown = FALSE;                     // re-armed by the VARS branch

  //
  // Page chips.
  //
  EmChipLayout (W);

  for (I = 0; I < EM_TAB_COUNT; I++) {
    EmChipRect (I, &R);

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

  UiFillRect (Px, W, H, 0, EM_CHIP_H - 1, (INT32)W, 1, T->Divider);

  ListH = (INT32)H - EM_CHIP_H - EM_STATUS_H;
  Lw    = EmListW ();

  //
  // Item list (or picker file list).
  //
  for (I = mTop; I < Count; I++) {
    EM_ITEM         *It;
    CONST CHAR16    *Nm;
    CONST CHAR16    *Vl;

    It = mPicker ? &mPick[I] : &Tab->Item[I];
    Nm = It->Name;
    Vl = It->Value;

    y = EM_CHIP_H + (INT32)((I - mTop) * EM_ROW_H);

    if (y + EM_ROW_H > EM_CHIP_H + ListH) {
      break;
    }

    if (I == mSel) {
      UiFillRect (Px, W, H, 2, y, Lw - 4, EM_ROW_H, T->Accent);
    } else if ((I & 1) != 0) {
      UiFillRect (Px, W, H, 2, y, Lw - 4, EM_ROW_H, T->WindowBgAlt);
    }

    UiTextOutClipped (
      Px, W, H, 12, y + 6, Lw - 110, Nm, &gFontUiSm,
      (I == mSel) ? T->AccentText : T->TextPrimary, FALSE, EM_ROW_H - 12
      );

    if ((Vl[0] != 0) && (Lw - 20 - (INT32)UiTextWidth (&gFontUiSm, Vl) > (Lw / 2) + 30)) {
      UiTextOutClipped (
        Px, W, H, Lw - 12 - (INT32)UiTextWidth (&gFontUiSm, Vl), y + 6,
        Lw / 2 - 10, Vl, &gFontUiSm,
        (I == mSel) ? T->AccentText : T->TextSecondary, FALSE, EM_ROW_H - 12
        );
    }
  }

  UiFillRect (Px, W, H, Lw, EM_CHIP_H, 1, ListH, T->Divider);

  UiScrollBar (
    Px, W, H,
    Lw - 9,
    EM_CHIP_H,
    ListH,
    (UINT32)mTop, (UINT32)Count, (UINT32)(ListH / EM_ROW_H)
    );

  //
  // Detail panel.
  //
  Dx = Lw + 20;
  Dw = (INT32)W - Dx - 20;
  y  = EM_CHIP_H + 12;

  if (mPicker) {
    EM_ITEM  *Pk;

    Pk = (mSel < mPickCount) ? &mPick[mSel] : NULL;

    UiTextOutClipped (Px, W, H, Dx, y, Dw, L"Add boot option", &gFontUiMd, T->TextPrimary, FALSE, 24);
    y += 30;

    if (Pk != NULL) {
      UnicodeSPrint (Buf, sizeof (Buf), L"File: %s  (%s)", Pk->Name, Pk->Value);
      UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->TextPrimary, FALSE, 22);
      y += 26;
    }

    EmWrapDraw (
      Px, W, H, Dx, y + 8, Dw, 20,
      L"Press Enter to create a new Boot#### variable pointing at this file "
      L"(active, category BOOT) and append it to BootOrder. Left or Esc "
      L"cancels without changes.",
      &gFontUiSm, T->TextSecondary
      );

    goto Status;
  }

  if ((mCur == EM_BOOT) && (mSel == 0)) {
    UiTextOutClipped (Px, W, H, Dx, y, Dw, L"Boot menu timeout", &gFontUiMd, T->TextPrimary, FALSE, 24);
    y += 30;

    if (mTimeoutOk) {
      UnicodeSPrint (Buf, sizeof (Buf), L"Current value: %u second(s)", mTimeout);
    } else {
      StrCpyS (Buf, ARRAY_SIZE (Buf), L"Current value: not set (firmware default)");
    }

    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->Accent, FALSE, 22);
    y += 28;

    if (Sel != NULL) {
      y = EmWrapDraw (Px, W, H, Dx, y, Dw, 20, Sel->Info, &gFontUiSm, T->TextSecondary);
    }

    EmWrapDraw (
      Px, W, H, Dx, y + 12, Dw, 20,
      L"+/- adjusts by one second. The value is written to the Timeout NV "
      L"variable immediately.",
      &gFontUiSm, T->TextDisabled
      );
    goto Status;
  }

  if ((mCur == EM_BOOT) && (Sel != NULL)) {
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Sel->Name, &gFontUiMd, T->TextPrimary, FALSE, 24);
    y += 30;

    UnicodeSPrint (Buf, sizeof (Buf), L"Boot number: Boot%04x", (UINT32)Sel->Num);
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->TextPrimary, FALSE, 22);
    y += 22;

    UnicodeSPrint (
      Buf, sizeof (Buf), L"State: %s",
      Sel->Active ? L"ENABLED (LOAD_OPTION_ACTIVE)" : L"disabled"
      );
    UiTextOutClipped (
      Px, W, H, Dx, y, Dw, Buf, &gFontUiSm,
      Sel->Active ? T->Accent : T->TextSecondary, FALSE, 22
      );
    y += 22;

    UnicodeSPrint (
      Buf, sizeof (Buf), L"Load option: %u bytes, variable attrs 0x%08x",
      (UINT32)Sel->Size, Sel->Attr
      );
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->TextSecondary, FALSE, 22);
    y += 28;

    if (Sel->Info[0] != 0) {
      UiTextOutClipped (Px, W, H, Dx, y, Dw, L"File path:", &gFontUiSm, T->TextPrimary, FALSE, 22);
      y += 24;
      y = EmWrapDraw (Px, W, H, Dx + 8, y, Dw - 8, 20, Sel->Info, &gFontMono, T->TextSecondary);
      y += 10;
    }

    EmWrapDraw (
      Px, W, H, Dx, y, Dw, 20,
      L"Enter enables/disables this entry, PgUp/PgDn moves it in BootOrder, "
      L"Del removes the Boot#### variable, N adds another one.",
      &gFontUiSm, T->TextDisabled
      );
    goto Status;
  }

  if ((mCur == EM_TIME) && mTimeOk && (Sel != NULL)) {
    UiTextOutClipped (Px, W, H, Dx, y, Dw, L"Date and time", &gFontUiMd, T->TextPrimary, FALSE, 24);
    y += 30;

    UnicodeSPrint (
      Buf, sizeof (Buf), L"Pending: %04u-%02u-%02u  %02u:%02u:%02u",
      mTime.Year, mTime.Month, mTime.Day, mTime.Hour, mTime.Minute, mTime.Second
      );
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->Accent, FALSE, 22);
    y += 26;

    UnicodeSPrint (Buf, sizeof (Buf), L"Selected field: %s = %s", Sel->Name, Sel->Value);
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->TextPrimary, FALSE, 22);
    y += 28;

    if (mSetTimeResult != EFI_NOT_READY) {
      UnicodeSPrint (Buf, sizeof (Buf), L"Last SetTime result: %r", mSetTimeResult);
      UiTextOutClipped (
        Px, W, H, Dx, y, Dw, Buf, &gFontUiSm,
        EFI_ERROR (mSetTimeResult) ? T->TextSecondary : T->Accent, FALSE, 22
        );
      y += 28;
    }

    EmWrapDraw (
      Px, W, H, Dx, y, Dw, 20,
      L"Select a field in the list, adjust it with + and -, then press Enter "
      L"to call RT->SetTime. If the firmware refuses (EFI_UNSUPPORTED on "
      L"this host), the clock keeps the platform value.",
      &gFontUiSm, T->TextDisabled
      );
    goto Status;
  }

  if ((mCur == EM_VARS) && (Sel != NULL)) {
    //
    // "Save to file" button, top-right of the detail pane, on the variable
    // name line. Stored as a rect so the mouse handler can hit-test it.
    //
    mSaveBtnShown = (Dw >= 200);

    if (mSaveBtnShown) {
      mSaveBtn.X = Dx + Dw - 132;
      mSaveBtn.Y = y - 2;
      mSaveBtn.W = 132;
      mSaveBtn.H = 24;

      UiFillRound (
        Px, W, H, mSaveBtn.X, mSaveBtn.Y, mSaveBtn.W, mSaveBtn.H, 8,
        mHoverSave ? T->ControlBgHover : T->ControlBg, 255
        );
      UiTextOutClipped (
        Px, W, H,
        mSaveBtn.X + (mSaveBtn.W - (INT32)UiTextWidth (&gFontUiSm, L"Save to file")) / 2,
        mSaveBtn.Y + 4, mSaveBtn.W - 8, L"Save to file", &gFontUiSm,
        T->TextPrimary, FALSE, 16
        );
    }

    UiTextOutClipped (
      Px, W, H, Dx, y, mSaveBtnShown ? (Dw - 145) : Dw,
      Sel->Name, &gFontUiMd, T->TextPrimary, FALSE, 24
      );
    y += 28;

    EmGuidText (Gt, sizeof (Gt), &Sel->Guid);
    UnicodeSPrint (Buf, sizeof (Buf), L"GUID: %s", Gt);
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontMono, T->TextSecondary, FALSE, 20);
    y += 20;

    EmAttrText (Buf, ARRAY_SIZE (Buf), Sel->Attr);
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->TextSecondary, FALSE, 20);
    y += 20;

    UnicodeSPrint (
      Buf, sizeof (Buf), L"Data: %u of %u bytes%s", (UINT32)mHexLen,
      (UINT32)mHexShown, (mHexShown > mHexLen) ? L" (dump truncated)" : L""
      );
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Buf, &gFontUiSm, T->TextSecondary, FALSE, 20);
    y += 26;

    EmPaintHex (Px, W, H, Dx, y, T);
    goto Status;
  }

  if (Sel != NULL) {
    UiTextOutClipped (Px, W, H, Dx, y, Dw, Sel->Name, &gFontUiMd, T->TextPrimary, FALSE, 24);
    y += 30;

    if (Sel->Value[0] != 0) {
      UiTextOutClipped (Px, W, H, Dx, y, Dw, Sel->Value, &gFontUiSm, T->Accent, FALSE, 22);
      y += 28;
    }

    if (Sel->Info[0] != 0) {
      y = EmWrapDraw (Px, W, H, Dx, y, Dw, 20, Sel->Info, &gFontUiSm, T->TextSecondary);
      y += 12;
    }

    if ((mCur == EM_EXIT) && (mConfirm != 0)) {
      StrCpyS (
        Buf, ARRAY_SIZE (Buf),
        (mConfirm == 1) ? L"CONFIRM cold reset - press Y now (any other key cancels)"
                        : L"CONFIRM shutdown - press Y now (any other key cancels)"
        );
      UiTextOutClipped (Px, W, H, Dx, y + 10, Dw, Buf, &gFontUiMd, T->Accent, FALSE, 24);
    }
  }

Status:
  //
  // Status bar.
  //
  if (mPicker) {
    UnicodeSPrint (
      Buf, sizeof (Buf), L"Pick %u/%u - Enter adds - Left or Esc cancels",
      (UINT32)(mSel + 1), (UINT32)Count
      );
  } else {
    UnicodeSPrint (
      Buf, sizeof (Buf), L"%s %u/%u - %u items - F5 Refresh - F10 Exit",
      mTab[mCur].Label, (UINT32)(mCur + 1),
      (UINT32)EM_TAB_COUNT, (UINT32)Count
      );
  }

  UiStatusBar (Px, W, H, T, mStatus, Buf);
}

// ---------------------------------------------------------------------------
// Input handling
// ---------------------------------------------------------------------------

STATIC
VOID
EmGotoTab (
  IN UINTN  Tab
  )
{
  if (Tab >= EM_TAB_COUNT) {
    return;
  }

  mPicker  = FALSE;
  mConfirm = 0;
  mCur     = Tab;
  mSel     = 0;
  mTop     = 0;
  mScroll  = 0;
  EmSayF (L"%s page", mTab[Tab].Label);
}

STATIC
BOOLEAN
EmKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINTN  Count;

  Count = mPicker ? mPickCount : mTab[mCur].Count;

  DEBUG ((
    DEBUG_ERROR,
    EFIM "key Ch=%x Scan=%x page=%u picker=%d\n",
    Ev->Char, Ev->Scan, (UINT32)mCur, (INT32)mPicker
    ));

  //
  // A destructive Exit action is armed and waits for a single Y press.
  //
  if (mConfirm != 0) {
    UINTN  Which = mConfirm;

    mConfirm = 0;

    if ((Ev->Char == L'y') || (Ev->Char == L'Y')) {
      if (Which == 1) {
        EmSay (L"Resetting the system (cold)...");
        gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      } else {
        EmSay (L"Shutting the system down...");
        gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      }

      EmSay (L"Firmware refused the reset request");
    } else {
      EmSay (L"Operation cancelled");
    }

    return FALSE;
  }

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
      if (mPicker) {
        mPicker = FALSE;
        EmSay (L"Add boot option cancelled");
      } else if (mCur > 0) {
        EmGotoTab (mCur - 1);
      }

      break;

    case SCAN_RIGHT:
      if (!mPicker && ((mCur + 1) < EM_TAB_COUNT)) {
        EmGotoTab (mCur + 1);
      }

      break;

    case SCAN_PAGE_UP:
      if ((mCur == EM_BOOT) && !mPicker && (mSel >= 1)) {
        EmBootMove (-1);
      } else if ((mCur == EM_VARS) && !mPicker) {
        mScroll -= 10;
      } else {
        mSel = (mSel > 7) ? (mSel - 8) : 0;
      }

      break;

    case SCAN_PAGE_DOWN:
      if ((mCur == EM_BOOT) && !mPicker && (mSel >= 1)) {
        EmBootMove (1);
      } else if ((mCur == EM_VARS) && !mPicker) {
        mScroll += 10;
      } else if (Count > 0) {
        mSel = MIN (mSel + 8, Count - 1);
      }

      break;

    case SCAN_DELETE:
      if (mPicker) {
        EmSay (L"Del is disabled inside the file picker");
      } else if (mCur == EM_BOOT) {
        EmBootDelete ();
      } else if (mCur == EM_VARS) {
        EmVarDeleteSelected ();
      } else {
        EmSay (L"Del works on the Boot and Variables pages");
      }

      break;

    case SCAN_F5:
      EmScanAll ();
      EmVarDetail ();
      EmSay (L"All pages scanned again");
      break;

    case SCAN_ESC:
    case SCAN_F10:
      return TRUE;

    default:
      break;
  }

  //
  // Enter arrives as character 0x0D, not as a scan code.
  //
  if (Ev->Char == CHAR_CARRIAGE_RETURN) {
    if (mPicker) {
      if (Count > 0) {
        EmBootAddFile (mPick[mSel].Name);
      }

      return FALSE;
    }

    switch (mCur) {
      case EM_BOOT:
        if (mSel >= 1) {
          EmBootToggle ();
        } else {
          EmSay (L"Use + and - to change the boot timeout");
        }

        break;

      case EM_TIME:
        if (mTimeOk && (mSel < 6)) {
          mTimeField = mSel;
          EmTimeApply ();
        } else {
          EmSay (L"Nothing to apply on this row");
        }

        break;

      case EM_EXIT:
        if (mSel == 0) {
          return TRUE;
        } else if (mSel == 1) {
          mConfirm = 1;
          EmSay (L"Press Y to confirm the cold reset");
        } else if (mSel == 2) {
          mConfirm = 2;
          EmSay (L"Press Y to confirm the shutdown");
        }

        break;

      default:
        break;
    }

    return FALSE;
  }

  //
  // Other character keys (only meaningful outside the file picker).
  //
  if (!mPicker) {
    if ((Ev->Char == L'+') || (Ev->Char == L'=')) {
      if ((mCur == EM_BOOT) && (mSel == 0)) {
        EmTimeoutStep (1);
      } else if ((mCur == EM_TIME) && mTimeOk && (mSel < 6)) {
        mTimeField = mSel;
        EmTimeStep (1);
      } else {
        EmSay (L"+ adjusts the Timeout row and the Time page fields");
      }
    } else if ((Ev->Char == L'-') || (Ev->Char == L'_')) {
      if ((mCur == EM_BOOT) && (mSel == 0)) {
        EmTimeoutStep (-1);
      } else if ((mCur == EM_TIME) && mTimeOk && (mSel < 6)) {
        mTimeField = mSel;
        EmTimeStep (-1);
      } else {
        EmSay (L"- adjusts the Timeout row and the Time page fields");
      }
    } else if ((Ev->Char == L'n') || (Ev->Char == L'N')) {
      if (mCur == EM_BOOT) {
        EmPickOpen ();
      } else {
        EmSay (L"N adds a boot option on the Boot page");
      }
    } else if ((Ev->Char == L'c') || (Ev->Char == L'C')) {
      if (mCur == EM_VARS) {
        EmVarCreateDemo ();
      } else {
        EmSay (L"C creates a demo variable on the Variables page");
      }
    } else if ((Ev->Char == L's') || (Ev->Char == L'S')) {
      if (mCur == EM_VARS) {
        EmVarSaveSelected ();
      } else {
        EmSay (L"S saves the selected variable's data on the Variables page");
      }
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
EmMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  INTN  Chip;

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Chip = EmChipHit (Ev->X, Ev->Y);

      if ((UINTN)Chip != mHoverChip) {
        mHoverChip = (UINTN)Chip;
        UiInvalidateAll (mWin);
      }

      {
        BOOLEAN  Hover;

        Hover = mSaveBtnShown &&
                UiPtInRect (Ev->X, Ev->Y, mSaveBtn.X, mSaveBtn.Y, mSaveBtn.W, mSaveBtn.H);

        if (Hover != mHoverSave) {
          mHoverSave = Hover;
          UiInvalidateAll (mWin);
        }
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Ev->Buttons & GOOD_EFI_MB_LEFT) == 0) {
        break;
      }

      Chip = EmChipHit (Ev->X, Ev->Y);

      if (Chip >= 0) {
        if ((UINTN)Chip != mCur) {
          EmGotoTab ((UINTN)Chip);

          //
          // Opening the Variables page counts as a selection change: the
          // hex pane is filled from here, not from the paint routine.
          //
          EmVarDetail ();
          UiInvalidateAll (mWin);
        }

        break;
      }

      if (mSaveBtnShown &&
          UiPtInRect (Ev->X, Ev->Y, mSaveBtn.X, mSaveBtn.Y, mSaveBtn.W, mSaveBtn.H))
      {
        EmVarSaveSelected ();
        UiInvalidateAll (mWin);
        break;
      }

      if ((Ev->X < EmListW ()) && (Ev->Y >= EM_CHIP_H)) {
        INTN  Row;

        Row = (Ev->Y - EM_CHIP_H) / EM_ROW_H;

        if ((Row >= 0) && ((mTop + (UINTN)Row) < (mPicker ? mPickCount : mTab[mCur].Count))) {
          mSel = mTop + (UINTN)Row;
          EmVarDetail ();
          UiInvalidateAll (mWin);
        }
      }

      break;

    case WM_MOUSE_WHEEL:
      if (mPicker) {
        break;
      }

      if ((mCur == EM_VARS) && (Ev->X >= EmListW ())) {
        mScroll += (Ev->Wheel > 0) ? -3 : 3;
      } else {
        UINTN  Count = mTab[mCur].Count;

        if (Ev->Wheel > 0) {
          mSel = (mSel > 2) ? (mSel - 3) : 0;
        } else if ((mSel + 3) < Count) {
          mSel += 3;
        } else if (Count > 0) {
          mSel = Count - 1;
        }

        EmVarDetail ();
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
  UINTN           PrevSel;
  UINTN           PrevCur;

  DEBUG ((DEBUG_ERROR, EFIM "app started\n"));

  for (I = 0; I < EM_TAB_COUNT; I++) {
    mTab[I].Item = AllocateZeroPool (sizeof (EM_ITEM) * mTab[I].Max);

    if (mTab[I].Item == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }

  mOrder = AllocateZeroPool (EM_ORDER_MAX * sizeof (UINT16));
  mPick  = AllocateZeroPool (EM_PICK_MAX * sizeof (EM_ITEM));

  if ((mOrder == NULL) || (mPick == NULL)) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = UiConnect ();

  if (EFI_ERROR (Status) || (Ui () == NULL)) {
    DEBUG ((DEBUG_ERROR, EFIM "no shell UI (%r) - exiting\n", Status));
    return EFI_UNSUPPORTED;
  }

  //
  // Optional: pretty-printed device paths on the Boot page.
  //
  Status = gBS->LocateProtocol (
                  &gEfiDevicePathToTextProtocolGuid, NULL, (VOID **)&mDpText
                  );

  if (EFI_ERROR (Status)) {
    mDpText = NULL;
  }

  StrCpyS (mStatus, ARRAY_SIZE (mStatus), L"Scanning firmware variables ...");

  Status = Ui ()->CreateWindow (
                   Ui (), L"EfiMenu", 980, 620,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &mWin
                   );

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, EFIM "CreateWindow failed %r\n", Status));
    return Status;
  }

  EmScanAll ();
  EmVarDetail ();
  EmSay (L"EfiMenu ready - Left/Right pages, Enter apply, +/- adjust, F10 quit");
  UiInvalidateAll (mWin);

  while (!mQuit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, EFIM "UiWait failed %r - exiting\n", Status));
      break;
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        EmPaint ();
        break;

      case WM_KEY_DOWN:
        PrevSel = mSel;
        PrevCur = mCur;

        if (EmKey (&Ev)) {
          mQuit = TRUE;
        }

        if ((mSel != PrevSel) || (mCur != PrevCur)) {
          EmVarDetail ();
        }

        UiInvalidateAll (mWin);
        break;

      case WM_MOUSE_MOVE:
      case WM_MOUSE_DOWN:
      case WM_MOUSE_UP:
      case WM_MOUSE_WHEEL:
      case WM_MOUSE_LEAVE:
      case WM_MOUSE_DBLCLICK:
        EmMouse (&Ev);
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        DEBUG ((DEBUG_ERROR, EFIM "quit on event T=%x\n", Ev.Type));
        mQuit = TRUE;
        break;

      default:
        break;
    }
  }

  DEBUG ((DEBUG_ERROR, EFIM "main loop done (quit=%d)\n", (INT32)mQuit));
  Ui ()->DestroyWindow (Ui (), mWin);

  for (I = 0; I < EM_TAB_COUNT; I++) {
    if (mTab[I].Item != NULL) {
      FreePool (mTab[I].Item);
      mTab[I].Item = NULL;
    }
  }

  if (mOrder != NULL) {
    FreePool (mOrder);
  }

  if (mPick != NULL) {
    FreePool (mPick);
  }

  if (mHex != NULL) {
    FreePool (mHex);
  }

  return EFI_SUCCESS;
}
