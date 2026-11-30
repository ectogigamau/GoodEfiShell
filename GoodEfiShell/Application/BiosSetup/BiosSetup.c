/** @file
  BiosSetup - a GUI BIOS configuration app for the GoodEfiShell desktop.

  Enumerates every form set that has an EFI_HII_CONFIG_ACCESS_PROTOCOL on its
  driver handle (the same list SetupBrowserDxe works with), parses the IFR
  opcode stream and renders the forms as GoodEfi-style pages. The visible
  options can be walked with keyboard or mouse and changed: one-of options
  cycle, checkboxes toggle, numerics step or take a typed-in number (Enter
  opens the number box, digits on the row start one, clamped to the
  question's minimum and maximum); the new value is committed through
  the driver callback chain (CHANGING -> RouteConfig -> CHANGED) exactly like
  the text browser does, so it lands wherever the driver keeps it.

  Pages:   0 = driver (form set) list   1 = form list   2 = questions
  Keys:    Up/Down/PgUp/PgDn/Home/End navigate   Enter open / activate
           a one-of opens its drop-down list (Up/Down choose, Enter picks,
           Esc closes); a numeric opens its number box (Enter commits,
           Esc cancels, Backspace erases); Left/Right still step values
           directly   Esc back   F5 rescan   F4 show / hide hidden settings
  Mouse:   click selects, click on the selected row or double-click opens or
           activates, wheel scrolls.  A one-of row opens a drop-down list;
           inside it a click picks, a click outside closes, the wheel moves
           the highlight.

  suppress-if / gray-out-if / disable-if expressions run through a tiny
  evaluator (TRUE/FALSE/AND/OR/NOT). Anything it cannot resolve is treated as
  "do not hide, do not gray" - fail-open, same as the text browser does when
  an expression errors out.  Questions a setup browser may leave out - those
  inside a suppress-if that is true, or that the evaluator could not resolve -
  are still rendered, tagged "[hidden]" after the prompt, so the whole option
  tree stays reachable; F4 or the "Hidden on" toolbar button hides them.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/SimpleTextIn.h>              // SCAN_* codes
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/HiiDatabase.h>
#include <Protocol/HiiString.h>
#include <Protocol/HiiConfigAccess.h>
#include <Uefi/UefiInternalFormRepresentation.h>
#include <UiLib.h>

//
// Tiano extended-opcode GUID (label / banner pseudo opcodes). Kept local so
// the module only depends on MdePkg headers.
//
STATIC CONST EFI_GUID  mTianoGuid = {
  0x49817d7b, 0x03a8, 0x4f37, { 0xbc, 0x9a, 0x0f, 0xa1, 0xdf, 0x4e, 0xcc, 0x30 }
};

#define EXTEND_OP_LABEL   0x00
#define EXTEND_OP_BANNER  0x01

#pragma pack(1)
//
// On-wire layout of the Tiano banner GUID opcode (MdeModuleHii.h equivalent).
//
typedef struct {
  EFI_IFR_OP_HEADER    Header;
  EFI_GUID             Guid;
  UINT8                ExtendOpCode;
  EFI_STRING_ID        Title;
  UINT16               LineNumber;
  UINT8                Alignment;
} EFI_IFR_GUID_BANNER_LOCAL;
#pragma pack()
#define FORM_SET_FLAGS_DISPLAY_HIDDEN  0x01   // EFI_IFR_FORM_SET.Flags bit

#define BS_TB_H      40                        // toolbar height
#define BS_HDR_H     26                        // list header band
#define BS_ROW_H     30                        // one row
#define BS_ST_H      UI_STATUS_H                   // unified status bar
#define BS_HELP_H    44                        // help band above the status bar

//
// Chrome colours are theme tokens, not fixed greys: the shell recolours a
// parked app's buffer by mapping its palette, so anything hardcoded here
// would keep the old theme's look until the window wakes up again.
//
#define BS_TB_BG(T)    ((T)->WindowBgAlt)      // toolbar band
#define BS_BAND_BG(T)  ((T)->WindowBgAlt)      // help / status bands
#define BS_DROP_BG(T)  ((T)->CardBg)           // drop-down list panel
#define BS_VAL_W     340                       // value column width
#define BS_DROP_IH   26                        // drop-down list item height
#define BS_DROP_MAXV 8                         // rows a drop-down list shows at once
#define BS_PROMPT    120
#define BS_HELP      240
#define BS_VALTXT    96
#define BS_MAXOPT    64
#define BS_STATUS    200
#define BS_EDIT      130

//
// Question "effect" bits accumulated from suppress/gray-out/disable scopes.
// EFF_SUPP_UNK marks a question that sits inside a suppress-if the evaluator
// could not resolve: a real setup browser may well hide it, so it counts as
// hidden-class for the show/hide toggle and carries the "[hidden]" tag.
//
#define EFF_SUPPRESS  0x01
#define EFF_GRAY      0x02
#define EFF_DISABLE   0x04
#define EFF_SUPP_UNK  0x08

//
// EFI_IFR_DISPLAY (bits 4-5 of the numeric / one-of flags) values; the names
// live in private browser headers, the encoding is part of the IFR spec.
//
#define DISP_INT_DEC    0x00                   // EFI_IFR_DISPLAY_INT_DEC
#define DISP_UINT_DEC   0x10                   // EFI_IFR_DISPLAY_UINT_DEC
#define DISP_UINT_HEX   0x20                   // EFI_IFR_DISPLAY_UINT_HEX
#define DISP_ASCII      0x30                   // EFI_IFR_DISPLAY_ASCII

//
// Size of an opcode header plus a question header, the part every question
// opcode starts with.  VfrCompile only emits the bytes a question really needs
// (a one-of with 8 bit values is far shorter than EFI_IFR_ONE_OF), so the
// parser gates on this minimum instead of on sizeof (the opcode struct).
//
#define BS_IFR_Q_MIN    (sizeof (EFI_IFR_OP_HEADER) + sizeof (EFI_IFR_QUESTION_HEADER))

typedef struct {
  CHAR16             Text[64];
  EFI_IFR_TYPE_VALUE Val;
  UINT8              Type;                     // EFI_IFR_TYPE_* of the value
  UINT8              Flags;                    // EFI_IFR_OPTION_DEFAULT ...
} BS_OPT;

typedef struct {
  UINT8    Kind;                               // originating opcode
  UINT8    Type;                               // callback type
  UINT16   QId;
  UINT16   VsId;                               // var store id, 0 = none
  UINT16   VsOffset;
  EFI_STRING_ID  VsNameTok;                    // name-value var stores
  UINT8    QFlags;                             // EFI_IFR_FLAG_* of the question
  UINT8    Effect;                             // EFF_* bits
  CHAR16   Prompt[BS_PROMPT];
  CHAR16   Help[BS_HELP];
  BS_OPT   Opt[BS_MAXOPT];
  UINTN    OptCount;
  CHAR16   Text2[BS_PROMPT];                   // EFI_IFR_TEXT second string
  UINTN    Align;                              // banner alignment
  UINT8    NumSize;                            // 1/2/4/8 bytes
  UINT8    NumDisp;                            // EFI_IFR_DISPLAY_*
  UINT8    StrMax;                             // max size of a string question
  UINT8    BitField;                           // value lives in a bit field
  UINT8    BitWidth;                           // bits of the field when BitField
  UINT16   BitOffset;                          // bit offset inside the var store
  INT64    Min;
  INT64    Max;
  INT64    Step;
  UINT16   RefFormId;
  EFI_GUID RefFsGuid;                          // REF target form set
  CHAR16   ValText[BS_VALTXT];
  EFI_IFR_TYPE_VALUE  Val;
  BOOLEAN  HasVal;
} BS_Q;

typedef struct {
  UINT16   Id;
  UINT8    Kind;                               // 0 = buffer, 1 = name/value, 2 = EFI variable
  UINT8    Pad;
  UINT16   Size;                               // var store size in bytes, 0 = unknown
  UINT32   Attributes;                         // EFI variable attributes (kind 2)
  EFI_GUID Guid;
  CHAR8    Name[40];                           // ASCII name carried by the opcode
} BS_VS;

typedef struct {
  UINT16   FormId;
  CHAR16   Title[BS_PROMPT];
  BS_Q     *Q;
  UINTN    Count;
  UINTN    Cap;
} BS_FORM;

typedef struct {
  EFI_HII_HANDLE     Hii;
  EFI_HANDLE         Drv;
  EFI_HII_CONFIG_ACCESS_PROTOCOL  *Cfg;
  EFI_GUID           Guid;
  CHAR16             GuidText[40];
  CHAR16             Title[BS_PROMPT];
  BS_VS              Vs[12];
  UINTN              VsCount;
  BS_FORM            *F;
  UINTN              FormCount;
  UINTN              FormCap;
  BOOLEAN            FormOpened;               // FORM_OPEN callback was sent
} BS_SET;

STATIC EFI_HII_DATABASE_PROTOCOL  *mHiiDb;
STATIC EFI_HII_STRING_PROTOCOL    *mHiiStr;
STATIC GOOD_EFI_UI_WINDOW            mWin;

STATIC BS_SET  *mSets;
STATIC UINTN   mSetCount;
STATIC UINTN   mPage;                          // 0 sets | 1 forms | 2 questions
STATIC BS_SET  *mSet;                          // current set on pages 1/2
STATIC BS_FORM *mForm;                         // current form on page 2
STATIC UINTN   mSel;                           // selected row index
STATIC UINTN   mTop;                           // first visible row (row units)
STATIC CHAR16  mStatus[BS_STATUS];
STATIC BOOLEAN mEditing;
STATIC BOOLEAN mEditNum;                   // the edit box holds a number
STATIC CHAR16  mEdit[BS_EDIT];
STATIC BOOLEAN mQuit;
STATIC UINTN   mBackSel;                       // set index to restore on Esc
STATIC INT32   mCW;                            // client size, cached at paint
STATIC INT32   mCH;
STATIC INT32   mHover;                         // hovered toolbar button, -1 none
STATIC INT32   mPress;                         // pressed toolbar button, -1 none
STATIC BOOLEAN mDrop;                          // one-of drop-down list is open
STATIC BOOLEAN mShowHidden = TRUE;             // render suppress-if-ed questions, tagged
STATIC INTN    mDropOpt;                       // option highlighted in the list
STATIC INTN    mDropTop;                       // first option shown in the list
STATIC INT32   mDropX;                         // popup box, cached when it opens
STATIC INT32   mDropY;
STATIC INT32   mDropW;
STATIC INT32   mDropH;

//
// VfrCompile wraps every question that refers to a bit field of a var store in
// an EFI_IFR_GUID_OP scope carrying EDKII_IFR_BIT_VARSTORE_GUID.  Inside such a
// scope the VarStoreInfo of the wrapped question is a bit offset and its Flags
// carry the width of the field (and the display style) instead of a number
// size, so the parser has to know that it is inside one.
//
STATIC CONST EFI_GUID  mBitVsGuid = {
  0x82DDD68B, 0x9163, 0x4187, { 0x9B, 0x27, 0x20, 0xA8, 0xFD, 0x60, 0xA7, 0x1D }
};

#define BS_BIT_SIZE_BIT    0x3F                // EDKII_IFR_NUMERIC_SIZE_BIT
#define BS_BIT_DISPLAY_BIT 0xC0                // EDKII_IFR_DISPLAY_BIT

#define BTN_BACK   0
#define BTN_RESCAN 1
#define BTN_HIDDEN 2

//
// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
//

STATIC
VOID
BsSay (
  IN CONST CHAR16  *Msg
  )
{
  StrnCpyS (mStatus, BS_STATUS, Msg, BS_STATUS - 2);
}

//
// Alignment-safe GUID compare: IFR stream members can sit at odd addresses.
//
STATIC
BOOLEAN
BsGuidEq (
  IN CONST VOID  *A,
  IN CONST VOID  *B
  )
{
  EFI_GUID  X;
  EFI_GUID  Y;

  CopyMem (&X, A, sizeof (X));
  CopyMem (&Y, B, sizeof (Y));
  return CompareGuid (&X, &Y);
}

//
// Fetch one HII string token into a fixed buffer. GetString in this tree is
// buffer-based, so probe the size first and pick a language the package
// really supports, preferring "eng".
//
STATIC
VOID
BsToken (
  IN     EFI_HII_HANDLE  Hii,
  IN     EFI_STRING_ID   Token,
  OUT    CHAR16          *Buf,
  IN     UINTN           Size                        // in CHAR16 units
  )
{
  EFI_STATUS  Status;
  UINTN       StrSize;
  UINTN       LangSize;
  CHAR16      OneCh;
  CHAR8       OneCh8;
  CHAR8       *Sup;
  CHAR8       *Lang;
  CHAR8       *Nxt;
  CHAR8       *Best;
  CHAR16      *Tmp;

  Buf[0] = 0;
  if ((Hii == NULL) || (Token == 0) || (mHiiStr == NULL)) {
    return;
  }

  Sup  = NULL;
  Best = NULL;

  StrSize = 0;
  Status  = mHiiStr->GetString (mHiiStr, "eng", Hii, Token, &OneCh, &StrSize, NULL);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    Best = "eng";
  } else if (Status == EFI_SUCCESS) {
    return;                                          // empty string
  } else {
    LangSize = 0;
    if (mHiiStr->GetLanguages (mHiiStr, Hii, &OneCh8, &LangSize) != EFI_BUFFER_TOO_SMALL) {
      return;
    }

    Sup = AllocateZeroPool (LangSize + 1);
    if (Sup == NULL) {
      return;
    }

    if (EFI_ERROR (mHiiStr->GetLanguages (mHiiStr, Hii, Sup, &LangSize))) {
      FreePool (Sup);
      return;
    }

    for (Lang = Sup; *Lang != 0; Lang = Nxt) {
      Nxt = Lang;
      while ((*Nxt != 0) && (*Nxt != ';')) {
        Nxt++;
      }

      if (*Nxt == ';') {
        *Nxt++ = 0;
      }

      StrSize = 0;
      Status  = mHiiStr->GetString (mHiiStr, Lang, Hii, Token, &OneCh, &StrSize, NULL);

      if (Status == EFI_BUFFER_TOO_SMALL) {
        Best = Lang;
        break;
      }

      if (Status == EFI_SUCCESS) {
        return;                                      // empty string
      }
    }
  }

  if (Best == NULL) {
    if (Sup != NULL) {
      FreePool (Sup);
    }

    return;
  }

  Tmp = AllocatePool (StrSize + sizeof (CHAR16));
  if (Tmp != NULL) {
    if (!EFI_ERROR (mHiiStr->GetString (mHiiStr, Best, Hii, Token, Tmp, &StrSize, NULL))) {
      StrnCpyS (Buf, Size, Tmp, Size - 2);
    }

    FreePool (Tmp);
  }

  if (Sup != NULL) {
    FreePool (Sup);
  }
}

STATIC
BOOLEAN
BsIsVisibleQ (
  IN BS_Q  *Q
  )
{
  //
  // Text lines and subtitles render but are not selectable.  Hidden-class
  // questions (suppress-if known true, or a suppress-if the evaluator could
  // not resolve) render as well when mShowHidden is set; the row painter tags
  // them so they cannot be mistaken for regular options.
  //
  return mShowHidden || ((Q->Effect & (EFF_SUPPRESS | EFF_SUPP_UNK)) == 0);
}

STATIC
BOOLEAN
BsSelectable (
  IN BS_Q  *Q
  )
{
  if (!BsIsVisibleQ (Q)) {
    return FALSE;
  }

  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
    case EFI_IFR_CHECKBOX_OP:
    case EFI_IFR_NUMERIC_OP:
    case EFI_IFR_STRING_OP:
    case EFI_IFR_REF_OP:
    case EFI_IFR_ACTION_OP:
    case EFI_IFR_RESET_BUTTON_OP:
      return TRUE;
    default:
      return FALSE;
  }
}

//
// Number of storage bytes a question is read and written with.  A question
// that refers to a bit field is handled as the whole byte block covering the
// field (the block is fetched, the bits are picked out of it and written back),
// which is what the SetupBrowser does as well.
//
STATIC
UINT8
BsQWidth (
  IN BS_Q  *Q
  )
{
  UINTN  Bits;

  if (Q->BitField != 0) {
    Bits = (UINTN)(Q->BitOffset & 7) + ((Q->BitWidth != 0) ? Q->BitWidth : 1);
    return (UINT8)((Bits + 7) / 8);
  }

  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
    case EFI_IFR_NUMERIC_OP:
      if (Q->NumSize == 0) {
        Q->NumSize = 1;
      }

      return Q->NumSize;
    case EFI_IFR_CHECKBOX_OP:
      return 1;
    default:
      return 8;
  }
}

//
// Mask covering the bits of a bit field question.
//
STATIC
UINT64
BsBitMask (
  IN BS_Q  *Q
  )
{
  UINTN  Bits;

  Bits = (Q->BitWidth != 0) ? Q->BitWidth : 1;
  if (Bits >= 64) {
    return 0xFFFFFFFFFFFFFFFFULL;
  }

  return (LShiftU64 (1, Bits) - 1);
}

STATIC
UINT64
BsValOf (
  IN BS_Q  *Q
  )
{
  UINT8  W = BsQWidth (Q);

  switch (W) {
    case 1: return Q->Val.u8;
    case 2: return Q->Val.u16;
    case 4: return Q->Val.u32;
    default: return Q->Val.u64;
  }
}

STATIC
VOID
BsSetVal (
  IN OUT BS_Q  *Q,
  IN     UINT64  V
  )
{
  Q->Val.u64 = V;                              // little-endian overlay
  Q->HasVal  = TRUE;
}

//
// ---------------------------------------------------------------------------
// IFR opcode walking
// ---------------------------------------------------------------------------
//

//
// Return the opcode following h and the opcodes owned by its scope (the
// matching EFI_IFR_END is consumed). Returns NULL on a corrupt stream.
//
STATIC
UINT8
*
BsSkipOp (
  IN UINT8  *p,
  IN UINT8  *End
  )
{
  EFI_IFR_OP_HEADER  *h = (EFI_IFR_OP_HEADER *)p;
  EFI_IFR_OP_HEADER  *c;
  UINTN              Depth;

  if ((h->Length == 0) || (p + h->Length > End)) {
    return NULL;
  }

  Depth = h->Scope ? 1 : 0;
  p    += h->Length;

  while ((Depth != 0) && (p + sizeof (EFI_IFR_OP_HEADER) <= End)) {
    c = (EFI_IFR_OP_HEADER *)p;
    if ((c->Length == 0) || (p + c->Length > End)) {
      return NULL;
    }

    if (c->OpCode == EFI_IFR_END_OP) {
      Depth--;
    } else if (c->Scope) {
      Depth++;
    }

    p += c->Length;
  }

  return p;
}

//
// Read a little-endian number out of an opcode.  VfrCompile trims the tail of
// an opcode (a min/max/step triple is only as wide as the value it belongs to),
// so a field that was trimmed off reads as zero instead of running into the
// opcodes that follow.
//
STATIC
UINT64
BsPeek (
  IN UINT8  *Op,
  IN UINTN  Len,
  IN UINTN  Off,
  IN UINTN  Width
  )
{
  UINT64  Val;
  UINTN   I;

  Val = 0;
  for (I = 0; (I < Width) && (Off + I < Len); I++) {
    Val |= LShiftU64 (Op[Off + I], I * 8);
  }

  return Val;
}

//
// Same as BsPeek for a signed field of Width bytes.
//
STATIC
INT64
BsPeekS (
  IN UINT8  *Op,
  IN UINTN  Len,
  IN UINTN  Off,
  IN UINTN  Width
  )
{
  UINT64  Val;

  Val = BsPeek (Op, Len, Off, Width);
  if ((Width < 8) && ((Val & LShiftU64 (1, (Width * 8) - 1)) != 0)) {
    Val |= LShiftU64 (0xFFFFFFFFFFFFFFFFULL, Width * 8);
  }

  return (INT64)Val;
}

//
// Width in bytes of an EFI_IFR_TYPE_NUM_SIZE_* value.
//STATIC
UINTN
BsTypeWidth (
  IN UINT8  Type
  )
{
  return (UINTN)(1u << (Type & EFI_IFR_NUMERIC_SIZE));
}

typedef enum { TriFalse, TriTrue, TriUnknown } BS_TRI;

//
// Minimal expression evaluator: TRUE / FALSE / AND / OR / NOT. Every other
// subexpression evaluates to TriUnknown and is skipped whole.
//
STATIC
BS_TRI
BsEvalExpr (
  IN  UINT8  *p,
  IN  UINT8  *End,
  OUT UINT8  **After
  )
{
  EFI_IFR_OP_HEADER  *h;
  BS_TRI             A;
  BS_TRI             B;
  UINT8              *Q1;
  UINT8              *Q2;

  *After = End;
  if ((p == NULL) || (p + sizeof (EFI_IFR_OP_HEADER) > End)) {
    return TriUnknown;
  }

  h = (EFI_IFR_OP_HEADER *)p;
  if ((h->Length == 0) || (p + h->Length > End)) {
    return TriUnknown;
  }

  switch (h->OpCode) {
    case EFI_IFR_TRUE_OP:
    case EFI_IFR_ONE_OP:
    case EFI_IFR_ONES_OP:
      *After = p + h->Length;
      return TriTrue;

    case EFI_IFR_FALSE_OP:
    case EFI_IFR_ZERO_OP:
      *After = p + h->Length;
      return TriFalse;

    case EFI_IFR_AND_OP:
    case EFI_IFR_OR_OP:
      A = BsEvalExpr (p + h->Length, End, &Q1);
      B = BsEvalExpr (Q1, End, &Q2);
      //
      // Consume the END that closes the binary operator's scope.
      //
      if ((Q2 + sizeof (EFI_IFR_OP_HEADER) <= End) &&
          (((EFI_IFR_OP_HEADER *)Q2)->OpCode == EFI_IFR_END_OP))
      {
        Q2 += ((EFI_IFR_OP_HEADER *)Q2)->Length;
      }

      *After = Q2;
      if (h->OpCode == EFI_IFR_AND_OP) {
        if (A == TriFalse || B == TriFalse) {
          return TriFalse;
        }

        return (A == TriTrue && B == TriTrue) ? TriTrue : TriUnknown;
      } else {
        if (A == TriTrue || B == TriTrue) {
          return TriTrue;
        }

        return (A == TriFalse && B == TriFalse) ? TriFalse : TriUnknown;
      }

    case EFI_IFR_NOT_OP:
      A = BsEvalExpr (p + h->Length, End, &Q1);
      if ((Q1 + sizeof (EFI_IFR_OP_HEADER) <= End) &&
          (((EFI_IFR_OP_HEADER *)Q1)->OpCode == EFI_IFR_END_OP))
      {
        Q1 += ((EFI_IFR_OP_HEADER *)Q1)->Length;
      }

      *After = Q1;
      if (A == TriTrue) {
        return TriFalse;
      }

      if (A == TriFalse) {
        return TriTrue;
      }

      return TriUnknown;

    default:
      *After = BsSkipOp (p, End);
      if (*After == NULL) {
        *After = End;
        return TriUnknown;
      }

      return TriUnknown;
  }
}

//
// ---------------------------------------------------------------------------
// Building the in-memory model out of the IFR stream
// ---------------------------------------------------------------------------
//

STATIC
BS_FORM
*
BsAddForm (
  IN BS_SET    *Set,
  IN UINT16    FormId,
  IN EFI_STRING_ID  TitleTok
  )
{
  BS_FORM  *F;

  if (Set->FormCount == Set->FormCap) {
    Set->F = ReallocatePool (
               Set->FormCap * sizeof (BS_FORM),
               (Set->FormCap + 8) * sizeof (BS_FORM),
               Set->F
               );
    if (Set->F == NULL) {
      return NULL;
    }

    Set->FormCap += 8;
  }

  F = &Set->F[Set->FormCount++];
  ZeroMem (F, sizeof (*F));
  F->FormId = FormId;
  BsToken (Set->Hii, TitleTok, F->Title, BS_PROMPT);
  return F;
}

STATIC
BS_Q
*
BsAddQ (
  IN BS_FORM  *Form
  )
{
  BS_Q  *Q;

  if (Form->Count == Form->Cap) {
    Form->Q = ReallocatePool (
                Form->Cap * sizeof (BS_Q),
                (Form->Cap + 24) * sizeof (BS_Q),
                Form->Q
                );
    if (Form->Q == NULL) {
      Form->Cap = 0;
      return NULL;
    }

    Form->Cap += 24;
  }

  Q = &Form->Q[Form->Count++];
  ZeroMem (Q, sizeof (*Q));
  return Q;
}

//
// Walk the children of a one-of (its options) and of any scope nested in them.
// Returns the pointer at the END that closes the one-of scope, or NULL.
//
STATIC
UINT8
*
BsParseOptions (
  IN BS_SET  *Set,
  IN BS_Q    *Q,
  IN UINT8   *p,
  IN UINT8   *End
  )
{
  EFI_IFR_OP_HEADER  *h;
  UINTN              Depth;
  UINTN              Width;

  Depth = 0;
  while (p + sizeof (EFI_IFR_OP_HEADER) <= End) {
    h = (EFI_IFR_OP_HEADER *)p;
    if ((h->Length == 0) || (p + h->Length > End)) {
      return NULL;
    }

    if (h->OpCode == EFI_IFR_END_OP) {
      if (Depth == 0) {
        return p;
      }

      Depth--;
      p += h->Length;
      continue;
    }

    //
    // EFI_IFR_ONE_OF_OPTION is trimmed to the width of the value it carries,
    // so read the members one by one: text, flags, type, then the value.
    //
    if ((h->OpCode == EFI_IFR_ONE_OF_OPTION_OP) &&
        (h->Length >= (sizeof (EFI_IFR_OP_HEADER) + sizeof (EFI_STRING_ID) + 2)) &&
        (Q->OptCount < BS_MAXOPT))
    {
      Width = BsTypeWidth ((UINT8)BsPeek (p, h->Length, 5, 1));
      if ((6 + Width) <= h->Length) {
        BsToken (Set->Hii, (EFI_STRING_ID)BsPeek (p, h->Length, 2, 2),
                 Q->Opt[Q->OptCount].Text, 64);
        Q->Opt[Q->OptCount].Flags = (UINT8)BsPeek (p, h->Length, 4, 1);
        Q->Opt[Q->OptCount].Type  = (UINT8)BsPeek (p, h->Length, 5, 1);
        Q->Opt[Q->OptCount].Val.u64 = BsPeek (p, h->Length, 6, Width);
        Q->OptCount++;
      }
    }

    if (h->Scope != 0) {
      Depth++;
    }

    p += h->Length;
  }

  return End;
}

STATIC
VOID
BsFillQuestionHeader (
  IN     BS_SET                *Set,
  IN     BS_Q                  *Q,
  IN     EFI_IFR_QUESTION_HEADER  *qh,
  IN     UINT8                 Effect,
  IN     BOOLEAN               InBit,
  IN     UINT8                 OpFlags
  )
{
  Q->QId       = qh->QuestionId;
  Q->VsId      = qh->VarStoreId;
  Q->VsOffset  = qh->VarStoreInfo.VarOffset;
  Q->VsNameTok = qh->VarStoreInfo.VarName;
  Q->QFlags    = qh->Flags;
  Q->Effect    = Effect;

  if (InBit && (qh->VarStoreId != 0)) {
    //
    // The question is wrapped in a bit var store scope: VarStoreInfo counts
    // bits, not bytes, and the width of the field lives in the flags of the
    // opcode itself (a checkbox always owns a single bit).
    //
    Q->BitField  = 1;
    Q->BitOffset = qh->VarStoreInfo.VarOffset;
    Q->VsOffset  = (UINT16)(Q->BitOffset / 8);
    if (Q->Kind == EFI_IFR_CHECKBOX_OP) {
      Q->BitWidth = 1;
    } else {
      Q->BitWidth = (UINT8)(OpFlags & BS_BIT_SIZE_BIT);
      if (Q->BitWidth == 0) {
        Q->BitWidth = 1;
      }
    }
  }

  BsToken (Set->Hii, qh->Header.Prompt, Q->Prompt, BS_PROMPT);
  BsToken (Set->Hii, qh->Header.Help, Q->Help, BS_HELP);
}

//
// Depth of nested IFR scopes the parser tracks: every scope opening opcode
// (gray-out, one-of, bit var store, ...) owns an EFI_IFR_END that closes it, so
// an END only ends this level when no scope of ours is open.  The tag of a
// depth carries the EFF_* bits inherited by its children, plus 0x80 while
// inside a bit var store scope.
//
#define BS_TAG_BIT  0x80
#define BS_MAXDEPTH  24

//
// Walk the children of a FORM.  Returns the pointer at the END that closes the
// form, or NULL on corruption.
//
STATIC
UINT8
*
BsParseChildren (
  IN BS_SET   *Set,
  IN BS_FORM  *Form,
  IN UINT8    *p,
  IN UINT8    *End
  )
{
  EFI_IFR_OP_HEADER  *h;
  BS_Q               *Q;
  BS_TRI             Tri;
  UINT8              *After;
  UINT8              *Qend;
  UINT8              Bit;
  UINT8              Add;
  UINTN              Depth;
  UINT8              Tag[BS_MAXDEPTH];
  EFI_IFR_GUID_BANNER_LOCAL  *Banner;

  Depth = 0;
  Tag[0] = 0;

  while (p + sizeof (EFI_IFR_OP_HEADER) <= End) {
    h = (EFI_IFR_OP_HEADER *)p;
    if ((h->Length == 0) || (p + h->Length > End)) {
      return NULL;
    }

    if (h->OpCode == EFI_IFR_END_OP) {
      if (Depth == 0) {
        return p;
      }

      Depth--;
      p += h->Length;
      continue;
    }

    switch (h->OpCode) {
      case EFI_IFR_SUPPRESS_IF_OP:
      case EFI_IFR_GRAY_OUT_IF_OP:
      case EFI_IFR_DISABLE_IF_OP:
        Bit  = (h->OpCode == EFI_IFR_SUPPRESS_IF_OP) ? EFF_SUPPRESS :
               ((h->OpCode == EFI_IFR_GRAY_OUT_IF_OP) ? EFF_GRAY : EFF_DISABLE);
        Tri  = BsEvalExpr (p + h->Length, End, &After);
        if ((After == NULL) || (After < p + h->Length)) {
          After = p + h->Length;
        }

        //
        // Questions inside the scope inherit the effect of a condition that is
        // known to hold.  An unknown gray-out / disable-if leaves them as they
        // are; an unknown suppress-if still flags them hidden-class, because a
        // real setup browser might resolve the condition and drop the row.
        //
        if (Tri == TriTrue) {
          Add = Bit;
        } else if ((Tri == TriUnknown) && (h->OpCode == EFI_IFR_SUPPRESS_IF_OP)) {
          Add = EFF_SUPP_UNK;
        } else {
          Add = 0;
        }

        if (++Depth >= BS_MAXDEPTH) {
          return NULL;
        }

        Tag[Depth] = (UINT8)(Tag[Depth - 1] | Add);
        p = After;
        break;

      case EFI_IFR_ONE_OF_OP:
        if (h->Length >= (BS_IFR_Q_MIN + 1)) {
          UINT8  OFlags;

          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind = EFI_IFR_ONE_OF_OP;
          Q->Type = EFI_IFR_TYPE_OTHER;
          OFlags  = (UINT8)BsPeek (p, h->Length, BS_IFR_Q_MIN, 1);
          BsFillQuestionHeader (
            Set,
            Q,
            &((EFI_IFR_ONE_OF *)p)->Question,
            (UINT8)(Tag[Depth] & 0x0F),
            (BOOLEAN)((Tag[Depth] & BS_TAG_BIT) != 0),
            OFlags
            );
          if (Q->BitField != 0) {
            //
            // In a bit field the flags of the opcode carry the width of the
            // field and, two bits above their usual place, the display style -
            // exactly what the SetupBrowser shifts back.
            //
            Q->NumSize = BsQWidth (Q);
            Q->NumDisp = (UINT8)((OFlags & BS_BIT_DISPLAY_BIT) >> 2);
          } else {
            Q->NumSize = (UINT8)(1u << (OFlags & EFI_IFR_NUMERIC_SIZE));
            Q->NumDisp = (UINT8)(OFlags & EFI_IFR_DISPLAY);
          }

          Qend = BsParseOptions (Set, Q, p + h->Length, End);
          if (Qend == NULL) {
            return NULL;
          }

          //
          // The options are consumed and Qend waits on the END that closes the
          // one-of scope: open the scope here so that the loop only ends this
          // level once that END is reached.
          //
          if (++Depth >= BS_MAXDEPTH) {
            return NULL;
          }

          Tag[Depth] = Tag[Depth - 1];
          p          = Qend;
          break;
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_CHECKBOX_OP:
        if (h->Length >= (BS_IFR_Q_MIN + 1)) {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind = EFI_IFR_CHECKBOX_OP;
          Q->Type = EFI_IFR_TYPE_BOOLEAN;
          BsFillQuestionHeader (
            Set,
            Q,
            &((EFI_IFR_CHECKBOX *)p)->Question,
            (UINT8)(Tag[Depth] & 0x0F),
            (BOOLEAN)((Tag[Depth] & BS_TAG_BIT) != 0),
            (UINT8)BsPeek (p, h->Length, BS_IFR_Q_MIN, 1)
            );
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_NUMERIC_OP:
        if (h->Length >= (BS_IFR_Q_MIN + 1)) {
          EFI_IFR_NUMERIC  *n = (EFI_IFR_NUMERIC *)p;
          UINT8            NFlags;
          UINTN            Width;

          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          NFlags  = (UINT8)BsPeek (p, h->Length, BS_IFR_Q_MIN, 1);
          Q->Kind = EFI_IFR_NUMERIC_OP;
          Q->Type = NFlags & EFI_IFR_NUMERIC_SIZE;     // NUM_SIZE_* == type
          BsFillQuestionHeader (
            Set,
            Q,
            &n->Question,
            (UINT8)(Tag[Depth] & 0x0F),
            (BOOLEAN)((Tag[Depth] & BS_TAG_BIT) != 0),
            NFlags
            );
          if (Q->BitField != 0) {
            //
            // A bit field numeric keeps its limits in 32 bit fields and its
            // display style in the flag bits above the width of the field.
            //
            Q->NumSize = BsQWidth (Q);
            Q->NumDisp = (UINT8)((NFlags & BS_BIT_DISPLAY_BIT) >> 2);
            Q->Min     = BsPeekS (p, h->Length, BS_IFR_Q_MIN + 1, 4);
            Q->Max     = BsPeekS (p, h->Length, BS_IFR_Q_MIN + 5, 4);
            Q->Step    = BsPeekS (p, h->Length, BS_IFR_Q_MIN + 9, 4);
          } else {
            Width      = (UINTN)(1u << (NFlags & EFI_IFR_NUMERIC_SIZE));
            Q->NumSize = (UINT8)Width;
            Q->NumDisp = (UINT8)(NFlags & EFI_IFR_DISPLAY);
            if (Q->NumDisp == DISP_INT_DEC) {
              Q->Min  = BsPeekS (p, h->Length, BS_IFR_Q_MIN + 1, Width);
              Q->Max  = BsPeekS (p, h->Length, BS_IFR_Q_MIN + 1 + Width, Width);
              Q->Step = BsPeekS (p, h->Length, BS_IFR_Q_MIN + 1 + (2 * Width), Width);
            } else {
              Q->Min  = (INT64)BsPeek (p, h->Length, BS_IFR_Q_MIN + 1, Width);
              Q->Max  = (INT64)BsPeek (p, h->Length, BS_IFR_Q_MIN + 1 + Width, Width);
              Q->Step = (INT64)BsPeek (p, h->Length, BS_IFR_Q_MIN + 1 + (2 * Width), Width);
            }
          }
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_STRING_OP:
        if (h->Length >= BS_IFR_Q_MIN) {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind   = EFI_IFR_STRING_OP;
          Q->Type   = EFI_IFR_TYPE_STRING;
          Q->StrMax = (UINT8)BsPeek (p, h->Length, BS_IFR_Q_MIN + 1, 1);
          BsFillQuestionHeader (
            Set,
            Q,
            &((EFI_IFR_STRING *)p)->Question,
            (UINT8)(Tag[Depth] & 0x0F),
            FALSE,
            0
            );
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_REF_OP:
      case EFI_IFR_ACTION_OP:
        if (h->Length >= BS_IFR_Q_MIN) {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind = h->OpCode;
          if (h->OpCode == EFI_IFR_REF_OP) {
            Q->Type = EFI_IFR_TYPE_REF;
            //
            // A reference to form 0 is trimmed away by VfrCompile, and a REF3
            // names another form set after its form and question id.
            //
            Q->RefFormId = (UINT16)BsPeek (p, h->Length, 13, 2);
            CopyGuid (&Q->RefFsGuid, &Set->Guid);
            if ((h->OpCode == EFI_IFR_REF_OP) &&
                (h->Length >= (17 + sizeof (EFI_GUID))))
            {
              CopyMem (&Q->RefFsGuid, p + 17, sizeof (EFI_GUID));
            }

            BsFillQuestionHeader (
              Set,
              Q,
              &((EFI_IFR_REF *)p)->Question,
              (UINT8)(Tag[Depth] & 0x0F),
              FALSE,
              0
              );
          } else {
            Q->Type = EFI_IFR_TYPE_ACTION;
            BsFillQuestionHeader (
              Set,
              Q,
              &((EFI_IFR_ACTION *)p)->Question,
              (UINT8)(Tag[Depth] & 0x0F),
              FALSE,
              0
              );
          }
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_RESET_BUTTON_OP:
        if (h->Length >= (sizeof (EFI_IFR_OP_HEADER) + sizeof (EFI_IFR_STATEMENT_HEADER))) {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind = EFI_IFR_RESET_BUTTON_OP;
          Q->Type = EFI_IFR_TYPE_ACTION;
          Q->QId  = 0xFFFF;                    // statement, no question id
          BsToken (Set->Hii, ((EFI_IFR_RESET_BUTTON *)p)->Statement.Prompt, Q->Prompt, BS_PROMPT);
          BsToken (Set->Hii, ((EFI_IFR_RESET_BUTTON *)p)->Statement.Help, Q->Help, BS_HELP);
          Q->Effect = (UINT8)(Tag[Depth] & 0x0F);
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_TEXT_OP:
        if (h->Length >= (sizeof (EFI_IFR_OP_HEADER) + sizeof (EFI_IFR_STATEMENT_HEADER))) {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind   = EFI_IFR_TEXT_OP;
          Q->Effect = (UINT8)(Tag[Depth] & 0x0F);
          BsToken (Set->Hii, ((EFI_IFR_TEXT *)p)->Statement.Prompt, Q->Prompt, BS_PROMPT);
          BsToken (Set->Hii, (EFI_STRING_ID)BsPeek (p, h->Length, OFFSET_OF (EFI_IFR_TEXT, TextTwo), 2),
                   Q->Text2, BS_PROMPT);
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_SUBTITLE_OP:
        if (h->Length >= (sizeof (EFI_IFR_OP_HEADER) + sizeof (EFI_IFR_STATEMENT_HEADER))) {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind   = EFI_IFR_SUBTITLE_OP;
          Q->Effect = (UINT8)(Tag[Depth] & 0x0F);
          BsToken (Set->Hii, ((EFI_IFR_SUBTITLE *)p)->Statement.Prompt, Q->Prompt, BS_PROMPT);
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      case EFI_IFR_GUID_OP:
        if ((h->Scope != 0) &&
            (h->Length >= sizeof (EFI_IFR_OP_HEADER) + sizeof (EFI_GUID)) &&
            BsGuidEq ((EFI_GUID *)(p + sizeof (EFI_IFR_OP_HEADER)), &mBitVsGuid))
        {
          //
          // Bit var store scope: it owns the questions written against a "bit"
          // entry of a var store, so every child of it is flagged as a bit
          // field.  Its EFI_IFR_END is popped by the loop.
          //
          if (++Depth >= BS_MAXDEPTH) {
            return NULL;
          }

          Tag[Depth] = (UINT8)(Tag[Depth - 1] | BS_TAG_BIT);
          p         += h->Length;
          break;
        }

        //
        // Tiano banner pseudo opcode -> render as a text line.
        //
        Banner = (EFI_IFR_GUID_BANNER_LOCAL *)p;
        if ((h->Length >= sizeof (EFI_IFR_GUID_BANNER_LOCAL)) &&
            BsGuidEq (&Banner->Guid, &mTianoGuid) &&
            (Banner->ExtendOpCode == EXTEND_OP_BANNER))
        {
          Q = BsAddQ (Form);
          if (Q == NULL) {
            return NULL;
          }

          Q->Kind   = EFI_IFR_TEXT_OP;
          Q->Effect = (UINT8)(Tag[Depth] & 0x0F);
          Q->Align  = Banner->Alignment;
          BsToken (Set->Hii, Banner->Title, Q->Prompt, BS_PROMPT);
        }

        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;

      default:
        p = BsSkipOp (p, End);
        if (p == NULL) {
          return NULL;
        }

        break;
    }
  }

  return End;
}

STATIC
UINT8
*
BsParseForm (
  IN BS_SET  *Set,
  IN UINT8   *p,
  IN UINT8   *End
  )
{
  EFI_IFR_FORM  *f = (EFI_IFR_FORM *)p;
  BS_FORM       *Form;
  UINT8         *Qend;

  Form = BsAddForm (Set, f->FormId, f->FormTitle);
  if (Form == NULL) {
    return NULL;
  }

  Qend = BsParseChildren (Set, Form, p + f->Header.Length, End);
  if (Qend == NULL) {
    return NULL;
  }

  //
  // Qend waits on the END that closed the form: step over it so that the form
  // set scanner goes on with the opcode that follows the form.
  //
  if (Qend >= End) {
    return End;
  }

  return Qend + ((EFI_IFR_OP_HEADER *)Qend)->Length;
}

//
// The three var store opcodes carry their storage description inline: buffer
// and EFI var stores name themselves with an ASCII string, name/value stores
// have no name at all (the questions carry a name string token instead).
//
STATIC
UINT8
BsVsKind (
  IN UINT8  OpCode
  )
{
  switch (OpCode) {
    case EFI_IFR_VARSTORE_NAME_VALUE_OP:
      return 1;

    case EFI_IFR_VARSTORE_EFI_OP:
      return 2;

    default:
      return 0;
  }
}

STATIC
VOID
BsVsAsciiName (
  IN OUT BS_VS    *Vs,
  IN     CONST UINT8  *Name,
  IN     UINTN    Len
  )
{
  UINTN  I;

  for (I = 0; (I < Len) && (I < (sizeof (Vs->Name) - 1)) && (Name[I] != 0); I++) {
    Vs->Name[I] = (CHAR8)Name[I];
  }

  Vs->Name[I] = 0;
}

STATIC
VOID
BsParseFormSet (
  IN UINT8   *Data,
  IN UINTN   Len,
  IN BS_SET  *Set
  )
{
  EFI_IFR_FORM_SET       *fs = (EFI_IFR_FORM_SET *)Data;
  EFI_IFR_OP_HEADER      *h;
  EFI_IFR_VARSTORE       *v;
  EFI_IFR_VARSTORE_EFI   *Efi;
  UINT8                  *p;
  UINT8                  *End;
  UINTN                  Depth;
  BS_VS                  *Vs;

  End = Data + Len;
  if (Len < sizeof (EFI_IFR_FORM_SET) || fs->Header.OpCode != EFI_IFR_FORM_SET_OP) {
    return;
  }

  CopyMem (&Set->Guid, &fs->Guid, sizeof (EFI_GUID));
  UnicodeSPrint (Set->GuidText, sizeof (Set->GuidText), L"%g", &fs->Guid);
  BsToken (Set->Hii, fs->FormSetTitle, Set->Title, BS_PROMPT);

  //
  // A conditional scope may wrap a whole form (drivers hide pages behind
  // suppressif), so the scanner walks such scopes one opcode deep instead of
  // skipping them: only the END that closes the form set itself - with no
  // nested scope of ours still open - ends the scan.
  //
  Depth = 0;
  p     = Data + fs->Header.Length;
  while (p + sizeof (EFI_IFR_OP_HEADER) <= End) {
    h = (EFI_IFR_OP_HEADER *)p;
    if ((h->Length == 0) || (p + h->Length > End)) {
      return;
    }

    if (h->OpCode == EFI_IFR_END_OP) {
      if (Depth == 0) {
        return;                                // end of the form set
      }

      Depth--;
      p += h->Length;
      continue;
    }

    switch (h->OpCode) {
      case EFI_IFR_VARSTORE_OP:
      case EFI_IFR_VARSTORE_EFI_OP:
      case EFI_IFR_VARSTORE_NAME_VALUE_OP:
        if (Set->VsCount < (sizeof (Set->Vs) / sizeof (Set->Vs[0]))) {
          Vs = &Set->Vs[Set->VsCount++];
          ZeroMem (Vs, sizeof (*Vs));
          Vs->Kind = BsVsKind (h->OpCode);
          if (Vs->Kind == 1) {
            if (h->Length >= sizeof (EFI_IFR_VARSTORE_NAME_VALUE)) {
              Vs->Id = ((EFI_IFR_VARSTORE_NAME_VALUE *)p)->VarStoreId;
              CopyMem (&Vs->Guid, &((EFI_IFR_VARSTORE_NAME_VALUE *)p)->Guid, sizeof (EFI_GUID));
            }
          } else if ((Vs->Kind == 0) && (h->Length >= OFFSET_OF (EFI_IFR_VARSTORE, Name))) {
            v = (EFI_IFR_VARSTORE *)p;
            Vs->Id   = v->VarStoreId;
            Vs->Size = v->Size;
            CopyMem (&Vs->Guid, &v->Guid, sizeof (EFI_GUID));
            BsVsAsciiName (Vs, v->Name, h->Length - OFFSET_OF (EFI_IFR_VARSTORE, Name));
          } else if ((Vs->Kind == 2) && (h->Length >= OFFSET_OF (EFI_IFR_VARSTORE_EFI, Name))) {
            Efi = (EFI_IFR_VARSTORE_EFI *)p;
            Vs->Id         = Efi->VarStoreId;
            Vs->Size       = Efi->Size;
            Vs->Attributes = Efi->Attributes;
            CopyMem (&Vs->Guid, &Efi->Guid, sizeof (EFI_GUID));
            BsVsAsciiName (Vs, Efi->Name, h->Length - OFFSET_OF (EFI_IFR_VARSTORE_EFI, Name));
          }
        }

        p += h->Length;
        break;

      case EFI_IFR_FORM_OP:
      case EFI_IFR_FORM_MAP_OP:
        //
        // A form map is a page the same way a form is: same FormId and title
        // offsets, same END-terminated body, and goto opcodes point at it.
        //
        if (h->Length >= sizeof (EFI_IFR_FORM)) {
          p = BsParseForm (Set, p, End);
          if (p == NULL) {
            return;
          }
        } else {
          p += h->Length;
        }

        break;

      default:
        //
        // Step over one opcode.  Scopes that may contain forms (the
        // conditionals above) stay open until their END decrements Depth.
        //
        if (h->Scope) {
          Depth++;
        }

        p += h->Length;
        break;
    }
  }
}

//
// Export the FORMS package payload of a package list. Caller frees *Buf on
// success; *Data points inside it.
//
STATIC
EFI_STATUS
BsExportIfr (
  IN  EFI_HII_HANDLE  Hii,
  OUT UINT8           **Buf,
  OUT UINT8           **Data,
  OUT UINTN           *DataLen
  )
{
  EFI_STATUS                   Status;
  UINTN                        Size;
  EFI_HII_PACKAGE_LIST_HEADER  ListHdr;
  EFI_HII_PACKAGE_HEADER       PkgHdr;
  UINT8                        *Pkg;
  UINT32                       ListLen;
  UINTN                        Off;

  Size   = 0;
  Status = mHiiDb->ExportPackageLists (mHiiDb, Hii, &Size, NULL);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  *Buf = AllocatePool (Size);
  if (*Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = mHiiDb->ExportPackageLists (mHiiDb, Hii, &Size, (EFI_HII_PACKAGE_LIST_HEADER *)*Buf);
  if (EFI_ERROR (Status)) {
    FreePool (*Buf);
    return Status;
  }

  CopyMem (&ListHdr, *Buf, sizeof (ListHdr));
  ListLen = ReadUnaligned32 ((UINT32 *)&ListHdr.PackageLength);

  Off = sizeof (EFI_HII_PACKAGE_LIST_HEADER);
  while (Off + sizeof (EFI_HII_PACKAGE_HEADER) <= ListLen) {
    Pkg = *Buf + Off;
    CopyMem (&PkgHdr, Pkg, sizeof (PkgHdr));
    if (PkgHdr.Length <= sizeof (PkgHdr)) {
      break;
    }

    if ((PkgHdr.Type == EFI_HII_PACKAGE_FORMS) &&
        (Off + PkgHdr.Length <= ListLen))
    {
      *Data    = Pkg + sizeof (EFI_HII_PACKAGE_HEADER);
      *DataLen = PkgHdr.Length - sizeof (EFI_HII_PACKAGE_HEADER);
      return EFI_SUCCESS;
    }

    Off += PkgHdr.Length;
  }

  FreePool (*Buf);
  return EFI_NOT_FOUND;
}

//
// Release the pools a set owns (its question arrays and its form array).
// The BS_SET struct itself is NOT freed: the callers hold it on the stack
// (BsScan's scratch set) or inside the mSets array (BsFreeAll), so freeing
// the pointer would hand free() a stack or interior address and corrupt the
// heap - which is exactly what killed the emulator on window close.
// The struct is zeroed so a later pass cannot reuse a freed pointer.
//
STATIC
VOID
BsFreeSet (
  IN BS_SET  *Set
  )
{
  UINTN  I;

  if (Set == NULL) {
    return;
  }

  for (I = 0; I < Set->FormCount; I++) {
    if (Set->F[I].Q != NULL) {
      FreePool (Set->F[I].Q);
      Set->F[I].Q = NULL;
    }
  }

  if (Set->F != NULL) {
    FreePool (Set->F);
  }

  Set->F          = NULL;
  Set->FormCount  = 0;
  Set->FormCap    = 0;
}

STATIC
VOID
BsFreeAll (
  VOID
  )
{
  UINTN  I;

  for (I = 0; I < mSetCount; I++) {
    BsFreeSet (&mSets[I]);
  }

  if (mSets != NULL) {
    FreePool (mSets);
    mSets = NULL;
  }

  mSetCount = 0;
  mSet      = NULL;
  mForm     = NULL;
}

//
// Enumerate every HII package list that has a ConfigAccess driver behind it.
//
STATIC
VOID
BsScan (
  VOID
  )
{
  EFI_STATUS                         Status;
  UINTN                              Len;
  EFI_HII_HANDLE                     *Handles;
  EFI_HII_HANDLE                     *List;
  EFI_HANDLE                         Drv;
  EFI_HII_CONFIG_ACCESS_PROTOCOL     *Cfg;
  BS_SET                             Set;
  BS_SET                             *Grow;
  UINT8                              *Buf;
  UINT8                              *Ifr;
  UINTN                              IfrLen;
  UINTN                              I;
  CHAR16                             Msg[BS_STATUS];

  BsFreeAll ();

  Len      = 0;
  Handles  = NULL;
  Status   = mHiiDb->ListPackageLists (mHiiDb, EFI_HII_PACKAGE_TYPE_ALL, NULL, &Len, NULL);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    BsSay (L"No HII package lists found");
    return;
  }

  List = AllocateZeroPool (Len + sizeof (EFI_HII_HANDLE));
  if (List == NULL) {
    BsSay (L"Out of resources");
    return;
  }

  Status = mHiiDb->ListPackageLists (mHiiDb, EFI_HII_PACKAGE_TYPE_ALL, NULL, &Len, List);
  if (EFI_ERROR (Status)) {
    FreePool (List);
    BsSay (L"ListPackageLists failed");
    return;
  }

  for (I = 0; List[I] != NULL; I++) {
    Drv = NULL;
    if (EFI_ERROR (mHiiDb->GetPackageListHandle (mHiiDb, List[I], &Drv)) || (Drv == NULL)) {
      continue;
    }

    Cfg = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Drv, &gEfiHiiConfigAccessProtocolGuid, (VOID **)&Cfg)) ||
        (Cfg == NULL) || (Cfg->Callback == NULL))
    {
      continue;
    }

    Buf    = NULL;
    Ifr    = NULL;
    IfrLen = 0;
    if (EFI_ERROR (BsExportIfr (List[I], &Buf, &Ifr, &IfrLen))) {
      continue;
    }

    ZeroMem (&Set, sizeof (Set));
    Set.Hii = List[I];
    Set.Drv = Drv;
    Set.Cfg = Cfg;
    BsParseFormSet (Ifr, IfrLen, &Set);
    FreePool (Buf);

    if (Set.FormCount == 0) {
      BsFreeSet (&Set);
      continue;
    }

    Grow = ReallocatePool (mSetCount * sizeof (BS_SET), (mSetCount + 1) * sizeof (BS_SET), mSets);
    if (Grow == NULL) {
      BsFreeSet (&Set);
      break;
    }

    mSets = Grow;
    CopyMem (&mSets[mSetCount], &Set, sizeof (BS_SET));
    mSetCount++;
  }

  FreePool (List);

  UnicodeSPrint (Msg, sizeof (Msg), L"%u BIOS page(s) found - Enter to open, F5 to rescan", mSetCount);
  BsSay (Msg);
}

//
// ---------------------------------------------------------------------------
// Values: retrieve, read from var store, commit through the driver
// ---------------------------------------------------------------------------
//

STATIC
EFI_STATUS
BsCb (
  IN     BS_SET                     *Set,
  IN     EFI_BROWSER_ACTION         Action,
  IN     UINT16                     QId,
  IN     UINT8                      Type,
  IN OUT EFI_IFR_TYPE_VALUE         *Val,
  OUT    EFI_BROWSER_ACTION_REQUEST *Req
  )
{
  if (Req != NULL) {
    *Req = EFI_BROWSER_ACTION_REQUEST_NONE;
  }

  return Set->Cfg->Callback (Set->Cfg, Action, QId, Type, Val, Req);
}

STATIC
BS_VS
*
BsFindVs (
  IN BS_SET  *Set,
  IN UINT16  VsId
  )
{
  UINTN  I;

  for (I = 0; I < Set->VsCount; I++) {
    if (Set->Vs[I].Id == VsId) {
      return &Set->Vs[I];
    }
  }

  return NULL;
}

//
// Hex digits written by hand: the PrintLib of this tree renders %x upper case
// (mHexStr is '0'-'9A-F'), while the routing strings a driver compares against
// are lower case - HiiConstructConfigHdr() folds the whole string with
// UnicodeStrLwr() - and the comparison in HiiIsConfigHdrMatch() is
// case sensitive.  UnicodeSPrint() is also byte-counted, which makes the usual
// "%02x into two characters" trick write nothing at all.
//
STATIC
VOID
BsPutHex (
  OUT CHAR16  *Out,                               // >= Digits + 1, NUL added
  IN  UINTN   Val,
  IN  UINTN   Digits                              // most significant first
  )
{
  STATIC CONST CHAR16  mHex[] = L"0123456789abcdef";
  UINTN                I;

  for (I = Digits; I > 0; I--) {
    Out[I - 1] = mHex[Val & 0xF];
    Val      >>= 4;
  }

  Out[Digits] = 0;
}

//
// Print an EFI_GUID as 32 hex digits in memory byte order, the same way the
// HII config routing (GenerateSubStr, Flag 1) builds the GUID= element that
// driver-side ExtractConfig / RouteConfig implementations parse.
//
STATIC
VOID
BsGuidHex (
  IN  CONST EFI_GUID  *G,
  OUT CHAR16          *Out                        // >= 33 CHAR16
  )
{
  UINT8  *B;
  UINTN  I;

  B = (UINT8 *)G;
  for (I = 0; I < sizeof (EFI_GUID); I++) {
    BsPutHex (Out + (I * 2), (UINTN)B[I], 2);
  }

  Out[sizeof (EFI_GUID) * 2] = 0;
}

//
// Build a canonical <ConfigHdr>:
//
//   GUID=<32 hex>&NAME=<4 hex per name character>&PATH=
//
// Drivers match the routing data with HiiIsConfigHdrMatch(), which compares
// the text between "GUID=" and "&NAME=" (and between "&NAME=" and "&PATH=")
// with a string built by HiiConstructConfigHdr().  That builder always emits
// both separators, even for an empty name, and folds every hex digit to lower
// case - so a request without "&NAME=" is never recognised, no matter how the
// GUID looks.
//
STATIC
VOID
BsCfgHdr (
  IN     BS_SET  *Set,
  IN     BS_VS   *Vs,                         // OPTIONAL
  OUT    CHAR16  *Hdr,
  IN     UINTN   Size                         // bytes
  )
{
  CHAR16  Guid[33];
  CHAR16  Ch[5];
  UINTN   Chars;
  UINTN   Left;
  UINTN   I;

  BsGuidHex ((Vs != NULL) ? &Vs->Guid : &Set->Guid, Guid);
  UnicodeSPrint (Hdr, Size, L"GUID=%s&NAME=", Guid);

  Chars = Size / sizeof (CHAR16);
  Left  = Chars - StrLen (Hdr);
  if (Left < 1) {
    return;
  }

  if (Vs != NULL) {
    for (I = 0; (Vs->Name[I] != 0) && (Left >= 5); I++) {
      BsPutHex (Ch, (UINTN)(UINT8)Vs->Name[I], 4);
      StrCatS (Hdr, Chars, Ch);
      Left -= 4;
    }
  }

  if (Left >= 7) {
    StrCatS (Hdr, Chars, L"&PATH=");
  }
}

//
// EFI variable backed var stores are served by the HII database itself -
// drivers answer EFI_UNSUPPORTED for them - so read and write the variable
// directly, exactly like the database routing code does.
//
#define BS_VSBUF  512

#define BS_VS_ATTR  (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | \
                     EFI_VARIABLE_RUNTIME_ACCESS)

STATIC
EFI_STATUS
BsEfiVsName (
  IN  BS_VS   *Vs,
  OUT CHAR16  *Name,
  IN  UINTN   Max                             // characters
  )
{
  UINTN  I;

  for (I = 0; (Vs->Name[I] != 0) && ((I + 1) < Max); I++) {
    Name[I] = (CHAR16)(UINT8)Vs->Name[I];
  }

  Name[I] = 0;
  return (I != 0) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
BsEfiVsLoad (
  IN     BS_VS   *Vs,
  OUT    CHAR16  *Name,
  IN     UINTN   NameMax,
  OUT    UINT8   *Buf,
  IN OUT UINTN   *Size
  )
{
  EFI_STATUS  Status;

  if (BsEfiVsName (Vs, Name, NameMax) != EFI_SUCCESS) {
    return EFI_UNSUPPORTED;
  }

  Status = gRT->GetVariable (Name, &Vs->Guid, NULL, Size, Buf);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    Status = gRT->GetVariable (Name, &Vs->Guid, NULL, Size, Buf);
  }

  return Status;
}

STATIC
EFI_STATUS
BsEfiVsRead (
  IN     BS_VS  *Vs,
  IN     UINTN  Offset,
  OUT    UINT8  *Out,
  IN     UINTN  Len
  )
{
  CHAR16      Name[40];
  UINT8       Buf[BS_VSBUF];
  EFI_STATUS  Status;
  UINTN       Size;

  Size = sizeof (Buf);
  ZeroMem (Buf, Size);
  Status = BsEfiVsLoad (Vs, Name, sizeof (Name) / sizeof (Name[0]), Buf, &Size);
  if (EFI_ERROR (Status) || ((Offset + Len) > Size)) {
    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  CopyMem (Out, Buf + Offset, Len);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BsEfiVsWrite (
  IN  BS_VS       *Vs,
  IN  UINTN       Offset,
  IN  CONST UINT8 *Data,
  IN  UINTN       Len
  )
{
  CHAR16      Name[40];
  UINT8       Buf[BS_VSBUF];
  EFI_STATUS  Status;
  UINTN       Size;

  Size = sizeof (Buf);
  ZeroMem (Buf, Size);
  Status = BsEfiVsLoad (Vs, Name, sizeof (Name) / sizeof (Name[0]), Buf, &Size);
  if (EFI_ERROR (Status)) {
    if ((Status != EFI_NOT_FOUND) || (Vs->Size == 0) || ((Offset + Len) > Vs->Size)) {
      return Status;
    }

    //
    // The variable has not been created yet - start from a zeroed store as
    // the drivers do when they install their defaults.
    //
    Size = Vs->Size;
    ZeroMem (Buf, Size);
  }

  if ((Offset + Len) > Size) {
    return EFI_UNSUPPORTED;
  }

  CopyMem (Buf + Offset, Data, Len);
  return gRT->SetVariable (
                Name,
                &Vs->Guid,
                (Vs->Attributes != 0) ? Vs->Attributes : BS_VS_ATTR,
                Size,
                Buf
                );
}

STATIC
BOOLEAN
BsHexNib (
  IN  CHAR16  C,
  OUT UINTN   *Nib
  )
{
  if ((C >= L'0') && (C <= L'9')) {
    *Nib = (UINTN)(C - L'0');
    return TRUE;
  }

  if ((C >= L'a') && (C <= L'f')) {
    *Nib = (UINTN)(C - L'a' + 10);
    return TRUE;
  }

  if ((C >= L'A') && (C <= L'F')) {
    *Nib = (UINTN)(C - L'A' + 10);
    return TRUE;
  }

  return FALSE;
}

//
// Compare part of a routing string with a word, ignoring case: both the
// routing of the HII database and the drivers echo parts of a request back in
// lower case.
//
STATIC
BOOLEAN
BsCfgIEquals (
  IN CHAR16  *Text,
  IN UINTN   Len,
  IN CHAR16  *Want
  )
{
  CHAR16  A;
  CHAR16  B;
  UINTN   I;

  for (I = 0; I < Len; I++, Want++) {
    if (*Want == 0) {
      return FALSE;
    }

    A = Text[I];
    B = *Want;
    if ((A >= L'a') && (A <= L'z')) {
      A = (CHAR16)(A - (L'a' - L'A'));
    }

    if ((B >= L'a') && (B <= L'z')) {
      B = (CHAR16)(B - (L'a' - L'A'));
    }

    if (A != B) {
      return FALSE;
    }
  }

  return TRUE;
}

//
// A <ConfigResp> can answer more than what was asked for - the sample driver
// appends its alternate configuration elements after the requested one - so
// the payload of the requested element has to be picked out: it follows
// "VALUE=" in a block element and the name itself in a name/value element.
//
STATIC
CHAR16 *
BsCfgPayload (
  IN CHAR16  *Resp,
  IN CHAR16  *Name                       // OPTIONAL - name/value stores
  )
{
  CHAR16  *Key;
  CHAR16  *Eq;
  CHAR16  *p;
  UINTN   Len;

  p = Resp;
  while (*p != 0) {
    Key = p;
    Eq  = NULL;
    while ((*p != 0) && (*p != L'&')) {
      if ((Eq == NULL) && (*p == L'=')) {
        Eq = p;
      }

      p++;
    }

    if (Eq != NULL) {
      Len = (UINTN)(Eq - Key);
      if (Name == NULL) {
        if ((Len >= 5) && BsCfgIEquals (Eq - 5, 5, L"VALUE")) {
          return Eq + 1;
        }
      } else if ((Len == StrLen (Name)) && BsCfgIEquals (Key, Len, Name)) {
        return Eq + 1;
      }
    }

    if (*p == L'&') {
      p++;
    }
  }

  return NULL;
}

//
// Parse the hex payload of a <ConfigResp> body as a number.  The routing code
// of the HII database (HiiBlockToConfig and HiiConfigToBlock) writes and reads
// a block payload with the highest address first, so the payload is the number
// itself with the most significant digit first - exactly the text a name/value
// store uses for its value.  Both storages therefore parse the same way.
//
STATIC
BOOLEAN
BsParseCfgValue (
  IN  CHAR16   *Resp,
  IN  CHAR16   *Name,                           // OPTIONAL - name/value store
  OUT UINT64   *Val
  )
{
  CHAR16  *p;
  UINT64  V;
  UINTN   N;
  UINTN   Lo;

  p = BsCfgPayload (Resp, Name);
  if (p == NULL) {
    return FALSE;
  }

  V = 0;
  N = 0;
  while ((N < 16) && BsHexNib (p[0], &Lo)) {
    V = LShiftU64 (V, 4) | Lo;
    N++;
    p++;
  }

  *Val = V;
  return (N != 0);
}

//
// Render the value of a question as the hex payload of a <ConfigResp>: the
// number with its most significant digit first, padded to the width of the
// storage.
//
STATIC
VOID
BsValToHex (
  IN  UINT64   Val,
  IN  UINTN    Width,                           // bytes of the value
  OUT CHAR16   *Hex                             // >= Width * 2 + 1
  )
{
  BsPutHex (Hex, (UINTN)Val, Width * 2);
}

STATIC
VOID
BsBytesToStr (
  IN  CONST UINT8  *Bytes,
  IN  UINTN        Len,
  OUT CHAR16       *Str,                          // >= MaxChars CHAR16
  IN  UINTN        MaxChars
  )
{
  UINTN  I;
  UINTN  N;

  N = 0;
  for (I = 0; (I + 1) < Len && ((N + 1) < MaxChars); I += 2) {
    Str[N] = (CHAR16)(Bytes[I] | ((UINT16)Bytes[I + 1] << 8));
    if (Str[N] == 0) {
      break;
    }

    N++;
  }

  Str[N] = 0;
}

STATIC
VOID
BsStrToBytes (
  IN  CONST CHAR16  *Str,                         // NUL terminated, NUL kept
  OUT UINT8         *Bytes,
  IN  UINTN         Size
  )
{
  UINTN  I;

  for (I = 0; ((I + 1) < Size); I += 2) {
    Bytes[I]     = (UINT8)(Str[I / 2] & 0xFF);
    Bytes[I + 1] = (UINT8)(Str[I / 2] >> 8);
  }
}

STATIC
EFI_STATUS
BsCfgExtract (
  IN     BS_SET    *Set,
  IN     CHAR16    *Req,
  OUT    CHAR16    **Resp
  )
{
  CHAR16      *Progress;
  EFI_STATUS  Status;

  if ((Set == NULL) || (Set->Cfg == NULL) || (Set->Cfg->ExtractConfig == NULL)) {
    return EFI_UNSUPPORTED;
  }

  *Resp    = NULL;
  Progress = NULL;
  Status   = Set->Cfg->ExtractConfig (Set->Cfg, Req, &Progress, Resp);
  if (EFI_ERROR (Status) && (*Resp != NULL)) {
    FreePool (*Resp);
    *Resp = NULL;
  }

  return Status;
}

STATIC
EFI_STATUS
BsCfgRoute (
  IN BS_SET   *Set,
  IN CHAR16   *Cfg
  )
{
  CHAR16      *Progress;
  EFI_STATUS  Status;

  if ((Set == NULL) || (Set->Cfg == NULL) || (Set->Cfg->RouteConfig == NULL)) {
    return EFI_UNSUPPORTED;
  }

  Progress = NULL;
  Status   = Set->Cfg->RouteConfig (Set->Cfg, Cfg, &Progress);
  return Status;
}

//
// The name a value carries inside a name/value storage.
//
STATIC
BOOLEAN
BsCfgName (
  IN     BS_SET  *Set,
  IN     BS_Q    *Q,
  OUT    CHAR16  *Name,
  IN     UINTN   MaxChars
  )
{
  BsToken (Set->Hii, Q->VsNameTok, Name, MaxChars);
  return (Name[0] != 0);
}

//
// Compose the routing string of one question:
//
//   buffer var store    GUID=..&NAME=..&PATH=&OFFSET=..&WIDTH=..[&VALUE=..]
//   name/value store    GUID=..&NAME=..&PATH=&Name[=<hex>]
//
// ValueHex is NULL for a <ConfigRequest> and the hex payload for the
// <ConfigResp> handed to RouteConfig.
//
STATIC
BOOLEAN
BsCfgStr (
  IN     BS_SET        *Set,
  IN     BS_VS         *Vs,
  IN     BS_Q          *Q,
  IN     UINTN         Width,
  IN     CONST CHAR16  *ValueHex,                 // OPTIONAL
  OUT    CHAR16        *Out,
  IN     UINTN         Size
  )
{
  CHAR16  Hdr[200];
  CHAR16  Name[BS_PROMPT];

  BsCfgHdr (Set, Vs, Hdr, sizeof (Hdr));
  if (Vs->Kind == 1) {
    if (!BsCfgName (Set, Q, Name, BS_PROMPT)) {
      return FALSE;
    }

    if (ValueHex == NULL) {
      UnicodeSPrint (Out, Size, L"%s&%s", Hdr, Name);
    } else {
      UnicodeSPrint (Out, Size, L"%s&%s=%s", Hdr, Name, ValueHex);
    }

    return TRUE;
  }

  if ((Width == 0) || (Width > 0xFFFF)) {
    return FALSE;
  }

  if (ValueHex == NULL) {
    UnicodeSPrint (Out, Size, L"%s&OFFSET=%04x&WIDTH=%04x", Hdr, Q->VsOffset, Width);
  } else {
    UnicodeSPrint (
      Out,
      Size,
      L"%s&OFFSET=%04x&WIDTH=%04x&VALUE=%s",
      Hdr,
      Q->VsOffset,
      Width,
      ValueHex
      );
  }

  return TRUE;
}

//
// Read and write the storage bytes a question lives in.  Buffer and name/value
// storages are reached through the ExtractConfig / RouteConfig of the driver
// that owns them, EFI variable storages through the runtime services, which is
// what the routing of the HII database would end up doing anyway.
//
STATIC
EFI_STATUS
BsRawRead (
  IN     BS_SET  *Set,
  IN     BS_VS   *Vs,
  IN     BS_Q    *Q,
  IN     UINTN   W,                             // bytes to read
  OUT    UINT64  *Raw
  )
{
  CHAR16      Req[400];
  CHAR16      *Resp;
  CHAR16      Name[BS_PROMPT];
  EFI_STATUS  Status;
  UINT8       Bytes[8];
  UINTN       I;

  Name[0] = 0;
  if (W > sizeof (Bytes)) {
    return EFI_UNSUPPORTED;
  }

  if (Vs->Kind == 2) {
    if (EFI_ERROR (BsEfiVsRead (Vs, Q->VsOffset, Bytes, W))) {
      return EFI_NOT_FOUND;
    }

    *Raw = 0;
    for (I = 0; I < W; I++) {
      *Raw |= LShiftU64 ((UINT64)Bytes[I], (8 * I));
    }

    return EFI_SUCCESS;
  }

  if (!BsCfgStr (Set, Vs, Q, W, NULL, Req, sizeof (Req))) {
    return EFI_UNSUPPORTED;
  }

  Status = BsCfgExtract (Set, Req, &Resp);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Resp == NULL) {
    return EFI_NOT_FOUND;
  }

  if ((Vs->Kind == 1) && !BsCfgName (Set, Q, Name, BS_PROMPT)) {
    FreePool (Resp);
    return EFI_NOT_FOUND;
  }

  Status = BsParseCfgValue (Resp, (Vs->Kind == 1) ? Name : NULL, Raw)
           ? EFI_SUCCESS : EFI_NOT_FOUND;
  FreePool (Resp);
  return Status;
}

STATIC
EFI_STATUS
BsRawWrite (
  IN BS_SET   *Set,
  IN BS_VS    *Vs,
  IN BS_Q     *Q,
  IN UINTN    W,                                // bytes to write
  IN UINT64   Raw
  )
{
  CHAR16      Cfg[420];
  CHAR16      Hex[20];
  EFI_STATUS  Status;
  UINT8       Bytes[8];
  UINTN       I;

  if (W > sizeof (Bytes)) {
    return EFI_UNSUPPORTED;
  }

  if (Vs->Kind == 2) {
    for (I = 0; I < W; I++) {
      Bytes[I] = (UINT8)RShiftU64 (Raw, (8 * I));
    }

    return BsEfiVsWrite (Vs, Q->VsOffset, Bytes, W);
  }

  BsValToHex (Raw, W, Hex);
  if (!BsCfgStr (Set, Vs, Q, W, Hex, Cfg, sizeof (Cfg))) {
    return EFI_UNSUPPORTED;
  }

  Status = BsCfgRoute (Set, Cfg);
  if ((Status == EFI_UNSUPPORTED) && (Vs->Kind == 0) && (Vs->Size != 0)) {
    //
    // Some drivers route every storage through their EFI variables without
    // declaring the var store as one; the plain variable write is then the
    // only way in, and it is what the HII database would do anyway.
    //
    for (I = 0; I < W; I++) {
      Bytes[I] = (UINT8)RShiftU64 (Raw, (8 * I));
    }

    Status = BsEfiVsWrite (Vs, Q->VsOffset, Bytes, W);
  }

  return Status;
}

STATIC
VOID
BsVsRead (
  IN BS_Q  *Q
  )
{
  BS_VS       *Vs;
  EFI_STATUS  Status;
  UINT64      Raw;
  UINTN       W;

  Vs = BsFindVs (mSet, Q->VsId);
  if (Vs == NULL) {
    return;
  }

  W = BsQWidth (Q);
  if (W == 0) {
    return;
  }

  Status = BsRawRead (mSet, Vs, Q, W, &Raw);
  if (EFI_ERROR (Status)) {
    return;
  }

  if (Q->BitField != 0) {
    Raw = RShiftU64 (Raw, (Q->BitOffset & 7)) & BsBitMask (Q);
  }

  BsSetVal (Q, Raw);
}

STATIC
EFI_STATUS
BsVsWrite (
  IN BS_Q    *Q,
  IN UINT64  Val
  )
{
  BS_VS   *Vs;
  UINT64  Raw;
  UINTN   W;

  Vs = BsFindVs (mSet, Q->VsId);
  if (Vs == NULL) {
    return EFI_NOT_FOUND;
  }

  W = BsQWidth (Q);
  if (W == 0) {
    return EFI_UNSUPPORTED;
  }

  if (Q->BitField != 0) {
    //
    // Only the bits of the field change, the rest of the block that covers it
    // belongs to the questions next to it.
    //
    Raw = 0;
    if (W <= 8) {
      BsRawRead (mSet, Vs, Q, W, &Raw);
    }

    Raw &= ~LShiftU64 (BsBitMask (Q), (Q->BitOffset & 7));
    Raw |= LShiftU64 (Val & BsBitMask (Q), (Q->BitOffset & 7));
  } else {
    Raw = Val;
  }

  return BsRawWrite (mSet, Vs, Q, W, Raw);
}

//
// Honour what the driver asked for after a callback: close the browser or
// reset the machine (the UiApp front page uses both).
//
STATIC
VOID
BsApplyRequest (
  IN EFI_BROWSER_ACTION_REQUEST  Req
  )
{
  switch (Req) {
    case EFI_BROWSER_ACTION_REQUEST_EXIT:
      mQuit = TRUE;
      break;

    case EFI_BROWSER_ACTION_REQUEST_RESET:
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      break;

    default:
      break;
  }
}

//
// Decode the hex payload of the answer to a string request into a UTF-16
// string.  A name/value store encodes every character as four hex digits (most
// significant byte first); a buffer storage carries the raw bytes of the
// storage and the routing string lists them from the highest address down, so
// its pairs are read from the tail.
//
STATIC
BOOLEAN
BsCfgHexToStr (
  IN  CHAR16   *Resp,
  IN  CHAR16   *Name,                             // OPTIONAL - name/value store
  OUT CHAR16   *Str,
  IN  UINTN    MaxChars
  )
{
  CHAR16  *p;
  UINTN   N;
  UINTN   Lo;
  UINTN   Hi;
  UINTN   Len;
  UINTN   V;

  p = BsCfgPayload (Resp, Name);
  if (p == NULL) {
    Str[0] = 0;
    return FALSE;
  }

  N = 0;
  if (Name != NULL) {
    while ((N + 1) < MaxChars) {
      if (!BsHexNib (p[0], &Lo) || !BsHexNib (p[1], &Hi)) {
        break;
      }

      V = (Lo << 12) | (Hi << 8);
      if (!BsHexNib (p[2], &Lo) || !BsHexNib (p[3], &Hi)) {
        break;
      }

      V   |= (Lo << 4) | Hi;
      p   += 4;
      Str[N] = (CHAR16)V;
      if (Str[N] == 0) {
        break;
      }

      N++;
    }
  } else {
    //
    // Raw storage: pair pairs from the end of the payload, the last byte of
    // the block comes first in the string.
    //
    for (Len = 0; BsHexNib (p[Len], &Lo); Len++) {
    }

    while ((Len >= 4) && ((N + 1) < MaxChars)) {
      Len -= 4;
      if (!BsHexNib (p[Len + 2], &Lo) || !BsHexNib (p[Len + 3], &Hi)) {
        break;
      }

      V = (Lo << 4) | Hi;                        // low byte of the character
      if (!BsHexNib (p[Len], &Lo) || !BsHexNib (p[Len + 1], &Hi)) {
        break;
      }

      V   |= ((Lo << 4) | Hi) << 8;              // high byte
      Str[N] = (CHAR16)V;
      if (Str[N] == 0) {
        break;
      }

      N++;
    }
  }

  Str[N] = 0;
  return (N != 0);
}

//
// Encode a string (including its NUL) the way the storage expects it.
//
STATIC
VOID
BsStrToCfgHex (
  IN  CONST CHAR16  *Str,
  IN  BOOLEAN       NameValue,
  OUT CHAR16        *Hex                          // >= (Len + 1) * 4 + 1
  )
{
  UINTN  I;
  UINTN  N;

  N = StrLen (Str);
  if (NameValue) {
    for (I = 0; I <= N; I++) {
      BsPutHex (Hex + (I * 4), (UINTN)Str[I], 4);
    }

    Hex[(N + 1) * 4] = 0;
    return;
  }

  //
  // Raw storage: the routing string carries the bytes of the block from the
  // highest address down, so the characters go in reverse, each with its high
  // byte first.
  //
  for (I = 0; I <= N; I++) {
    BsPutHex (Hex + (I * 4),     (UINTN)((Str[N - I] >> 8) & 0xFF), 2);
    BsPutHex (Hex + (I * 4) + 2, (UINTN)(Str[N - I] & 0xFF), 2);
  }

  Hex[(N + 1) * 4] = 0;
}

STATIC
EFI_STATUS
BsEfiVsReadStr (
  IN     BS_VS  *Vs,
  IN     UINTN  Offset,
  OUT    CHAR16 *Str,
  IN     UINTN  MaxChars
  )
{
  UINT8       Bytes[BS_EDIT * 2];
  EFI_STATUS  Status;
  UINTN       Len;

  Len = sizeof (Bytes);
  if ((Vs->Size != 0) && (Vs->Size < Len)) {
    Len = Vs->Size;
  }

  if (Offset >= Len) {
    return EFI_UNSUPPORTED;
  }

  Status = BsEfiVsRead (Vs, Offset, Bytes, Len - Offset);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BsBytesToStr (Bytes, Len - Offset, Str, MaxChars);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BsEfiVsWriteStr (
  IN  BS_VS       *Vs,
  IN  UINTN       Offset,
  IN  CONST CHAR16  *Str
  )
{
  UINT8  Bytes[BS_EDIT * 2];

  if ((StrLen (Str) + 1) > (sizeof (Bytes) / sizeof (CHAR16))) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Keep the terminating NUL: the store holds a C string, and the drivers
  // read back exactly the bytes they wrote.
  //
  BsStrToBytes (Str, Bytes, (StrLen (Str) + 1) * sizeof (CHAR16));
  return BsEfiVsWrite (Vs, Offset, Bytes, (StrLen (Str) + 1) * sizeof (CHAR16));
}

//
// How many bytes of the storage a string question can be read with: the opcode
// says how large the value may become, and a request that would run past the
// end of the storage is refused by the routing, so both limits shrink the read.
//
STATIC
UINTN
BsStrSpan (
  IN BS_VS  *Vs,
  IN BS_Q   *Q
  )
{
  UINTN  W;

  W = (BS_EDIT - 1) * sizeof (CHAR16);
  if ((Q->StrMax != 0) && (((UINTN)Q->StrMax * sizeof (CHAR16)) < W)) {
    W = (UINTN)Q->StrMax * sizeof (CHAR16);
  }

  if ((Vs->Size != 0) && (Vs->Size > Q->VsOffset) && ((Vs->Size - Q->VsOffset) < W)) {
    W = Vs->Size - Q->VsOffset;
  }

  return W & ~(UINTN)1;
}

STATIC
VOID
BsVsReadStr (
  IN BS_Q  *Q
  )
{
  CHAR16     Req[400];
  CHAR16     *Resp;
  CHAR16     Name[BS_PROMPT];
  BS_VS      *Vs;
  EFI_STATUS Status;
  UINTN      W;

  Vs = BsFindVs (mSet, Q->VsId);
  if (Vs == NULL) {
    return;
  }

  if (Vs->Kind == 2) {
    if (!EFI_ERROR (BsEfiVsReadStr (Vs, Q->VsOffset, Q->ValText, BS_VALTXT))) {
      Q->HasVal = TRUE;
    }

    return;
  }

  Name[0] = 0;
  if ((Vs->Kind == 1) && !BsCfgName (mSet, Q, Name, BS_PROMPT)) {
    return;
  }

  W = BsStrSpan (Vs, Q);
  if (W == 0) {
    return;
  }

  if (!BsCfgStr (mSet, Vs, Q, W, NULL, Req, sizeof (Req))) {
    return;
  }

  Status = BsCfgExtract (mSet, Req, &Resp);
  if (!EFI_ERROR (Status) && (Resp != NULL)) {
    if (BsCfgHexToStr (Resp, (Vs->Kind == 1) ? Name : NULL, Q->ValText, BS_VALTXT)) {
      Q->HasVal = TRUE;
    }

    FreePool (Resp);
  }
}

STATIC
EFI_STATUS
BsVsWriteStr (
  IN BS_Q         *Q,
  IN CONST CHAR16  *Str
  )
{
  CHAR16     Cfg[900];
  CHAR16     Hex[BS_EDIT * 4 + 8];
  BS_VS      *Vs;
  EFI_STATUS Status;
  UINTN      N;

  Vs = BsFindVs (mSet, Q->VsId);
  if (Vs == NULL) {
    return EFI_NOT_FOUND;
  }

  N = StrLen (Str);
  if (N > (BS_EDIT - 1)) {
    return EFI_INVALID_PARAMETER;
  }

  if (Vs->Kind == 2) {
    return BsEfiVsWriteStr (Vs, Q->VsOffset, Str);
  }

  if ((Vs->Kind == 0) && (Vs->Size != 0) &&
      ((Q->VsOffset + (N + 1) * sizeof (CHAR16)) > Vs->Size))
  {
    return EFI_INVALID_PARAMETER;
  }

  BsStrToCfgHex (Str, (Vs->Kind == 1), Hex);     // keeps the terminating NUL

  if (!BsCfgStr (mSet, Vs, Q, (N + 1) * sizeof (CHAR16), Hex, Cfg, sizeof (Cfg))) {
    return EFI_UNSUPPORTED;
  }

  Status = BsCfgRoute (mSet, Cfg);
  if ((Status == EFI_UNSUPPORTED) && (Vs->Kind == 0) && (Vs->Size != 0)) {
    UINT8  Bytes[BS_EDIT * 2];

    BsStrToBytes (Str, Bytes, (N + 1) * sizeof (CHAR16));
    Status = BsEfiVsWrite (Vs, Q->VsOffset, Bytes, (N + 1) * sizeof (CHAR16));
  }

  return Status;
}

STATIC BOOLEAN  BsEditable (IN BS_Q  *Q);

//
// Write Str into the form set's string package at token Token (allocating a
// fresh token when Token is 0), for every language the package supports -
// the same dance HiiLib does before the CHANGING / CHANGED callbacks, since
// EFI_IFR_TYPE_VALUE.string is a string token, not a CHAR16 pointer.
//
STATIC
EFI_STRING_ID
BsSetStringToken (
  IN EFI_HII_HANDLE  Hii,
  IN EFI_STRING_ID   Token,
  IN CONST CHAR16    *Str
  )
{
  EFI_STATUS  Status;
  UINTN       LangSize;
  CHAR8       OneCh8;
  CHAR8       *Sup;
  CHAR8       *Lang;
  CHAR8       *Nxt;
  BOOLEAN     WasZero;

  if ((Hii == NULL) || (mHiiStr == NULL)) {
    return Token;
  }

  LangSize = 0;
  if (mHiiStr->GetLanguages (mHiiStr, Hii, &OneCh8, &LangSize) != EFI_BUFFER_TOO_SMALL) {
    return Token;
  }

  Sup = AllocateZeroPool (LangSize + 1);
  if (Sup == NULL) {
    return Token;
  }

  if (EFI_ERROR (mHiiStr->GetLanguages (mHiiStr, Hii, Sup, &LangSize))) {
    FreePool (Sup);
    return Token;
  }

  WasZero = (Token == 0);
  for (Lang = Sup; *Lang != 0; Lang = Nxt) {
    Nxt = Lang;
    while ((*Nxt != 0) && (*Nxt != ';')) {
      Nxt++;
    }

    if (*Nxt == ';') {
      *Nxt++ = 0;
    }

    if (WasZero) {
      Status = mHiiStr->NewString (mHiiStr, Hii, &Token, Lang, NULL, (EFI_STRING)Str, NULL);
    } else {
      Status = mHiiStr->SetString (mHiiStr, Hii, Token, Lang, (EFI_STRING)Str, NULL);
    }

    if (EFI_ERROR (Status)) {
      break;
    }
  }

  FreePool (Sup);
  return Token;
}

STATIC
VOID
BsCommitStr (
  IN BS_Q         *Q,
  IN CONST CHAR16  *Str
  )
{
  EFI_IFR_TYPE_VALUE           V;
  EFI_BROWSER_ACTION_REQUEST   Req;
  EFI_STATUS                   Status;
  CHAR16                       Msg[BS_STATUS];
  EFI_STRING_ID                Token;

  if (!BsEditable (Q)) {
    BsSay (L"Option is read-only");
    return;
  }

  //
  // The driver reads the new string back through its HII handle, so publish
  // the text as a string token first (mirrors what SetupBrowser does).
  //
  Token = BsSetStringToken (mSet->Hii, Q->Val.string, Str);

  ZeroMem (&V, sizeof (V));
  V.string = Token;

  Status = BsCb (mSet, EFI_BROWSER_ACTION_CHANGING, Q->QId, EFI_IFR_TYPE_STRING, &V, &Req);
  if (EFI_ERROR (Status) && (Status != EFI_UNSUPPORTED)) {
    UnicodeSPrint (Msg, sizeof (Msg), L"Driver rejected the change (%r)", Status);
    BsSay (Msg);
    return;
  }

  if (Q->VsId != 0) {
    Status = BsVsWriteStr (Q, Str);
    if (EFI_ERROR (Status)) {
      UnicodeSPrint (Msg, sizeof (Msg), L"Write failed (%r)", Status);
      BsSay (Msg);
      return;
    }
  }

  StrnCpyS (Q->ValText, BS_VALTXT, Str, BS_VALTXT - 2);
  Q->HasVal    = TRUE;
  Q->Val.string = Token;

  BsCb (mSet, EFI_BROWSER_ACTION_CHANGED, Q->QId, EFI_IFR_TYPE_STRING, &V, &Req);
  BsApplyRequest (Req);
  if (mQuit) {
    return;
  }

  UnicodeSPrint (Msg, sizeof (Msg), L"%s = %s", Q->Prompt[0] ? Q->Prompt : L"Option", Str);
  BsSay (Msg);
}

STATIC
UINTN
BsOptIndexOfVal (
  IN BS_Q    *Q,
  IN UINT64  Val
  )
{
  UINTN  I;
  UINTN  W;
  UINT64 M;

  for (I = 0; I < Q->OptCount; I++) {
    W = 8;
    switch (Q->Opt[I].Type) {
      case EFI_IFR_TYPE_NUM_SIZE_8:  W = 1; break;
      case EFI_IFR_TYPE_NUM_SIZE_16: W = 2; break;
      case EFI_IFR_TYPE_NUM_SIZE_32: W = 4; break;
      case EFI_IFR_TYPE_BOOLEAN:     W = 1; break;
      default:                       W = 8; break;
    }

    M = (W >= 8) ? 0xFFFFFFFFFFFFFFFFULL : ((1ULL << (8 * W)) - 1);
    if (((Val ^ Q->Opt[I].Val.u64) & M) == 0) {
      return I;
    }
  }

  return BS_MAXOPT;
}

STATIC
VOID
BsRefreshValText (
  IN BS_Q  *Q
  )
{
  UINTN  I;
  INT64  V;
  UINT64 U;

  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
      I = BsOptIndexOfVal (Q, BsValOf (Q));
      if ((I == BS_MAXOPT) && (!Q->HasVal)) {
        //
        // Nothing retrieved: fall back to the DEFAULT-marked option.
        //
        for (I = 0; I < Q->OptCount; I++) {
          if ((Q->Opt[I].Flags & EFI_IFR_OPTION_DEFAULT) != 0) {
            break;
          }
        }
      }

      if (I < Q->OptCount) {
        StrnCpyS (Q->ValText, BS_VALTXT, Q->Opt[I].Text, BS_VALTXT - 2);
      } else {
        StrnCpyS (Q->ValText, BS_VALTXT, Q->OptCount ? L"(none)" : L"n/a", BS_VALTXT - 2);
      }

      break;

    case EFI_IFR_CHECKBOX_OP:
      StrnCpyS (Q->ValText, BS_VALTXT, Q->Val.b ? L"On" : L"Off", BS_VALTXT - 2);
      break;

    case EFI_IFR_NUMERIC_OP:
      U = BsValOf (Q);
      V = 0;
      switch (Q->NumSize) {
        case 1: V = (INT8)U;         break;
        case 2: V = (INT16)U;        break;
        case 4: V = (INT32)U;        break;
        default: V = (INT64)U;       break;
      }

      if (!Q->HasVal) {
        StrnCpyS (Q->ValText, BS_VALTXT, L"---", BS_VALTXT - 2);
      } else if ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_INT_DEC) {
        UnicodeSPrint (Q->ValText, sizeof (Q->ValText), L"%ld", V);
      } else if ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_UINT_HEX) {
        UnicodeSPrint (Q->ValText, sizeof (Q->ValText), L"0x%lx", U);
      } else {
        UnicodeSPrint (Q->ValText, sizeof (Q->ValText), L"%lu", U);
      }

      break;

    case EFI_IFR_ACTION_OP:
      StrnCpyS (Q->ValText, BS_VALTXT, L"Enter", BS_VALTXT - 2);
      break;

    case EFI_IFR_RESET_BUTTON_OP:
      StrnCpyS (Q->ValText, BS_VALTXT, L"Defaults", BS_VALTXT - 2);
      break;

    case EFI_IFR_REF_OP:
      StrnCpyS (Q->ValText, BS_VALTXT, L">>", BS_VALTXT - 2);
      break;

    case EFI_IFR_STRING_OP:
      //
      // ValText holds the string itself; an empty one renders as "(default)".
      //
      break;

    default:
      Q->ValText[0] = 0;
      break;
  }
}

STATIC
VOID
BsReadQuestion (
  IN BS_Q  *Q
  )
{
  EFI_IFR_TYPE_VALUE           V;
  EFI_BROWSER_ACTION_REQUEST   Req;

  if (!BsSelectable (Q)) {
    return;
  }

  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
    case EFI_IFR_CHECKBOX_OP:
    case EFI_IFR_NUMERIC_OP:
      if (Q->VsId != 0) {
        BsVsRead (Q);
      } else {
        ZeroMem (&V, sizeof (V));
        if (!EFI_ERROR (BsCb (mSet, EFI_BROWSER_ACTION_RETRIEVE, Q->QId, Q->Type, &V, &Req))) {
          BsSetVal (Q, V.u64);
        }
      }

      break;

    case EFI_IFR_STRING_OP:
      if (Q->VsId != 0) {
        BsVsReadStr (Q);
      } else {
        //
        // Value->string is a token into the form set's own string package;
        // remember it so a later commit can update the very same string.
        //
        ZeroMem (&V, sizeof (V));
        if (!EFI_ERROR (BsCb (mSet, EFI_BROWSER_ACTION_RETRIEVE, Q->QId, EFI_IFR_TYPE_STRING, &V, &Req))) {
          Q->Val.string = V.string;
          if (V.string != 0) {
            BsToken (mSet->Hii, V.string, Q->ValText, BS_VALTXT);
            Q->HasVal = TRUE;
          }
        }
      }

      break;

    default:
      break;
  }

  BsRefreshValText (Q);
}

STATIC
BOOLEAN
BsEditable (
  IN BS_Q  *Q
  )
{
  if ((Q->QFlags & EFI_IFR_FLAG_READ_ONLY) != 0) {
    return FALSE;
  }

  if ((Q->Effect & (EFF_GRAY | EFF_DISABLE)) != 0) {
    return FALSE;
  }

  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
    case EFI_IFR_CHECKBOX_OP:
    case EFI_IFR_NUMERIC_OP:
    case EFI_IFR_STRING_OP:
      return TRUE;
    default:
      return FALSE;
  }
}

STATIC
VOID
BsCommit (
  IN BS_Q    *Q,
  IN UINT64  NewVal
  )
{
  EFI_IFR_TYPE_VALUE           V;
  EFI_BROWSER_ACTION_REQUEST   Req;
  EFI_STATUS                   Status;
  CHAR16                       Msg[BS_STATUS];

  if (!BsEditable (Q)) {
    BsSay (L"Option is read-only");
    return;
  }

  ZeroMem (&V, sizeof (V));
  V.u64 = NewVal;

  Status = BsCb (mSet, EFI_BROWSER_ACTION_CHANGING, Q->QId, Q->Type, &V, &Req);
  if (EFI_ERROR (Status) && (Status != EFI_UNSUPPORTED)) {
    UnicodeSPrint (Msg, sizeof (Msg), L"Driver rejected the change (%r)", Status);
    BsSay (Msg);
    return;
  }

  if (Q->VsId != 0) {
    BsSetVal (Q, NewVal);
    Status = BsVsWrite (Q, NewVal);
    if (EFI_ERROR (Status)) {
      UnicodeSPrint (Msg, sizeof (Msg), L"Write failed (%r)", Status);
      BsReadQuestion (Q);
      BsSay (Msg);
      return;
    }
  } else {
    BsSetVal (Q, NewVal);
  }

  BsCb (mSet, EFI_BROWSER_ACTION_CHANGED, Q->QId, Q->Type, &V, &Req);
  if ((Req == EFI_BROWSER_ACTION_REQUEST_EXIT) || (Req == EFI_BROWSER_ACTION_REQUEST_RESET)) {
    BsApplyRequest (Req);
    return;
  }

  BsRefreshValText (Q);

  UnicodeSPrint (Msg, sizeof (Msg), L"%s = %s", Q->Prompt[0] ? Q->Prompt : L"Option", Q->ValText);
  BsSay (Msg);
}

STATIC
VOID
BsChange (
  IN BS_Q    *Q,
  IN INTN    Dir
  )
{
  UINTN  I;

  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
      if (Q->OptCount == 0) {
        return;
      }

      I = BsOptIndexOfVal (Q, BsValOf (Q));
      if (I == BS_MAXOPT) {
        I = 0;
      } else {
        I = (I + (UINTN)((Dir > 0) ? 1 : (INTN)Q->OptCount - 1)) % Q->OptCount;
      }

      BsCommit (Q, Q->Opt[I].Val.u64);
      break;

    case EFI_IFR_CHECKBOX_OP:
      BsCommit (Q, Q->Val.b ? 0 : 1);
      break;

    case EFI_IFR_NUMERIC_OP: {
      UINT64  U = BsValOf (Q);
      UINT64  Step = ((UINT64)Q->Step == 0) ? 1 : (UINT64)Q->Step;

      if ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_INT_DEC) {
        INT64  V;

        switch (Q->NumSize) {
          case 1:  V = (INT8)U;   break;
          case 2:  V = (INT16)U;  break;
          case 4:  V = (INT32)U;  break;
          default: V = (INT64)U;  break;
        }

        V += (Dir > 0) ? Q->Step : -Q->Step;
        if (V < Q->Min) {
          V = Q->Min;
        }

        if (V > Q->Max) {
          V = Q->Max;
        }

        U = (UINT64)V;
      } else if (Dir > 0) {
        if ((U > (UINT64)Q->Max) || ((U + Step) > (UINT64)Q->Max)) {
          U = (UINT64)Q->Max;
        } else {
          U += Step;
        }
      } else {
        if (U < (UINT64)Q->Min + Step) {
          U = (UINT64)Q->Min;
        } else {
          U -= Step;
        }
      }

      BsCommit (Q, U);
      break;
    }

    default:
      break;
  }
}

//
// ---------------------------------------------------------------------------
// Typed numeric entry
//
// Enter on a numeric row (or simply typing a digit while it is selected)
// opens an edit box over the value; the box accepts the digits of the
// question's base plus a leading sign for signed decimal, Enter parses and
// clamps the text to Min/Max and commits through BsCommit exactly like the
// Left/Right stepping does.
// ---------------------------------------------------------------------------
//

STATIC
BOOLEAN
BsNumChar (
  IN BS_Q    *Q,
  IN UINT16  Ch,
  IN BOOLEAN AtStart
  )
{
  if (Ch == L'-') {
    return AtStart && ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_INT_DEC);
  }

  if ((Ch >= L'0') && (Ch <= L'9')) {
    return TRUE;
  }

  return (((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_UINT_HEX) &&
          (((Ch >= L'a') && (Ch <= L'f')) || ((Ch >= L'A') && (Ch <= L'F'))));
}

STATIC
VOID
BsBeginNumEdit (
  IN BS_Q    *Q,
  IN CHAR16  Seed               // first typed digit, 0 = prefill current
  )
{
  UINTN  Len;

  mEditing = TRUE;
  mEditNum = TRUE;
  mEdit[0] = 0;

  if (Seed != 0) {
    mEdit[0] = Seed;
    mEdit[1] = 0;
    return;
  }

  StrnCpyS (mEdit, BS_EDIT, Q->ValText, BS_EDIT - 2);

  //
  // A hex value is shown as 0x...; the parser works on plain digits, so
  // drop the prefix when seeding the box.
  //
  if (((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_UINT_HEX) &&
      (StrLen (mEdit) > 2) && (mEdit[0] == L'0') &&
      ((mEdit[1] == L'x') || (mEdit[1] == L'X')))
  {
    Len = StrLen (mEdit);
    CopyMem (mEdit, mEdit + 2, (Len - 1) * sizeof (CHAR16));
  }

  //
  // "---" (nothing read back yet) or any other non-numeric text must not
  // round-trip through the parser: start from an empty box instead.
  //
  if ((mEdit[0] != 0) && !BsNumChar (Q, mEdit[0], TRUE)) {
    mEdit[0] = 0;
  }
}

STATIC
VOID
BsCommitNum (
  IN BS_Q         *Q,
  IN CONST CHAR16 *Text
  )
{
  BOOLEAN  Hex;
  BOOLEAN  Neg;
  UINTN    Base;
  UINTN    I;
  UINTN    Digits;
  UINTN    D;
  UINT64   U;
  INT64    V;
  CHAR16   Msg[BS_STATUS];

  Hex  = ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_UINT_HEX);
  Base = Hex ? 16 : 10;

  I     = 0;
  Neg   = FALSE;
  Digits = 0;

  if ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_INT_DEC) {
    if ((Text[0] == L'-') || (Text[0] == L'+')) {
      Neg = (Text[0] == L'-');
      I   = 1;
    }
  }

  U = 0;

  for (; Text[I] != 0; I++) {
    D = MAX_UINTN;

    if ((Text[I] >= L'0') && (Text[I] <= L'9')) {
      D = Text[I] - L'0';
    } else if (Hex && (Text[I] >= L'a') && (Text[I] <= L'f')) {
      D = Text[I] - L'a' + 10;
    } else if (Hex && (Text[I] >= L'A') && (Text[I] <= L'F')) {
      D = Text[I] - L'A' + 10;
    }

    if (D >= Base) {
      UnicodeSPrint (
        Msg, sizeof (Msg), L"\"%s\" is not a valid %s number",
        Text, Hex ? L"hex" : L"decimal"
        );
      BsSay (Msg);
      return;
    }

    //
    // Saturate instead of wrapping; the clamp below pulls it back into
    // the question's range.
    //
    if (U > ((MAX_UINT64 - D) / Base)) {
      U = MAX_UINT64;
    } else {
      U = U * Base + D;
    }

    Digits++;
  }

  if (Digits == 0) {
    BsSay (L"Type a number first (Esc keeps the old value)");
    return;
  }

  if ((Q->NumDisp & EFI_IFR_DISPLAY) == DISP_INT_DEC) {
    V = Neg ? -(INT64)U : (INT64)U;

    if (V < Q->Min) {
      V = Q->Min;
    }

    if (V > Q->Max) {
      V = Q->Max;
    }

    U = (UINT64)V;
  } else {
    if (U < (UINT64)Q->Min) {
      U = (UINT64)Q->Min;
    }

    if (U > (UINT64)Q->Max) {
      U = (UINT64)Q->Max;
    }
  }

  BsCommit (Q, U);
}

//
// ---------------------------------------------------------------------------
// Drop-down list for one-of questions
//
// A question that offers several options is chosen from a popup list instead
// of only cycling the value: activating the row opens the list anchored to
// the row, Up/Down/wheel move in it, Enter or a click picks, Esc or a click
// outside dismisses.  The commit itself goes through BsCommit, exactly like
// the Left/Right cycling does.
// ---------------------------------------------------------------------------
//

//
// Client Y of the row that shows question index Idx on page 2, -1 when the
// row is not currently visible.  Mirrors the row loop of BsPaint so the
// list anchors to the row it belongs to.
//
STATIC
INT32
BsRowY (
  IN UINTN  Idx
  )
{
  UINTN  I;
  INT32  Y;

  if ((mPage != 2) || (mForm == NULL)) {
    return -1;
  }

  Y = BS_TB_H;
  for (I = mTop; I < mForm->Count; I++) {
    if (!BsIsVisibleQ (&mForm->Q[I])) {
      continue;
    }

    if (I == Idx) {
      return Y;
    }

    Y += BS_ROW_H;
    if (Y + BS_ROW_H > mCH - BS_HELP_H - BS_ST_H) {
      break;
    }
  }

  return -1;
}

STATIC
UINTN
BsDropVisible (
  VOID
  )
{
  UINTN  Fit;

  Fit = (UINTN)((mDropH - 8) / BS_DROP_IH);
  return (Fit == 0) ? 1 : Fit;
}

//
// Scroll the open list so that the highlighted option is visible.
//
STATIC
VOID
BsDropEnsure (
  VOID
  )
{
  BS_Q   *Q;
  UINTN  Fit;

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    return;
  }

  Q   = &mForm->Q[mSel];
  Fit = BsDropVisible ();

  if ((UINTN)mDropOpt < (UINTN)mDropTop) {
    mDropTop = (INTN)mDropOpt;
  }

  if ((UINTN)mDropOpt >= (mDropTop + Fit)) {
    mDropTop = (INTN)mDropOpt - (INTN)Fit + 1;
  }

  if (mDropTop < 0) {
    mDropTop = 0;
  }

  if ((UINTN)(mDropTop + Fit) > Q->OptCount) {
    mDropTop = (INTN)((Q->OptCount > Fit) ? (Q->OptCount - Fit) : 0);
  }
}

//
// Open the list for the selected one-of question.  The box is as wide as the
// longest option needs, right-aligned with the value column, and flips above
// the row when there is no room below it.
//
STATIC
VOID
BsDropOpen (
  VOID
  )
{
  BS_Q   *Q;
  INT32  RowY;
  UINTN  I;
  UINTN  W;
  UINTN  Tw;
  UINTN  Cur;

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    return;
  }

  Q = &mForm->Q[mSel];
  if ((Q->Kind != EFI_IFR_ONE_OF_OP) || (Q->OptCount == 0)) {
    return;
  }

  if (!BsEditable (Q)) {
    BsSay (L"Option is read-only");
    return;
  }

  RowY = BsRowY (mSel);
  if (RowY < 0) {
    return;
  }

  W = 180;
  for (I = 0; I < Q->OptCount; I++) {
    Tw = UiTextWidth (&gFontUi, Q->Opt[I].Text) + 56;   // pad + check + chevron
    if (Tw > W) {
      W = Tw;
    }
  }

  if (W > (UINTN)(mCW - 40)) {
    W = (UINTN)(mCW - 40);
  }

  mDropW = (INT32)W;
  mDropH = BS_DROP_IH * (INT32)((Q->OptCount > BS_DROP_MAXV) ? BS_DROP_MAXV : Q->OptCount) + 8;
  mDropX = mCW - 14 - mDropW;

  mDropY = RowY + BS_ROW_H + 2;
  if (mDropY + mDropH > mCH - BS_ST_H) {
    mDropY = RowY - mDropH - 2;
    if (mDropY < BS_TB_H + 2) {
      mDropY = BS_TB_H + 2;
    }
  }

  Cur = BsOptIndexOfVal (Q, BsValOf (Q));
  if (Cur == BS_MAXOPT) {
    Cur = 0;
  }

  mDrop    = TRUE;
  mDropOpt = (INTN)Cur;
  mDropTop = 0;
  BsDropEnsure ();
}

//
// Option index under (X, Y) inside the open list, -1 for anything else
// (padding, the scrollbar strip, outside the box).
//
STATIC
INTN
BsDropItemHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  BS_Q   *Q;
  UINTN  I;
  INT32  J;

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    return -1;
  }

  Q = &mForm->Q[mSel];

  if (!UiPtInRect (X, Y, mDropX, mDropY, mDropW, mDropH)) {
    return -1;
  }

  if (X >= mDropX + mDropW - 10) {
    return -1;
  }

  J = (Y - (mDropY + 4)) / BS_DROP_IH;
  if (J < 0) {
    return -1;
  }

  I = (UINTN)mDropTop + (UINTN)J;
  return (I < Q->OptCount) ? (INTN)I : -1;
}

//
// Close the list.  I >= 0 picks that option (a click or Enter on the option
// already in effect just closes); I < 0 dismisses without a change.
//
STATIC
VOID
BsDropPick (
  IN INTN  I
  )
{
  BS_Q   *Q;
  UINTN  Cur;

  mDrop = FALSE;

  if ((I < 0) || (mForm == NULL) || (mSel >= mForm->Count)) {
    return;
  }

  Q   = &mForm->Q[mSel];
  Cur = BsOptIndexOfVal (Q, BsValOf (Q));

  if (((UINTN)I < Q->OptCount) && ((UINTN)I != Cur)) {
    BsCommit (Q, Q->Opt[I].Val.u64);
  }
}

//
// Keys while the list is open; the list owns the keyboard until it closes.
//
STATIC
VOID
BsDropKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  BS_Q   *Q;
  UINTN  Fit;

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    mDrop = FALSE;
    return;
  }

  Q   = &mForm->Q[mSel];
  Fit = BsDropVisible ();

  switch (Ev->Scan) {
    case SCAN_UP:
      if (mDropOpt > 0) {
        mDropOpt--;
      }

      BsDropEnsure ();
      return;

    case SCAN_DOWN:
      if ((UINTN)(mDropOpt + 1) < Q->OptCount) {
        mDropOpt++;
      }

      BsDropEnsure ();
      return;

    case SCAN_PAGE_UP:
      mDropOpt -= (INTN)Fit;
      if (mDropOpt < 0) {
        mDropOpt = 0;
      }

      BsDropEnsure ();
      return;

    case SCAN_PAGE_DOWN:
      mDropOpt += (INTN)Fit;
      if ((UINTN)mDropOpt >= Q->OptCount) {
        mDropOpt = (INTN)Q->OptCount - 1;
      }

      BsDropEnsure ();
      return;

    case SCAN_HOME:
      mDropOpt = 0;
      BsDropEnsure ();
      return;

    case SCAN_END:
      mDropOpt = (INTN)Q->OptCount - 1;
      BsDropEnsure ();
      return;

    case SCAN_ESC:
      mDrop = FALSE;
      BsSay (L"List closed");
      return;

    default:
      break;
  }

  if (Ev->Char == CHAR_CARRIAGE_RETURN) {
    BsDropPick (mDropOpt);
  }
}

STATIC
VOID
BsDropMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  BS_Q   *Q;
  INTN   Hit;
  INTN   Step;

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    mDrop = FALSE;
    return;
  }

  Q  = &mForm->Q[mSel];

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Hit = BsDropItemHit (Ev->X, Ev->Y);
      if ((Hit >= 0) && (Hit != mDropOpt)) {
        mDropOpt = Hit;
        BsDropEnsure ();
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Ev->Buttons & GOOD_EFI_MB_LEFT) == 0) {
        break;
      }

      Hit = BsDropItemHit (Ev->X, Ev->Y);
      if (Hit >= 0) {
        BsDropPick (Hit);
      } else if (!UiPtInRect (Ev->X, Ev->Y, mDropX, mDropY, mDropW, mDropH)) {
        mDrop = FALSE;                             // dismissed with an outside click
      }

      UiInvalidateAll (mWin);
      break;

    case WM_MOUSE_DBLCLICK:
      //
      // The second press of a double-click on a row is what opens the list,
      // so a dblclick landing outside the box must not close it again.
      //
      Hit = BsDropItemHit (Ev->X, Ev->Y);
      if (Hit >= 0) {
        BsDropPick (Hit);
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_WHEEL:
      Step = (Ev->Wheel > 0) ? -1 : 1;
      if (((Step < 0) && (mDropOpt > 0)) ||
          ((Step > 0) && ((UINTN)(mDropOpt + 1) < Q->OptCount)))
      {
        mDropOpt += Step;
        BsDropEnsure ();
        UiInvalidateAll (mWin);
      }

      break;

    default:
      break;                                       // UP and LEAVE leave the list as it is
  }
}

//
// The open list itself: a flyout with the GoodEfi look, a check mark at the
// value in effect, a highlight at the option under the cursor and a thin
// scrollbar when the options do not all fit.
//
STATIC
VOID
BsPaintDrop (
  IN OUT UINT32         *Px,
  IN     UINT32          W,
  IN     UINT32          H,
  IN     CONST UI_THEME  *T
  )
{
  BS_Q    *Q;
  UINTN   Cur;
  UINTN   Fit;
  UINTN   I;
  UINTN   Idx;
  INT32   Y;
  INT32   Cx;
  INT32   Cy;
  INT32   Track;
  INT32   Thumb;
  INT32   Ty;

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    return;
  }

  Q = &mForm->Q[mSel];
  if ((Q->Kind != EFI_IFR_ONE_OF_OP) || (Q->OptCount == 0)) {
    return;
  }

  UiDropShadow (Px, W, H, mDropX, mDropY, mDropW, mDropH, 8, 12, 110);
  UiFillRound (Px, W, H, mDropX, mDropY, mDropW, mDropH, 8,
               BS_DROP_BG (T), 255);
  UiStrokeRound (Px, W, H, mDropX, mDropY, mDropW, mDropH, 8, T->ControlBorder, 255);

  Cur = BsOptIndexOfVal (Q, BsValOf (Q));
  Fit = BsDropVisible ();

  for (I = 0; I < Fit; I++) {
    Idx = (UINTN)mDropTop + I;
    if (Idx >= Q->OptCount) {
      break;
    }

    Y = mDropY + 4 + (INT32)(I * BS_DROP_IH);

    if ((INTN)Idx == mDropOpt) {
      UiBlendRect (Px, W, H, mDropX + 4, Y, mDropW - 14, BS_DROP_IH, T->Accent, 46);
      UiFillRect (Px, W, H, mDropX + 4, Y, 3, BS_DROP_IH, T->Accent);
    }

    if (Idx == Cur) {
      Cx = mDropX + 12;
      Cy = Y + BS_DROP_IH / 2;
      UiLine (Px, W, H, Cx, Cy, Cx + 4, Cy + 4, T->Accent, 2);
      UiLine (Px, W, H, Cx + 4, Cy + 4, Cx + 12, Cy - 5, T->Accent, 2);
    }

    UiTextOutClipped (
      Px, W, H, mDropX + 34, Y, mDropW - 48,
      Q->Opt[Idx].Text, &gFontUi, T->TextPrimary, TRUE, BS_DROP_IH
      );
  }

  if (Q->OptCount > Fit) {
    Track = mDropH - 10;
    Thumb = (INT32)(((UINTN)Track * Fit) / Q->OptCount);
    if (Thumb < 24) {
      Thumb = 24;
    }

    if (Thumb > Track) {
      Thumb = Track;
    }

    Ty = mDropY + 5;
    if (Q->OptCount > Fit) {
      Ty += (INT32)((((UINTN)(Track - Thumb)) * (UINTN)mDropTop) / (Q->OptCount - Fit));
    }

    UiFillRound (Px, W, H, mDropX + mDropW - 8, Ty, 3, Thumb, 1, T->TextSecondary, 200);
  }
}

//
// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------
//

STATIC
UINTN
BsListCount (
  VOID
  )
{
  if (mPage == 0) {
    return mSetCount;
  }

  if (mPage == 1) {
    return (mSet != NULL) ? mSet->FormCount : 0;
  }

  return (mForm != NULL) ? mForm->Count : 0;
}

STATIC
UINTN
BsViewRows (
  VOID
  )
{
  INT32  ListH;

  ListH = mCH - BS_TB_H - ((mPage == 2) ? (BS_HELP_H + BS_ST_H) : BS_ST_H);
  if (ListH < BS_ROW_H) {
    ListH = BS_ROW_H;
  }

  return (UINTN)(ListH / BS_ROW_H);
}

//
// Visible row position of the selection (page 2 counts only non-suppressed
// rows). MAX_UINTN when the selection sits above the scroll window.
//
STATIC
UINTN
BsSelPos (
  VOID
  )
{
  UINTN  I;
  UINTN  Pos;

  if ((mPage != 2) || (mForm == NULL)) {
    return (mSel >= mTop) ? (mSel - mTop) : (UINTN)-1;
  }

  if (mSel < mTop) {
    return (UINTN)-1;
  }

  Pos = 0;
  for (I = mTop; I < mSel; I++) {
    if (BsIsVisibleQ (&mForm->Q[I])) {
      Pos++;
    }
  }

  return Pos;
}

STATIC
VOID
BsEnsureView (
  VOID
  )
{
  UINTN  Fit;
  UINTN  Guard;

  if (BsListCount () == 0) {
    mTop = 0;
    return;
  }

  Guard = 0;
  while ((BsSelPos () == (UINTN)-1) && (mTop > 0) && (Guard++ < 65536)) {
    mTop--;
  }

  Fit = BsViewRows ();
  while ((BsSelPos () >= Fit) && (Guard++ < 65536)) {
    mTop++;
  }
}

STATIC
VOID
BsMoveSel (
  IN INTN  Step
  )
{
  UINTN  Count;
  UINTN  I;
  UINTN  N;
  INTN   K;
  BS_Q   *Q;

  Count = BsListCount ();
  if (Count == 0) {
    return;
  }

  for (K = 0; K < ((Step > 0) ? Step : -Step); K++) {
    if (mPage != 2) {
      if (Step > 0) {
        if ((INTN)mSel + 1 < (INTN)Count) {
          mSel++;
        }
      } else if (mSel > 0) {
        mSel--;
      }

      continue;
    }

    I = mSel;
    for (N = 0; N < Count; N++) {
      I = (Step > 0) ? (I + 1) % Count : (I + Count - 1) % Count;
      Q = &mForm->Q[I];
      if (BsSelectable (Q)) {
        mSel = I;
        break;
      }
    }
  }
}

STATIC
VOID
BsSelectEdge (
  IN BOOLEAN  First
  )
{
  UINTN  Count;
  UINTN  I;
  BS_Q   *Q;

  Count = BsListCount ();
  if (Count == 0) {
    return;
  }

  if (mPage != 2) {
    mSel = First ? 0 : Count - 1;
    return;
  }

  if (First) {
    for (I = 0; I < Count; I++) {
      Q = &mForm->Q[I];
      if (BsSelectable (Q)) {
        mSel = I;
        return;
      }
    }
  } else {
    for (I = Count; I-- > 0; ) {
      Q = &mForm->Q[I];
      if (BsSelectable (Q)) {
        mSel = I;
        return;
      }
    }
  }
}

//
// ---------------------------------------------------------------------------
// Page transitions
// ---------------------------------------------------------------------------
//

STATIC
VOID
BsEnterForm (
  IN UINTN  Idx
  )
{
  EFI_IFR_TYPE_VALUE       V;
  EFI_BROWSER_ACTION_REQUEST  Req;
  UINTN                    I;

  if ((mSet == NULL) || (Idx >= mSet->FormCount)) {
    return;
  }

  mForm    = &mSet->F[Idx];
  mPage    = 2;
  mSel     = 0;
  mTop     = 0;
  mEditing = FALSE;
  mEditNum = FALSE;
  mDrop    = FALSE;
  mStatus[0] = 0;                                // the old page's news is stale

  ZeroMem (&V, sizeof (V));
  BsCb (mSet, EFI_BROWSER_ACTION_FORM_OPEN, 0, EFI_IFR_TYPE_UNDEFINED, &V, &Req);

  for (I = 0; I < mForm->Count; I++) {
    BsReadQuestion (&mForm->Q[I]);
  }

  if ((mForm->Count == 0) || !BsSelectable (&mForm->Q[mSel])) {
    BsSelectEdge (TRUE);
  }
}

STATIC
VOID
BsGoBack (
  VOID
  )
{
  EFI_IFR_TYPE_VALUE       V;
  EFI_BROWSER_ACTION_REQUEST  Req;

  switch (mPage) {
    case 2:
      mDrop    = FALSE;
      ZeroMem (&V, sizeof (V));
      BsCb (mSet, EFI_BROWSER_ACTION_FORM_CLOSE, 0, EFI_IFR_TYPE_UNDEFINED, &V, &Req);
      mEditing = FALSE;
      mEditNum = FALSE;
      mForm    = NULL;
      mPage    = 1;
      mTop     = 0;
      break;

    case 1:
      mSet  = NULL;
      mPage = 0;
      mSel  = mBackSel;
      mTop  = 0;
      break;

    default:
      mQuit = TRUE;
      break;
  }
}

STATIC
VOID
BsActivate (
  VOID
  )
{
  BS_Q                         *Q;
  UINTN                        I;
  EFI_IFR_TYPE_VALUE           V;
  EFI_BROWSER_ACTION_REQUEST   Req;
  EFI_STATUS                   Status;
  CHAR16                       Msg[BS_STATUS];

  if (mPage == 0) {
    if (mSel < mSetCount) {
      mBackSel = mSel;
      mSet     = &mSets[mSel];
      mPage    = 1;
      mSel     = 0;
      mTop     = 0;
    }

    return;
  }

  if (mPage == 1) {
    if ((mSet != NULL) && (mSel < mSet->FormCount)) {
      BsEnterForm (mSel);
    }

    return;
  }

  if ((mForm == NULL) || (mSel >= mForm->Count)) {
    return;
  }

  Q = &mForm->Q[mSel];
  switch (Q->Kind) {
    case EFI_IFR_ONE_OF_OP:
      BsDropOpen ();
      break;

    case EFI_IFR_CHECKBOX_OP:
      BsChange (Q, 1);
      break;

    case EFI_IFR_NUMERIC_OP:
      if (BsEditable (Q)) {
        BsBeginNumEdit (Q, 0);
      } else {
        BsChange (Q, 1);
      }

      break;

    case EFI_IFR_STRING_OP:
      mEditing = TRUE;
      mEditNum = FALSE;
      StrnCpyS (mEdit, BS_EDIT, Q->ValText, BS_EDIT - 2);
      break;

    case EFI_IFR_REF_OP:
      for (I = 0; I < mSet->FormCount; I++) {
        if (mSet->F[I].FormId == Q->RefFormId) {
          BsEnterForm (I);
          return;
        }
      }

      BsSay (L"Reference target not found");
      break;

    case EFI_IFR_ACTION_OP:
    case EFI_IFR_RESET_BUTTON_OP:
      ZeroMem (&V, sizeof (V));
      BsCb (mSet, EFI_BROWSER_ACTION_CHANGING, Q->QId, Q->Type, &V, &Req);
      Status = BsCb (mSet, EFI_BROWSER_ACTION_CHANGED, Q->QId, Q->Type, &V, &Req);
      if ((Req == EFI_BROWSER_ACTION_REQUEST_EXIT) || (Req == EFI_BROWSER_ACTION_REQUEST_RESET)) {
        BsApplyRequest (Req);
        return;
      }

      UnicodeSPrint (Msg, sizeof (Msg), L"%s - %r", Q->Prompt[0] ? Q->Prompt : L"Action", Status);
      BsSay (Msg);
      for (I = 0; I < mForm->Count; I++) {
        BsReadQuestion (&mForm->Q[I]);
      }

      break;

    default:
      break;
  }
}

//
// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
//

STATIC
VOID
BsEditKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  BS_Q   *Q;
  UINTN  Len;

  Q = ((mForm != NULL) && (mSel < mForm->Count)) ? &mForm->Q[mSel] : NULL;

  if (Ev->Scan == SCAN_ESC) {
    mEditing = FALSE;
    mEditNum = FALSE;
    BsSay (L"Edit cancelled");
    return;
  }

  if (Ev->Char == CHAR_CARRIAGE_RETURN) {
    mEditing = FALSE;
    if (Q != NULL) {
      if (mEditNum) {
        BsCommitNum (Q, mEdit);
      } else {
        BsCommitStr (Q, mEdit);
      }
    }

    mEditNum = FALSE;
    return;
  }

  if (Ev->Char == CHAR_BACKSPACE) {
    Len = StrLen (mEdit);
    if (Len > 0) {
      mEdit[Len - 1] = 0;
    }

    return;
  }

  //
  // A number box takes only digits of the question's base and a leading
  // minus for signed decimals; every other key (arrows included) is
  // swallowed so it cannot step the value behind the box.
  //
  if (mEditNum) {
    Len = StrLen (mEdit);
    if ((Q != NULL) && BsNumChar (Q, (UINT16)Ev->Char, (Len == 0)) &&
        ((Len + 1) < (BS_EDIT - 1)))
    {
      mEdit[Len]     = (CHAR16)Ev->Char;
      mEdit[Len + 1] = 0;
    }

    return;
  }

  if ((Ev->Char >= L' ') && (Ev->Char < 0x7F)) {
    Len = StrLen (mEdit);
    if ((Len + 1) < (BS_EDIT - 1)) {
      mEdit[Len]     = (CHAR16)Ev->Char;
      mEdit[Len + 1] = 0;
    }
  }
}

STATIC
VOID
BsRescan (
  VOID
  )
{
  BsScan ();
  mForm    = NULL;
  mSet     = NULL;
  mPage    = 0;
  mSel     = 0;
  mTop     = 0;
  mEditing = FALSE;
  mEditNum = FALSE;
  mDrop    = FALSE;
}

STATIC
VOID
BsToggleHidden (
  VOID
  )
{
  mShowHidden = !mShowHidden;
  BsSay (mShowHidden
           ? L"Hidden settings are shown, tagged [hidden]"
           : L"Hidden settings are hidden again");

  //
  // The row under the cursor may have just left the list; fall back to the
  // first selectable question so navigation keeps a legal anchor.
  //
  if ((mPage == 2) && (mForm != NULL) && (mSel < mForm->Count) &&
      !BsSelectable (&mForm->Q[mSel]))
  {
    BsSelectEdge (TRUE);
  }

  BsEnsureView ();
  UiInvalidateAll (mWin);
}

STATIC
VOID
BsKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINTN  Fit;
  BS_Q   *Q;

  if (mEditing) {
    BsEditKey (Ev);
    return;
  }

  if (mDrop) {
    BsDropKey (Ev);
    return;
  }

  switch (Ev->Scan) {
    case SCAN_UP:
      BsMoveSel (-1);
      break;

    case SCAN_DOWN:
      BsMoveSel (1);
      break;

    case SCAN_PAGE_UP:
      Fit = BsViewRows () / 2;
      BsMoveSel (-(INTN)((Fit == 0) ? 1 : Fit));
      break;

    case SCAN_PAGE_DOWN:
      Fit = BsViewRows () / 2;
      BsMoveSel ((INTN)((Fit == 0) ? 1 : Fit));
      break;

    case SCAN_HOME:
      BsSelectEdge (TRUE);
      break;

    case SCAN_END:
      BsSelectEdge (FALSE);
      break;

    case SCAN_ESC:
      BsGoBack ();
      break;

    case SCAN_F4:
      BsToggleHidden ();
      break;

    case SCAN_F5:
      BsRescan ();
      break;

    case SCAN_LEFT:
    case SCAN_RIGHT:
      if ((mPage == 2) && (mForm != NULL) && (mSel < mForm->Count)) {
        Q = &mForm->Q[mSel];
        if (BsEditable (Q)) {
          BsChange (Q, (Ev->Scan == SCAN_RIGHT) ? 1 : -1);
        } else {
          BsSay (L"Option cannot be changed here");
        }
      }

      break;

    default:
      break;
  }

  if (Ev->Char == CHAR_CARRIAGE_RETURN) {      // Enter has no scan code here
    BsActivate ();
    return;
  }

  //
  // Typing a digit on a numeric row opens the number box right away with
  // that digit, the way a classic setup screen takes typed values.
  //
  if ((mPage == 2) && (mForm != NULL) && (mSel < mForm->Count)) {
    Q = &mForm->Q[mSel];
    if ((Q->Kind == EFI_IFR_NUMERIC_OP) && BsEditable (Q) &&
        ((Ev->Char >= L'0') && (Ev->Char <= L'9')))
    {
      BsBeginNumEdit (Q, (CHAR16)Ev->Char);
    }
  }
}

STATIC
INTN
BsBtnHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  if ((mPage > 0) && UiPtInRect (X, Y, 8, 6, 92, BS_TB_H - 12)) {
    return BTN_BACK;
  }

  if (UiPtInRect (X, Y, mCW - 200, 6, 92, BS_TB_H - 12)) {
    return BTN_HIDDEN;
  }

  if (UiPtInRect (X, Y, mCW - 100, 6, 92, BS_TB_H - 12)) {
    return BTN_RESCAN;
  }

  return -1;
}

STATIC
INTN
BsRowHit (
  IN INT32  X,
  IN INT32  Y
  )
{
  UINTN  I;
  INT32  Top;
  BS_Q   *Q;

  if ((Y < BS_TB_H) || (Y >= mCH - ((mPage == 2) ? (BS_HELP_H + BS_ST_H) : BS_ST_H))) {
    return -1;
  }

  if (mPage == 2) {
    if (mForm == NULL) {
      return -1;
    }

    Top = 0;
    for (I = mTop; I < mForm->Count; I++) {
      Q = &mForm->Q[I];
      if (!BsIsVisibleQ (Q)) {
        continue;
      }

      if (Y < BS_TB_H + ((INT32)Top + 1) * BS_ROW_H) {
        return BsSelectable (Q) ? (INTN)I : -1;
      }

      Top++;
    }

    return -1;
  }

  I = mTop + (UINTN)((Y - BS_TB_H) / BS_ROW_H);
  return (I < BsListCount ()) ? (INTN)I : -1;
}

STATIC
VOID
BsMouse (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  INTN  Hit;
  INTN  Row;

  if (mDrop) {
    BsDropMouse (Ev);
    return;
  }

  switch (Ev->Type) {
    case WM_MOUSE_MOVE:
      Hit = BsBtnHit (Ev->X, Ev->Y);
      if (Hit != mHover) {
        mHover = (INT32)Hit;
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_DOWN:
      if ((Ev->Buttons & GOOD_EFI_MB_LEFT) == 0) {
        break;
      }

      mPress = (INT32)BsBtnHit (Ev->X, Ev->Y);
      if (mPress >= 0) {
        UiInvalidateAll (mWin);
        break;
      }

      Row = BsRowHit (Ev->X, Ev->Y);
      if (Row >= 0) {
        if ((UINTN)Row == mSel) {
          BsActivate ();
        } else {
          mSel = (UINTN)Row;
        }

        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_UP:
      if (mPress < 0) {
        break;
      }

      Hit = BsBtnHit (Ev->X, Ev->Y);
      if (Hit == mPress) {
        if (mPress == BTN_BACK) {
          BsGoBack ();
        } else if (mPress == BTN_HIDDEN) {
          BsToggleHidden ();
        } else {
          BsRescan ();
        }
      }

      mPress = -1;
      UiInvalidateAll (mWin);
      break;

    case WM_MOUSE_DBLCLICK:
      Row = BsRowHit (Ev->X, Ev->Y);
      if (Row >= 0) {
        mSel = (UINTN)Row;
        BsActivate ();
        UiInvalidateAll (mWin);
      }

      break;

    case WM_MOUSE_WHEEL:
      BsMoveSel ((Ev->Wheel > 0) ? -1 : 1);
      UiInvalidateAll (mWin);
      break;

    case WM_MOUSE_LEAVE:
      if (mHover != -1) {
        mHover = -1;
        UiInvalidateAll (mWin);
      }

      break;

    default:
      break;
  }
}

//
// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
//

STATIC
VOID
BsDrawBtn (
  IN OUT UINT32         *Px,
  IN     UINT32         W,
  IN     UINT32         H,
  IN     CONST UI_THEME  *T,
  IN     INT32           X,
  IN     CONST CHAR16    *Label,
  IN     INT32            Id
  )
{
  UINT32  Bg;

  Bg = (mPress == Id) ? T->ControlBgPressed : ((mHover == Id) ? T->ControlBgHover : T->ControlBg);
  UiFillRound (Px, W, H, X, 6, 92, BS_TB_H - 12, 6, Bg, 255);
  UiStrokeRound (Px, W, H, X, 6, 92, BS_TB_H - 12, 6, T->ControlBorder, 255);
  UiTextOutClipped (Px, W, H, X + 10, 6, 72, Label, &gFontUiSm, T->TextPrimary, TRUE, BS_TB_H - 12);
}

STATIC
UINT32
BsRowColor (
  IN CONST UI_THEME  *T,
  IN BS_Q             *Q
  )
{
  if ((Q->Effect & (EFF_GRAY | EFF_DISABLE)) != 0) {
    return T->TextDisabled;
  }

  if ((Q->QFlags & EFI_IFR_FLAG_READ_ONLY) != 0) {
    return T->TextSecondary;
  }

  if ((Q->Kind == EFI_IFR_TEXT_OP) && (Q->Align == 0)) {
    return T->TextSecondary;
  }

  return T->TextPrimary;
}

STATIC
VOID
BsDrawQRow (
  IN OUT UINT32         *Px,
  IN     UINT32          W,
  IN     UINT32          H,
  IN     CONST UI_THEME  *T,
  IN     INT32            Y,
  IN     BS_Q             *Q,
  IN     BOOLEAN          Selected,
  IN     BOOLEAN          Editing
  )
{
  INT32    XVal;
  INT32    Bx;
  INT32    By;
  INT32    Bw;
  INT32    Bh;
  INT32    Cx;
  INT32    Cy;
  INT32    ClipW;
  INT32    TagW;
  INT32    TagX;
  BOOLEAN  En;
  BOOLEAN  Hidden;
  CHAR16   Val[BS_VALTXT + 8];
  UINT32   Color;
  UINT32   Cc;

  if (Selected) {
    UiBlendRect (Px, W, H, 2, Y, (INT32)W - 4, BS_ROW_H, T->Accent, 46);
    UiFillRect (Px, W, H, 2, Y, 3, BS_ROW_H, T->Accent);
  }

  XVal = mCW - BS_VAL_W;
  if (XVal < 420) {
    XVal = (mCW > 620) ? 420 : (mCW / 2);
  }

  Color = BsRowColor (T, Q);

  if ((Q->Kind == EFI_IFR_TEXT_OP) || (Q->Kind == EFI_IFR_SUBTITLE_OP)) {
    UiTextOutClipped (
      Px, W, H,
      (Q->Align == 1) ? (mCW - (INT32)UiTextWidth (&gFontUi, Q->Prompt)) / 2 : 14,
      Y,
      (INT32)W - 28,
      Q->Prompt,
      (Q->Kind == EFI_IFR_SUBTITLE_OP) ? &gFontUiMd : &gFontUiSm,
      Color,
      TRUE,
      BS_ROW_H
      );
    return;
  }

  //
  // Prompt on the left.  A hidden (suppress-if) question carries an accent
  // "[hidden]" tag right behind the prompt so a row a real setup menu would
  // leave out cannot be mistaken for a regular option; the tag only ever
  // squeezes the prompt clip, never the value column.
  //
  Hidden = mShowHidden && ((Q->Effect & (EFF_SUPPRESS | EFF_SUPP_UNK)) != 0);
  TagW   = Hidden ? ((INT32)UiTextWidth (&gFontUiSm, L"[hidden]") + 6) : 0;
  ClipW  = XVal - 24 - TagW;
  UiTextOutClipped (Px, W, H, 14, Y, ClipW, Q->Prompt, &gFontUi, Color, TRUE, BS_ROW_H);

  if (Hidden) {
    TagX = 14 + (INT32)UiTextWidth (&gFontUi, Q->Prompt) + 8;
    if (TagX + TagW > XVal - 10) {
      TagX = XVal - 10 - TagW;
    }

    UiTextOutClipped (Px, W, H, TagX, Y, TagW, L"[hidden]", &gFontUiSm, T->Accent, TRUE, BS_ROW_H);
  }

  if (Q->Kind == EFI_IFR_ONE_OF_OP) {
    //
    // A one-of is chosen from a drop-down list, so its value is drawn as a
    // combo box: the box lights up with the row and stays pressed while the
    // list is open.
    //
    Bx = XVal - 6;
    By = Y + 3;
    Bw = mCW - XVal - 4;
    Bh = BS_ROW_H - 6;
    En = BsEditable (Q);

    UiFillRound (Px, W, H, Bx, By, Bw, Bh, 4,
                 (mDrop && Selected) ? T->ControlBgPressed : T->ControlBg, 255);
    UiStrokeRound (Px, W, H, Bx, By, Bw, Bh, 4,
                   (Selected && En) ? T->Accent : T->ControlBorder, 255);
    UiTextOutClipped (
      Px, W, H, Bx + 10, Y, Bw - 36,
      Q->ValText[0] ? Q->ValText : L"(not set)", &gFontUi,
      En ? T->TextPrimary : T->TextDisabled, TRUE, BS_ROW_H
      );

    Cx = Bx + Bw - 16;
    Cy = Y + BS_ROW_H / 2;
    Cc = En ? T->TextSecondary : T->TextDisabled;
    UiLine (Px, W, H, Cx - 4, Cy - 2, Cx, Cy + 2, Cc, 2);
    UiLine (Px, W, H, Cx, Cy + 2, Cx + 4, Cy - 2, Cc, 2);
    return;
  }

  Val[0] = 0;
  if (Q->Kind == EFI_IFR_STRING_OP) {
    StrnCpyS (Val, BS_VALTXT + 8, Q->ValText[0] ? Q->ValText : L"(default)", BS_VALTXT + 6);
  } else {
    StrnCpyS (Val, BS_VALTXT + 8, Q->ValText, BS_VALTXT + 6);
  }

  if (Editing) {
    UiFillRect (Px, W, H, XVal - 6, Y + 3, mCW - XVal - 4, BS_ROW_H - 6, T->ControlBg);
    UiStrokeRound (Px, W, H, XVal - 6, Y + 3, mCW - XVal - 4, BS_ROW_H - 6, 4, T->Accent, 255);
    UnicodeSPrint (Val, sizeof (Val), L"%s|", mEdit);
  }

  UiTextOutClipped (
    Px, W, H,
    XVal, Y, mCW - XVal - 14,
    Val, &gFontUi,
    Editing ? T->TextPrimary : Color,
    TRUE,
    BS_ROW_H
    );
}

STATIC
VOID
BsPaint (
  VOID
  )
{
  EFI_STATUS      Status;
  UINT32          *Px;
  UINT32          W;
  UINT32          H;
  CONST UI_THEME  *T;
  INT32           Y;
  UINTN           I;
  UINTN           Total;
  UINTN           VisTop;
  INT32           TrackH;
  BS_Q            *Q;
  CONST CHAR16    *Title;
  CHAR16          Buf[80];

  Status = UiGetBuffer (mWin, &Px, &W, &H);
  if (EFI_ERROR (Status) || (Px == NULL)) {
    return;
  }

  mCW = (INT32)W;
  mCH = (INT32)H;
  T   = UiThemeRef ();

  UiFillRect (Px, W, H, 0, 0, (INT32)W, (INT32)H, T->WindowBg);

  //
  // Toolbar: Back / page title / Rescan.
  //
  UiFillRect (Px, W, H, 0, 0, (INT32)W, BS_TB_H, BS_TB_BG (T));
  UiFillRect (Px, W, H, 0, BS_TB_H - 1, (INT32)W, 1, T->Divider);

  Title = (mPage == 0) ? L"BIOS Setup"
          : ((mPage == 1) ? ((mSet != NULL) ? mSet->Title : L"Forms")
                          : ((mForm != NULL) ? mForm->Title : L"Settings"));
  UiTextOutClipped (Px, W, H, 112, 0, (INT32)W - 336, Title, &gFontUiMd, T->TextPrimary, TRUE, BS_TB_H);

  if (mPage > 0) {
    BsDrawBtn (Px, W, H, T, 8, L"< Back", BTN_BACK);
  }

  BsDrawBtn (Px, W, H, T, mCW - 200, mShowHidden ? L"Hidden on" : L"Hidden off", BTN_HIDDEN);
  BsDrawBtn (Px, W, H, T, mCW - 100, L"Rescan", BTN_RESCAN);

  //
  // List.
  //
  Y = BS_TB_H;
  if (mPage == 2) {
    if (mForm != NULL) {
      for (I = mTop; (I < mForm->Count) && (Y + BS_ROW_H <= mCH - BS_HELP_H - BS_ST_H); I++) {
        Q = &mForm->Q[I];
        if (!BsIsVisibleQ (Q)) {
          continue;
        }

        BsDrawQRow (Px, W, H, T, Y, Q, (I == mSel), mEditing && (I == mSel));
        Y += BS_ROW_H;
      }
    }

    //
    // Help band for the selected option.
    //
    Y = mCH - BS_HELP_H - BS_ST_H;
    UiFillRect (Px, W, H, 0, Y, (INT32)W, BS_HELP_H, BS_BAND_BG (T));
    UiFillRect (Px, W, H, 0, Y, (INT32)W, 1, T->Divider);
    Q = ((mForm != NULL) && (mSel < mForm->Count)) ? &mForm->Q[mSel] : NULL;
    UiTextOutClipped (
      Px, W, H, 14, Y + 3, (INT32)W - 28,
      ((Q != NULL) && (Q->Help[0] != 0)) ? Q->Help : L"",
      &gFontUiSm, T->TextSecondary, FALSE, 0
      );
    UiTextOutClipped (
      Px, W, H, 14, Y + 23, (INT32)W - 28,
      (mEditing && mEditNum)
        ? L"Type the number   Enter applies (kept inside the allowed range)   Esc cancels"
        : L"Enter open list / number   digits type a value   Up/Down choose   Esc back   F5 rescan   F4 hidden",
      &gFontUiSm, T->TextDisabled, FALSE, 0
      );
  } else {
    for (I = mTop; (I < BsListCount ()) && (Y + BS_ROW_H <= mCH - BS_ST_H); I++) {
      if (I == mSel) {
        UiBlendRect (Px, W, H, 2, Y, (INT32)W - 4, BS_ROW_H, T->Accent, 46);
        UiFillRect (Px, W, H, 2, Y, 3, BS_ROW_H, T->Accent);
      }

      if (mPage == 0) {
        UiTextOutClipped (
          Px, W, H, 14, Y, (INT32)W - 480,
          (mSets[I].Title[0] != 0) ? mSets[I].Title : mSets[I].GuidText,
          &gFontUi, T->TextPrimary, TRUE, BS_ROW_H
          );
        UiTextOutClipped (
          Px, W, H, (INT32)W - 450, Y, 436,
          mSets[I].GuidText, &gFontUiSm, T->TextDisabled, TRUE, BS_ROW_H
          );
      } else {
        UiTextOutClipped (
          Px, W, H, 14, Y, (INT32)W - 220,
          (mSet->F[I].Title[0] != 0) ? mSet->F[I].Title : L"(untitled form)",
          &gFontUi, T->TextPrimary, TRUE, BS_ROW_H
          );
        UnicodeSPrint (Buf, sizeof (Buf), L"%u option(s)", (UINT32)mSet->F[I].Count);
        UiTextOutClipped (Px, W, H, (INT32)W - 200, Y, 186, Buf, &gFontUiSm, T->TextDisabled, TRUE, BS_ROW_H);
      }

      Y += BS_ROW_H;
    }
  }

  //
  // Overlay scrollbar for the list on the current page.
  //
  if (mPage == 2) {
    Total  = 0;
    VisTop = 0;

    if (mForm != NULL) {
      for (I = 0; I < mForm->Count; I++) {
        if (BsIsVisibleQ (&mForm->Q[I])) {
          if (I < mTop) {
            VisTop++;
          }

          Total++;
        }
      }
    }

    TrackH = mCH - BS_HELP_H - BS_ST_H - BS_TB_H;
  } else {
    Total  = BsListCount ();
    VisTop = mTop;
    TrackH = mCH - BS_ST_H - BS_TB_H;
  }

  UiScrollBar (
    Px, W, H,
    mCW - 9,
    BS_TB_H,
    TrackH,
    (UINT32)VisTop, (UINT32)Total, (UINT32)BsViewRows ()
    );

  //
  // Status bar (Setup keeps its band colour, unified geometry).
  //
  UiStatusBarEx (
    Px, W, H,
    BS_BAND_BG (T), T->Divider, T->TextSecondary, T->TextDisabled,
    mStatus, NULL
    );

  //
  // The drop-down list sits above everything else while it is open.
  //
  if (mDrop) {
    BsPaintDrop (Px, W, H, T);
  }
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

  Status = UiConnect ();
  if (EFI_ERROR (Status) || (Ui () == NULL)) {
    return EFI_UNSUPPORTED;
  }

  Status = gBS->LocateProtocol (&gEfiHiiDatabaseProtocolGuid, NULL, (VOID **)&mHiiDb);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BS: no HII database %r\n", Status));
    return EFI_UNSUPPORTED;
  }

  Status = gBS->LocateProtocol (&gEfiHiiStringProtocolGuid, NULL, (VOID **)&mHiiStr);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BS: no HII string protocol %r\n", Status));
    mHiiStr = NULL;
  }

  Status = Ui ()->CreateWindow (
                   Ui (), L"BiosSetup", 900, 620,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &mWin
                   );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BS: CreateWindow failed %r\n", Status));
    return Status;
  }

  BsSay (L"Scanning the HII database ...");
  BsScan ();

  while (!mQuit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "BS: UiWait failed %r - exiting\n", Status));
      break;
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_THEME_CHANGED:
        BsEnsureView ();
        BsPaint ();
        break;

      case WM_SIZE:
        mDrop = FALSE;                           // the cached popup box is stale
        BsEnsureView ();
        BsPaint ();
        break;

      case WM_KEY_DOWN:
        BsKey (&Ev);
        BsEnsureView ();
        UiInvalidateAll (mWin);
        break;

      case WM_MOUSE_MOVE:
      case WM_MOUSE_DOWN:
      case WM_MOUSE_UP:
      case WM_MOUSE_DBLCLICK:
      case WM_MOUSE_WHEEL:
      case WM_MOUSE_LEAVE:
        BsMouse (&Ev);
        BsEnsureView ();
        break;

      case WM_CLOSE:
      case WM_SHUTDOWN:
      case WM_DESTROY:
        mQuit = TRUE;
        break;

      default:
        break;
    }
  }

  Ui ()->DestroyWindow (Ui (), mWin);
  BsFreeAll ();
  return EFI_SUCCESS;
}

