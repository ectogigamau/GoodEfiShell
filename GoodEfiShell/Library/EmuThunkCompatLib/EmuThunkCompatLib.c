/** @file
  EmuThunkLib instance that tolerates running outside the EmulatorPkg host.

  EmulatorPkg's DxeEmuLib constructor asserts on the gEmuThunkProtocolGuid HOB,
  which only exists when the image is launched by WinHost. On real firmware
  (QEMU/OVMF, hardware) the HOB is absent and the ASSERT crashes the image
  before its entry point runs. This instance probes for the HOB instead:

    - WinHost: HOB found  -> gEmuThunk is cached, DEBUG()/Print() keep flowing
                 to the host's stderr through DxeEmuStdErrSerialPortLib.
    - QEMU/UEFI: no HOB   -> gEmuThunk stays NULL; every consumer in this tree
                 (DxeEmuStdErrSerialPortLib) is NULL-safe and drops output.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/EmuThunkLib.h>
#include <Library/BaseMemoryLib.h>

EMU_THUNK_PROTOCOL  *gEmuThunk = NULL;

/**
  Cache the EMU thunk pointer when the image runs under the EmulatorPkg host.

  @param  ImageHandle   The firmware allocated handle for the EFI image.
  @param  SystemTable   A pointer to the EFI System Table.

  @retval EFI_SUCCESS   Always; a missing HOB just means "not the host".

**/
EFI_STATUS
EFIAPI
DxeEmuLibConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HOB_GUID_TYPE  *GuidHob;

  GuidHob = GetFirstGuidHob (&gEmuThunkProtocolGuid);
  if ((GuidHob == NULL) ||
      (GuidHob->Header.HobLength <= sizeof (EFI_HOB_GUID_TYPE))) {
    gEmuThunk = NULL;
    return EFI_SUCCESS;
  }

  gEmuThunk = (EMU_THUNK_PROTOCOL *)(*(UINTN *)(GET_GUID_HOB_DATA (GuidHob)));
  return EFI_SUCCESS;
}

/**
  Search the EMU IO thunk database for a matching protocol instance.

  @param  Protocol  Protocol GUID to search for.
  @param  Instance  Instance number to search for.

  @retval NULL   Not the EmulatorPkg host, or no matching instance.
  @retval other  The matching EMU_IO_THUNK_PROTOCOL.

**/
EMU_IO_THUNK_PROTOCOL *
EFIAPI
GetIoThunkInstance (
  IN  EFI_GUID  *Protocol,
  IN  UINTN     Instance
  )
{
  EFI_STATUS             Status;
  EMU_IO_THUNK_PROTOCOL  *EmuIoThunk;

  if (gEmuThunk == NULL) {
    return NULL;
  }

  for (Status = EFI_SUCCESS, EmuIoThunk = NULL; !EFI_ERROR (Status); ) {
    Status = gEmuThunk->GetNextProtocol (FALSE, &EmuIoThunk);
    if (EFI_ERROR (Status)) {
      break;
    }

    if (EmuIoThunk->Instance == Instance) {
      if (CompareGuid (EmuIoThunk->Protocol, Protocol)) {
        return EmuIoThunk;
      }
    }
  }

  return NULL;
}
