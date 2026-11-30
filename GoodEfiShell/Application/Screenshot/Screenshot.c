/** @file
  Screenshot - saves the current screen to a BMP file on the first filesystem.

  Reads the whole GOP framebuffer with EfiBltVideoToBltBuffer, encodes it as an
  uncompressed 24-bit BMP and writes it to the root of the first filesystem as
  "screenshot-YYYYMMDD-HHMMSS.bmp" ("screenshot.bmp" when the RTC is broken).
  A different file name can be passed through the image load options.

  GoodEfiShell starts it from the Start menu or on the Ctrl+Alt+S hotkey.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/LoadedImage.h>

//
// BMP = 14-byte file header + 40-byte info header + 24bpp bottom-up pixels
//
#define BMP_HEADER_SIZE  54

#pragma pack(1)
typedef struct {
  UINT16  FileType;          // 'B' | 'M' << 8
  UINT32  FileSize;
  UINT32  Reserved;
  UINT32  PixelDataOffset;
  UINT32  InfoHeaderSize;    // 40
  INT32   Width;
  INT32   Height;            // positive: rows stored bottom-up
  UINT16  Planes;            // 1
  UINT16  BitCount;          // 24
  UINT32  Compression;       // BI_RGB
  UINT32  ImageSize;
  UINT32  XPixelsPerMeter;
  UINT32  YPixelsPerMeter;
  UINT32  ColorsUsed;
  UINT32  ColorsImportant;
} BMP_FILE;
#pragma pack()

// ---------------------------------------------------------------------------
// Screen capture
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
GrabScreen (
  OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL  **Pixels,
  OUT UINT32                         *Width,
  OUT UINT32                         *Height
  )
{
  EFI_STATUS                     Status;
  EFI_HANDLE                     *Handles;
  UINTN                          Count;
  UINTN                          I;
  EFI_GRAPHICS_OUTPUT_PROTOCOL   *Gop;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Buf;
  UINT32                         W;
  UINT32                         H;

  *Pixels = NULL;
  *Width  = 0;
  *Height = 0;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiGraphicsOutputProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status) || (Count == 0)) {
    return EFI_NOT_FOUND;
  }

  Gop = NULL;
  for (I = 0; I < Count; I++) {
    Status = gBS->HandleProtocol (Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);
    if (!EFI_ERROR (Status) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL)) {
      break;
    }

    Gop = NULL;
  }

  FreePool (Handles);
  if (Gop == NULL) {
    return EFI_NOT_FOUND;
  }

  W = Gop->Mode->Info->HorizontalResolution;
  H = Gop->Mode->Info->VerticalResolution;
  if ((W == 0) || (H == 0)) {
    return EFI_DEVICE_ERROR;
  }

  Buf = AllocatePool ((UINTN)W * H * sizeof (*Buf));
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Gop->Blt (
                 Gop,
                 Buf,
                 EfiBltVideoToBltBuffer,
                 0,
                 0,
                 0,
                 0,
                 W,
                 H,
                 (UINTN)W * sizeof (*Buf)
                 );
  if (EFI_ERROR (Status)) {
    FreePool (Buf);
    return Status;
  }

  *Pixels = Buf;
  *Width  = W;
  *Height = H;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// BMP encoding + file output
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
SaveBmpFile (
  IN  CONST CHAR16                         *Name,
  IN  CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Px,
  IN  UINT32                               Width,
  IN  UINT32                               Height
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE                         *Root;
  EFI_FILE                         *File;
  BMP_FILE                         Hdr;
  UINT8                            *Img;
  UINTN                            RowBytes;
  UINTN                            ImgSize;
  UINTN                            Wr;
  UINT32                           Y;
  UINT32                           X;

  RowBytes = ((UINTN)Width * 3 + 3) & ~(UINTN)3;   // rows pad to 4 bytes
  ImgSize  = RowBytes * Height;

  Status = gBS->LocateProtocol (&gEfiSimpleFileSystemProtocolGuid, NULL, (VOID **)&Fs);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Root->Open (
                   Root,
                   &File,
                   (CHAR16 *)Name,
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   0
                   );
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    return Status;
  }

  Img = AllocateZeroPool (ImgSize);
  if (Img == NULL) {
    File->Close (File);
    Root->Close (Root);
    return EFI_OUT_OF_RESOURCES;
  }

  //
  // GOP pixels are top-down BGRx; BMP wants bottom-up BGR rows.
  //
  for (Y = 0; Y < Height; Y++) {
    UINT8                                *Dst;
    CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Src;

    Dst = Img + (UINTN)(Height - 1 - Y) * RowBytes;
    Src = Px + (UINTN)Y * Width;
    for (X = 0; X < Width; X++) {
      Dst[X * 3 + 0] = Src[X].Blue;
      Dst[X * 3 + 1] = Src[X].Green;
      Dst[X * 3 + 2] = Src[X].Red;
    }
  }

  ZeroMem (&Hdr, sizeof (Hdr));
  Hdr.FileType       = (UINT16)(('M' << 8) | 'B');
  Hdr.FileSize       = (UINT32)(BMP_HEADER_SIZE + ImgSize);
  Hdr.PixelDataOffset = BMP_HEADER_SIZE;
  Hdr.InfoHeaderSize = 40;
  Hdr.Width          = (INT32)Width;
  Hdr.Height         = (INT32)Height;
  Hdr.Planes         = 1;
  Hdr.BitCount       = 24;
  Hdr.Compression    = 0;                    // BI_RGB
  Hdr.ImageSize      = (UINT32)ImgSize;

  Wr = BMP_HEADER_SIZE;
  Status = File->Write (File, &Wr, &Hdr);
  if (!EFI_ERROR (Status)) {
    Wr = ImgSize;
    Status = File->Write (File, &Wr, Img);
  }

  FreePool (Img);
  File->Close (File);
  Root->Close (Root);
  return Status;
}

// ---------------------------------------------------------------------------
// File name: load-option token wins, else a timestamped default
// ---------------------------------------------------------------------------

STATIC
VOID
BuildFileName (
  IN  EFI_HANDLE  ImageHandle,
  OUT CHAR16      *Name,
  IN  UINTN       NameMax
  )
{
  EFI_STATUS               Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  CHAR16                   *Opt;
  UINTN                    Start;
  UINTN                    End;
  EFI_TIME                 T;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (!EFI_ERROR (Status) && (Loaded->LoadOptions != NULL) &&
      (Loaded->LoadOptionsSize >= sizeof (CHAR16)))
  {
    Opt = (CHAR16 *)Loaded->LoadOptions;

    Start = 0;
    while (Opt[Start] == L' ') {
      Start++;
    }

    End = Start;
    while ((Opt[End] != L'\0') && (Opt[End] != L' ') &&
           (Opt[End] != CHAR_CARRIAGE_RETURN) && (Opt[End] != CHAR_LINEFEED))
    {
      End++;
    }

    if (End > Start) {
      End -= Start;
      if (End > NameMax - 1) {
        End = NameMax - 1;
      }

      CopyMem (Name, Opt + Start, End * sizeof (CHAR16));
      Name[End] = L'\0';
      return;
    }
  }

  if (!EFI_ERROR (gRT->GetTime (&T, NULL)) && (T.Year >= 2000)) {
    UnicodeSPrint (
      Name,
      NameMax,
      L"screenshot-%04u%02u%02u-%02u%02u%02u.bmp",
      T.Year,
      T.Month,
      T.Day,
      T.Hour,
      T.Minute,
      T.Second
      );
  } else {
    StrCpyS (Name, NameMax, L"screenshot.bmp");
  }
}

// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                     Status;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Px;
  UINT32                         Width;
  UINT32                         Height;
  CHAR16                         Name[64];

  Status = GrabScreen (&Px, &Width, &Height);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BuildFileName (ImageHandle, Name, ARRAY_SIZE (Name));
  Status = SaveBmpFile (Name, Px, Width, Height);

  FreePool (Px);
  return Status;
}
