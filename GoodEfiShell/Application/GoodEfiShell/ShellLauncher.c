/** @file
  GoodEfiShell application launcher: volume scan, root *.efi app discovery,
  launch queue and the synchronous LoadImage/StartImage path with a nested
  launch frame per app (so its windows get grouped + reclaimed on exit).

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Shell.h"
#include "EmbeddedFs.h"
#include <Guid/FileInfo.h>

// ---------------------------------------------------------------------------
// Per-frame app identity (display name + icon for taskbar buttons)
// ---------------------------------------------------------------------------

typedef struct {
  BOOLEAN            Used;
  UINTN              FrameId;
  CHAR16             Name[48];
  CONST UI_SPRITE    *Icon;
} APP_FRAME;

STATIC APP_FRAME  mAppFrames[SHELL_MAX_FRAMES];

// ---------------------------------------------------------------------------
// Small string helpers
// ---------------------------------------------------------------------------

STATIC
CHAR16
LowChar (
  IN CHAR16  C
  )
{
  // ASCII-only case folding (file names in the emulator are ASCII)
  return (CHAR16)(((C >= L'A') && (C <= L'Z')) ? (CHAR16)(C + 32) : C);
}

STATIC
BOOLEAN
EndsWithCi (
  IN CONST CHAR16  *Text,
  IN CONST CHAR16  *Suffix
  )
{
  UINTN  Lt = StrLen (Text);
  UINTN  Ls = StrLen (Suffix);
  UINTN  I;

  if (Lt < Ls) {
    return FALSE;
  }

  Text += Lt - Ls;
  for (I = 0; I < Ls; I++) {
    if (LowChar (Text[I]) != LowChar (Suffix[I])) {
      return FALSE;
    }
  }

  return TRUE;
}

// ASCII case-insensitive strcmp (<0, 0, >0); the edk2 Unicode variants
// (StriCmp / StriColl) were dropped from BaseLib in this tree.
STATIC
INTN
StriCmpCi (
  IN CONST CHAR16  *S1,
  IN CONST CHAR16  *S2
  )
{
  while ((*S1 != L'\0') && (LowChar (*S1) == LowChar (*S2))) {
    S1++;
    S2++;
  }

  return (INTN)LowChar (*S1) - (INTN)LowChar (*S2);
}

// ASCII case-insensitive strstr (edk2 StriStr was dropped from BaseLib).
STATIC
CHAR16 *
StriStrCi (
  IN CONST CHAR16  *Haystack,
  IN CONST CHAR16  *Needle
  )
{
  UINTN  Ln;
  UINTN  I;

  Ln = StrLen (Needle);

  while (*Haystack != L'\0') {
    for (I = 0; I < Ln; I++) {
      if (LowChar (Haystack[I]) != LowChar (Needle[I])) {
        break;
      }
    }

    if (I == Ln) {
      return (CHAR16 *)Haystack;
    }

    Haystack++;
  }

  return NULL;
}

STATIC
CONST CHAR16 *
BaseNameOf (
  IN CONST CHAR16  *Path
  )
{
  CONST CHAR16  *Base = Path;
  CONST CHAR16  *P    = Path;

  while (*P != L'\0') {
    if ((*P == L'\\') || (*P == L'/')) {
      Base = P + 1;
    }

    P++;
  }

  return Base;
}

//
// "FileExplorer" -> "File Explorer": a space goes in front of an uppercase
// letter that follows a lowercase one.
//
STATIC
VOID
PrettyName (
  IN  CONST CHAR16  *Src,
  OUT CHAR16        *Dst,
  IN  UINTN         DstMax
  )
{
  UINTN   i;
  UINTN   O;
  CHAR16  Prev;

  O    = 0;
  Prev = 0;

  for (i = 0; (Src[i] != L'\0') && (O + 2 < DstMax); i++) {
    CHAR16  C = Src[i];

    if ((C >= L'A') && (C <= L'Z') && (Prev >= L'a') && (Prev <= L'z')) {
      Dst[O++] = L' ';
    }

    Dst[O++] = C;
    Prev     = C;
  }

  Dst[O] = L'\0';
}

//
// One unique icon per known application.  Matched on the exact file stem
// (case-insensitive); anything else falls back to keyword guessing.
//
STATIC CONST struct {
  CONST CHAR16      *Stem;
  CONST UI_SPRITE   *Icon;
} mAppIconMap[] = {
  { L"BiosSetup",       &gIconBios      },
  { L"DiskManagement",  &gIconDrive     },
  { L"DualCommander",   &gIconPanels    },
  { L"EfiInfo",         &gIconInfo      },
  { L"EfiMenu",         &gIconListMenu  },
  { L"EfiShell",        &gIconEfiShell  },
  { L"FileExplorer",    &gIconFolder    },
  { L"Hello",           &gIconHello     },
  { L"HwInfo",          &gIconHw        },
  { L"ImageViewer",     &gIconPhoto     },
  { L"MemView",         &gIconRam       },
  { L"Screenshot",      &gIconCamera    },
  { L"Settings",        &gIconGear      },
  { L"SystemInfo",      &gIconBoard     },
  { L"Terminal",        &gIconTerm      },
  { L"TextEditor",      &gIconEdit      },
};

STATIC
CONST UI_SPRITE *
IconForBase (
  IN CONST CHAR16  *Base          // file name without extension
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_COUNT (mAppIconMap); I++) {
    if (StriCmpCi (Base, mAppIconMap[I].Stem) == 0) {
      return mAppIconMap[I].Icon;
    }
  }

  if (StriStrCi (Base, L"explorer") != NULL) {
    return &gIconFolder;
  }

  if (StriStrCi (Base, L"disk") != NULL) {
    return &gIconDrive;
  }

  if (StriStrCi (Base, L"setting") != NULL) {
    return &gIconGear;
  }

  if (StriStrCi (Base, L"term") != NULL) {
    return &gIconTerm;
  }

  if (StriStrCi (Base, L"hello") != NULL) {
    return &gIconHello;
  }

  if (StriStrCi (Base, L"info") != NULL) {
    return &gIconInfo;
  }

  return &gIconExe;
}

//
// Copy the base name of Path without the ".efi" suffix.
//
STATIC
VOID
StemOf (
  IN  CONST CHAR16  *Path,
  OUT CHAR16        *Stem,
  IN  UINTN         StemMax
  )
{
  CONST CHAR16  *Base = BaseNameOf (Path);
  UINTN         Len   = StrLen (Base);

  if ((Len >= 4) && EndsWithCi (Base, L".efi")) {
    Len -= 4;
  }

  if (Len > StemMax - 1) {
    Len = StemMax - 1;
  }

  CopyMem (Stem, Base, Len * sizeof (CHAR16));
  Stem[Len] = L'\0';
}

// ---------------------------------------------------------------------------
// Frame identity registry
// ---------------------------------------------------------------------------

STATIC
VOID
FrameRegister (
  IN UINTN         FrameId,
  IN CONST CHAR16  *Path
  )
{
  UINTN     I;
  UINTN     Free = ARRAY_COUNT (mAppFrames);
  CHAR16    Stem[64];

  for (I = 0; I < ARRAY_COUNT (mAppFrames); I++) {
    if (mAppFrames[I].Used) {
      continue;
    }

    if (Free == ARRAY_COUNT (mAppFrames)) {
      Free = I;
    }
  }

  if (Free == ARRAY_COUNT (mAppFrames)) {
    Free = 0;                                // recycle the first slot
  }

  StemOf (Path, Stem, sizeof (Stem) / sizeof (Stem[0]));
  PrettyName (Stem, mAppFrames[Free].Name, ARRAY_COUNT (mAppFrames[Free].Name));
  mAppFrames[Free].Icon     = IconForBase (Stem);
  mAppFrames[Free].FrameId  = FrameId;
  mAppFrames[Free].Used     = TRUE;
}

STATIC
VOID
FrameUnregister (
  IN UINTN  FrameId
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_COUNT (mAppFrames); I++) {
    if (mAppFrames[I].Used && (mAppFrames[I].FrameId == FrameId)) {
      mAppFrames[I].Used = FALSE;
    }
  }
}

BOOLEAN
ShellLauncherInfoForFrame (
  IN  UINTN             FrameId,
  OUT CHAR16            *Name,             // buffer >= 48
  IN  UINTN             NameMax,
  OUT CONST UI_SPRITE   **Icon             // OPTIONAL
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_COUNT (mAppFrames); I++) {
    if (mAppFrames[I].Used && (mAppFrames[I].FrameId == FrameId)) {
      UINTN  Len = StrLen (mAppFrames[I].Name);

      if (Len > NameMax - 1) {
        Len = NameMax - 1;
      }

      CopyMem (Name, mAppFrames[I].Name, Len * sizeof (CHAR16));
      Name[Len] = L'\0';

      if (Icon != NULL) {
        *Icon = mAppFrames[I].Icon;
      }

      return TRUE;
    }
  }

  return FALSE;
}

// ---------------------------------------------------------------------------
// Volume + app scan
// ---------------------------------------------------------------------------

EFI_STATUS
ShellScanVolumes (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       I;

  gShell.VolCount = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (I = 0; (I < Count) && (gShell.VolCount < SHELL_MAX_VOLS); I++) {
    gShell.Vols[gShell.VolCount].Vol = Handles[I];
    gShell.Vols[gShell.VolCount].Embedded =
      (BOOLEAN)((ShellEmbeddedVolume () != NULL) &&
                (Handles[I] == ShellEmbeddedVolume ()));
    UnicodeSPrint (
      gShell.Vols[gShell.VolCount].Label,
      sizeof (gShell.Vols[gShell.VolCount].Label),
      L"FS%d",
      (UINTN)gShell.VolCount
      );
    gShell.VolCount++;
  }

  FreePool (Handles);
  return EFI_SUCCESS;
}

STATIC
VOID
ScanVolumeRoot (
  IN UINTN  VolIndex
  )
{
  EFI_STATUS                         Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL    *Fs;
  EFI_FILE_HANDLE                    Root;
  EFI_FILE_INFO                      *Info;
  UINTN                              InfoSize;
  UINTN                              BufSize;
  CONST CHAR16                       *Name;
  UINTN                              Len;
  UINTN                              I;
  CHAR16                             Stem[64];

  Status = gBS->HandleProtocol (
                  gShell.Vols[VolIndex].Vol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  (VOID **)&Fs
                  );
  if (EFI_ERROR (Status)) {
    return;
  }

  Root = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    return;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + (256 * sizeof (CHAR16));
  Info     = NULL;
  Status   = gBS->AllocatePool (EfiRuntimeServicesData, InfoSize, (VOID **)&Info);
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    return;
  }

  for ( ; ; ) {
    BufSize = InfoSize;
    Status  = Root->Read (Root, &BufSize, Info);
    if (EFI_ERROR (Status) || (BufSize == 0)) {
      break;
    }

    if ((Info->Size < SIZE_OF_EFI_FILE_INFO) || (Info->Size > BufSize)) {
      continue;                              // malformed entry, skip
    }

    //
    // guarantee NUL termination inside the returned buffer
    //
    Name = Info->FileName;
    Len  = (Info->Size - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16);
    if ((Len > 0) && (Name[Len - 1] == L'\0')) {
      // fine
    } else if (Len > 1) {
      ((CHAR16 *)Name)[Len - 1] = L'\0';
    } else {
      continue;
    }

    Len = StrLen (Name);

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      continue;
    }

    if ((Len < 5) || !EndsWithCi (Name, L".efi")) {
      continue;
    }

    if (Len >= ARRAY_COUNT (gShell.Apps[0].FileName)) {
      continue;                              // does not fit the entry
    }

    if ((StriCmpCi (Name, L"GoodEfiShell.efi") == 0) ||
        (StriCmpCi (Name, L"GoodEfiShell-All.efi") == 0) ||
        (StriCmpCi (Name, L"BOOTX64.EFI") == 0) ||   // the all-in-one under its boot name
        (StriCmpCi (Name, L"Shell.efi") == 0)) {
      continue;                              // not ourselves, not the hosted shell
    }

    // duplicate (same volume, same file, case-insensitive)?
    {
      BOOLEAN  Dup = FALSE;

      for (I = 0; I < gShell.AppCount; I++) {
        if ((gShell.Apps[I].VolIndex == VolIndex) &&
            (StriCmpCi (gShell.Apps[I].FileName, Name) == 0))
        {
          Dup = TRUE;
          break;
        }
      }

      if (Dup) {
        continue;
      }
    }

    if (gShell.AppCount >= ARRAY_COUNT (gShell.Apps)) {
      break;
    }

    {
      SHELL_APP_ENTRY  *App = &gShell.Apps[gShell.AppCount];

      CopyMem (App->FileName, Name, (Len + 1) * sizeof (CHAR16));
      App->VolIndex = VolIndex;
      StemOf (Name, Stem, ARRAY_COUNT (Stem));
      PrettyName (Stem, App->Name, ARRAY_COUNT (App->Name));
      App->Icon = IconForBase (Stem);
      gShell.AppCount++;
    }
  }

  gBS->FreePool (Info);
  Root->Close (Root);
}

VOID
ShellScanApps (
  VOID
  )
{
  UINTN  I;
  UINTN  J;

  ShellScanVolumes ();

  gShell.AppCount = 0;
  for (I = 0; I < gShell.VolCount; I++) {
    ScanVolumeRoot (I);

    if (gShell.AppCount >= ARRAY_COUNT (gShell.Apps)) {
      break;
    }
  }

  //
  // Built-in twins of real disk files would put two identical icons in the
  // menu: keep the disk copy, drop the embedded one.
  //
  for (I = 0; I < gShell.AppCount; ) {
    if (!gShell.Vols[gShell.Apps[I].VolIndex].Embedded) {
      I++;
      continue;
    }

    for (J = 0; J < gShell.AppCount; J++) {
      if ((J != I) &&
          !gShell.Vols[gShell.Apps[J].VolIndex].Embedded &&
          (StriCmpCi (gShell.Apps[J].FileName, gShell.Apps[I].FileName) == 0))
      {
        break;
      }
    }

    if (J < gShell.AppCount) {
      for (J = I; (J + 1) < gShell.AppCount; J++) {
        gShell.Apps[J] = gShell.Apps[J + 1];
      }

      gShell.AppCount--;
    } else {
      I++;
    }
  }

  ShellUiFilterStart ();

  if (gShell.StartMenuOpen) {
    ShellDirtyAll ();
  }
}

// ---------------------------------------------------------------------------
// fsN:\path parsing
// ---------------------------------------------------------------------------

BOOLEAN
ShellParseFsPath (
  IN  CONST CHAR16  *Path,
  OUT UINTN         *VolIndex,
  OUT CHAR16        *Rest,                  // buffer >= 256
  UINTN             RestMax
  )
{
  UINTN  I;
  UINTN  Num;

  if ((Path == NULL) || (Rest == NULL) || (RestMax < 2)) {
    return FALSE;
  }

  if (((Path[0] != L'F') && (Path[0] != L'f')) ||
      ((Path[1] != L'S') && (Path[1] != L's')))
  {
    return FALSE;
  }

  I   = 2;
  Num = 0;
  while ((Path[I] >= L'0') && (Path[I] <= L'9')) {
    Num = Num * 10 + (UINTN)(Path[I] - L'0');
    if (Num >= SHELL_MAX_VOLS) {
      return FALSE;
    }

    I++;
  }

  if ((I == 2) || (Path[I] != L':')) {
    return FALSE;                            // "FS" without digits or ':'
  }

  I++;                                       // past ':'
  if (Num >= gShell.VolCount) {
    return FALSE;                            // that volume does not exist
  }

  StrCpyS (Rest, RestMax, Path + I);
  *VolIndex = Num;
  return TRUE;
}

// ---------------------------------------------------------------------------
// Queue + launch
// ---------------------------------------------------------------------------

//
// Resolve a bare file name ("BiosSetup.efi") through the scanned app list.
// The built-in embedded volume registers after the real disks, so a plain
// Vols[0] guess would never see an app that only lives inside this binary.
// App entries store plain file names, so anything with a directory part can
// never match and returns NULL.
//
STATIC
EFI_HANDLE
AppVolumeForName (
  IN CONST CHAR16  *Name
  )
{
  UINTN  I;

  for (I = 0; I < gShell.AppCount; I++) {
    if (StriCmpCi (gShell.Apps[I].FileName, Name) == 0) {
      return gShell.Vols[gShell.Apps[I].VolIndex].Vol;
    }
  }

  return NULL;
}

EFI_STATUS
ShellQueueLaunch (
  IN EFI_HANDLE   Vol,                      // OPTIONAL
  IN CONST CHAR16 *Path
  )
{
  UINTN   I;
  UINTN   Slot = ARRAY_COUNT (gShell.LaunchQueue);

  if ((Path == NULL) || (Path[0] == L'\0')) {
    return EFI_INVALID_PARAMETER;
  }

  if ((StrLen (Path) + 1) > ARRAY_COUNT (gShell.LaunchQueue[0].Path)) {
    return EFI_INVALID_PARAMETER;
  }

  for (I = 0; I < ARRAY_COUNT (gShell.LaunchQueue); I++) {
    if (!gShell.LaunchQueue[I].Used) {
      Slot = I;
      break;
    }
  }

  if (Slot == ARRAY_COUNT (gShell.LaunchQueue)) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (Vol == NULL) {
    UINTN   VolIdx;
    CHAR16  Rest[256];

    if (ShellParseFsPath (Path, &VolIdx, Rest, ARRAY_COUNT (Rest))) {
      Vol  = gShell.Vols[VolIdx].Vol;
      Path = Rest;
    } else {
      Vol = AppVolumeForName (Path);
      if (Vol == NULL) {
        if (gShell.VolCount > 0) {
          Vol = gShell.Vols[0].Vol;          // relative paths -> first volume
        } else {
          return EFI_NOT_FOUND;
        }
      }
    }
  }

  gShell.LaunchQueue[Slot].Vol  = Vol;
  StrCpyS (gShell.LaunchQueue[Slot].Path, ARRAY_COUNT (gShell.LaunchQueue[Slot].Path), Path);
  gShell.LaunchQueue[Slot].Used = TRUE;
  return EFI_SUCCESS;
}

EFI_STATUS
ShellDoLaunch (
  IN EFI_HANDLE             Vol,            // OPTIONAL
  IN CONST CHAR16           *Path,
  IN CONST CHAR16           *LoadOptions,   // OPTIONAL, caller keeps it alive
  OUT GOOD_EFI_UI_WINDOW       *FirstWindow    // OPTIONAL
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 UseVol;
  EFI_HANDLE                 Image;
  EFI_DEVICE_PATH            *FilePath;
  EFI_LOADED_IMAGE_PROTOCOL  *Child;
  CHAR16                     Local[256];
  CHAR16                     Msg[320];
  CHAR16                     Base[64];
  UINTN                      VolIdx;
  UINTN                      FrameId;
  UINTN                      ExitDataSize;
  CHAR16                     *ExitData;
  if (FirstWindow != NULL) {
    *FirstWindow = NULL;
  }

  if ((Path == NULL) || (Path[0] == L'\0')) {
    return EFI_INVALID_PARAMETER;
  }

  StrCpyS (Local, ARRAY_COUNT (Local), Path);
  UseVol = Vol;

  if (UseVol == NULL) {
    CHAR16  Rest[256];

    if (ShellParseFsPath (Local, &VolIdx, Rest, ARRAY_COUNT (Rest))) {
      UseVol = gShell.Vols[VolIdx].Vol;
      StrCpyS (Local, ARRAY_COUNT (Local), Rest);
    } else {
      // bare name: prefer the scanned app list (embedded volume included)
      UseVol = AppVolumeForName (Local);
      if (UseVol == NULL) {
        if (gShell.VolCount > 0) {
          UseVol = gShell.Vols[0].Vol;
        } else {
          return EFI_NOT_FOUND;
        }
      }
    }
  }

  StemOf (Local, Base, ARRAY_COUNT (Base));

  FilePath = FileDevicePath (UseVol, Local);
  if (FilePath == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Image = NULL;
  Status = gBS->LoadImage (FALSE, gImageHandle, FilePath, NULL, 0, &Image);
  FreePool (FilePath);

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "GES: launch %s LoadImage=%r\n", Base, Status));
    UnicodeSPrint (
      Msg, sizeof (Msg),
      L"\"%s\" could not be loaded.\n\nThe file may not be an EFI application (%r).",
      Base, Status
      );
    ShellMessageBox (NULL, L"GoodEfiShell", Msg, GOOD_EFI_MB_OK, NULL);
    return Status;
  }

  FrameId = gShell.NextFrameId++;
  FrameRegister (FrameId, Local);

  //
  // Command-line options for the child, exactly as the UEFI shell would hand
  // them over: the caller's buffer stays valid while we block in StartImage.
  //
  if (LoadOptions != NULL) {
    Child = NULL;

    if (!EFI_ERROR (gBS->HandleProtocol (Image, &gEfiLoadedImageProtocolGuid, (VOID **)&Child)) &&
        (Child != NULL))
    {
      Child->LoadOptions     = (VOID *)(UINTN)LoadOptions;
      Child->LoadOptionsSize = (UINT32)StrSize (LoadOptions);
    }
  }

  ShellPushFrame (FrameId);

  ExitData     = NULL;
  ExitDataSize = 0;
  Status       = gBS->StartImage (Image, &ExitDataSize, &ExitData);
  if ((ExitData != NULL) && (ExitDataSize != 0)) {
    gBS->FreePool (ExitData);
  }

  ShellPopFrame ();
  FrameUnregister (FrameId);
  ShellProtocolPurgeFrame (FrameId);

  if (EFI_ERROR (Status) && (Status != EFI_ABORTED) && !gShell.ExitRequested) {
    UnicodeSPrint (
      Msg, sizeof (Msg),
      L"\"%s\" reported an error:\n\n%r",
      Base, Status
      );
    ShellMessageBox (NULL, L"GoodEfiShell", Msg, GOOD_EFI_MB_OK, NULL);
  }

  return Status;
}

CONST UI_SPRITE *
ShellIconForFile (
  IN CONST CHAR16  *FileName
  )
{
  CHAR16  Stem[64];

  if (FileName == NULL) {
    return &gIconExe;
  }

  StemOf (FileName, Stem, ARRAY_COUNT (Stem));
  return IconForBase (Stem);
}
