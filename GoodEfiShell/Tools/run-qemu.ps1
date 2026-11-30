<#
.SYNOPSIS
  Boot GoodEfiShell in QEMU (OVMF) from GoodEfiShell\dist.

.DESCRIPTION
  Builds a fresh FAT image (Tools\mkfat.py), copies the OVMF vars template,
  and starts qemu-system-x86_64 with pflash code/vars, a virtio disk and a
  virtio tablet (OVMF has no UsbMouseDxe; VirtioInputDxe turns the tablet
  into EFI_ABSOLUTE_POINTER_PROTOCOL, which GoodEfiShell drives). A QEMU
  monitor listens on -MonitorPort (default 5559) so the harness can take
  screenshots with Tools\qemu-shot.ps1.

.EXAMPLE
  GoodEfiShell\Tools\run-qemu.ps1              # headless, monitor on 5559
  GoodEfiShell\Tools\run-qemu.ps1 -Gui         # visible window, still monitorable
  GoodEfiShell\Tools\run-qemu.ps1 -NoBuild     # reuse the existing image
#>
param(
  [switch]$Gui,
  [switch]$NoBuild,
  [int]$Port = 5559,
  [string]$Qemu = 'C:\Program Files\qemu\qemu-system-x86_64.exe',
  [string]$CodeFd = '',
  [string]$VarsFd = ''
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$run  = Join-Path $PSScriptRoot '..\qemu-run'
New-Item -ItemType Directory -Force -Path $run | Out-Null

if (-not $CodeFd) { $CodeFd = Join-Path $root 'Build\OvmfX64\DEBUG_VS2019\FV\OVMF_CODE.fd' }
if (-not $VarsFd) {
  # never write to the pristine template: boot with a per-run copy
  $src  = Join-Path $root 'Build\OvmfX64\DEBUG_VS2019\FV\OVMF_VARS.fd'
  $VarsFd = Join-Path $run 'OVMF_VARS-test.fd'
  Copy-Item $src $VarsFd -Force
}

$img = Join-Path $run 'goodefi.img'
if (-not $NoBuild) {
  python (Join-Path $PSScriptRoot 'mkfat.py') $img
  if ($LASTEXITCODE -ne 0) { throw 'mkfat.py failed' }
}

foreach ($p in @($Qemu, $CodeFd, $VarsFd, $img)) {
  if (-not (Test-Path $p)) { throw "missing: $p" }
}

$serial = Join-Path (Resolve-Path $run).Path 'serial.log'
$qargs = @(
  '-machine', 'q35', '-m', '512', '-cpu', 'max'
  '-drive', "if=pflash,format=raw,readonly=on,file=$CodeFd"
  '-drive', "if=pflash,format=raw,file=$VarsFd"
  '-drive', "if=virtio,format=raw,file=$img"
  '-device', 'virtio-tablet-pci'
  '-monitor', "tcp:127.0.0.1:$Port,server,nowait"
  # QMP carries input-send-event (absolute tablet events); the plain monitor
  # does not implement it, and its mouse_move only feeds relative devices.
  '-qmp', "tcp:127.0.0.1:$($Port + 1),server,nowait"
  '-chardev', "file,id=ser0,path=$serial"
  '-serial', 'chardev:ser0'
  '-nic', 'none'
)
if ($Gui) { $qargs += @('-display', 'gtk') } else { $qargs += @('-display', 'none') }

Write-Host "[run-qemu] monitor: 127.0.0.1:$Port  serial: $serial"
& $Qemu @qargs
