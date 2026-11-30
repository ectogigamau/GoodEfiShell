#ifndef _GES_EMBEDDED_FS_H_
#define _GES_EMBEDDED_FS_H_

// ---------------------------------------------------------------------------
// Read-only RAM volume that holds the applications built into GoodEfiShell
// itself (package built with -Embed / -D EMBED_APPS=TRUE).
//
// The payloads live in EmbeddedApps.c, a file generated at build time by
// Tools\GenEmbedded.py; without an embed build the manifest is empty and no
// volume is registered at all. With one, the shell sees an extra
// EFI_SIMPLE_FILE_SYSTEM_PROTOCOL handle whose root directory lists the
// embedded .efi files, so scanning, launching and EfiShell's hunt for
// Shell.efi all work on it unchanged. Writing anywhere fails with
// EFI_WRITE_PROTECTED.
// ---------------------------------------------------------------------------

#include <Uefi.h>

//
// One file on the embedded volume: name in the root directory (no leading
// backslash), the bytes, and how many there are.
//
typedef struct {
  CONST CHAR16  *Name;
  CONST VOID    *Data;
  UINT64        Size;
} SHELL_EMBED_FILE;

//
// Register the volume. EFI_SUCCESS once registered, EFI_UNSUPPORTED when the
// build carries no payloads, any other error from the protocol install.
// Safe to call more than once.
//
EFI_STATUS
ShellEmbeddedFsInit (
  VOID
  );

//
// Drop the volume again (shell is exiting; its memory goes with it).
//
VOID
ShellEmbeddedFsShutdown (
  VOID
  );

//
// Handle of the registered volume, NULL when there is none.
//
EFI_HANDLE
ShellEmbeddedVolume (
  VOID
  );

//
// Number of embedded files (0 unless this binary was built with -Embed).
//
UINTN
ShellEmbeddedCount (
  VOID
  );

#endif // _GES_EMBEDDED_FS_H_
