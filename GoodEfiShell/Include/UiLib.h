/** @file
  GoodEfiUiLib - application-side helper library for the GoodEfiUiProtocol API.

  Provides:
    - UiConnect()/Ui()           protocol access
    - UiRun()                    window+event-loop bootstrap (callback style)
    - UiCreate/UiClose           window helpers
    - 2D drawing into a UINT32 0x00RRGGBB buffer (the window back buffer):
      rectangles, rounded rectangles, gradients, alpha blend, sprites/icons,
      and proportional text with generated Segoe UI / Consolas bitmap fonts.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef __GOOD_EFI_UI_LIB_H__
#define __GOOD_EFI_UI_LIB_H__

#include <Uefi.h>
#include <Protocol/GoodEfiUiProtocol.h>

// ============================================================================
// Connection / lifecycle
// ============================================================================

/// Locate the GoodEfiUiProtocol. Call once at app entry.
/// Returns EFI_NOT_FOUND when no graphical shell is running.
EFI_STATUS
EFIAPI
UiConnect (
  VOID
  );

/// The protocol pointer (NULL if not connected).
GOOD_EFI_UI_PROTOCOL *
EFIAPI
Ui (
  VOID
  );

/// Create a window bound to Context and run the callback event loop until the
/// window is destroyed. WndProc receives all events. ImageBase/ImageHandle:
/// pass the parameters of your UEFI image entry point.
/// Typical app:
///   UiRun(ImageHandle, L"Hello", 320, 200, GOOD_EFI_WS_RESIZABLE, WndProc, &Ctx);
EFI_STATUS
EFIAPI
UiRun (
  IN EFI_HANDLE        ImageHandle OPTIONAL,
  IN CONST CHAR16      *Title,
  IN UINT32            Width,
  IN UINT32            Height,
  IN UINT32            Style,
  IN GOOD_EFI_UI_WNDPROC  WndProc,
  IN VOID              *Context
  );

/// Close the current loop's window (called from WndProc on WM_CLOSE).
VOID
EFIAPI
UiClose (
  VOID
  );

// Convenience wrappers over the protocol -----------------------------------
EFI_STATUS EFIAPI UiGetInfo        (OUT GOOD_EFI_UI_SYSTEM_INFO *Info);
EFI_STATUS EFIAPI UiSetTitle       (IN GOOD_EFI_UI_WINDOW W, IN CONST CHAR16 *Title);
EFI_STATUS EFIAPI UiSetPos         (IN GOOD_EFI_UI_WINDOW W, IN INT32 X, IN INT32 Y);
EFI_STATUS EFIAPI UiSetSize        (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Wd, IN UINT32 Ht);
EFI_STATUS EFIAPI UiGetGeometry    (IN GOOD_EFI_UI_WINDOW W, OUT INT32 *X, OUT INT32 *Y,
                                    OUT UINT32 *Wd, OUT UINT32 *Ht, OUT UINT32 *State);
EFI_STATUS EFIAPI UiGetBuffer      (IN GOOD_EFI_UI_WINDOW W, OUT UINT32 **Px,
                                    OUT UINT32 *Wd, OUT UINT32 *Ht);
EFI_STATUS EFIAPI UiInvalidate     (IN GOOD_EFI_UI_WINDOW W, IN CONST GOOD_EFI_RECT *R OPTIONAL);
EFI_STATUS EFIAPI UiInvalidateAll  (IN GOOD_EFI_UI_WINDOW W);
EFI_STATUS EFIAPI UiWait           (OUT GOOD_EFI_UI_EVENT *Ev, IN UINT64 TimeoutMs);
EFI_STATUS EFIAPI UiPoll           (OUT GOOD_EFI_UI_EVENT *Ev);
EFI_STATUS EFIAPI UiSetTimer       (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Id, IN UINT32 Ms, IN BOOLEAN Periodic);
EFI_STATUS EFIAPI UiKillTimer      (IN GOOD_EFI_UI_WINDOW W, IN UINT32 Id);
EFI_STATUS EFIAPI UiPost           (IN GOOD_EFI_UI_WINDOW W OPTIONAL, IN UINT32 Type, IN UINT64 Value);
EFI_STATUS EFIAPI UiLaunch         (IN EFI_HANDLE Vol OPTIONAL, IN CONST CHAR16 *Path);
EFI_STATUS EFIAPI UiLaunchEx       (IN EFI_HANDLE Vol OPTIONAL, IN CONST CHAR16 *Path, IN CONST CHAR16 *LoadOptions OPTIONAL);
EFI_STATUS EFIAPI UiMsgBox         (IN GOOD_EFI_UI_WINDOW Parent OPTIONAL, IN CONST CHAR16 *Title,
                                    IN CONST CHAR16 *Text, IN UINT32 Style, OUT UINT32 *Button OPTIONAL);
EFI_STATUS EFIAPI UiSetOption      (IN UINT32 Opt, IN UINT32 Value);
EFI_STATUS EFIAPI UiPointer        (OUT INT32 *X OPTIONAL, OUT INT32 *Y OPTIONAL, OUT UINT32 *Btns OPTIONAL);
EFI_STATUS EFIAPI UiRegisterHotKey (IN GOOD_EFI_UI_WINDOW W, IN CHAR16 Char, IN UINT32 Scan,
                                    IN UINT32 ShiftMask, OUT UINT32 *HotkeyId OPTIONAL);
EFI_STATUS EFIAPI UiUnregisterHotKey (IN UINT32 HotkeyId);

// ============================================================================
// Colors
// ============================================================================
#define UI_ARGB(a,r,g,b)   ((((UINT32)(a))<<24)|(((UINT32)(r))<<16)|(((UINT32)(g))<<8)|(UINT32)(b))
#define UI_RGB(r,g,b)      (UI_ARGB(255,r,g,b))
#define UI_R(c)            (((c)>>16)&0xFF)
#define UI_G(c)            (((c)>>8)&0xFF)
#define UI_B(c)            ((c)&0xFF)
#define UI_A(c)            ((c)>>24)

/// Theme color set (matches the shell theme; via UiThemeColors()).
typedef struct {
  UINT32  WindowBg;         // client background (light/dark)
  UINT32  WindowBgAlt;      // list / alternate rows
  UINT32  WindowBorder;     // 1px window border
  UINT32  TextPrimary;
  UINT32  TextSecondary;
  UINT32  TextDisabled;
  UINT32  Accent;           // also UiGetInfo()->AccentColor
  UINT32  AccentText;       // text on accent
  UINT32  ControlBg;        // buttons/fields
  UINT32  ControlBgHover;
  UINT32  ControlBgPressed;
  UINT32  ControlBorder;
  UINT32  CardBg;           // settings "card" background
  UINT32  Divider;
  UINT32  TooltipBg;
  BOOLEAN Dark;
} UI_THEME;

/// Snapshot of the current theme (kept fresh by WM_THEME_CHANGED).
EFI_STATUS
EFIAPI
UiTheme (
  OUT UI_THEME  *Theme
  );

/// The same theme struct, for internal/shell use (cached copy refresh).
CONST UI_THEME *
EFIAPI
UiThemeRef (
  VOID
  );

/// Rebuild the cached theme from Dark + Accent (used by the shell).
VOID
EFIAPI
UiThemeRebuild (
  IN BOOLEAN   Dark,
  IN UINT32    Accent
  );

// ============================================================================
// Fonts (generated by Tools/GenFont.ps1 -> Include/Generated/GoodEfiFontData.h)
// ============================================================================
typedef struct {
  CONST CHAR8   *Name;
  UINT32        FirstChar;      // 0x20
  UINT32        CharCount;      // 95
  UINT32        LineHeight;     // pixel rows of the em box
  UINT32        Ascent;         // baseline offset from box top
  UINT8         CellW;          // max glyph bitmap width
  UINT8         CellH;          // max glyph bitmap height
  UINT8         MaxAdvance;
  UINT8         Flags;          // bit0 = monospace
  CONST UINT8   *Advance;       // [CharCount]
  CONST INT8    *OffX;          // [CharCount] ink offset from pen X
  CONST INT8    *OffY;          // [CharCount] ink offset from baseline (up = negative)
  CONST UINT8   *InkW;          // [CharCount]
  CONST UINT8   *InkH;          // [CharCount]
  CONST UINT32  *DataOff;       // [CharCount+1] into Alpha (2-bit pixels, rows
                                // padded to a byte; DataOff[i+1]-DataOff[i] used)
  CONST UINT8   *Alpha;         // 2-bit alpha: 4 px/byte, MSB-first
} UI_FONT;

extern UI_FONT  gFontUi;        // Segoe UI Regular  15 px  (titles, labels)
extern UI_FONT  gFontUiSm;      // Segoe UI Regular  12 px  (body, taskbar)
extern UI_FONT  gFontUiMd;      // Segoe UI Semibold 15 px  (headers)
extern UI_FONT  gFontMono;      // Consolas          13 px  (terminal)

// ============================================================================
// 2D drawing. All functions clip to the buffer (BufW x BufH). Buffer pixels
// are UINT32 0x00RRGGBB unless noted. "Alpha" parameters are 0..255.
// ============================================================================
VOID   UiFillRect     (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 y, INT32 w, INT32 h, UINT32 Color);
VOID   UiBlendRect    (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 y, INT32 w, INT32 h, UINT32 Color, UINT32 Alpha);
/// Horizontal+vertical symmetric gradient.
VOID   UiGradRect     (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 y, INT32 w, INT32 h, UINT32 Top, UINT32 Bottom);
/// Rounded rectangle (radius r), interior fill, alpha-blended.
VOID   UiFillRound    (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 y, INT32 w, INT32 h, INT32 r, UINT32 Color, UINT32 Alpha);
VOID   UiStrokeRound  (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 y, INT32 w, INT32 h, INT32 r, UINT32 Color, UINT32 Alpha);
VOID   UiFillEllipse  (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 cx, INT32 cy, INT32 rx, INT32 ry, UINT32 Color, UINT32 Alpha);
VOID   UiLine         (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x0, INT32 y0, INT32 x1, INT32 y1, UINT32 Color, UINT32 Thick);
/// Opaque copy of a src rect into dst pos.
VOID   UiCopyRect     (IN OUT UINT32 *Dst, UINT32 DstW, UINT32 DstH, INT32 dx, INT32 dy,
                       IN CONST UINT32 *Src, UINT32 SrcW, UINT32 SrcH, INT32 sx, INT32 sy,
                       INT32 w, INT32 h);
/// Alpha-blend Src (0x00RRGGBB) with a constant alpha.
VOID   UiBlendSrc     (IN OUT UINT32 *Dst, UINT32 DstW, UINT32 DstH, INT32 dx, INT32 dy,
                       IN CONST UINT32 *Src, UINT32 SrcW, UINT32 SrcH, INT32 sx, INT32 sy,
                       INT32 w, INT32 h, UINT32 Alpha);
/// Blend a 32bpp straight-alpha sprite (0xAARRGGBB), like generated icons.
VOID   UiDrawSprite   (IN OUT UINT32 *Dst, UINT32 DstW, UINT32 DstH, INT32 dx, INT32 dy,
                       IN CONST UINT32 *Sprite, UINT32 SW, UINT32 SH);
/// Blend a 2-bit alpha mask texture (mask[i] 0..3 -> alpha 0/85/170/255) of
/// Color over the destination.
VOID   UiDrawMask     (IN OUT UINT32 *Dst, UINT32 DstW, UINT32 DstH, INT32 dx, INT32 dy,
                       IN CONST UINT8 *Mask, UINT32 MW, UINT32 MH, UINT32 Color);
/// Soft drop shadow (dark, blurred rectangle) drawn *behind* a rounded rect.
VOID   UiDropShadow   (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 y, INT32 w, INT32 h, INT32 r, INT32 blur, UINT32 Alpha);

/// Global clip honoured by every drawing primitive on top of the buffer
/// bounds: draws touch only [x, x+w) * [y, y+h). W/H <= 0 turns it off.
/// For the compositor's per-region repaints; single-threaded: set, paint,
/// reset. Keeps alpha blends idempotent (pixels outside the region are
/// never re-blended) and cursor-only presents cheap.
VOID    UiSetClip     (INT32 x, INT32 y, INT32 w, INT32 h);
/// Shrink a box to the global clip (no-op when off). TRUE = box stays
/// non-empty. For primitives with their own pixel loops.
BOOLEAN UiClipBox     (IN OUT INT32 *X, IN OUT INT32 *Y, IN OUT INT32 *W, IN OUT INT32 *H);

// ============================================================================
// Text
// ============================================================================
UINT32 UiTextWidth    (IN CONST UI_FONT *Font, IN CONST CHAR16 *Text);
/// Draw text with baseline at (x, yBase). Color blended over background.
VOID   UiTextOut      (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 x, INT32 yBase, IN CONST CHAR16 *Text,
                       IN CONST UI_FONT *Font, UINT32 Color);
/// Draw text with a bounding box + clipping and optional '...' truncation
/// (returns TRUE if truncated). x,y = top-left; vertical center of Font cell
/// sits at y + h/2 when CenterV.
BOOLEAN UiTextOutClipped (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                          INT32 x, INT32 y, INT32 maxW, IN CONST CHAR16 *Text,
                          IN CONST UI_FONT *Font, UINT32 Color, BOOLEAN CenterV, INT32 BoxH);
/// Measure + draw a UINTN/INTN in decimal.
UINT32 UiU64ToText    (OUT CHAR16 *Buf, IN UINT64 Val);
UINT32 UiSizeText     (OUT CHAR16 *Buf, IN UINT64 Bytes);   // "1.4 GB" style

// ============================================================================
// Small UI helpers shared by shell + apps
// ============================================================================
typedef struct { INT32 X, Y, W, H; } UI_RECTI;
BOOLEAN UiPtInRect    (INT32 px, INT32 py, INT32 x, INT32 y, INT32 w, INT32 h);
BOOLEAN UiIntersect   (IN CONST UI_RECTI *A, IN CONST UI_RECTI *B, OUT UI_RECTI *R);
UINT32  UiLerpColor   (UINT32 c0, UINT32 c1, UINT32 t /*0..256*/);

/// Windows-11 style overlay scrollbar for long lists. Draws a 4px
/// translucent track with a rounded thumb sized Visible/Total and placed
/// Top/(Total-Visible). No-op when everything fits (Total <= Visible) or
/// the track is degenerate. Call *after* painting list content so the
/// thumb is not overdrawn. TrackX = left edge of the 4px column.
VOID    UiScrollBar   (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       INT32 TrackX, INT32 TrackY, INT32 TrackH,
                       UINT32 Top, UINT32 Total, UINT32 Visible);

/// Standard bottom status bar height shared by every app that has one.
#define UI_STATUS_H  24

/// Paint the standard bottom status strip, flush with the buffer bottom:
/// UI_STATUS_H tall, WindowBgAlt fill with a 1px Divider top line; Left text
/// at x=12 (TextSecondary), optional Right text right-aligned at W-12
/// (TextDisabled). Both gFontUiSm, vertically centred, clipped against each
/// other. Call last, over the content.
VOID    UiStatusBar   (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       IN CONST UI_THEME *T, IN CONST CHAR16 *Left,
                       IN CONST CHAR16 *Right OPTIONAL);
/// Same strip with explicit colours, for apps keeping a custom palette.
VOID    UiStatusBarEx (IN OUT UINT32 *Buf, UINT32 BufW, UINT32 BufH,
                       UINT32 Bg, UINT32 Divider, UINT32 LeftColor,
                       UINT32 RightColor, IN CONST CHAR16 *Left,
                       IN CONST CHAR16 *Right OPTIONAL);

// ============================================================================
// Flow layout - HTML-like box model (see UiLayout.c)
//
// Containers are rects; padding carves the content box out of them
// (UiInner). UiLayoutFlow() then stacks elements along one axis (row or
// column) honouring each element's margin (outside) and padding (inside,
// measured into UI_AUTO sizes), like CSS display:flex with margin/padding/
// flex-grow/align-items. Pure math: returns absolute rects to paint into
// and to hit-test; allocates nothing.
// ============================================================================

/// CSS-like spacing outside the element box.
typedef struct { INT32 Top, Right, Bottom, Left; } UI_MARGIN;

#define UI_MARGIN_ALL(v)   { (v), (v), (v), (v) }

/// Size keywords for UI_ELEM.W / UI_ELEM.H.
/// UI_AUTO (0): size measured from Text/Font along that axis (+padding).
/// UI_FILL:     take the free space - split evenly among UI_FILL siblings
///              on the main axis; on the cross axis = stretch to the
///              content box (minus margins).
/// UI_FILLW(n): like UI_FILL but claims a proportional weight n (n >= 1):
///              free space is shared as n / sum(weights), e.g. a 1:3
///              sidebar/split is UI_FILLW(1) next to UI_FILLW(3).
#define UI_AUTO  0
#define UI_FILL  (-1)
#define UI_FILLW(n)  (-(INT32)(n) - 1)

/// Cross-axis placement (per element via AlignSelf, or container default).
typedef enum {
  UiAlignInherit = 0,       // use the container Align
  UiAlignStart,
  UiAlignCenter,
  UiAlignEnd,
  UiAlignStretch            // cross axis: full content-box width/height
} UI_ALIGN;

/// Main-axis justification when nothing is UI_FILL (extra space placement).
typedef enum {
  UiJustifyStart = 0,
  UiJustifyCenter,
  UiJustifyEnd
} UI_JUSTIFY;

/// Flow direction: row (left->right) or column (top->bottom).
typedef enum {
  UI_FLOW_H = 0,
  UI_FLOW_V
} UI_FLOW;

typedef struct {
  CONST CHAR16   *Text;         // measured by UI_AUTO sizing (may be NULL)
  CONST UI_FONT  *Font;         // for Text; NULL => gFontUi
  INT32          W, H;          // fixed px | UI_AUTO | UI_FILL
  INT32          MinW, MinH;    // floor for measured/filled sizes
  INT32          PadL, PadT, PadR, PadB;    // inside the box (added to AUTO)
  UI_MARGIN      Margin;        // outside the box
  UI_ALIGN       AlignSelf;     // cross axis (UiAlignInherit => container)
} UI_ELEM;

/// Container box minus padding = content box (CSS box model).
UI_RECTI UiInner (IN CONST UI_RECTI *Box, INT32 PadL, INT32 PadT, INT32 PadR, INT32 PadB);

/// Lay out Count elements inside Content along Flow. Margins keep elements
/// apart and off the container edges; Gap adds extra spacing between
/// neighbours. Rects (optional) receives the final boxes in absolute coords.
/// Returns the total main-axis extent the content wants (margins + gap
/// included), e.g. for auto-height or scroll-range decisions.
INT32 UiLayoutFlow (IN CONST UI_RECTI *Content, IN UI_FLOW Flow, IN INT32 Gap,
                    IN UI_ALIGN Align, IN UI_JUSTIFY Justify,
                    IN CONST UI_ELEM *Elems, IN UINTN Count,
                    OUT UI_RECTI *Rects OPTIONAL);

/// Baseline Y for drawing Font vertically centered inside R.
INT32 UiBaselineY (IN CONST UI_RECTI *R, IN CONST UI_FONT *Font);
/// X for drawing Text horizontally centered inside R.
INT32 UiTextCX    (IN CONST UI_RECTI *R, IN CONST UI_FONT *Font, IN CONST CHAR16 *Text);

#endif // __GOOD_EFI_UI_LIB_H__
