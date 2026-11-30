@echo off
rem ============================================================================
rem  run-qemu.bat - double-click to boot GoodEfiShell in QEMU (OVMF).
rem
rem  With no arguments a visible QEMU window opens and the shell boots from a
rem  freshly built FAT image of GoodEfiShell\dist (GoodEfiShell.efi as BOOTX64.EFI
rem  plus every app and startup.nsh found there). Everything typed after
rem  run-qemu.bat is forwarded to Tools\run-qemu.ps1, e.g.:
rem
rem    run-qemu.bat                 visible window, image rebuilt from dist
rem    run-qemu.bat -NoBuild        reuse the existing image (faster restart)
rem    run-qemu.bat -Port 5561      monitor 5561, QMP 5562 (harness ports)
rem    run-qemu.bat -Qemu "D:\qemu\qemu-system-x86_64.exe"
rem
rem  The QEMU monitor/serial stay available even with the visible window, so
rem  Tools\qemu-shot.ps1 and Tools\qemu-input.ps1 can drive it as usual.
rem ============================================================================
setlocal

set "PS1=%~dp0run-qemu.ps1"
if not exist "%PS1%" (
  echo [run-qemu] missing %PS1%
  pause
  exit /b 1
)

where powershell >nul 2>nul
if errorlevel 1 (
  echo [run-qemu] powershell not found in PATH
  pause
  exit /b 1
)

rem no arguments means double-click: make the window visible
set "ARGS=%*"
if "%~1"=="" set "ARGS=-Gui"

powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %ARGS%
set RC=%ERRORLEVEL%

if not "%RC%"=="0" (
  echo.
  echo [run-qemu] QEMU run failed with code %RC% - see the messages above.
  pause
)
exit /b %RC%
