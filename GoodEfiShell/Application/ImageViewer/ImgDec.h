/** @file
  ImgDec - internal decoder interface shared by the ImageViewer translation
  units (ImgDec.c: BMP + PNG/inflate, ImgJpeg.c: baseline JPEG).

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef __IMG_DEC_H__
#define __IMG_DEC_H__

#include <Uefi.h>

//
// One decoded picture: top-down 32-bit 0xAARRGGBB (alpha 255 when
// HasAlpha is FALSE).
//
typedef struct {
  UINT32    *Px;        // AllocatePool'd W*H pixels
  UINTN     W;
  UINTN     H;
  BOOLEAN   HasAlpha;
} IV_IMAGE;

#define IV_MAX_PIXELS  (64u * 1024u * 1024u)   // 64 Mpx ceiling
#define IV_MAX_SRC     (128u * 1024u * 1024u)  // 128 MB compressed ceiling

// ---------------------------------------------------------------------------
// Canonical Huffman table (used by both the PNG inflate and the JPEG path).
// Sym[] holds the symbols ordered by (code length, value), exactly the order
// a DHT chunk / a code-length sequence lists them.
// ---------------------------------------------------------------------------
typedef struct {
  UINTN    Counts[17];        // [1..16] codes per length
  UINTN    NumSyms;
  UINT8    Sym[288];
  INT32    MinCode[17];
  INT32    MaxCode[17];       // -1 = no code of this length
  UINTN    ValPtr[17];
  BOOLEAN  Ready;
} IV_HUFF;

typedef UINT32 (*IV_GETBIT)(VOID *Ctx);   // next bit, 0 once the stream died

VOID
EFIAPI
IvHuffBuild (
  IN OUT IV_HUFF  *T
  );

INTN
EFIAPI
IvHuffDecode (
  IN CONST IV_HUFF  *T,
  IN     IV_GETBIT  GetBit,
  IN     VOID       *Ctx
  );

// ---------------------------------------------------------------------------
// Decoders. All return EFI_SUCCESS with Img->Px allocated, or an error with
// nothing allocated. Fmt (OPTIONAL, >= 8 chars) receives a short format tag.
// ---------------------------------------------------------------------------
EFI_STATUS
IvDecodeBmp (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  );

EFI_STATUS
IvDecodePng (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  );

EFI_STATUS
IvDecodeJpeg (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  );

//
// JPEG helpers reused by nothing else today, but they live with the decoder.
//
EFI_STATUS
IvJpegIdctInit (
  VOID
  );

#endif // __IMG_DEC_H__
