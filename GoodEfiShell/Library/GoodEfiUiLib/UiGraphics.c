/** @file
  GoodEfiUiLib 2D primitives. All coordinates are pixels; the destination buffer
  is Width*Height UINT32 0x00RRGGBB. Everything clips against the buffer and
  against the requested rectangle. Pure integer math (the guest runs on a JS
  interpreter - keep the inner loops cheap).

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <UiLib.h>

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

//
// Global clip (see UiSetClip): rectangle every primitive is clipped against
// on top of the buffer bounds. The shell compositor sets it while painting
// one dirty region. mClipW == 0 means "off". Single-threaded by design.
//
STATIC INT32  mClipX = 0;
STATIC INT32  mClipY = 0;
STATIC INT32  mClipW = 0;
STATIC INT32  mClipH = 0;

VOID
UiSetClip (
  IN INT32  X,
  IN INT32  Y,
  IN INT32  W,
  IN INT32  H
  )
{
  if ((W <= 0) || (H <= 0)) {
    mClipW = 0;
    mClipH = 0;
    return;
  }

  mClipX = X;
  mClipY = Y;
  mClipW = W;
  mClipH = H;
}

BOOLEAN
UiClipBox (
  IN OUT INT32  *X,
  IN OUT INT32  *Y,
  IN OUT INT32  *W,
  IN OUT INT32  *H
  )
{
  INT32  X0 = *X;
  INT32  Y0 = *Y;
  INT32  X1 = *X + *W;
  INT32  Y1 = *Y + *H;

  if (mClipW == 0) {
    return (*W > 0) && (*H > 0);
  }

  if (X0 < mClipX) {
    X0 = mClipX;
  }

  if (Y0 < mClipY) {
    Y0 = mClipY;
  }

  if (X1 > mClipX + mClipW) {
    X1 = mClipX + mClipW;
  }

  if (Y1 > mClipY + mClipH) {
    Y1 = mClipY + mClipH;
  }

  *X = X0;
  *Y = Y0;
  *W = X1 - X0;
  *H = Y1 - Y0;
  return (*W > 0) && (*H > 0);
}

STATIC
BOOLEAN
ClipRect (
  IN OUT INT32  *X,
  IN OUT INT32  *Y,
  IN OUT INT32  *W,
  IN OUT INT32  *H,
  IN     UINT32 BufW,
  IN     UINT32 BufH
  )
{
  INT32  X0 = *X;
  INT32  Y0 = *Y;
  INT32  X1 = *X + *W;
  INT32  Y1 = *Y + *H;

  if (X0 < 0) {
    X0 = 0;
  }

  if (Y0 < 0) {
    Y0 = 0;
  }

  if (X1 > (INT32)BufW) {
    X1 = (INT32)BufW;
  }

  if (Y1 > (INT32)BufH) {
    Y1 = (INT32)BufH;
  }

  *X = X0;
  *Y = Y0;
  *W = X1 - X0;
  *H = Y1 - Y0;

  // on top of the buffer bounds: the global clip (UiSetClip)
  return UiClipBox (X, Y, W, H);
}

/// Source-over blend of one pixel. A = 0..255.
STATIC
VOID
BlendPix (
  IN OUT UINT32  *Dst,
  IN     UINT32  Src,
  IN     UINT32  A
  )
{
  UINT32  D;
  UINT32  NA;

  if (A >= 255) {
    *Dst = Src & 0x00FFFFFF;
    return;
  }

  if (A == 0) {
    return;
  }

  D  = *Dst;
  NA = 256 - A;

  *Dst = ((((Src & 0x00FF00FF) * A) + ((D & 0x00FF00FF) * NA)) >> 8 & 0x00FF00FF) |
         ((((Src & 0x0000FF00) * A) + ((D & 0x0000FF00) * NA)) >> 8 & 0x0000FF00);
}

// ---------------------------------------------------------------------------
// Rectangles
// ---------------------------------------------------------------------------

VOID
UiFillRect (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x,
  IN     INT32   y,
  IN     INT32   w,
  IN     INT32   h,
  IN     UINT32  Color
  )
{
  INT32   Row;
  UINT32  *P;

  Color &= 0x00FFFFFF;
  if (!ClipRect (&x, &y, &w, &h, BufW, BufH)) {
    return;
  }

  P = Buf + (UINTN)y * BufW + x;
  for (Row = 0; Row < h; Row++) {
    UINTN  Col;
    for (Col = 0; Col < (UINTN)w; Col++) {
      P[Col] = Color;
    }

    P += BufW;
  }
}

VOID
UiBlendRect (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x,
  IN     INT32   y,
  IN     INT32   w,
  IN     INT32   h,
  IN     UINT32  Color,
  IN     UINT32  Alpha
  )
{
  INT32   Row;
  UINT32  *P;

  if (Alpha >= 255) {
    UiFillRect (Buf, BufW, BufH, x, y, w, h, Color);
    return;
  }

  if ((Alpha == 0) || !ClipRect (&x, &y, &w, &h, BufW, BufH)) {
    return;
  }

  P = Buf + (UINTN)y * BufW + x;
  for (Row = 0; Row < h; Row++) {
    UINTN  Col;
    for (Col = 0; Col < (UINTN)w; Col++) {
      BlendPix (&P[Col], Color, Alpha);
    }

    P += BufW;
  }
}

VOID
UiGradRect (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x,
  IN     INT32   y,
  IN     INT32   w,
  IN     INT32   h,
  IN     UINT32  Top,
  IN     UINT32  Bottom
  )
{
  INT32   Row;
  INT32   X0, Y0, W0, H0;

  X0 = x;
  Y0 = y;
  W0 = w;
  H0 = h;
  if (!ClipRect (&X0, &Y0, &W0, &H0, BufW, BufH)) {
    return;
  }

  if (h < 2) {
    UiFillRect (Buf, BufW, BufH, x, y, w, h, Top);
    return;
  }

  for (Row = Y0; Row < Y0 + H0; Row++) {
    UINT32  *P  = Buf + (UINTN)Row * BufW + X0;
    UINT32  t   = ((UINT32)(Row - y) << 8) / (UINT32)(h - 1);
    UINT32  Col = UiLerpColor (Top, Bottom, t);
    UINTN   C;

    for (C = 0; C < (UINTN)W0; C++) {
      P[C] = Col;
    }
  }
}

//
// Coverage of a rounded rect region at point (px,py): 255 inside, 128 on the
// anti-aliased edge band, 0 outside. Integer two-level approximation.
//
STATIC
UINT32
RoundCov (
  INT32  px,
  INT32  py,
  INT32  x,
  INT32  y,
  INT32  w,
  INT32  h,
  INT32  r
  )
{
  INT32  cx, cy;
  INT32  d2, ri, ro;

  if ((px < x) || (py < y) || (px >= x + w) || (py >= y + h)) {
    return 0;
  }

  if (r <= 0) {
    return 255;
  }

  //
  // Offset of the point from the inner rect [x+r, x+w-r) x [y+r, y+h-r),
  // measured from pixel centers (the rounded corner is a circle of radius r
  // centered at (x + r - 0.5, y + r - 0.5); doubled coordinates keep the
  // math integral). Both offsets are zero outside the corner bands, where
  // the shape covers the pixel fully. Coverage: 255 inside the corner circle,
  // 128 on the one-pixel anti-alias band, 0 outside.
  //
  cx = 2 * r - 1 - 2 * (px - x);
  if (cx < 0) {
    cx = 2 * (px - x) - (2 * (w - r) - 1);
    if (cx < 0) {
      cx = 0;
    }
  }

  cy = 2 * r - 1 - 2 * (py - y);
  if (cy < 0) {
    cy = 2 * (py - y) - (2 * (h - r) - 1);
    if (cy < 0) {
      cy = 0;
    }
  }

  if ((cx == 0) && (cy == 0)) {
    return 255;                 // straight edges: inside
  }

  d2 = cx * cx + cy * cy;
  ri = (2 * r - 1) * (2 * r - 1);
  ro = (2 * r + 1) * (2 * r + 1);

  if (d2 <= ri) {
    return 255;
  }

  if (d2 <= ro) {
    return 128;
  }

  return 0;
}

VOID
UiFillRound (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x,
  IN     INT32   y,
  IN     INT32   w,
  IN     INT32   h,
  IN     INT32   r,
  IN     UINT32  Color,
  IN     UINT32  Alpha
  )
{
  INT32   X0, Y0, W0, H0, Px, Py;

  if ((r <= 0) || (r * 2 > w) || (r * 2 > h)) {
    if (r * 2 > w) {
      r = w / 2;
    }

    if (r * 2 > h) {
      r = h / 2;
    }

    if (r <= 0) {
      UiBlendRect (Buf, BufW, BufH, x, y, w, h, Color, Alpha);
      return;
    }
  }

  X0 = x;
  Y0 = y;
  W0 = w;
  H0 = h;
  if (!ClipRect (&X0, &Y0, &W0, &H0, BufW, BufH)) {
    return;
  }

  for (Py = Y0; Py < Y0 + H0; Py++) {
    UINT32  *P = Buf + (UINTN)Py * BufW + X0;
    for (Px = X0; Px < X0 + W0; Px++) {
      UINT32  Cov = RoundCov (Px, Py, x, y, w, h, r);
      if (Cov != 0) {
        BlendPix (P + (Px - X0), Color, (Alpha * Cov) >> 8);
      }
    }
  }
}

VOID
UiStrokeRound (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x,
  IN     INT32   y,
  IN     INT32   w,
  IN     INT32   h,
  IN     INT32   r,
  IN     UINT32  Color,
  IN     UINT32  Alpha
  )
{
  INT32   X0, Y0, W0, H0, Px, Py;
  INT32   ir = (r > 1) ? (r - 1) : 0;

  X0 = x;
  Y0 = y;
  W0 = w;
  H0 = h;
  if (!ClipRect (&X0, &Y0, &W0, &H0, BufW, BufH)) {
    return;
  }

  for (Py = Y0; Py < Y0 + H0; Py++) {
    UINT32  *P = Buf + (UINTN)Py * BufW + X0;
    for (Px = X0; Px < X0 + W0; Px++) {
      UINT32  Cov = RoundCov (Px, Py, x, y, w, h, r);
      if (Cov != 0) {
        Cov -= RoundCov (Px, Py, x + 1, y + 1, w - 2, h - 2, ir);
        if (Cov != 0) {
          BlendPix (P + (Px - X0), Color, (Alpha * Cov) >> 8);
        }
      }
    }
  }
}

STATIC
UINT32
ISqrt (
  UINT32  V
  )
{
  UINT32  Res = 0;
  UINT32  Bit = 1;

  while ((Bit << 2) <= V) {
    Bit <<= 2;
  }

  while (Bit != 0) {
    if (V >= Res + Bit) {
      V   -= Res + Bit;
      Res  = (Res >> 1) + Bit;
    } else {
      Res >>= 1;
    }

    Bit >>= 2;
  }

  return Res;
}

VOID
UiFillEllipse (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   cx,
  IN     INT32   cy,
  IN     INT32   rx,
  IN     INT32   ry,
  IN     UINT32  Color,
  IN     UINT32  Alpha
  )
{
  INT32   Dy;
  INT32   Y0 = cy - ry;
  INT32   Y1 = cy + ry;

  if ((rx <= 0) || (ry <= 0)) {
    return;
  }

  if (Y0 < 0) {
    Y0 = 0;
  }

  if (Y1 > (INT32)BufH - 1) {
    Y1 = (INT32)BufH - 1;
  }

  if (mClipW != 0) {
    if (Y0 < mClipY) {
      Y0 = mClipY;
    }

    if (Y1 > mClipY + mClipH - 1) {
      Y1 = mClipY + mClipH - 1;
    }
  }

  for (Dy = Y0; Dy <= Y1; Dy++) {
    INT32   dy  = Dy - cy;
    INT32   num = ry * ry - dy * dy;
    INT32   hw;
    INT32   Xa, Xb;

    if (num < 0) {
      continue;
    }

    hw = (INT32)((rx * ISqrt ((UINT32)num)) / ry);
    Xa = cx - hw;
    Xb = cx + hw;
    if (Xa < 0) {
      Xa = 0;
    }

    if (Xb > (INT32)BufW - 1) {
      Xb = (INT32)BufW - 1;
    }

    if (mClipW != 0) {
      if (Xa < mClipX) {
        Xa = mClipX;
      }

      if (Xb > mClipX + mClipW - 1) {
        Xb = mClipX + mClipW - 1;
      }
    }

    {
      UINT32  *P = Buf + (UINTN)Dy * BufW + Xa;
      INT32   X;
      for (X = Xa; X <= Xb; X++) {
        BlendPix (P++, Color, Alpha);
      }
    }
  }
}

VOID
UiLine (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x0,
  IN     INT32   y0,
  IN     INT32   x1,
  IN     INT32   y1,
  IN     UINT32  Color,
  IN     UINT32  Thick
  )
{
  INT32   dx, dy, sx, sy, err, e2;
  INT32   Half;

  if (Thick == 0) {
    Thick = 1;
  }

  Half = (INT32)(Thick / 2);

  dx = x1 - x0;
  if (dx < 0) {
    dx = -dx;
  }

  dy = y1 - y0;
  if (dy < 0) {
    dy = -dy;
  }

  sx = (x0 < x1) ? 1 : -1;
  sy = (y0 < y1) ? 1 : -1;
  err = dx - dy;

  for ( ; ; ) {
    UiBlendRect (Buf, BufW, BufH, x0 - Half, y0 - Half, Thick, Thick, Color, 255);

    if ((x0 == x1) && (y0 == y1)) {
      break;
    }

    e2 = 2 * err;
    if (e2 > -dy) {
      err -= dy;
      x0  += sx;
    }

    if (e2 < dx) {
      err += dx;
      y0  += sy;
    }
  }
}

// ---------------------------------------------------------------------------
// Blits
// ---------------------------------------------------------------------------

VOID
UiCopyRect (
  IN OUT UINT32  *Dst,
  IN     UINT32  DstW,
  IN     UINT32  DstH,
  IN     INT32   dx,
  IN     INT32   dy,
  IN     CONST UINT32  *Src,
  IN     UINT32  SrcW,
  IN     UINT32  SrcH,
  IN     INT32   sx,
  IN     INT32   sy,
  IN     INT32   w,
  IN     INT32   h
  )
{
  INT32   X0 = dx;
  INT32   Y0 = dy;
  INT32   W0 = w;
  INT32   H0 = h;
  INT32   Row;

  if (!ClipRect (&X0, &Y0, &W0, &H0, DstW, DstH)) {
    return;
  }

  // destination was clipped by (X0-dx, Y0-dy): shift source accordingly
  sx += (X0 - dx);
  sy += (Y0 - dy);
  dx  = X0;
  dy  = Y0;
  w   = W0;
  h   = H0;

  // clamp source side
  if (sx < 0) {
    dx  -= sx;
    w   += sx;
    sx   = 0;
  }

  if (sy < 0) {
    dy  -= sy;
    h   += sy;
    sy   = 0;
  }

  if (sx + w > (INT32)SrcW) {
    w = (INT32)SrcW - sx;
  }

  if (sy + h > (INT32)SrcH) {
    h = (INT32)SrcH - sy;
  }

  if ((w <= 0) || (h <= 0)) {
    return;
  }

  for (Row = 0; Row < h; Row++) {
    CopyMem (
      Dst + (UINTN)(dy + Row) * DstW + dx,
      Src + (UINTN)(sy + Row) * SrcW + sx,
      (UINTN)w * sizeof (UINT32)
      );
  }
}

VOID
UiBlendSrc (
  IN OUT UINT32  *Dst,
  IN     UINT32  DstW,
  IN     UINT32  DstH,
  IN     INT32   dx,
  IN     INT32   dy,
  IN     CONST UINT32  *Src,
  IN     UINT32  SrcW,
  IN     UINT32  SrcH,
  IN     INT32   sx,
  IN     INT32   sy,
  IN     INT32   w,
  IN     INT32   h,
  IN     UINT32  Alpha
  )
{
  INT32   X0 = dx, Y0 = dy, W0 = w, H0 = h;
  INT32   Row;

  if (!ClipRect (&X0, &Y0, &W0, &H0, DstW, DstH)) {
    return;
  }

  sx += (X0 - dx);
  sy += (Y0 - dy);
  dx  = X0;
  dy  = Y0;
  w   = W0;
  h   = H0;

  if (sx < 0) {
    dx -= sx;
    w  += sx;
    sx  = 0;
  }

  if (sy < 0) {
    dy -= sy;
    h  += sy;
    sy  = 0;
  }

  if (sx + w > (INT32)SrcW) {
    w = (INT32)SrcW - sx;
  }

  if (sy + h > (INT32)SrcH) {
    h = (INT32)SrcH - sy;
  }

  if ((w <= 0) || (h <= 0) || (Alpha == 0)) {
    return;
  }

  for (Row = 0; Row < h; Row++) {
    UINT32        *D = Dst + (UINTN)(dy + Row) * DstW + dx;
    CONST UINT32  *S = Src + (UINTN)(sy + Row) * SrcW + sx;
    INT32         X;

    for (X = 0; X < w; X++) {
      BlendPix (&D[X], S[X], Alpha);
    }
  }
}

VOID
UiDrawSprite (
  IN OUT UINT32  *Dst,
  IN     UINT32  DstW,
  IN     UINT32  DstH,
  IN     INT32   dx,
  IN     INT32   dy,
  IN     CONST UINT32  *Sprite,
  IN     UINT32  SW,
  IN     UINT32  SH
  )
{
  INT32  X0  = dx;
  INT32  Y0  = dy;
  INT32  CW  = (INT32)SW;
  INT32  CH  = (INT32)SH;
  INT32  Row;
  INT32  Col;

  if (!UiClipBox (&X0, &Y0, &CW, &CH)) {
    return;
  }

  for (Row = Y0 - dy; Row < Y0 - dy + CH; Row++) {
    INT32  Ty = dy + Row;

    if ((Ty < 0) || (Ty >= (INT32)DstH)) {
      continue;
    }

    for (Col = X0 - dx; Col < X0 - dx + CW; Col++) {
      INT32   Tx = dx + Col;
      UINT32  C;

      if ((Tx < 0) || (Tx >= (INT32)DstW)) {
        continue;
      }

      C = Sprite[(UINTN)Row * SW + (UINTN)Col];
      if ((C >> 24) != 0) {
        BlendPix (&Dst[(UINTN)Ty * DstW + Tx], C, C >> 24);
      }
    }
  }
}

VOID
UiDrawMask (
  IN OUT UINT32  *Dst,
  IN     UINT32  DstW,
  IN     UINT32  DstH,
  IN     INT32   dx,
  IN     INT32   dy,
  IN     CONST UINT8   *Mask,
  IN     UINT32  MW,
  IN     UINT32  MH,
  IN     UINT32  Color
  )
{
  STATIC CONST UINT32  mAlpha[4] = { 0, 85, 170, 255 };
  UINT32  RowBytes = (MW + 3) / 4;
  INT32   X0  = dx;
  INT32   Y0  = dy;
  INT32   CW  = (INT32)MW;
  INT32   CH  = (INT32)MH;
  INT32   Row;
  INT32   Col;

  if (!UiClipBox (&X0, &Y0, &CW, &CH)) {
    return;
  }

  for (Row = Y0 - dy; Row < Y0 - dy + CH; Row++) {
    INT32  Ty = dy + Row;

    if ((Ty < 0) || (Ty >= (INT32)DstH)) {
      continue;
    }

    for (Col = X0 - dx; Col < X0 - dx + CW; Col++) {
      INT32   Tx = dx + Col;
      UINT32  A;

      if ((Tx < 0) || (Tx >= (INT32)DstW)) {
        continue;
      }

      A = mAlpha[(Mask[(UINTN)Row * RowBytes + ((UINTN)Col >> 2)] >> (6 - 2 * (Col & 3))) & 3];
      if (A != 0) {
        BlendPix (&Dst[(UINTN)Ty * DstW + Tx], Color, A);
      }
    }
  }
}

VOID
UiDropShadow (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   x,
  IN     INT32   y,
  IN     INT32   w,
  IN     INT32   h,
  IN     INT32   r,
  IN     INT32   blur,
  IN     UINT32  Alpha
  )
{
  INT32   i;
  INT32   n;
  INT32   per;

  if (blur < 2) {
    blur = 2;
  }

  if (blur > 16) {
    blur = 16;
  }

  n   = blur / 2;
  per = (INT32)Alpha / n;

  //
  // Concentric rounded rects: cheap approximation of a gaussian blur.
  // Outer rings first so inner rings stack on top of them.
  //
  for (i = n; i >= 1; i--) {
    INT32   ext = i * 2;
    UINT32  a   = (UINT32)per + ((UINT32)per * (n - i)) / n;

    UiFillRound (
      Buf, BufW, BufH,
      x - ext, y - ext + 2,                 // slight downward offset, like GoodEfi
      w + 2 * ext, h + 2 * ext,
      r + ext,
      UI_RGB (0, 0, 0),
      a
      );
  }
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

BOOLEAN
UiPtInRect (
  INT32  px,
  INT32  py,
  INT32  x,
  INT32  y,
  INT32  w,
  INT32  h
  )
{
  return (px >= x) && (px < x + w) && (py >= y) && (py < y + h);
}

BOOLEAN
UiIntersect (
  IN  CONST UI_RECTI  *A,
  IN  CONST UI_RECTI  *B,
  OUT UI_RECTI        *R
  )
{
  INT32  X0 = (A->X > B->X) ? A->X : B->X;
  INT32  Y0 = (A->Y > B->Y) ? A->Y : B->Y;
  INT32  X1 = (A->X + A->W < B->X + B->W) ? A->X + A->W : B->X + B->W;
  INT32  Y1 = (A->Y + A->H < B->Y + B->H) ? A->Y + A->H : B->Y + B->H;

  R->X = X0;
  R->Y = Y0;
  R->W = X1 - X0;
  R->H = Y1 - Y0;
  return (R->W > 0) && (R->H > 0);
}

UINT32
UiLerpColor (
  UINT32  c0,
  UINT32  c1,
  UINT32  t     // 0..256
  )
{
  UINT32  r0, g0, b0, r1, g1, b1;

  if (t > 256) {
    t = 256;
  }

  r0 = (c0 >> 16) & 0xFF;
  g0 = (c0 >> 8) & 0xFF;
  b0 = c0 & 0xFF;
  r1 = (c1 >> 16) & 0xFF;
  g1 = (c1 >> 8) & 0xFF;
  b1 = c1 & 0xFF;

  return ((r0 + ((r1 - (INT32)r0) * (INT32)t >> 8)) << 16) |
         ((g0 + ((g1 - (INT32)g0) * (INT32)t >> 8)) << 8) |
          (b0 + ((b1 - (INT32)b0) * (INT32)t >> 8));
}

/**
  Windows-11 style overlay scrollbar for long lists (see UiLib.h).

  A 4px translucent track with a pill-shaped thumb. Purely decorative
  geometry: it reflects the current scroll position, it is not draggable
  (mouse wheel / keys keep driving the scroll).
**/
VOID
UiScrollBar (
  IN OUT UINT32  *Buf,
  IN     UINT32  BufW,
  IN     UINT32  BufH,
  IN     INT32   TrackX,
  IN     INT32   TrackY,
  IN     INT32   TrackH,
  IN     UINT32  Top,
  IN     UINT32  Total,
  IN     UINT32  Visible
  )
{
  CONST UI_THEME  *T;
  INT32  MaxTop;
  INT32  ThumbH;
  INT32  ThumbY;

  if ((Total <= Visible) || (Visible == 0) || (TrackH < 16)) {
    return;
  }

  MaxTop = (INT32)(Total - Visible);

  if ((INT32)Top > MaxTop) {
    Top = (UINT32)MaxTop;
  }

  ThumbH = (TrackH * (INT32)Visible) / (INT32)Total;

  if (ThumbH < 22) {
    ThumbH = 22;
  }

  if (ThumbH > TrackH) {
    ThumbH = TrackH;
  }

  ThumbY = TrackY + (((TrackH - ThumbH) * (INT32)Top) / MaxTop);

  T = UiThemeRef ();

  UiBlendRect (Buf, BufW, BufH, TrackX, TrackY, 4, TrackH, T->Divider, 80);
  UiFillRound (Buf, BufW, BufH, TrackX, ThumbY, 4, ThumbH, 2, T->TextSecondary, 235);
}
