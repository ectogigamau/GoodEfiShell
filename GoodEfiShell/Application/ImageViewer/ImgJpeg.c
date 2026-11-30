/** @file
  ImgJpeg.c - baseline / extended sequential Huffman JPEG decoder for
  ImageViewer. Grayscale and YCbCr, 1x/2x sampling factors, restart
  intervals. Truncated streams render as far as they decode (progressive
  files are reported as unsupported). The IDCT is an accurate float two
  pass transform - the viewer runs on WinHost/OVMR where SSE math is live.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include "ImgDec.h"

//
// This module uses floating point; the Microsoft compiler references the
// CRT's _fltused flag in every object with FP math and edk2 does not link
// the CRT, so the module supplies it itself (same pattern as
// CryptoPkg/Library/IntrinsicLib).
//
INT32  _fltused = 1;

// ---------------------------------------------------------------------------
// Float IDCT: cos table C(u)*cos((2x+1)*u*pi/16), built once.
// ---------------------------------------------------------------------------
STATIC float  mCosT[8][8];
STATIC BOOLEAN  mIdctReady = FALSE;

STATIC
float
CosApprox (
  IN float  X
  )
{
  float  T;
  float  S;
  float  X2;
  UINTN  N;

  while (X > 3.14159265f) {
    X -= 6.28318531f;
  }

  while (X < -3.14159265f) {
    X += 6.28318531f;
  }

  X2 = X * X;
  T  = 1.0f;
  S  = 1.0f;

  for (N = 1; N <= 12; N++) {
    T *= (-X2) / (float)((2 * N - 1) * (2 * N));
    S += T;
  }

  return S;
}

EFI_STATUS
IvJpegIdctInit (
  VOID
  )
{
  UINTN  U;
  UINTN  X;
  float  V;

  if (mIdctReady) {
    return EFI_SUCCESS;
  }

  for (U = 0; U < 8; U++) {
    for (X = 0; X < 8; X++) {
      V = CosApprox (((float)(2 * X + 1) * (float)U * 3.14159265f) / 16.0f);

      if (U == 0) {
        V *= 0.70710678f;
      }

      mCosT[U][X] = V;
    }
  }

  mIdctReady = TRUE;
  return EFI_SUCCESS;
}

STATIC
VOID
IvIdctBlock (
  IN  CONST INT32  *C,
  OUT UINT8        *Out
  )
{
  float  T[64];
  float  S;
  INTN   R;
  INTN   X;
  INTN   U;
  INTN   V;

  for (R = 0; R < 8; R++) {
    for (X = 0; X < 8; X++) {
      S = 0.0f;

      for (U = 0; U < 8; U++) {
        S += (float)C[R * 8 + U] * mCosT[U][X];
      }

      T[R * 8 + X] = S;
    }
  }

  for (X = 0; X < 8; X++) {
    for (R = 0; R < 8; R++) {
      S = 0.0f;

      for (U = 0; U < 8; U++) {
        S += T[U * 8 + X] * mCosT[U][R];
      }

      V = (INTN)(S + 128.5f);
      Out[R * 8 + X] = (UINT8)((V < 0) ? 0 : ((V > 255) ? 255 : V));
    }
  }
}

STATIC CONST UINT8  mZig[64] = {
  0,  1,  8,  16, 9,  2,  3,  10,
  17, 24, 32, 25, 18, 11, 4,  5,
  12, 19, 26, 33, 40, 48, 41, 34,
  27, 20, 13, 6,  7,  14, 21, 28,
  35, 42, 49, 56, 57, 50, 43, 36,
  29, 22, 15, 23, 30, 37, 44, 51,
  58, 59, 52, 45, 38, 31, 39, 46,
  53, 60, 61, 54, 47, 55, 62, 63
};

// ---------------------------------------------------------------------------
// Entropy-coded segment reader: MSB-first bits, 0xFF00 unstuffing, marker
// detection ends the scan.
// ---------------------------------------------------------------------------
typedef struct {
  CONST UINT8  *Src;
  UINTN        Pos;
  UINTN        End;
  UINT32       BitBuf;
  UINTN        BitCnt;
  BOOLEAN      Done;
} JR;

STATIC
INTN
JrRead (
  IN OUT JR  *R
  )
{
  UINT8  B;
  UINT8  B2;

  if (R->Done || (R->Pos >= R->End)) {
    R->Done = TRUE;
    return -1;
  }

  B = R->Src[R->Pos++];

  if (B != 0xFF) {
    return B;
  }

  if (R->Pos >= R->End) {
    R->Done = TRUE;
    return -1;
  }

  B2 = R->Src[R->Pos++];

  if (B2 == 0) {
    return 0xFF;                     // stuffed byte
  }

  //
  // Real marker: the scan is over. Leave the reader dead.
  //
  R->Done  = TRUE;
  R->BitBuf = 0;
  R->BitCnt = 0;
  return -1;
}

STATIC
UINT32
EFIAPI
JrBit (
  IN VOID  *C
  )
{
  JR  *R = (JR *)C;

  if (R->BitCnt == 0) {
    INTN  B = JrRead (R);

    if (B < 0) {
      return 0;
    }

    R->BitBuf = (UINT32)B;
    R->BitCnt = 8;
  }

  R->BitCnt--;
  return (R->BitBuf >> R->BitCnt) & 1;
}

STATIC
UINT32
JrBits (
  IN OUT JR    *R,
  IN     UINTN N
  )
{
  UINT32  V;

  V = 0;

  while (N > 0) {
    V = (V << 1) | JrBit (R);
    N--;
  }

  return V;
}

// JPEG EXTEND(): S extra bits, sign by the leading bit.
STATIC
INT32
JrExt (
  IN OUT JR    *R,
  IN     UINTN S
  )
{
  UINT32  V;

  if (S == 0) {
    return 0;
  }

  V = JrBits (R, S);

  if (V < (1u << (S - 1))) {
    V += 0 - (1u << S) + 1;
  }

  return (INT32)V;
}

// ---------------------------------------------------------------------------
typedef struct {
  UINT8   Id;
  UINT8   H;
  UINT8   V;
  UINT8   Tq;
  UINT8   *Plane;
  UINTN   Pw;
  UINTN   Ph;
  INT32   Pred;
} JCOMP;

typedef struct {
  JCOMP     Comp[4];
  UINTN     NComp;
  UINTN     MaxH;
  UINTN     MaxV;
  UINTN     W;
  UINTN     H;
  UINTN     RestartInt;
  IV_HUFF   Dc[4];
  IV_HUFF   Ac[4];
  UINT16    Q[4][64];
} JPEG;

STATIC
VOID
JrSkipToRestart (
  IN OUT JR  *R
  )
{
  R->BitBuf = 0;
  R->BitCnt = 0;

  while (R->Pos + 1 < R->End) {
    if ((R->Src[R->Pos] == 0xFF) &&
        (R->Src[R->Pos + 1] >= 0xD0) && (R->Src[R->Pos + 1] <= 0xD7))
    {
      R->Pos += 2;
      return;
    }

    if ((R->Src[R->Pos] == 0xFF) && (R->Src[R->Pos + 1] != 0)) {
      R->Done = TRUE;
      return;
    }

    R->Pos++;
  }

  R->Done = TRUE;
}

// Decode one 8x8 block; returns with Out filled (gray 128 where the stream
// died - the picture degrades instead of failing).
STATIC
VOID
JrBlock (
  IN OUT JPEG    *J,
  IN OUT JR      *R,
  IN     UINTN   Ci,
  OUT    UINT8   *Out
  )
{
  INT32    C[64];
  INTN     S;
  INTN     RS;
  UINTN    I;
  UINTN    N;
  INT32    V;
  CONST JPEG  *JJ = J;
  JCOMP    *K = &J->Comp[Ci];

  ZeroMem (C, sizeof (C));

  S = IvHuffDecode (&JJ->Dc[K->Tq], JrBit, R);

  if (S >= 0) {
    V = JrExt (R, (UINTN)S);
    K->Pred += V;
    C[0] = K->Pred * (INT32)J->Q[K->Tq][0];
  }

  I = 1;

  while (I < 64) {
    RS = IvHuffDecode (&J->Ac[K->Tq], JrBit, R);

    if (RS < 0) {
      break;
    }

    N = (UINTN)RS >> 4;
    S = (UINTN)RS & 15u;

    if (S == 0) {
      if (N < 15) {
        break;                       // EOB
      }

      I += 16;
      continue;
    }

    I += N;

    if (I >= 64) {
      break;
    }

    C[mZig[I]] = JrExt (R, (UINTN)S) * (INT32)J->Q[K->Tq][mZig[I]];
    I++;
  }

  IvIdctBlock (C, Out);
}

STATIC
EFI_STATUS
JrScan (
  IN OUT JPEG        *J,
  IN     CONST UINT8 *Data,
  IN     UINTN       ScanStart,
  IN     UINTN       Size
  )
{
  JR         R;
  UINTN      McuW;
  UINTN      McuH;
  UINTN      McusX;
  UINTN      McusY;
  UINTN      My;
  UINTN      Mx;
  UINTN      Ci;
  UINTN      By;
  UINTN      Bx;
  UINTN      InInt;
  UINTN      Px;
  UINT8      Blk[64];
  JCOMP      *K;

  McuW = 8 * J->MaxH;
  McuH = 8 * J->MaxV;
  McusX = (J->W + McuW - 1) / McuW;
  McusY = (J->H + McuH - 1) / McuH;

  for (Ci = 0; Ci < J->NComp; Ci++) {
    K = &J->Comp[Ci];
    K->Pw = (J->W * K->H + J->MaxH - 1) / J->MaxH;
    K->Ph = (J->H * K->V + J->MaxV - 1) / J->MaxV;
    K->Plane = AllocateZeroPool (K->Pw * K->Ph);

    if (K->Plane == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }

  R.Src    = Data;
  R.Pos    = ScanStart;
  R.End    = Size;
  R.BitBuf = 0;
  R.BitCnt = 0;
  R.Done   = FALSE;

  InInt = 0;

  for (My = 0; My < McusY; My++) {
    for (Mx = 0; Mx < McusX; Mx++) {
      if ((J->RestartInt != 0) && (InInt == 0)) {
        JrSkipToRestart (&R);

        for (Ci = 0; Ci < J->NComp; Ci++) {
          J->Comp[Ci].Pred = 0;
        }

        InInt = J->RestartInt;
      }

      for (Ci = 0; Ci < J->NComp; Ci++) {
        K = &J->Comp[Ci];

        for (By = 0; By < K->V; By++) {
          for (Bx = 0; Bx < K->H; Bx++) {
            JrBlock (J, &R, Ci, Blk);

            // copy clipped into the component plane
            {
              UINTN  X0 = (Mx * K->H + Bx) * 8;
              UINTN  Y0 = (My * K->V + By) * 8;
              UINTN  Y;

              for (Y = 0; Y < 8; Y++) {
                UINTN  yy = Y0 + Y;

                if (yy >= K->Ph) {
                  break;
                }

                for (Px = 0; Px < 8; Px++) {
                  UINTN  xx = X0 + Px;

                  if (xx >= K->Pw) {
                    break;
                  }

                  K->Plane[yy * K->Pw + xx] = Blk[Y * 8 + Px];
                }
              }
            }
          }
        }
      }

      if (J->RestartInt != 0) {
        InInt--;
      }
    }
  }

  return EFI_SUCCESS;
}

STATIC
UINT8
JrClamp (
  IN INTN  V
  )
{
  return (UINT8)((V < 0) ? 0 : ((V > 255) ? 255 : V));
}

EFI_STATUS
IvDecodeJpeg (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT IV_IMAGE     *Img
  )
{
  JPEG        J;
  UINTN       Pos;
  UINTN       M;
  UINTN       L;
  CONST UINT8 *Seg;
  UINTN       SegLen;
  UINTN       I;
  UINTN       N;
  UINTN       Total;
  UINT32      *Px;
  UINTN       X;
  UINTN       Y;
  JCOMP       *Yc;
  JCOMP       *Cb;
  JCOMP       *Cr;
  INTN        Vy;
  EFI_STATUS  Status;

  IvJpegIdctInit ();

  if ((Size < 2) || (Data[0] != 0xFF) || (Data[1] != 0xD8)) {
    return EFI_UNSUPPORTED;
  }

  ZeroMem (&J, sizeof (J));
  J.NComp  = 0;
  J.MaxH   = 1;
  J.MaxV   = 1;
  Status   = EFI_UNSUPPORTED;

  Pos = 2;

  while ((Pos + 1) < Size) {
    if (Data[Pos] != 0xFF) {
      Pos++;
      continue;
    }

    M = Data[Pos + 1];

    if (M == 0xFF) {
      Pos++;
      continue;
    }

    if (M == 0xD9) {                       // EOI
      break;
    }

    Pos += 2;

    if ((M >= 0xD0) && (M <= 0xD7)) {      // stray restart
      continue;
    }

    if (M == 0x01) {                       // TEM
      Pos += 2;
      continue;
    }

    if ((Pos + 2) > Size) {
      break;
    }

    L = ((UINTN)Data[Pos] << 8) | Data[Pos + 1];

    if ((L < 2) || (Pos + L > Size)) {
      break;
    }

    Seg    = Data + Pos + 2;
    SegLen = L - 2;

    switch (M) {
      case 0xC4:                       // DHT
        I = 0;

        while (I + 17 <= SegLen) {
          UINTN   Tc = (UINTN)Seg[I] & 15u;
          IV_HUFF *T;

          if (Tc > 3) {
            I = SegLen;
            break;
          }

          T = (Seg[I] & 0x10) ? &J.Ac[Tc] : &J.Dc[Tc];
          I++;

          ZeroMem (T, sizeof (*T));
          Total = 0;

          for (N = 0; N < 16; N++) {
            T->Counts[N + 1] = Seg[I + N];
            Total += Seg[I + N];
          }

          I += 16;

          if ((I + Total) > SegLen) {
            I = SegLen;
            break;
          }

          for (N = 0; N < Total; N++) {
            T->Sym[N] = Seg[I + N];
          }

          IvHuffBuild (T);
          I += Total;
        }

        break;

      case 0xDB:                       // DQT
        I = 0;

        while (I < SegLen) {
          UINTN  Pq = Seg[I] >> 4;
          UINTN  Tq = Seg[I] & 15u;
          UINTN  K;

          if (Tq > 3) {
            break;
          }

          I++;

          if (Pq == 0) {
            if ((I + 64) > SegLen) {
              break;
            }

            for (K = 0; K < 64; K++) {
              J.Q[Tq][mZig[K]] = Seg[I + K];
            }

            I += 64;
          } else if (Pq == 1) {
            if ((I + 128) > SegLen) {
              break;
            }

            for (K = 0; K < 64; K++) {
              J.Q[Tq][mZig[K]] = (UINT16)(((UINTN)Seg[I + K * 2] << 8) | Seg[I + K * 2 + 1]);
            }

            I += 128;
          } else {
            break;
          }
        }

        break;

      case 0xC0:                       // SOF0 baseline
      case 0xC1:                       // SOF1 extended sequential
        if ((SegLen < 6) || (Seg[0] != 8)) {
          return EFI_UNSUPPORTED;
        }

        J.H = ((UINTN)Seg[1] << 8) | Seg[2];
        J.W = ((UINTN)Seg[3] << 8) | Seg[4];
        J.NComp = Seg[5];

        if ((J.W == 0) || (J.H == 0) || (J.W > 16383) || (J.H > 16383) || ((J.W * J.H) > IV_MAX_PIXELS)) {
          return EFI_VOLUME_FULL;
        }

        if ((J.NComp != 1) && (J.NComp != 3)) {
          return EFI_UNSUPPORTED;            // CMYK etc.
        }

        if ((6 + 3 * J.NComp) > SegLen) {
          return EFI_COMPROMISED_DATA;
        }

        J.MaxH = 1;
        J.MaxV = 1;

        for (N = 0; N < J.NComp; N++) {
          J.Comp[N].Id = Seg[6 + N * 3];
          J.Comp[N].H  = Seg[6 + N * 3 + 1] >> 4;
          J.Comp[N].V  = Seg[6 + N * 3 + 1] & 0x0F;
          J.Comp[N].Tq = Seg[6 + N * 3 + 2];

          if ((J.Comp[N].H < 1) || (J.Comp[N].H > 4) || (J.Comp[N].V < 1) || (J.Comp[N].V > 4)) {
            return EFI_UNSUPPORTED;
          }

          J.MaxH = MAX (J.MaxH, J.Comp[N].H);
          J.MaxV = MAX (J.MaxV, J.Comp[N].V);
        }

        break;

      case 0xC2:                       // progressive - out of scope
        return EFI_UNSUPPORTED;

      case 0xDD:                       // DRI
        if (SegLen >= 2) {
          J.RestartInt = ((UINTN)Seg[0] << 8) | Seg[1];
        }

        break;

      case 0xDA:                       // SOS
        if ((SegLen < 6) || ((Seg[0] != 1) && (Seg[0] != 3))) {
          Status = EFI_UNSUPPORTED;    // multi-scan / spectral - out of scope
          goto Done;
        }

        if (J.NComp == 0) {
          Status = EFI_COMPROMISED_DATA;
          goto Done;
        }

        JrScan (&J, Data, Pos + L, Size);

        Px = AllocatePool (J.W * J.H * sizeof (UINT32));

        if (Px == NULL) {
          Status = EFI_OUT_OF_RESOURCES;
          goto Done;
        }

        Yc = &J.Comp[0];

        if (J.NComp == 1) {
          for (Y = 0; Y < J.H; Y++) {
            for (X = 0; X < J.W; X++) {
              Vy = (INTN)Yc->Plane[(Y * Yc->V / J.MaxV) * Yc->Pw + (X * Yc->H / J.MaxH)];
              Px[Y * J.W + X] = 0xFF000000u |
                                (((UINT32)JrClamp (Vy)) << 16) |
                                (((UINT32)JrClamp (Vy)) << 8) |
                                (UINT32)JrClamp (Vy);
            }
          }
        } else {
          Cb = &J.Comp[1];
          Cr = &J.Comp[2];

          for (Y = 0; Y < J.H; Y++) {
            UINTN  Cy = (Y * Cb->V) / J.MaxV;
            UINTN  Ry = (Y * Cr->V) / J.MaxV;

            for (X = 0; X < J.W; X++) {
              INTN  Yy  = (INTN)Yc->Plane[Y * Yc->Pw + X];
              INTN  CbV = (INTN)Cb->Plane[Cy * Cb->Pw + (X * Cb->H) / J.MaxH] - 128;
              INTN  CrV = (INTN)Cr->Plane[Ry * Cr->Pw + (X * Cr->H) / J.MaxH] - 128;

              INTN  R2 = Yy + (CrV * 359) / 256;
              INTN  G2 = Yy - ((CbV * 88 + CrV * 183) / 256);
              INTN  B2 = Yy + (CbV * 454) / 256;

              Px[Y * J.W + X] = 0xFF000000u |
                                (((UINT32)JrClamp (R2)) << 16) |
                                (((UINT32)JrClamp (G2)) << 8) |
                                (UINT32)JrClamp (B2);
            }
          }
        }

        Img->Px       = Px;
        Img->W        = J.W;
        Img->H        = J.H;
        Img->HasAlpha = FALSE;
        Status        = EFI_SUCCESS;
        goto Done;

      default:
        break;                          // APPn, COM, ... skip
    }

    Pos += L;
  }

Done:

  for (I = 0; I < 4; I++) {
    if (J.Comp[I].Plane != NULL) {
      FreePool (J.Comp[I].Plane);
    }
  }

  return Status;
}
