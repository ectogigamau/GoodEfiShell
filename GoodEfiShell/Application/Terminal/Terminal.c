/** @file
  Terminal - GoodEfiShell demo application written in *polling* mode: it has no
  WndProc, it drives itself through UiWait() and receives coalesced WM_PAINT
  repaint requests. Offers a small built-in command set that exercises the
  GUI protocol (theme, wallpaper, launching apps) and simple file listing.

  Copyright (c) GoodEfiShell project. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>          // SCAN_* codes
#include <Guid/FileInfo.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <UiLib.h>

#define TL_MAX_LINES  400
#define TL_LINE_LEN   100
#define TL_STATUS_H   UI_STATUS_H
#define TL_TIMER_ID   1
#define TL_PROMPT     L"GoodEfi> "

STATIC CHAR16   mLines[TL_MAX_LINES][TL_LINE_LEN];
STATIC UINTN    mLineHead;                   // next write slot
STATIC UINTN    mLineCount;                  // valid lines (<= MAX)
STATIC CHAR16   mInput[TL_LINE_LEN];
STATIC UINTN    mInputLen;
STATIC UINTN    mScrollUp;                   // lines scrolled up from bottom
STATIC UINTN    mVisRows        = 20;        // rows that fit, cached from paint
STATIC BOOLEAN  mQuit;

STATIC CONST CHAR16  *mBanner[] = {
  L"GoodEfiShell Terminal 1.0  (polling-mode demo app)",
  L"Type \"help\" for the built-in commands.",
  L""
};

// ---------------------------------------------------------------------------
// Line buffer
// ---------------------------------------------------------------------------

STATIC
VOID
TlAppend (
  IN CONST CHAR16  *Text
  )
{
  StrCpyS (mLines[mLineHead], TL_LINE_LEN, Text);
  mLineHead = (mLineHead + 1) % TL_MAX_LINES;

  if (mLineCount < TL_MAX_LINES) {
    mLineCount++;
  }
}

STATIC
CONST CHAR16 *
TlLineFromEnd (
  IN UINTN  N                                  // 0 = last stored line
  )
{
  if (N >= mLineCount) {
    return NULL;
  }

  return mLines[(mLineHead + TL_MAX_LINES - 1 - N) % TL_MAX_LINES];
}

STATIC
VOID
TlClear (
  VOID
  )
{
  mLineHead  = 0;
  mLineCount = 0;
  mScrollUp  = 0;
}

STATIC
VOID
TlLower (
  IN CHAR16  *Text
  )
{
  while (*Text != L'\0') {
    if ((*Text >= L'A') && (*Text <= L'Z')) {
      *Text = (CHAR16)(*Text + 32);
    }

    Text++;
  }
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

STATIC
VOID
TlCmdLs (
  IN CONST CHAR16  *Arg                       // "" | "fsN"
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_HANDLE                  Root;
  EFI_FILE_INFO                    *Info;
  UINTN                            InfoSize;
  UINTN                            BufSize;
  UINT32                           Shown;

  Index = 0;
  if ((Arg[0] != L'\0') &&
      ((Arg[0] == L'f') || (Arg[0] == L'F')) &&
      ((Arg[1] == L's') || (Arg[1] == L'S')))
  {
    Index = (UINTN)(Arg[2] - L'0');
  }

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    TlAppend (L"no file systems found");
    return;
  }

  if (Index >= Count) {
    TlAppend (L"no such volume");
    FreePool (Handles);
    return;
  }

  Status = gBS->HandleProtocol (
                  Handles[Index],
                  &gEfiSimpleFileSystemProtocolGuid,
                  (VOID **)&Fs
                  );
  FreePool (Handles);
  if (EFI_ERROR (Status)) {
    TlAppend (L"volume is not usable");
    return;
  }

  Root = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    TlAppend (L"cannot open volume root");
    return;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + (512 * sizeof (CHAR16));
  Info     = AllocatePool (InfoSize);
  if (Info == NULL) {
    Root->Close (Root);
    TlAppend (L"out of resources");
    return;
  }

  Shown = 0;
  for ( ; ; ) {
    CHAR16  Row[256];

    BufSize = InfoSize;
    Status  = Root->Read (Root, &BufSize, Info);
    if (EFI_ERROR (Status) || (BufSize == 0)) {
      break;
    }

    if ((Info->Size < SIZE_OF_EFI_FILE_INFO) || (Info->Size > BufSize)) {
      continue;
    }

    if ((StrCmp (Info->FileName, L".") == 0) || (StrCmp (Info->FileName, L"..") == 0)) {
      continue;
    }

    if (Shown++ >= 120) {
      TlAppend (L"... (truncated)");
      break;
    }

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      UnicodeSPrint (Row, sizeof (Row), L"  [dir]  %s", Info->FileName);
    } else {
      UnicodeSPrint (Row, sizeof (Row), L"  %12lu  %s", Info->FileSize, Info->FileName);
    }

    TlAppend (Row);
  }

  FreePool (Info);
  Root->Close (Root);

  {
    CHAR16  Row[64];
    UnicodeSPrint (Row, sizeof (Row), L"%u entries on FS%u", Shown, (UINT32)Index);
    TlAppend (Row);
  }
}

STATIC
VOID
TlExecute (
  VOID
  )
{
  CHAR16  Echo[TL_LINE_LEN + 16];
  CHAR16  Cmd[TL_LINE_LEN];
  CHAR16  Rest[TL_LINE_LEN];
  CHAR16  Row[256];
  UINTN   I;
  UINTN   O;

  UnicodeSPrint (Echo, sizeof (Echo), L"%s%s", TL_PROMPT, mInput);
  TlAppend (Echo);

  // split "word rest..."
  I  = 0;
  O  = 0;
  while ((mInput[I] != L'\0') && (mInput[I] != L' ')) {
    if (O < TL_LINE_LEN - 1) {
      Cmd[O++] = mInput[I];
    }

    I++;
  }

  Cmd[O] = L'\0';
  while ((mInput[I] == L' ') && (mInput[I] != L'\0')) {
    I++;
  }

  StrCpyS (Rest, TL_LINE_LEN, mInput + I);
  TlLower (Cmd);
  mInputLen = 0;
  mInput[0] = L'\0';

  if (Cmd[0] == L'\0') {
    return;
  }

  if (StrCmp (Cmd, L"help") == 0) {
    TlAppend (L"help                 this text");
    TlAppend (L"cls                  clear the screen");
    TlAppend (L"echo <text>          print the text");
    TlAppend (L"ver                  shell and API versions");
    TlAppend (L"time                 firmware clock + uptime");
    TlAppend (L"ls [fsN]             list a volume root (default fs0)");
    TlAppend (L"theme dark|light     switch the desktop theme");
    TlAppend (L"wallpaper <0-3>      change the wallpaper preset");
    TlAppend (L"launch <path>        start an .efi application");
    TlAppend (L"about                about this terminal");
    TlAppend (L"exit                 close the terminal");
    return;
  }

  if (StrCmp (Cmd, L"cls") == 0) {
    TlClear ();
    return;
  }

  if (StrCmp (Cmd, L"echo") == 0) {
    TlAppend (Rest);
    return;
  }

  if (StrCmp (Cmd, L"ver") == 0) {
    GOOD_EFI_UI_SYSTEM_INFO  Info;

    if (!EFI_ERROR (UiGetInfo (&Info))) {
      UnicodeSPrint (
        Row, sizeof (Row),
        L"GoodEfiShell %u.%02u, GUI ABI %u.%u",
        (UINT32)(Info.ShellVersion >> 16), (UINT32)(Info.ShellVersion & 0xFFFF),
        (UINT32)(Info.AbiVersion >> 16), (UINT32)(Info.AbiVersion & 0xFFFF)
        );
      TlAppend (Row);
    } else {
      TlAppend (L"cannot query the shell");
    }

    return;
  }

  if (StrCmp (Cmd, L"time") == 0) {
    EFI_TIME               Time;
    EFI_TIME_CAPABILITIES  Cap;
    GOOD_EFI_UI_SYSTEM_INFO   Info;

    if (!EFI_ERROR (gRT->GetTime (&Time, &Cap))) {
      UnicodeSPrint (Row, sizeof (Row), L"Firmware clock: %04u-%02u-%02u %02u:%02u:%02u",
                     Time.Year, Time.Month, Time.Day, Time.Hour, Time.Minute, Time.Second);
      TlAppend (Row);
    } else {
      TlAppend (L"No real-time clock available.");
    }

    if (!EFI_ERROR (UiGetInfo (&Info))) {
      UnicodeSPrint (Row, sizeof (Row), L"Shell uptime: %lu ms", Info.ShellUptimeMs);
      TlAppend (Row);
    }

    return;
  }

  if (StrCmp (Cmd, L"ls") == 0) {
    TlCmdLs (Rest);
    return;
  }

  if (StrCmp (Cmd, L"theme") == 0) {
    if (StrCmp (Rest, L"dark") == 0) {
      UiSetOption (GOOD_EFI_OPT_THEME, 0);
      TlAppend (L"theme: dark");
    } else if (StrCmp (Rest, L"light") == 0) {
      UiSetOption (GOOD_EFI_OPT_THEME, 1);
      TlAppend (L"theme: light");
    } else {
      TlAppend (L"use: theme dark|light");
    }

    return;
  }

  if (StrCmp (Cmd, L"wallpaper") == 0) {
    if ((Rest[0] >= L'0') && (Rest[0] <= L'3')) {
      UiSetOption (GOOD_EFI_OPT_WALLPAPER, (UINT32)(Rest[0] - L'0'));
      UnicodeSPrint (Row, sizeof (Row), L"wallpaper preset %c", Rest[0]);
      TlAppend (Row);
    } else {
      TlAppend (L"use: wallpaper <0-3>");
    }

    return;
  }

  if (StrCmp (Cmd, L"launch") == 0) {
    CHAR16  Path[256];

    if (Rest[0] == L'\0') {
      TlAppend (L"use: launch <file.efi | fsN:\\path>");
      return;
    }

    if ((Rest[0] != L'\\') && ((Rest[0] != L'f') && (Rest[0] != L'F'))) {
      UnicodeSPrint (Path, sizeof (Path), L"\\%s", Rest);
    } else {
      StrCpyS (Path, ARRAY_SIZE (Path), Rest);
    }

    if (EFI_ERROR (UiLaunch (NULL, Path))) {
      TlAppend (L"launch failed");
    }

    return;
  }

  if (StrCmp (Cmd, L"about") == 0) {
    TlAppend (L"This window has no WndProc - it is a polling GoodEfiUi window");
    TlAppend (L"that drains its event queue in a UiWait() loop and repaints");
    TlAppend (L"on the coalesced WM_PAINT the shell sends.");
    return;
  }

  if (StrCmp (Cmd, L"exit") == 0) {
    mQuit = TRUE;
    return;
  }

  UnicodeSPrint (Row, sizeof (Row), L"unknown command: %s (\"help\")", Cmd);
  TlAppend (Row);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

STATIC
VOID
TlDraw (
  IN GOOD_EFI_UI_WINDOW  W
  )
{
  UINT32   *Px;
  UINT32   Wd;
  UINT32   Ht;
  UINT32   Bg;
  UINT32   Fg;
  UINT32   RowH;
  UINT32   Rows;
  UINT32   I;
  CHAR16   Row[TL_LINE_LEN + 16];
  INT32    BaseIn;
  INT32    Base;
  UINT32   CaretX;
  GOOD_EFI_UI_SYSTEM_INFO  Info;

  if (EFI_ERROR (UiGetBuffer (W, &Px, &Wd, &Ht))) {
    return;
  }

  Bg   = UI_RGB (0x0C, 0x0C, 0x0C);
  Fg   = UI_RGB (0xCC, 0xCC, 0xCC);
  RowH = gFontMono.LineHeight + 2;
  Rows = (Ht - TL_STATUS_H - 8) / RowH;
  if (Rows != 0) {
    mVisRows = Rows;                      // key handler clamps against this
  }

  UiFillRect (Px, Wd, Ht, 0, 0, (INT32)Wd, (INT32)Ht, Bg);

  // input line sits just above the status bar
  BaseIn = (INT32)Ht - TL_STATUS_H - 10;
  UnicodeSPrint (Row, sizeof (Row), L"%s%s", TL_PROMPT, mInput);
  UiTextOut (Px, Wd, Ht, 8, BaseIn, Row, &gFontMono, Fg);

  CaretX = 8 + UiTextWidth (&gFontMono, Row) + 1;
  if (CaretX < Wd - 12) {
    UiFillRect (
      Px, Wd, Ht, (INT32)CaretX,
      BaseIn - (INT32)gFontMono.Ascent,
      8, (INT32)gFontMono.LineHeight,
      UI_RGB (0x4C, 0xC2, 0xFF)
      );
  }

  // stored lines, newest just above the input line
  Base = BaseIn - (INT32)RowH;
  for (I = 0; I < Rows; I++) {
    CONST CHAR16  *Line;
    UINTN         Skip;

    Skip = mScrollUp + I;
    if (Skip >= mLineCount) {
      break;
    }

    Line = TlLineFromEnd (Skip);
    if (Line == NULL) {
      break;
    }

    UiTextOut (Px, Wd, Ht, 8, Base, Line, &gFontMono, Fg);
    Base -= (INT32)RowH;
  }

  //
  // Scrollbar. The view is bottom-anchored: convert the offset-from-newest
  // into a distance from the top of the buffer.
  //
  if (mLineCount > Rows) {
    UINT32  MaxUp = (UINT32)(mLineCount - Rows);
    UINT32  Top   = (mScrollUp < MaxUp) ? (MaxUp - (UINT32)mScrollUp) : 0;

    UiScrollBar (
      Px, Wd, Ht,
      (INT32)Wd - 9,
      4,
      BaseIn - 14,
      Top, (UINT32)mLineCount, Rows
      );
  }

  // status bar (terminal keeps its dark palette, unified geometry)
  if (!EFI_ERROR (UiGetInfo (&Info))) {
    UnicodeSPrint (
      Row, sizeof (Row),
      L"%u lines   |   shell up %u:%02u",
      (UINT32)mLineCount,
      (UINT32)(Info.ShellUptimeMs / 60000ULL),
      (UINT32)((Info.ShellUptimeMs / 1000ULL) % 60ULL)
      );
  } else {
    UnicodeSPrint (Row, sizeof (Row), L"polling-mode UI");
  }

  UiStatusBarEx (
    Px, Wd, Ht,
    UI_RGB (0x16, 0x16, 0x16), UI_RGB (0x2E, 0x2E, 0x2E),
    UI_RGB (0x9A, 0x9A, 0x9A), UI_RGB (0x6A, 0x6A, 0x6A),
    Row, L"Enter run   Arrows/PgUp/PgDn scroll   Home/End jump   Esc clear"
    );
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

/// Furthest the view can scroll up: oldest page fully on screen.
STATIC
UINTN
TlMaxScroll (
  VOID
  )
{
  return (mLineCount > mVisRows) ? (mLineCount - mVisRows) : 0;
}

STATIC
VOID
TlKey (
  IN GOOD_EFI_UI_EVENT  *Ev
  )
{
  UINT32  C = Ev->Char;

  if ((C >= 0x20) && (C < 0x7F)) {
    if (mInputLen < TL_LINE_LEN - 2) {
      mInput[mInputLen++] = (CHAR16)C;
      mInput[mInputLen]   = L'\0';
    }
  } else if ((C == 0x0D) || (C == 0x0A)) {
    TlExecute ();
  } else if ((C == 0x08) && (mInputLen > 0)) {
    mInputLen--;
    mInput[mInputLen] = L'\0';
  } else if (C == 0x1B) {
    mInputLen = 0;
    mInput[0] = L'\0';
  } else {
    //
    // The shell hands over the EFI scan codes (Protocol/SimpleTextIn.h),
    // not raw PS/2 set-1 values: up is SCAN_UP, not 0x0148.
    //
    switch (Ev->Scan) {
      case SCAN_UP:
        if (mScrollUp < TlMaxScroll ()) {
          mScrollUp++;
        }

        break;

      case SCAN_DOWN:
        if (mScrollUp > 0) {
          mScrollUp--;
        }

        break;

      case SCAN_PAGE_UP:
        mScrollUp += 10;
        if (mScrollUp > TlMaxScroll ()) {
          mScrollUp = TlMaxScroll ();
        }

        break;

      case SCAN_PAGE_DOWN:
        if (mScrollUp > 10) {
          mScrollUp -= 10;
        } else {
          mScrollUp = 0;
        }

        break;

      case SCAN_HOME:                           // oldest page on screen
        mScrollUp = TlMaxScroll ();
        break;

      case SCAN_END:                            // newest lines at the bottom
        mScrollUp = 0;
        break;

      default:
        return;                                 // unhandled special key
    }
  }

  UiInvalidateAll (Ev->Window);
}

// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  GOOD_EFI_UI_WINDOW  W;
  GOOD_EFI_UI_EVENT   Ev;
  EFI_STATUS       Status;
  UINTN            I;

  if (EFI_ERROR (UiConnect ())) {
    gST->ConOut->OutputString (gST->ConOut, L"Terminal needs the GoodEfiShell desktop to be running.\r\n");
    return EFI_UNSUPPORTED;
  }

  Status = Ui ()->CreateWindow (
                   Ui (), L"Terminal", 620, 380,
                   GOOD_EFI_WS_RESIZABLE, NULL, NULL, &W
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (I = 0; mBanner[I][0] != L'\0'; I++) {
    TlAppend (mBanner[I]);
  }

  UiSetTimer (W, TL_TIMER_ID, 1000, TRUE);

  //
  // Polling event loop. WM_PAINT arrives coalesced whenever the shell needs
  // this window repainted; key/mouse events are read straight from the queue.
  //
  while (!mQuit) {
    Status = UiWait (&Ev, GOOD_EFI_UI_TIMEOUT_INFINITE);
    if (EFI_ERROR (Status)) {
      break;                                   // window gone / shell exiting
    }

    switch (Ev.Type) {
      case WM_PAINT:
      case WM_SIZE:
      case WM_THEME_CHANGED:
        TlDraw (W);
        break;

      case WM_KEY_DOWN:
        TlKey (&Ev);
        break;

      case WM_MOUSE_WHEEL:
        if (Ev.Wheel > 0) {
          mScrollUp += 3;
          if (mScrollUp > mLineCount) {
            mScrollUp = mLineCount;
          }
        } else if (Ev.Wheel < 0) {
          if (mScrollUp > 3) {
            mScrollUp -= 3;
          } else {
            mScrollUp = 0;
          }
        }

        UiInvalidateAll (W);
        break;

      case WM_TIMER:
        UiInvalidate (W, NULL);                // refresh the uptime status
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

  Ui ()->DestroyWindow (Ui (), W);
  return EFI_SUCCESS;
}
