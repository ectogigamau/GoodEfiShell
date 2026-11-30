@echo off
rem ============================================================================
rem  build.cmd - build GoodEfiShell and all demo applications, then copy every
rem  .efi plus startup.nsh into GoodEfiShell\dist so they can be dragged into
rem  the browser emulator (EmulatorHtml\dist\edk2-emu.html).
rem
rem  build.cmd -Embed does one more step: Tools\GenEmbedded.py turns every
rem  built app plus the UEFI shell (dist\efishell\Shell.efi) into a C byte
rem  manifest, GoodEfiShell is rebuilt around it, and the result is
rem  dist\GoodEfiShell-All.efi - a single EFI file that carries the shell, all
rem  GUI applications and the terminal's Shell.efi inside itself. Boot that
rem  one file (e.g. as \EFI\BOOT\BOOTX64.EFI) and nothing else is needed.
rem ============================================================================
setlocal

set WORKSPACE=%~dp0..
cd /d "%WORKSPACE%"

rem
rem options: -Embed builds the all-in-one file on top of the normal build;
rem everything else is forwarded to the edk2 build command unchanged.
rem (cmd's %* never reflects a shift, so the forwarded list is built by hand.)
rem
set EMBED=
set FORW=
:optloop
if "%~1"=="" goto optdone
if /i "%~1"=="-Embed" goto optembed
set FORW=%FORW% %1
goto optnext
:optembed
set EMBED=1
:optnext
shift
goto optloop
:optdone

call edksetup.bat >nul
if errorlevel 1 (
  echo [GoodEfiShell] edksetup.bat failed
  exit /b 1
)

call build -a X64 -t VS2019 -p GoodEfiShell\GoodEfiShellPkg.dsc %FORW%
if errorlevel 1 (
  echo [GoodEfiShell] build failed
  exit /b 1
)

set OUT=Build\GoodEfiShell\DEBUG_VS2019\X64
set DIST=%WORKSPACE%\GoodEfiShell\dist

if not exist "%DIST%" mkdir "%DIST%"

copy /y "%OUT%\GoodEfiShell.efi"     "%DIST%\" >nul
copy /y "%OUT%\Hello.efi"          "%DIST%\" >nul
copy /y "%OUT%\FileExplorer.efi"   "%DIST%\" >nul
copy /y "%OUT%\Screenshot.efi"     "%DIST%\" >nul
copy /y "%OUT%\MemView.efi"        "%DIST%\" >nul
copy /y "%OUT%\TextEditor.efi"     "%DIST%\" >nul
copy /y "%OUT%\DualCommander.efi"  "%DIST%\" >nul
copy /y "%OUT%\HwInfo.efi"         "%DIST%\" >nul
copy /y "%OUT%\EfiMenu.efi"        "%DIST%\" >nul
copy /y "%OUT%\EfiInfo.efi"        "%DIST%\" >nul
copy /y "%OUT%\EfiShell.efi"       "%DIST%\" >nul
copy /y "%OUT%\ImageViewer.efi"    "%DIST%\" >nul
copy /y "%OUT%\BiosSetup.efi"      "%DIST%\" >nul
copy /y "%OUT%\Settings.efi"       "%DIST%\" >nul
copy /y "%OUT%\Terminal.efi"       "%DIST%\" >nul
copy /y "%OUT%\SystemInfo.efi"     "%DIST%\" >nul
copy /y "%OUT%\DiskManagement.efi" "%DIST%\" >nul
copy /y "%WORKSPACE%\GoodEfiShell\startup.nsh" "%DIST%\" >nul

rem
rem EfiShell.efi hosts the real UEFI Shell. Shell.efi is not built by this
rem package - it comes from any build of ShellPkg\Application\Shell, so the
rem emulator builds are looked for here and staged into dist\efishell, which is
rem the folder EfiShell.efi loads it from. Without it EfiShell.efi still starts
rem and says that the shell file is missing.
rem
set SHELL_EFI=%WORKSPACE%\Build\EmulatorX64\DEBUG_VS2019\X64\Shell.efi
if not exist "%SHELL_EFI%" set SHELL_EFI=%WORKSPACE%\Build\OvmfX64\DEBUG_VS2019\X64\Shell.efi
if exist "%SHELL_EFI%" (
  if not exist "%DIST%\efishell" mkdir "%DIST%\efishell"
  copy /y "%SHELL_EFI%" "%DIST%\efishell\Shell.efi" >nul
) else (
  echo [GoodEfiShell] note: no Shell.efi found - EfiShell.efi needs one in dist\efishell
)

if not defined EMBED goto :report

rem ---------------------------------------------------------------------------
rem stage 2: the all-in-one file. The manifest rewrites
rem Application\GoodEfiShell\EmbeddedApps.c (generated, not to be committed) and
rem the package is rebuilt with -D EMBED_APPS=TRUE into Build\GoodEfiShell-All.
rem ---------------------------------------------------------------------------
echo.
echo [GoodEfiShell] -Embed: generating the built-in volume manifest
python GoodEfiShell\Tools\GenEmbedded.py --src "%OUT%" --shell "%SHELL_EFI%" --out "GoodEfiShell\Application\GoodEfiShell\EmbeddedApps.c"
if errorlevel 1 (
  echo [GoodEfiShell] GenEmbedded.py failed
  exit /b 1
)

call build -a X64 -t VS2019 -p GoodEfiShell\GoodEfiShellPkg.dsc -D EMBED_APPS=TRUE
if errorlevel 1 (
  echo [GoodEfiShell] embedded build failed
  exit /b 1
)

copy /y "Build\GoodEfiShell-All\DEBUG_VS2019\X64\GoodEfiShell.efi" "%DIST%\GoodEfiShell-All.efi" >nul
if errorlevel 1 (
  echo [GoodEfiShell] could not copy the all-in-one image
  exit /b 1
)
echo [GoodEfiShell] all-in-one: GoodEfiShell\dist\GoodEfiShell-All.efi

:report
echo.
echo [GoodEfiShell] OK - files are in GoodEfiShell\dist:
dir /b "%DIST%\*.efi" "%DIST%\startup.nsh" 2>nul
echo.
echo Open EmulatorHtml\dist\edk2-emu.html and drop these files onto it.
exit /b 0
