/** @file
  GoodEfiShell compositor: wallpaper cache, screen mirror, dirty rectangles and
  the GOP present path.

  Invariant: outside ShellPresent(), gShell.Screen (the mirror) holds exactly
  the base frame (wallpaper + windows + chrome, WITHOUT the mouse cursor) and
  equals what GOP shows. ShellPresent() stamps the cursor, pushes the changed
  rectangles and restores the mirror back to cursor-free content.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Shell.h"

#define FULL_DIRTY   ((UINTN)0xFFFFFFFF)
#define NOISE_MASK   0x1F              // gNoiseTexture: one byte per pixel, 0..31

STATIC DIRTY_RECT  mLastCursorRect = { -1, -1, 0, 0 };

//
// Shape stamped at mLastCursorRect in the last present (NULL = none yet).
// A pointer move that keeps the same sprite and footprint is invisible to
// the display: without this, every pump tick re-blitted the cursor area
// even when nothing at all had changed.
//
STATIC CONST UI_CURSOR  *mLastCursorSprite = NULL;

//
// Scratch buffer holding the base pixels under the cursor while it is
// stamped into the mirror (the mirror must end every present cursor-free).
// Snapshot + restore costs a few hundred bytes of memcpy instead of one or
// two extra full composites of the pushed rects, which is what undoing the
// stamp used to mean.
//
STATIC UINT32  *mCursorSnap    = NULL;
STATIC UINTN   mCursorSnapCap = 0;   // elements in mCursorSnap

// ---------------------------------------------------------------------------
// Dirty rectangle bookkeeping
// ---------------------------------------------------------------------------

STATIC
VOID
IntersectScreen (
  IN OUT INT32   *X,
  IN OUT INT32   *Y,
  IN OUT UINT32  *W,
  IN OUT UINT32  *H
  )
{
  INT32  x0 = *X;
  INT32  y0 = *Y;
  INT32  x1 = *X + (INT32)*W;
  INT32  y1 = *Y + (INT32)*H;

  if (x0 < 0) {
    x0 = 0;
  }

  if (y0 < 0) {
    y0 = 0;
  }

  if (x1 > (INT32)gShell.ScreenW) {
    x1 = (INT32)gShell.ScreenW;
  }

  if (y1 > (INT32)gShell.ScreenH) {
    y1 = (INT32)gShell.ScreenH;
  }

  if (x1 < x0) {
    x1 = x0;
  }

  if (y1 < y0) {
    y1 = y0;
  }

  *X = x0;
  *Y = y0;
  *W = (UINT32)(x1 - x0);
  *H = (UINT32)(y1 - y0);
}

VOID
ShellDirty (
  IN INT32   X,
  IN INT32   Y,
  IN UINT32  W,
  IN UINT32  H
  )
{
  if (gShell.DirtyCount == FULL_DIRTY) {
    return;
  }

  IntersectScreen (&X, &Y, &W, &H);
  if ((W == 0) || (H == 0)) {
    return;
  }

  if (gShell.DirtyCount >= ARRAY_COUNT (gShell.Dirty)) {
    gShell.DirtyCount = FULL_DIRTY;      // too many small rects: repaint all
    return;
  }

  gShell.Dirty[gShell.DirtyCount].X = X;
  gShell.Dirty[gShell.DirtyCount].Y = Y;
  gShell.Dirty[gShell.DirtyCount].W = W;
  gShell.Dirty[gShell.DirtyCount].H = H;
  gShell.DirtyCount++;
}

VOID
ShellDirtyAll (
  VOID
  )
{
  gShell.DirtyCount = FULL_DIRTY;
}

STATIC
CONST UI_CURSOR *
ActiveCursor (
  VOID
  )
{
  return (gShell.Cursor != NULL) ? gShell.Cursor : &gCursorArrow;
}

STATIC
VOID
CursorBounds (
  OUT DIRTY_RECT  *R
  )
{
  CONST UI_CURSOR  *C = ActiveCursor ();

  R->X = gShell.PtrX - (INT32)C->HotX;
  R->Y = gShell.PtrY - (INT32)C->HotY;
  R->W = C->W;
  R->H = C->H;
  IntersectScreen (&R->X, &R->Y, &R->W, &R->H);
}

// ---------------------------------------------------------------------------
// Init / shutdown
// ---------------------------------------------------------------------------

VOID
ShellCompositorInit (
  VOID
  )
{
  mLastCursorRect.X = -1;
  mLastCursorRect.Y = -1;
  mLastCursorRect.W = 0;
  mLastCursorRect.H = 0;
  mLastCursorSprite = NULL;
}

VOID
ShellCompositorShutdown (
  VOID
  )
{
  if (mCursorSnap != NULL) {
    gBS->FreePool (mCursorSnap);
    mCursorSnap = NULL;
    mCursorSnapCap = 0;
  }

  if (gShell.Wallpaper != NULL) {
    gBS->FreePool (gShell.Wallpaper);
    gShell.Wallpaper = NULL;
  }

  if (gShell.Screen != NULL) {
    gBS->FreePool (gShell.Screen);
    gShell.Screen = NULL;
  }
}

// ---------------------------------------------------------------------------
// Wallpaper
// ---------------------------------------------------------------------------

//
// Smooth radial glow: alpha falls off from Ga at the centre to 0 at radius
// Gr (quadratic in (d/Gr)), blended over the existing pixel.
//
STATIC
VOID
AddGlow (
  IN OUT UINT32  *Pixel,
  IN     INT32   X,
  IN     INT32   Y,
  IN     INT32   Gx,
  IN     INT32   Gy,
  IN     UINT32  Gr,
  IN     UINT32  Gc,
  IN     UINT32  Ga
  )
{
  INT32   dx, dy;
  UINT32  d2, t, a;

  if (Gr == 0) {
    return;
  }

  dx = X - Gx;
  dy = Y - Gy;
  d2 = (UINT32)(dx < 0 ? -dx : dx);
  d2 = d2 * d2;
  d2 += (UINT32)(dy < 0 ? -dy : dy) * (UINT32)(dy < 0 ? -dy : dy);

  if (d2 >= Gr * Gr) {
    return;
  }

  // t = 1 - (d/Gr)^2 in 0..256 lerp units
  t = ((Gr * Gr - d2) << 8) / (Gr * Gr);
  a = (((Ga <= 255) ? Ga : 255) * t) >> 8;

  *Pixel = UiLerpColor (*Pixel, Gc, a);
}

STATIC
VOID
RenderWallpaperGradient (
  IN UINT32  TopColor,
  IN UINT32  BottomColor,
  IN INT32   G1x, IN INT32 G1y, IN UINT32 G1r, IN UINT32 G1c, IN UINT32 G1a,
  IN INT32   G2x, IN INT32 G2y, IN UINT32 G2r, IN UINT32 G2c, IN UINT32 G2a
  )
{
  UINT32  *Dst = gShell.Wallpaper;
  UINT32  Y, X;
  UINT32  H  = gShell.ScreenH;
  UINT32  W  = gShell.ScreenW;
  UINT32  Hm = (H > 1) ? (H - 1) : 1;

  if ((H == 0) || (W == 0)) {
    return;
  }

  for (Y = 0; Y < H; Y++) {
    UINT32   t    = (Y << 8) / Hm;
    UINT32   base = UiLerpColor (TopColor, BottomColor, t);
    UINT32   *Row = Dst + (UINTN)Y * W;

    for (X = 0; X < W; X++) {
      UINT32  Col = base;

      AddGlow (&Col, (INT32)X, (INT32)Y, G1x, G1y, G1r, G1c, G1a);
      AddGlow (&Col, (INT32)X, (INT32)Y, G2x, G2y, G2r, G2c, G2a);

      // film grain keeps the flat regions from banding
      Col = UiLerpColor (
              Col,
              UI_RGB (0, 0, 0),
              (gNoiseTexture[(Y & 127) * 128 + (X & 127)] & NOISE_MASK) / 4
              );
      Row[X] = Col;
    }
  }
}

VOID
ShellRenderWallpaper (
  IN UINT32  Preset
  )
{
  UINT32  W = gShell.ScreenW;
  UINT32  H = gShell.ScreenH;

  switch (Preset) {
    case 1: // aqua bloom
      RenderWallpaperGradient (
        UI_RGB (0x06, 0x2B, 0x2E), UI_RGB (0x0A, 0x14, 0x28),
        (INT32)(W * 3 / 4), (INT32)(H / 3), (UINT32)(H * 4 / 5), UI_RGB (0x2A, 0xC8, 0x9A), 150,
        (INT32)(W / 5),     (INT32)(H * 3 / 4), (UINT32)(H * 3 / 4), UI_RGB (0x2E, 0x7A, 0xD8), 120
        );
      break;

    case 2: // violet bloom
      RenderWallpaperGradient (
        UI_RGB (0x24, 0x10, 0x3A), UI_RGB (0x10, 0x0A, 0x24),
        (INT32)(W / 2), (INT32)(H * 2 / 5), (UINT32)(H * 7 / 8), UI_RGB (0x8A, 0x4A, 0xE8), 140,
        (INT32)(W * 8 / 10), (INT32)(H * 4 / 5), (UINT32)(H * 2 / 3), UI_RGB (0xE0, 0x50, 0x9A), 100
        );
      break;

    case 3: // flat slate
      UiFillRect (gShell.Wallpaper, W, H, 0, 0, (INT32)W, (INT32)H, UI_RGB (0x1E, 0x22, 0x2B));
      {
        UINT32  Y, X;

        for (Y = 0; Y < H; Y++) {
          UINT32  *Row = gShell.Wallpaper + (UINTN)Y * W;

          for (X = 0; X < W; X++) {
            Row[X] = UiLerpColor (
                       Row[X],
                       UI_RGB (0, 0, 0),
                       (gNoiseTexture[(Y & 127) * 128 + (X & 127)] & NOISE_MASK) / 5
                       );
          }
        }
      }

      break;

    case 0:
    default: // blue bloom (default)
      RenderWallpaperGradient (
        UI_RGB (0x0A, 0x24, 0x4E), UI_RGB (0x08, 0x10, 0x2A),
        (INT32)(W * 2 / 5), (INT32)(H * 2 / 5), (UINT32)(H * 8 / 9), UI_RGB (0x2E, 0x9A, 0xF0), 165,
        (INT32)(W * 8 / 10), (INT32)(H / 8), (UINT32)(H * 2 / 3), UI_RGB (0x7A, 0x5A, 0xE0), 110
        );
      break;
  }

  gShell.WallpaperPreset = Preset;
  gShell.ScreenValid     = FALSE;
  ShellDirtyAll ();
}

// ---------------------------------------------------------------------------
// Scaled icon draw (nearest neighbour, straight-alpha sprite)
// ---------------------------------------------------------------------------

VOID
ShellDrawIconScaledTint (
  IN OUT UINT32           *Dst,
  IN     UINT32           DstW,
  IN     UINT32           DstH,
  IN     INT32            dx,
  IN     INT32            dy,
  IN     INT32            dw,
  IN     INT32            dh,
  IN     CONST UI_SPRITE  *Icon,
  IN     UINT32           Tint         // 0 = keep the sprite's own colors
  )
{
  INT32   X, Y;

  if ((Icon == NULL) || (dw <= 0) || (dh <= 0)) {
    return;
  }

  for (Y = 0; Y < dh; Y++) {
    INT32         Ty  = dy + Y;
    UINT32        sy  = (UINT32)Y * Icon->H / (UINT32)dh;
    CONST UINT32  *SrcRow;

    if ((Ty < 0) || (Ty >= (INT32)DstH)) {
      continue;
    }

    if (sy >= Icon->H) {
      sy = Icon->H - 1;
    }

    SrcRow = Icon->Px + (UINTN)sy * Icon->W;

    for (X = 0; X < dw; X++) {
      INT32   Tx = dx + X;
      UINT32  sx = (UINT32)X * Icon->W / (UINT32)dw;
      UINT32  C;

      if ((Tx < 0) || (Tx >= (INT32)DstW)) {
        continue;
      }

      if (sx >= Icon->W) {
        sx = Icon->W - 1;
      }

      C = SrcRow[sx];
      if ((C >> 24) != 0) {
        if (Tint != 0) {
          C = (C & 0xFF000000u) | (Tint & 0x00FFFFFFu);
        }

        UiBlendRect (Dst, DstW, DstH, Tx, Ty, 1, 1, C, C >> 24);
      }
    }
  }
}

VOID
ShellDrawIconScaled (
  IN OUT UINT32        *Dst,
  IN     UINT32        DstW,
  IN     UINT32        DstH,
  IN     INT32         dx,
  IN     INT32         dy,
  IN     INT32         dw,
  IN     INT32         dh,
  IN     CONST UI_SPRITE  *Icon
  )
{
  ShellDrawIconScaledTint (Dst, DstW, DstH, dx, dy, dw, dh, Icon, 0);
}

// ---------------------------------------------------------------------------
// Present
// ---------------------------------------------------------------------------

STATIC
VOID
BltRectToGop (
  IN CONST DIRTY_RECT  *R
  )
{
  EFI_STATUS  Status;

  if ((R->W == 0) || (R->H == 0)) {
    return;
  }

  Status = gShell.Gop->Blt (
                         gShell.Gop,
                         (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)
                           (gShell.Screen + (UINTN)R->Y * gShell.ScreenW + R->X),
                         EfiBltBufferToVideo,
                         0,
                         0,
                         (UINTN)R->X,
                         (UINTN)R->Y,
                         R->W,
                         R->H,
                         gShell.ScreenW * sizeof (UINT32)
                         );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "GES: Blt(%u,%u %ux%u) err %r\n", R->X, R->Y, R->W, R->H, Status));
    // Blt quirk: force a full rebuild+push on the next present.
    gShell.ScreenValid = FALSE;
    ShellDirtyAll ();
  }
}

STATIC
VOID
CompositeRect (
  IN CONST DIRTY_RECT  *R
  )
{
  LIST_ENTRY      *Link;
  SHELL_WINDOW    *W;

  // 1. wallpaper base
  UiCopyRect (
    gShell.Screen, gShell.ScreenW, gShell.ScreenH,
    R->X, R->Y,
    gShell.Wallpaper, gShell.ScreenW, gShell.ScreenH,
    R->X, R->Y, (INT32)R->W, (INT32)R->H
    );

  // 2. windows back -> front
  for (Link = gShell.Windows.ForwardLink; Link != &gShell.Windows; Link = Link->ForwardLink) {
    W = CR (Link, SHELL_WINDOW, Link, GOOD_EFI_SIG);
    if ((W != NULL) && W->Visible && (W->State != WIN_STATE_MINIMIZED)) {
      ShellPaintWindow (W, R);
    }
  }

  // 3. shell chrome: taskbar strip, then the start panel on top of it
  ShellUiCopyTaskbar (R);
  ShellUiCopyPanel (R);
}

STATIC
VOID
DrawCursor (
  VOID
  )
{
  CONST UI_CURSOR  *C = (gShell.Cursor != NULL) ? gShell.Cursor : &gCursorArrow;
  CONST UI_THEME   *T = UiThemeRef ();
  INT32            Dx = gShell.PtrX - (INT32)C->HotX;
  INT32            Dy = gShell.PtrY - (INT32)C->HotY;

  // outline contrasts the fill: light cursor -> dark outline and vice versa
  UiDrawMask (
    gShell.Screen, gShell.ScreenW, gShell.ScreenH,
    Dx, Dy,
    C->Black, C->W, C->H,
    T->Dark ? UI_RGB (0x0A, 0x0A, 0x0A) : UI_RGB (0xFF, 0xFF, 0xFF)
    );
  UiDrawMask (
    gShell.Screen, gShell.ScreenW, gShell.ScreenH,
    Dx, Dy,
    C->White, C->W, C->H,
    T->Dark ? UI_RGB (0xFF, 0xFF, 0xFF) : UI_RGB (0x12, 0x12, 0x12)
    );
}

//
// Copy the footprint between the mirror and the scratch buffer (buffer
// stride is R->W). Save=TRUE grabs the base pixels, Save=FALSE puts them
// back, undoing the cursor stamp.
//
STATIC
VOID
CursorSnapCopy (
  IN CONST DIRTY_RECT  *R,
  IN UINT32            *Buf,
  IN BOOLEAN           Save
  )
{
  UINTN  Y;

  for (Y = 0; Y < R->H; Y++) {
    UINT32  *Scr = gShell.Screen + ((UINTN)R->Y + Y) * gShell.ScreenW + R->X;
    UINT32  *BufRow = Buf + Y * R->W;

    if (Save) {
      CopyMem (BufRow, Scr, R->W * sizeof (UINT32));
    } else {
      CopyMem (Scr, BufRow, R->W * sizeof (UINT32));
    }
  }
}

STATIC
BOOLEAN
RectInsideAny (
  IN CONST DIRTY_RECT  *A,
  IN CONST DIRTY_RECT  *List,
  IN UINTN             Count
  )
{
  UINTN  I;

  for (I = 0; I < Count; I++) {
    if ((A->X >= List[I].X) && (A->Y >= List[I].Y) &&
        (A->X + (INT32)A->W <= List[I].X + (INT32)List[I].W) &&
        (A->Y + (INT32)A->H <= List[I].Y + (INT32)List[I].H))
    {
      return TRUE;
    }
  }

  return FALSE;
}

VOID
ShellPresent (
  VOID
  )
{
  DIRTY_RECT  Cur;
  DIRTY_RECT  Old;
  DIRTY_RECT  List[ARRAY_COUNT (gShell.Dirty) + 1];
  UINTN       Count;
  UINTN       I;
  UINTN       Need;
  BOOLEAN     CursorChanged;
  BOOLEAN     PushGhost;
  BOOLEAN     PushFoot;
  BOOLEAN     Stamped;

  CursorBounds (&Cur);
  CursorChanged =
    (Cur.X != mLastCursorRect.X) || (Cur.Y != mLastCursorRect.Y) ||
    (Cur.W != mLastCursorRect.W) || (Cur.H != mLastCursorRect.H) ||
    (ActiveCursor () != mLastCursorSprite);

  if ((gShell.DirtyCount == 0) && !CursorChanged) {
    return;                       // mirror, GOP and the stamp are up to date
  }

  Old = mLastCursorRect;

  if (gShell.DirtyCount == FULL_DIRTY) {
    gShell.DirtyCount = 0;        // compositing may queue new damage
    Count = 1;
    List[0].X = 0;
    List[0].Y = 0;
    List[0].W = gShell.ScreenW;
    List[0].H = gShell.ScreenH;
    PushGhost = FALSE;            // the full push erases the ghost and
    PushFoot  = FALSE;            // carries the new stamp along
  } else {
    Count = gShell.DirtyCount;
    gShell.DirtyCount = 0;

    for (I = 0; I < Count; I++) {
      List[I] = gShell.Dirty[I];
    }

    //
    // A moved cursor needs its old footprint pushed to erase the ghost and
    // its new one pushed with the stamp. Regions already inside a damage
    // rect ride along with it; the mirror keeps base pixels everywhere, so
    // neither footprint needs a composite, only a push.
    //
    PushGhost = (Old.W != 0) && !RectInsideAny (&Old, List, Count);
    PushFoot  = (Cur.W  != 0) && !RectInsideAny (&Cur, List, Count);
  }

  // 1. mirror = fresh base pixels for the damage set (ghost/footprint are
  //    already base there, compositing them would repaint the world for a
  //    few square pixels of cursor)
  for (I = 0; I < Count; I++) {
    CompositeRect (&List[I]);
  }

  // 2. stamp the cursor into the mirror (snapshot first: it must not stay)
  Stamped = FALSE;
  if (Cur.W != 0) {
    Need = (UINTN)Cur.W * Cur.H;

    if (Need > mCursorSnapCap) {
      if (mCursorSnap != NULL) {
        gBS->FreePool (mCursorSnap);
        mCursorSnap = NULL;
        mCursorSnapCap = 0;
      }

      if (!EFI_ERROR (gBS->AllocatePool (EfiRuntimeServicesData, Need * sizeof (UINT32),
                                         (VOID **)&mCursorSnap)))
      {
        mCursorSnapCap = Need;
      } else {
        mCursorSnap = NULL;
      }
    }

    if (mCursorSnap != NULL) {
      CursorSnapCopy (&Cur, mCursorSnap, TRUE);
      DrawCursor ();
      Stamped = TRUE;
    }
  }

  //
  // 3. push. Order matters where the footprints touch: ghost (base) first,
  //    then the damage set (stamped wherever it overlaps the cursor), then
  //    the bare footprint with the stamp, so the cursor is never erased by
  //    a later base push.
  //
  if (PushGhost) {
    BltRectToGop (&Old);
  }

  for (I = 0; I < Count; I++) {
    BltRectToGop (&List[I]);
  }

  if (PushFoot) {
    BltRectToGop (&Cur);
  }

  // 4. mirror back to cursor-free base content
  if (Stamped) {
    CursorSnapCopy (&Cur, mCursorSnap, FALSE);
  }

  mLastCursorRect   = Cur;
  mLastCursorSprite = Stamped ? ActiveCursor () : NULL;
}
