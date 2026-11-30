<#
.SYNOPSIS
  Grab a screenshot from a running QEMU (plain monitor over TCP).

.EXAMPLE
  GoodEfiShell\Tools\qemu-shot.ps1 -Out temp\q1.png
  GoodEfiShell\Tools\qemu-shot.ps1 -Port 5559 -Out temp\q1.png -Cmd "system_reset"
#>
param(
  [int]$Port = 5559,
  [string]$Out = '',
  [string]$Cmd = ''
)

$ErrorActionPreference = 'Stop'
$tmp = Join-Path $env:TEMP 'goodefiqemu-shot.ppm'
Remove-Item $tmp -ErrorAction SilentlyContinue

$c = New-Object System.Net.Sockets.TcpClient('127.0.0.1', $Port)
$ns = $c.GetStream()
$ns.ReadTimeout = 3000
$w = New-Object System.IO.StreamWriter($ns)
$w.NewLine = "`n"
$w.AutoFlush = $true

function ReadSome {
  $buf = New-Object byte[] 65536
  try {
    $n = $ns.Read($buf, 0, $buf.Length)
    if ($n -gt 0) { return [System.Text.Encoding]::ASCII.GetString($buf, 0, $n) }
  } catch {}
  return ''
}

ReadSome | Out-Null   # greeting

if ($Cmd) {
  $w.WriteLine($Cmd)
  Start-Sleep -Milliseconds 800
  ReadSome | Out-Null
}

if ($Out) {
  $ppm = $tmp -replace '\\', '/'
  $w.WriteLine("screendump $ppm")
  # wait for QEMU to write the file
  $deadline = (Get-Date).AddSeconds(5)
  while (-not (Test-Path $tmp) -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 100 }
  if (-not (Test-Path $tmp)) { throw "screendump produced no file" }
  Start-Sleep -Milliseconds 200
  $pngDir = Split-Path -Parent $Out
  if ($pngDir) { New-Item -ItemType Directory -Force -Path $pngDir | Out-Null }
  python (Join-Path $PSScriptRoot 'ppm2png.py') $tmp $Out
}

$w.Close(); $c.Close()
