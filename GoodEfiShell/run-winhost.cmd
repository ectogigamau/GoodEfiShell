@echo off
rem ===========================================================================
rem  run-winhost.cmd - launch the LATEST GoodEfiShell build under the native
rem  WinHost emulator (EmulatorPkg, real Windows GUI window).
rem
rem  How WinHost finds its parts (EmulatorPkg/Win/Host):
rem    * firmware  - relative path "../FV/FV_RECOVERY.fd" from the CURRENT
rem      DIRECTORY (PcdEmuFirmwareVolume in EmulatorPkg.dsc);
rem    * disk fs0  - the current directory itself (files show up in the guest).
rem  Hence the run layout:
rem      GoodEfiShell\run\FV\FV_RECOVERY.fd   - firmware image
rem      GoodEfiShell\run\work\               - guest fs0 (apps + startup.nsh)
rem
rem  Usage:  run-winhost.cmd [-NoBuild] [extra WinHost.exe arguments]
rem  Every run rebuilds the package first (incremental, so it is fast when
rem  nothing changed) and re-stages fs0 - the emulator always gets the freshest
rem  .efi files. -NoBuild skips the package build for a quick relaunch.
rem  EmulatorPkg itself is built only when its binaries are missing, with
rem  -D NO_PLATFORM_BOOT_DELAYS so the shell starts without BDS/shell waits.
rem ===========================================================================
setlocal

set ROOT=%~dp0..
set BLD=%ROOT%\Build\EmulatorX64\DEBUG_VS2019
set DIST=%ROOT%\GoodEfiShell\dist
set RUN=%ROOT%\GoodEfiShell\run

set NOBUILD=
set FORW=
:optloop
if "%~1"=="" goto optdone
if /i "%~1"=="-NoBuild" goto optnobs
set FORW=%FORW% %1
goto optnext
:optnobs
set NOBUILD=1
:optnext
shift
goto optloop
:optdone

if not exist "%RUN%\FV"   mkdir "%RUN%\FV"
if not exist "%RUN%\work" mkdir "%RUN%\work"

rem ---- build the native emulator + firmware if absent ----
if exist "%BLD%\X64\WinHost.exe" if exist "%BLD%\FV\FV_RECOVERY.fd" goto :have_emupkg
echo [run] building EmulatorPkg ^(WinHost + FV, boot delays off^)...
call "%ROOT%\edksetup.bat" Rebuild >nul 2>&1
pushd "%ROOT%"
call build -a X64 -t VS2019 -b DEBUG -p EmulatorPkg\EmulatorPkg.dsc -D NO_PLATFORM_BOOT_DELAYS
popd
if not exist "%BLD%\X64\WinHost.exe" (
  echo [run] EmulatorPkg build failed - see output above
  exit /b 1
)
:have_emupkg

rem ---- keep the apps at the latest build ----
if defined NOBUILD goto :have_apps
echo [run] building GoodEfiShell ^(incremental^)...
call "%ROOT%\GoodEfiShell\build.cmd"
if not exist "%DIST%\GoodEfiShell.efi" (
  echo [run] GoodEfiShell build failed - see output above
  exit /b 1
)
:have_apps

rem ---- stage the run directory and start ----
copy /y "%BLD%\FV\FV_RECOVERY.fd" "%RUN%\FV\" >nul
copy /y "%BLD%\X64\WinHost.exe"   "%RUN%\work\" >nul
copy /y "%DIST%\*.efi"            "%RUN%\work\" >nul
copy /y "%DIST%\startup.nsh"      "%RUN%\work\" >nul
rem
rem The shell EfiShell.efi runs. It looks for Shell.efi in \efishell first and in
rem the volume root after that; the Start menu skips Shell.efi by name so it is
rem not offered as an app.
rem
if exist "%DIST%\efishell\Shell.efi" (
  if not exist "%RUN%\work\efishell" mkdir "%RUN%\work\efishell"
  copy /y "%DIST%\efishell\Shell.efi" "%RUN%\work\efishell\" >nul
)

echo [run] firmware: %RUN%\FV\FV_RECOVERY.fd
echo [run] fs0     : %RUN%\work  ^(startup.nsh auto-runs GoodEfiShell.efi^)
start "GoodEfiShell on WinHost" /D "%RUN%\work" "%RUN%\work\WinHost.exe" %FORW%
exit /b 0
