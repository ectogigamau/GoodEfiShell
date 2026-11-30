/** @file
  ImgDec.c - canonical Huffman tables, the DEFLATE (inflate) decoder and the
  BMP / PNG demuxers for ImageViewer. No external libraries: the platform
  tree carries no PNG/BMP support libs, so everything is self contained and
  UEFI-safe (no libc, no FP in the hot path).

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include "ImgDec.h"

// 0x00RRGGBB, alpha added by the caller.
#define UI_RGB_LOCAL(r, g, b)  ((((UINT32)(r)) << 16) | (((UINT32)(g)) << 8) | (UINT32)(b))

// ---------------------------------------------------------------------------
// Canonical Huffman
// ---------------------------------------------------------------------------
VOID
EFIAPI
IvHuffBuild (
  IN OUT IV_HUFF  *T
  )
{
  UINT32  Code;
  UINTN   L;
  UINTN   K;

  Code = 0;
  K    = 0;

  for (L = 1; L <= 16; L++) {
    T->ValPtr[L] = K;

    if (T->Counts[L] == 0) {
      T->MinCode[L] = 0;
      T->MaxCode[L] = -1;
    } else {
      T->MinCode[L] = (INT32)Code;
      T->MaxCode[L] = (INT32)(Code + T->Counts[L] - 1);
      K += T->Counts[L];
    }

    Code = (UINT32)((Code + T->Counts[L]) << 1);
  }

  T->NumSyms = K;
  T->Ready   = TRUE;
}

INTN
EFIAPI
IvHuffDecode (
  IN CONST IV_HUFF  *T,
  IN     IV_GETBIT  GetBit,
  IN     VOID       *Ctx
  )
{
  UINT32  Code;
  UINTN   Len;

  Code = GetBit (Ctx);
  Len  = 1;

  while ((INT32)Code > T->MaxCode[Len]) {
    Code = (Code << 1) | GetBit (Ctx);
    Len++;

    if (Len > 16) {
      return -1;              // corrupt / exhausted
    }
  }

  return (INTN)T->Sym[T->ValPtr[Len] + Code - T->MinCode[Len]];
}

// ---------------------------------------------------------------------------
// DEFLATE (RFC 1951) over a zlib wrapper (RFC 1950) - PNG IDAT payload.
// ---------------------------------------------------------------------------
typedef struct {
  CONST UINT8  *In;
  UINTN        InLen;
  UINTN        InPos;
  UINT8        *Out;
  UINTN        OutCap;
  UINTN        OutPos;
  UINT32       BitBuf;
  UINTN        BitCnt;
  BOOLEAN      Err;
} ZIN;

STATIC
UINT32
EFIAPI
ZBit (
  IN VOID  *C
  )
{
  ZIN  *Z = (ZIN *)C;

  UINT32  V;

  if (Z->BitCnt == 0) {
    if (Z->InPos >= Z->InLen) {
      Z->Err = TRUE;
      return 0;
    }

    Z->BitBuf = Z->In[Z->InPos++];
    Z->BitCnt = 8;
  }

  //
  // Deflate packs bit strings starting at the least significant bit of each
  // byte (RFC 1951 3.1) - hand out the LSB first.
  //
  V = Z->BitBuf & 1;
  Z->BitBuf >>= 1;
  Z->BitCnt--;
  return V;
}

// Multi-bit values (extra bits, HLIT, ...) are little endian bit order too.
STATIC
UINT32
ZBits (
  IN ZIN   *Z,
  IN UINTN N
  )
{
  UINT32  V;
  UINTN   I;

  V = 0;

  for (I = 0; I < N; I++) {
    V |= ZBit (Z) << I;
  }

  return V;
}

STATIC CONST UINTN  mLenBase  [29] = {
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
  35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
STATIC CONST UINTN  mLenExtra [29] = {
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
STATIC CONST UINTN  mDistBase [30] = {
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
  257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193,
  12289, 16385, 24577
};
STATIC CONST UINTN  mDistExtra[30] = {
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
STATIC CONST UINT8  mClenOrder[19] = {
  16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

STATIC
EFI_STATUS
ZBlock (
  IN OUT ZIN       *Z,
  IN     IV_HUFF   *Lit,
  IN     IV_HUFF   *Dist
  )
{
  INTN   Sym;
  UINTN  Len;
  UINTN  Dist2;
  UINTN  I;

  for ( ; ; ) {
    Sym = IvHuffDecode (Lit, ZBit, Z);

    if (Z->Err || (Sym < 0)) {
      return EFI_COMPROMISED_DATA;
    }

    if (Sym < 256) {
      if (Z->OutPos >= Z->OutCap) {
        return EFI_VOLUME_FULL;
      }

      Z->Out[Z->OutPos++] = (UINT8)Sym;
      continue;
    }

    if (Sym == 256) {
      return EFI_SUCCESS;                      // end of block
    }

    Sym -= 257;

    if (Sym >= 29) {
      return EFI_COMPROMISED_DATA;
    }

    Len = mLenBase[Sym] + ZBits (Z, mLenExtra[Sym]);

    Sym = IvHuffDecode (Dist, ZBit, Z);

    if (Z->Err || (Sym < 0) || (Sym > 29)) {
      return EFI_COMPROMISED_DATA;
    }

    Dist2 = mDistBase[Sym] + ZBits (Z, mDistExtra[Sym]);

    if ((Dist2 == 0) || (Dist2 > Z->OutPos) || (Len > (Z->OutCap - Z->OutPos))) {
      return EFI_COMPROMISED_DATA;
    }

    for (I = 0; I < Len; I++) {
      Z->Out[Z->OutPos] = Z->Out[Z->OutPos - Dist2];
      Z->OutPos++;
    }
  }
}

STATIC
EFI_STATUS
IvInflate (
  IN  CONST UINT8  *In,
  IN  UINTN        InLen,
  OUT UINT8        *Out,
  IN  UINTN        OutCap,
  OUT UINTN        *OutPos
  )
{
  ZIN       Z;
  IV_HUFF   Lit;
  IV_HUFF   Dist;
  IV_HUFF   Clen;
  UINT8     Lens[320];
  UINT8     ClenLens[19];
  UINTN     I;
  UINTN     N;
  UINTN     Len;
  UINTN     Nlit;
  UINTN     Ndist;
  UINTN     Nclen;
  UINTN     Prev;
  UINT32    Bfinal;
  UINT32    Btype;
  EFI_STATUS  Status;

  if ((InLen < 2) || ((In[0] & 0x0F) != 8) || (((UINTN)In[0] * 256 + In[1]) % 31 != 0)) {
    return EFI_COMPROMISED_DATA;
  }

  ZeroMem (&Z, sizeof (Z));
  Z.In     = In;
  Z.InLen  = InLen;
  Z.Out    = Out;
  Z.OutCap = OutCap;

  I = 2;

  if ((In[1] & BIT5) != 0) {
    I += 4;                                    // FDICT not produced by PNG
  }

  Z.InPos = I;

  for ( ; ; ) {
    Bfinal = ZBit (&Z);
    Btype  = ZBits (&Z, 2);

    if (Z.Err) {
      return EFI_COMPROMISED_DATA;
    }

    if (Btype == 0) {
      UINT32  L2;
      UINT32  Nl;

      // stored block: skip to byte boundary, LEN NLEN data
      Z.BitBuf = 0;
      Z.BitCnt = 0;

      if ((Z.InPos + 4) > InLen) {
        return EFI_COMPROMISED_DATA;
      }

      Nl = (UINTN)Z.In[Z.InPos] | ((UINTN)Z.In[Z.InPos + 1] << 8);
      L2 = (UINTN)Z.In[Z.InPos + 2] | ((UINTN)Z.In[Z.InPos + 3] << 8);
      Z.InPos += 4;

      if ((Nl ^ (L2 ^ 0xFFFFu)) != 0) {
        return EFI_COMPROMISED_DATA;
      }

      if ((Z.InPos + Nl) > InLen) {
        return EFI_COMPROMISED_DATA;
      }

      if (Nl > (OutCap - Z.OutPos)) {
        return EFI_VOLUME_FULL;
      }

      CopyMem (Out + Z.OutPos, In + Z.InPos, Nl);
      Z.OutPos += Nl;
      Z.InPos  += Nl;
      continue;
    }

    if (Btype == 1) {
      // fixed Huffman (RFC 1951 3.2.6)
      ZeroMem (&Lit, sizeof (Lit));
      ZeroMem (&Dist, sizeof (Dist));

      Lit.Counts[7] = 24;
      Lit.Counts[8] = 152;
      Lit.Counts[9] = 112;
      N = 0;

      for (I = 256; I <= 279; I++) {
        Lit.Sym[N++] = (UINT8)I;               // length 7
      }

      for (I = 0; I <= 143; I++) {
        Lit.Sym[N++] = (UINT8)I;               // length 8, low group
      }

      for (I = 280; I <= 287; I++) {
        Lit.Sym[N++] = (UINT8)I;               // length 8, high group
      }

      for (I = 144; I <= 255; I++) {
        Lit.Sym[N++] = (UINT8)I;               // length 9
      }

      Dist.Counts[5] = 32;

      for (I = 0; I < 32; I++) {
        Dist.Sym[I] = (UINT8)I;
      }

      IvHuffBuild (&Lit);
      IvHuffBuild (&Dist);
    } else if (Btype == 2) {
      // dynamic Huffman
      Nlit  = ZBits (&Z, 5) + 257;
      Ndist = ZBits (&Z, 5) + 1;
      Nclen = ZBits (&Z, 4) + 4;

      if ((Nlit > 288) || (Ndist > 32) || (Nclen > 19)) {
        return EFI_COMPROMISED_DATA;
      }

      //
      // Code-length code: lengths are listed at the mClenOrder positions;
      // the symbol alphabet is 0..18, codes canonical by (length, value).
      //
      ZeroMem (&Clen, sizeof (Clen));

      for (I = 0; I < 19; I++) {
        ClenLens[I] = 0;
      }

      for (I = 0; I < Nclen; I++) {
        ClenLens[mClenOrder[I]] = (UINT8)ZBits (&Z, 3);
      }

      for (I = 0; I < 19; I++) {
        Clen.Counts[ClenLens[I]]++;
      }

      N = 0;

      for (Len = 1; Len <= 7; Len++) {
        for (I = 0; I < 19; I++) {
          if (ClenLens[I] == Len) {
            Clen.Sym[N++] = (UINT8)I;
          }
        }
      }

      IvHuffBuild (&Clen);

      N   = 0;
      Prev = 0;

      while (N < (Nlit + Ndist)) {
        INTN  S = IvHuffDecode (&Clen, ZBit, &Z);

        if (Z.Err || (S < 0)) {
          return EFI_COMPROMISED_DATA;
        }

        if (S < 16) {
          Lens[N++] = (UINT8)S;
          Prev      = (UINTN)S;
        } else if (S == 16) {
          UINTN  R = 3 + ZBits (&Z, 2);

          if ((Prev == 0) || (N + R > Nlit + Ndist)) {
            return EFI_COMPROMISED_DATA;
          }

          while (R-- > 0) {
            Lens[N++] = (UINT8)Prev;
          }
        } else if (S == 17) {
          UINTN  R = 3 + ZBits (&Z, 3);

          if (N + R > Nlit + Ndist) {
            return EFI_COMPROMISED_DATA;
          }

          while (R-- > 0) {
            Lens[N++] = 0;
          }

          Prev = 0;
        } else {
          UINTN  R = 11 + ZBits (&Z, 7);

          if (N + R > Nlit + Ndist) {
            return EFI_COMPROMISED_DATA;
          }

          while (R-- > 0) {
            Lens[N++] = 0;
          }

          Prev = 0;
        }
      }

      ZeroMem (&Lit, sizeof (Lit));
      ZeroMem (&Dist, sizeof (Dist));

      for (I = 0; I < Nlit; I++) {
        Lit.Counts[Lens[I]]++;
      }

      for (I = Nlit; I < Nlit + Ndist; I++) {
        Dist.Counts[Lens[I]]++;
      }

      N = 0;

      for (I = 0; I < Nlit; I++) {
        if (Lens[I] != 0) {
          Lit.Sym[N++] = (UINT8)I;
        }
      }

      for (I = Nlit; I < Nlit + Ndist; I++) {
        if (Lens[I] != 0) {
          Dist.Sym[N++] = (UINT8)(I - Nlit);
        }
      }

      IvHuffBuild (&Lit);
      IvHuffBuild (&Dist);
    } else {
      return EFI_COMPROMISED_DATA;
    }

    Status = ZBlock (&Z, &Lit, &Dist);

    if (EFI_ERROR (Status)) {
      return Status;
    }

    if (Bfinal != 0) {
      break;
    }
  }

  *OutPos = Z.OutPos;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// PNG (non-interlaced): gray / RGB / palette / gray+alpha / RGBA, tRNS.
// ---------------------------------------------------------------------------
#define PNG_U32BE(p)  (((UINT32)(p)[0] << 24) | ((UINT32)(p)[1] << 16) | ((UINT32)(p)[2] << 8) | (UINT32)(p)[3])
#define PNG_U16BE(p)  ((UINTN)(((p)[0] << 8) | (p)[1]))

STATIC
UINTN
PngPaeth (
  IN UINTN  A,
  IN UINTN  B,
  IN UINTN  C
  )
{
  UINTN  P;
  UINTN  Pa;
  UINTN  Pb;
  UINTN  Pc;

  P  = A + B - C;
  Pa = (P > A) ? (P - A) : (A - P);
  Pb = (P > B) ? (P - B) : (B - P);
  Pc = (P > C) ? (P - C) : (C - P);

  if ((Pa <= Pb) && (Pa <= Pc)) {
    return A;
  }

  return (Pb <= Pc) ? B : C;
}

// Undo the per-scanline PNG filters in place. Raw holds (1 + RowBytes) per
// line, Bpp is bytes per pixel (min 1).
STATIC
EFI_STATUS
PngUnfilter (
  IN OUT UINT8  *Raw,
  IN     UINTN  RowBytes,
  IN     UINTN  Bpp,
  IN     UINTN  Height
  )
{
  UINTN   Y;
  UINTN   I;
  UINT8   *Row;
  UINT8   *Prev;
  UINTN   A;
  UINTN  BB;
  UINTN  C;

  for (Y = 0; Y < Height; Y++) {
    Row  = Raw + Y * (RowBytes + 1) + 1;
    Prev = (Y == 0) ? NULL : (Row - (RowBytes + 1));

    switch (Raw[Y * (RowBytes + 1)]) {
      case 0:
        break;

      case 1:                          // Sub
        for (I = RowBytes; I-- > 0; ) {
          if (I >= Bpp) {
            Row[I] = (UINT8)(Row[I] + Row[I - Bpp]);
          }
        }

        break;

      case 2:                          // Up
        if (Prev != NULL) {
          for (I = 0; I < RowBytes; I++) {
            Row[I] = (UINT8)(Row[I] + Prev[I]);
          }
        }

        break;

      case 3:                          // Average
        for (I = 0; I < RowBytes; I++) {
          A = (I >= Bpp) ? Row[I - Bpp] : 0;
          BB = (Prev != NULL) ? Prev[I] : 0;
          Row[I] = (UINT8)(Row[I] + ((A + BB) >> 1));
        }

        break;

      case 4:                          // Paeth
        for (I = 0; I < RowBytes; I++) {
          A  = (I >= Bpp) ? Row[I - Bpp] : 0;
          BB = (Prev != NULL) ? Prev[I] : 0;
          C  = (Prev != NULL && I >= Bpp) ? Prev[I - Bpp] : 0;
          Row[I] = (UINT8)(Row[I] + PngPaeth (A, BB, C));
        }

        break;

      default:
        return EFI_COMPROMISED_DATA;
    }
  }

  return EFI_SUCCESS;
}

// Sample value of one gray/palette element at index X with BitDepth 1/2/4/8.
STATIC
UINTN
PngSample (
  IN CONST UINT8  *Row,
  IN UINTN        X,
  IN UINTN        BitDepth
  )
{
  UINTN  Bit;
  UINTN  Mask;

  if (BitDepth == 8) {
    return Row[X];
  }

  Bit  = X * BitDepth;
  Mask = (1u << BitDepth) - 1;
  return ((UINTN)Row[Bit >> 3] >> (8 - (INTN)BitDepth - (INTN)(Bit & 7))) & Mask;
}

// Scale a gray/palette sample of the given depth to 0..255.
STATIC
UINTN
PngScale (
  IN UINTN  V,
  IN UINTN  BitDepth
  )
{
  if (BitDepth == 16) {
    return V >> 8;
  }

  if (BitDepth == 8) {
    return V;
  }

  return (V * 255) / ((1u << BitDepth) - 1);
}

EFI_STATUS
IvDecodePng (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  )
{
  STATIC CONST UINT8  mSig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };

  UINTN        Pos;
  UINTN        IdatTotal;
  UINTN        IdatPos;
  UINT8        *Idat;
  UINT8        *Raw;
  UINT8        *RawRt;
  UINT32       *Px;
  UINTN        W;
  UINTN        H;
  UINTN        Bd;
  UINTN        Ct;
  UINTN        Ch;
  UINTN        RowBytes;
  UINTN        Bpp;
  UINTN        Inflated;
  UINTN        X;
  UINTN        Y;
  UINT8        Pal[768];
  UINTN        PalN;
  UINT8        Trns[256];
  UINTN        TrnsLen;
  UINTN        KeyR;
  UINTN        KeyG;
  UINTN        KeyB;
  BOOLEAN      HasKey;
  BOOLEAN      HasAlpha;
  UINT32       Color;
  UINTN        A2;
  UINTN        Idx;
  UINTN        V;
  EFI_STATUS   Status;

  if ((Size < 8) || (CompareMem (Data, mSig, 8) != 0)) {
    return EFI_UNSUPPORTED;
  }

  W = 0;
  H = 0;
  Bd        = 0;
  Ct        = 0xFF;
  PalN      = 0;
  TrnsLen   = 0;
  KeyR      = 0;
  KeyG      = 0;
  KeyB      = 0;
  HasKey    = FALSE;
  IdatTotal = 0;

  //
  // Pass 1: header + palette + total IDAT size.
  //
  for (Pos = 8; (Pos + 8) <= Size; ) {
    UINTN  Len = PNG_U32BE (Data + Pos);

    if (Len > Size - (Pos + 8)) {
      return EFI_COMPROMISED_DATA;
    }

    if (CompareMem (Data + Pos + 4, "IHDR", 4) == 0) {
      if ((Len < 13) || (Pos != 8)) {
        return EFI_COMPROMISED_DATA;
      }

      W  = PNG_U32BE (Data + Pos + 8);
      H  = PNG_U32BE (Data + Pos + 12);
      Bd = Data[Pos + 16];
      Ct = Data[Pos + 17];

      if ((Data[Pos + 18] != 0) || (Data[Pos + 19] != 0) || (Data[Pos + 20] != 0)) {
        return EFI_UNSUPPORTED;              // compression/filter/interlace
      }

      if ((W == 0) || (H == 0) || (W > 16383) || (H > 16383) || ((W * H) > IV_MAX_PIXELS)) {
        return EFI_VOLUME_FULL;
      }

      Ch = 0;

      switch (Ct) {
        case 0:  Ch = 1; break;
        case 2:  Ch = 3; break;
        case 3:  Ch = 1; break;
        case 4:  Ch = 2; break;
        case 6:  Ch = 4; break;
        default: return EFI_UNSUPPORTED;
      }

      if (Ct == 3) {
        if ((Bd != 1) && (Bd != 2) && (Bd != 4) && (Bd != 8)) {
          return EFI_UNSUPPORTED;
        }
      } else if ((Bd != 8) && (Bd != 16) && ((Ct != 0) || ((Bd != 1) && (Bd != 2) && (Bd != 4)))) {
        return EFI_UNSUPPORTED;
      }
    } else if (CompareMem (Data + Pos + 4, "PLTE", 4) == 0) {
      PalN = (Len > sizeof (Pal)) ? sizeof (Pal) : Len;
      CopyMem (Pal, Data + Pos + 8, PalN);
    } else if (CompareMem (Data + Pos + 4, "tRNS", 4) == 0) {
      TrnsLen = (Len > sizeof (Trns)) ? sizeof (Trns) : Len;
      CopyMem (Trns, Data + Pos + 8, TrnsLen);
    } else if (CompareMem (Data + Pos + 4, "IDAT", 4) == 0) {
      IdatTotal += Len;
    } else if (CompareMem (Data + Pos + 4, "IEND", 4) == 0) {
      break;
    }

    Pos += 8 + Len + 4;
  }

  if ((Ct == 0xFF) || (IdatTotal == 0)) {
    return EFI_COMPROMISED_DATA;
  }

  if (Ct == 3) {
    Ch = 1;
  }

  RowBytes = (W * Ch * Bd + 7) / 8;
  Bpp      = (Ch * Bd) / 8;

  if (Bpp < 1) {
    Bpp = 1;
  }

  RawRt = AllocatePool ((RowBytes + 1) * H);
  Idat  = AllocatePool (IdatTotal);

  if ((RawRt == NULL) || (Idat == NULL)) {
    if (RawRt != NULL) {
      FreePool (RawRt);
    }

    if (Idat != NULL) {
      FreePool (Idat);
    }

    return EFI_OUT_OF_RESOURCES;
  }

  //
  // Gather the IDAT chunks into one zlib stream.
  //
  IdatPos = 0;

  for (Pos = 8; (Pos + 8) <= Size; ) {
    UINTN  Len = PNG_U32BE (Data + Pos);

    if (CompareMem (Data + Pos + 4, "IDAT", 4) == 0) {
      CopyMem (Idat + IdatPos, Data + Pos + 8, Len);
      IdatPos += Len;
    } else if (CompareMem (Data + Pos + 4, "IEND", 4) == 0) {
      break;
    }

    Pos += 8 + Len + 4;
  }

  Status = IvInflate (Idat, IdatTotal, RawRt, (RowBytes + 1) * H, &Inflated);
  FreePool (Idat);

  if (EFI_ERROR (Status) || (Inflated < (RowBytes + 1) * H)) {
    FreePool (RawRt);
    return EFI_COMPROMISED_DATA;
  }

  Raw = RawRt;

  Status = PngUnfilter (Raw, RowBytes, Bpp, H);

  if (EFI_ERROR (Status)) {
    FreePool (Raw);
    return Status;
  }

  Px = AllocatePool (W * H * sizeof (UINT32));

  if (Px == NULL) {
    FreePool (Raw);
    return EFI_OUT_OF_RESOURCES;
  }

  HasAlpha = FALSE;

  //
  // tRNS on gray / RGB is a color key stored as 16-bit big-endian samples
  // (values below 16-bit sit in the low byte). Keep the 8-bit form the
  // pixel loop produces.
  //
  if ((Ct == 0) || (Ct == 2)) {
    if (TrnsLen > 0) {
      HasKey = TRUE;
      KeyR   = (Bd == 16) ? (TrnsLen >= 1 ? Trns[0] : 0) : PngScale (Trns[1], Bd);
      KeyG   = (Ct == 2) ? ((Bd == 16) ? (TrnsLen >= 3 ? Trns[2] : 0) : PngScale (Trns[3], Bd)) : KeyR;
      KeyB   = (Ct == 2) ? ((Bd == 16) ? (TrnsLen >= 5 ? Trns[4] : 0) : PngScale (Trns[5], Bd)) : KeyR;
    }
  }

  for (Y = 0; Y < H; Y++) {
    UINT8  *RowP = Raw + Y * (RowBytes + 1) + 1;

    for (X = 0; X < W; X++) {
      A2    = 255;
      Color = 0;

      switch (Ct) {
        case 0:                        // gray
          V = PngScale (PngSample (RowP, X, Bd), Bd);
          if (HasKey && (V == KeyR)) {
            A2 = 0;
          }

          Color = UI_RGB_LOCAL ((UINT32)V, (UINT32)V, (UINT32)V);
          break;

        case 2:                        // RGB
          V = (Bd == 16) ? RowP[X * 6] : RowP[X * 3];
          Color = UI_RGB_LOCAL ((UINT32)V,
                                (UINT32)((Bd == 16) ? RowP[X * 6 + 2] : RowP[X * 3 + 1]),
                                (UINT32)((Bd == 16) ? RowP[X * 6 + 4] : RowP[X * 3 + 2]));

          if (HasKey &&
              (((Color >> 16) & 0xFF) == KeyR) &&
              (((Color >> 8) & 0xFF) == KeyG) &&
              ((Color & 0xFF) == KeyB))
          {
            A2 = 0;
          }

          break;

        case 3:                        // palette
          Idx = PngSample (RowP, X, Bd);

          if (Idx * 3 + 2 < PalN) {
            Color = UI_RGB_LOCAL (Pal[Idx * 3], Pal[Idx * 3 + 1], Pal[Idx * 3 + 2]);
          }

          if ((Idx < TrnsLen) && (Trns[Idx] != 255)) {
            A2 = Trns[Idx];
          }

          break;

        case 4:                        // gray + alpha (8/16)
          V = (Bd == 16) ? RowP[X * 4] : RowP[X * 2];

          if (Bd == 16) {
            A2 = RowP[X * 4 + 2];
          } else {
            A2 = RowP[X * 2 + 1];
          }

          Color = UI_RGB_LOCAL ((UINT32)V, (UINT32)V, (UINT32)V);
          break;

        case 6:                        // RGBA (8/16)
          V = (Bd == 16) ? RowP[X * 8] : RowP[X * 4];
          A2 = (Bd == 16) ? RowP[X * 8 + 6] : RowP[X * 4 + 3];
          Color = UI_RGB_LOCAL ((UINT32)V,
                           (UINT32)((Bd == 16) ? RowP[X * 8 + 2] : RowP[X * 4 + 1]),
                           (UINT32)((Bd == 16) ? RowP[X * 8 + 4] : RowP[X * 4 + 2]));
          break;

        default:
          break;
      }

      if ((Ct == 0) || (Ct == 2)) {
        A2 = (A2 == 0) ? 0u : 255u;
      }

      if (A2 != 255) {
        HasAlpha = TRUE;
      }

      Px[Y * W + X] = Color | ((UINT32)A2 << 24);
    }
  }

  FreePool (Raw);

  Img->Px       = Px;
  Img->W        = W;
  Img->H        = H;
  Img->HasAlpha = HasAlpha;
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// BMP: BI_RGB 1/4/8/16/24/32 (16 as 5-5-5), BI_BITFIELDS 16/32, RLE8/RLE4,
// bottom-up and top-down, and PNG/JPEG payloads wrapped in a BMP.
// ---------------------------------------------------------------------------
#define BMP_U32(p)  ((UINTN)(p)[0] | ((UINTN)(p)[1] << 8) | ((UINTN)(p)[2] << 16) | ((UINTN)(p)[3] << 24))
#define BMP_S32(p)  ((INT32)BMP_U32 (p))
#define BMP_U16(p)  ((UINTN)(p)[0] | ((UINTN)(p)[1] << 8))

#define BI_RGB        0
#define BI_RLE8       1
#define BI_RLE4       2
#define BI_BITFIELDS  3
#define BI_PNG_WRAP1  0x2047504A         // 'JPG ' little endian
#define BI_PNG_WRAP2  0x20474E50         // 'PNG ' little endian
#define BI_PNG        54

STATIC
EFI_STATUS
BmpMaskShift (
  IN  UINT32  Mask,
  OUT UINTN   *Shift,
  OUT UINTN   *Width
  )
{
  UINTN  S;
  UINTN  Wd;

  if (Mask == 0) {
    return EFI_INVALID_PARAMETER;
  }

  S = 0;

  while ((Mask & (1u << S)) == 0) {
    S++;
  }

  Wd = 0;

  while ((Mask & ((UINT32)1 << (S + Wd))) != 0) {
    Wd++;
  }

  *Shift = S;
  *Width = Wd;
  return EFI_SUCCESS;
}

STATIC
UINTN
BmpMaskGet (
  IN UINT32  Px,
  IN UINTN   Shift,
  IN UINTN   Width
  )
{
  UINT32  V;

  V = (Px >> Shift) & ((1u << Width) - 1);

  if (Width >= 8) {
    return V >> (Width - 8);
  }

  return (V * 255) / ((1u << Width) - 1);
}

// Write one palette index pixel (1/4/8 bpp) with RLE4 nibble support.
STATIC
EFI_STATUS
BmpRle (
  IN     CONST UINT8  *Data,
  IN     UINTN        Pos,
  IN     UINTN        End,
  IN     UINT8        *Pal,
  IN     UINTN        PalN,
  IN     BOOLEAN      Four,
  OUT    UINT32       *Px,
  IN     UINTN        W,
  IN     UINTN        H
  )
{
  INTN   X;
  INTN   Y;
  UINTN  N;
  UINTN  M;
  UINT32 Color;

  X = 0;
  Y = (INTN)H - 1;                 // RLE bitmaps are bottom-up

  while ((Pos + 1) < End) {
    N = Data[Pos++];
    M = Data[Pos++];

    if (N == 0) {
      // Control records follow the GDI / OS/2 1.x convention that every
      // Windows encoder implements: 00 00 ends a line, 00 01 ends the
      // bitmap. (The inverted "newer spec" reading truncates real files.)
      if (M == 1) {                       // end of bitmap
        break;
      }

      if (M == 0) {                       // end of line
        X = 0;
        Y--;

        if (Y < 0) {
          break;                          // past the top row: stop
        }

        continue;
      }

      if (M == 2) {                       // delta
        if (Pos + 2 > End) {
          break;
        }

        X += Data[Pos];
        Y -= Data[Pos + 1];
        Pos += 2;
        continue;
      }

      // literal run: M bytes (RLE8) or M/2 bytes holding nibbles (RLE4)
      if (Four) {
        UINTN  Bytes = (M + 1) / 2;

        if (Pos + Bytes > End) {
          break;
        }

        {
          UINTN  I;

          for (I = 0; I < M; I++) {
            UINTN  ByteIdx = I / 2;
            UINTN  Idx     = ((I & 1) == 0) ? (Data[Pos + ByteIdx] >> 4)
                                            : (Data[Pos + ByteIdx] & 0x0F);

            if ((X >= 0) && (Y >= 0) && ((UINTN)X < W) && ((UINTN)Y < H)) {
              Color = (Idx * 4 + 2 < PalN) ? (UINT32)(UI_RGB_LOCAL (Pal[Idx * 4 + 2], Pal[Idx * 4 + 1], Pal[Idx * 4 + 0])) : 0u;
              Px[(UINTN)Y * W + (UINTN)X] = Color | 0xFF000000u;
            }

            X++;
          }
        }

        Pos += Bytes;

        if ((Bytes & 1) != 0) {
          Pos += 1;                        // word padding
        }
      } else {
        if (Pos + M > End) {
          break;
        }

        {
          UINTN  I;

          for (I = 0; I < M; I++) {
            UINTN  Idx = Data[Pos + I];

            if ((X >= 0) && (Y >= 0) && ((UINTN)X < W) && ((UINTN)Y < H)) {
              Color = (Idx * 4 + 2 < PalN) ? (UINT32)(UI_RGB_LOCAL (Pal[Idx * 4 + 2], Pal[Idx * 4 + 1], Pal[Idx * 4 + 0])) : 0u;
              Px[(UINTN)Y * W + (UINTN)X] = Color | 0xFF000000u;
            }

            X++;
          }
        }

        Pos += M;

        if ((M & 1) != 0) {
          Pos += 1;
        }
      }

      continue;
    }

    // run of N copies of one index: the index is M itself for RLE8, or the
    // two nibbles of M (alternating) for RLE4. No extra data byte follows.
    {
      UINTN  I;
      UINTN  Idx;

      if (Four) {
        for (I = 0; I < N; I++) {
          Idx = ((I & 1) == 0) ? (M >> 4) : (M & 0x0F);

          if ((X >= 0) && (Y >= 0) && ((UINTN)X < W) && ((UINTN)Y < H)) {
            Color = (Idx * 4 + 2 < PalN) ? (UINT32)(UI_RGB_LOCAL (Pal[Idx * 4 + 2], Pal[Idx * 4 + 1], Pal[Idx * 4 + 0])) : 0u;
            Px[(UINTN)Y * W + (UINTN)X] = Color | 0xFF000000u;
          }

          X++;
        }
      } else {
        Idx = M;

        for (I = 0; I < N; I++) {
          if ((X >= 0) && (Y >= 0) && ((UINTN)X < W) && ((UINTN)Y < H)) {
            Color = (Idx * 4 + 2 < PalN) ? (UINT32)(UI_RGB_LOCAL (Pal[Idx * 4 + 2], Pal[Idx * 4 + 1], Pal[Idx * 4 + 0])) : 0u;
            Px[(UINTN)Y * W + (UINTN)X] = Color | 0xFF000000u;
          }

          X++;
        }
      }
    }
  }

  return EFI_SUCCESS;
}

EFI_STATUS
IvDecodeBmp (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  )
{
  UINTN       HdrSize;
  UINTN       OffBits;
  INT32       HRaw;
  UINTN       W;
  UINTN       H;
  UINTN       Bpp;
  UINTN       Comp;
  UINTN       Stride;
  UINTN       ClrUsed;
  UINTN       PalN;
  UINT8       *Pal;
  UINT32      MaskR;
  UINT32      MaskG;
  UINT32      MaskB;
  UINTN       Rs;
  UINTN       Rw;
  UINTN       Gs;
  UINTN       Gw;
  UINTN       Bs;
  UINTN       Bw;
  BOOLEAN     TopDown;
  BOOLEAN     AllA0;
  BOOLEAN     AllFF;
  UINT32      *Px;
  UINTN       X;
  UINTN       Y;
  CONST UINT8 *Src;
  UINT32      Raw;
  UINT32      Color;
  UINTN       A2;
  EFI_STATUS  Status;

  if ((Size < 26) || (Data[0] != 'B') || (Data[1] != 'M')) {
    return EFI_UNSUPPORTED;
  }

  OffBits = BMP_U32 (Data + 10);
  HdrSize = BMP_U32 (Data + 14);
  Comp    = 0;
  ClrUsed = 0;

  if (HdrSize >= 40) {
    W      = (UINTN)BMP_U32 (Data + 18);
    HRaw   = BMP_S32 (Data + 22);
    Bpp    = BMP_U16 (Data + 28);
    Comp   = BMP_U32 (Data + 30);
    ClrUsed = BMP_U32 (Data + 46);
  } else if (HdrSize >= 12) {           // BITMAPCOREHEADER
    W    = BMP_U16 (Data + 18);
    HRaw = (INT32)BMP_U16 (Data + 20);
    Bpp  = BMP_U16 (Data + 24);
  } else {
    return EFI_UNSUPPORTED;
  }

  //
  // Some tools ship PNG/JPEG inside a BMP wrapper - hand those over.
  //
  if ((Comp == BI_PNG_WRAP1) || (Comp == BI_PNG_WRAP2)) {
    if (OffBits >= Size) {
      return EFI_COMPROMISED_DATA;
    }

    if (Comp == BI_PNG_WRAP2) {
      return IvDecodePng (Data + OffBits, Size - OffBits, Img);
    }

    return IvDecodeJpeg (Data + OffBits, Size - OffBits, Img);
  }

  if (HRaw == 0) {
    return EFI_UNSUPPORTED;
  }

  TopDown = (HRaw < 0);
  H       = (UINTN)((HRaw < 0) ? -HRaw : HRaw);

  if ((W == 0) || (W > 16383) || (H == 0) || (H > 16383) || ((W * H) > IV_MAX_PIXELS)) {
    return EFI_VOLUME_FULL;
  }

  Stride = (W * Bpp + 31) / 32 * 4;

  if ((OffBits < 14) || (OffBits >= Size)) {
    return EFI_COMPROMISED_DATA;
  }

  //
  // Tolerate a bogus header height: clamp to what the file really holds.
  //
  if (Comp == BI_RGB) {
    UINTN  Fit = (Size - OffBits) / Stride;

    if (H > Fit) {
      H = Fit;
    }

    if (H == 0) {
      return EFI_COMPROMISED_DATA;
    }
  }

  //
  // Palette (BGRA entries, 3 bytes in the 12-byte core header).
  //
  Pal  = NULL;
  PalN = 0;
  MaskR = 0;
  MaskG = 0;
  MaskB = 0;

  if ((Bpp <= 8) || (Comp == BI_BITFIELDS)) {
    UINTN  PalOff = 14 + ((HdrSize > 128) ? 128 : HdrSize);
    UINTN  Want;
    UINTN  Entry;

    if (Bpp <= 8) {
      Want   = (ClrUsed != 0) ? ClrUsed : ((UINTN)1 << Bpp);
      Entry  = (HdrSize >= 40) ? 4 : 3;

      if (Want > 256) {
        Want = 256;
      }

      Pal = AllocatePool (Want * 4);

      if (Pal == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      PalN = Want * 4;

      for (X = 0; X < Want; X++) {
        if (PalOff + X * Entry + 2 < Size) {
          Pal[X * 4 + 0] = Data[PalOff + X * Entry + 0];
          Pal[X * 4 + 1] = Data[PalOff + X * Entry + 1];
          Pal[X * 4 + 2] = Data[PalOff + X * Entry + 2];
          Pal[X * 4 + 3] = 255;
        } else {
          Pal[X * 4 + 0] = 0;
          Pal[X * 4 + 1] = 0;
          Pal[X * 4 + 2] = 0;
          Pal[X * 4 + 3] = 255;
        }
      }
    } else if (Comp == BI_BITFIELDS) {
      // masks sit right after the 40-byte header
      if ((14 + 40 + 12) <= Size) {
        MaskR = (UINT32)BMP_U32 (Data + 14 + 40);
        MaskG = (UINT32)BMP_U32 (Data + 14 + 44);
        MaskB = (UINT32)BMP_U32 (Data + 14 + 48);
      }
    }
  }

  // zeroed: RLE streams may leave rows or gaps untouched and the viewer
  // blends transparent pixels onto the checkerboard instead of pool garbage
  Px = AllocateZeroPool (W * H * sizeof (UINT32));

  if (Px == NULL) {
    if (Pal != NULL) {
      FreePool (Pal);
    }

    return EFI_OUT_OF_RESOURCES;
  }

  Status = EFI_SUCCESS;

  if ((Comp == BI_RLE8) || (Comp == BI_RLE4)) {
    if (Pal == NULL) {
      Status = EFI_COMPROMISED_DATA;
      goto Done;
    }

    Status = BmpRle (Data, OffBits, Size, Pal, PalN, (BOOLEAN)(Comp == BI_RLE4), Px, W, H);
    goto Done;
  }

  if (Comp == BI_BITFIELDS) {
    if ((Bpp != 16) && (Bpp != 32)) {
      Status = EFI_UNSUPPORTED;
      goto Done;
    }

    if ((MaskR == 0) || (MaskG == 0) || (MaskB == 0)) {
      if (Bpp == 16) {
        MaskR = 0xF800;
        MaskG = 0x07E0;
        MaskB = 0x001F;
      } else {
        MaskR = 0x00FF0000;
        MaskG = 0x0000FF00;
        MaskB = 0x000000FF;
      }
    }
  } else if (Comp != BI_RGB) {
    Status = EFI_UNSUPPORTED;                  // RLE24 etc.
    goto Done;
  } else if ((Bpp != 1) && (Bpp != 4) && (Bpp != 8) && (Bpp != 16) && (Bpp != 24) && (Bpp != 32)) {
    Status = EFI_UNSUPPORTED;
    goto Done;
  }

  if (Bpp <= 8) {
    if (Pal == NULL) {
      Status = EFI_COMPROMISED_DATA;
      goto Done;
    }
  }

  if ((Bpp == 16) || (Bpp == 24) || (Bpp == 32)) {
    if (BmpMaskShift (MaskR == 0 ? ((Bpp == 16) ? 0x7C00 : 0x00FF0000) : MaskR, &Rs, &Rw) ||
        BmpMaskShift (MaskG == 0 ? ((Bpp == 16) ? 0x03E0 : 0x0000FF00) : MaskG, &Gs, &Gw) ||
        BmpMaskShift (MaskB == 0 ? ((Bpp == 16) ? 0x001F : 0x000000FF) : MaskB, &Bs, &Bw))
    {
      Status = EFI_COMPROMISED_DATA;
      goto Done;
    }
  }

  AllA0 = TRUE;
  AllFF = TRUE;

  for (Y = 0; Y < H; Y++) {
    UINTN  RowIdx = TopDown ? Y : (H - 1 - Y);

    Src = Data + OffBits + RowIdx * Stride;

    if ((UINTN)(Src - Data) + Stride > Size) {
      Status = EFI_COMPROMISED_DATA;
      goto Done;
    }

    for (X = 0; X < W; X++) {
      A2    = 255;
      Color = 0;

      switch (Bpp) {
        case 1:
        case 4:
        case 8:
          {
            UINTN  Idx;

            if (Bpp == 8) {
              Idx = Src[X];
            } else if (Bpp == 4) {
              Idx = ((X & 1) == 0) ? (Src[X / 2] >> 4) : (Src[X / 2] & 0x0F);
            } else {
              Idx = (Src[X / 8] >> (7 - (X & 7))) & 1;
            }

            Color = UI_RGB_LOCAL (Pal[Idx * 4 + 2], Pal[Idx * 4 + 1], Pal[Idx * 4 + 0]);
          }
          break;

        case 16:
        case 24:
        case 32:
          if (Bpp == 16) {
            Raw = (UINT32)(Src[X * 2] | (Src[X * 2 + 1] << 8));
          } else if (Bpp == 24) {
            Raw = (UINT32)(Src[X * 3] | (Src[X * 3 + 1] << 8) | (Src[X * 3 + 2] << 16));
          } else {
            Raw = (UINT32)BMP_U32 (Src + X * 4);
            A2  = (Raw >> 24) & 0xFF;

            if (A2 != 0) {
              AllA0 = FALSE;
            }

            if (A2 != 255) {
              AllFF = FALSE;
            }
          }

          Color = UI_RGB_LOCAL (
                    BmpMaskGet (Raw, Rs, Rw),
                    BmpMaskGet (Raw, Gs, Gw),
                    BmpMaskGet (Raw, Bs, Bw)
                    );
          break;

        default:
          break;
      }

      Px[Y * W + X] = Color | ((UINT32)A2 << 24);
    }
  }

  //
  // 32-bit files either carry real per-pixel alpha or garbage (all 0 or all
  // 255). Garbage becomes fully opaque.
  //
  Img->HasAlpha = FALSE;

  if (Bpp == 32) {
    if (!AllA0 && !AllFF) {
      Img->HasAlpha = TRUE;
    } else {
      {
        UINT32  *P = Px;
        UINT32  *Pend = Px + W * H;

        while (P < Pend) {
          *P = (*P & 0x00FFFFFFu) | 0xFF000000u;
          P++;
        }
      }
    }
  }

Done:

  if (!EFI_ERROR (Status)) {
    Img->Px = Px;
    Img->W  = W;
    Img->H  = H;

    if (Bpp != 32) {
      Img->HasAlpha = FALSE;
    }
  } else {
    FreePool (Px);
  }

  if (Pal != NULL) {
    FreePool (Pal);
  }

  return Status;
}

