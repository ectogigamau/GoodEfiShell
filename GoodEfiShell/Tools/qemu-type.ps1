<#
.SYNOPSIS
  Type text into a running QEMU guest through the monitor (sendkey).

.DESCRIPTION
  Each character becomes one sendkey command. US-layout mapping for the few
  symbols the debug flow needs (": \ . - space"). Use -Enter to send CR after.

.EXAMPLE
  GoodEfiShell\Tools\qemu-type.ps1 -Text "fs0:" -Enter
  GoodEfiShell\Tools\qemu-type.ps1 -Text "map -r" -Enter
#>
param(
  [string]$Text = '',
  [switch]$Enter,
  [int]$Port = 5559
)

$ErrorActionPreference = 'Stop'
$map = @{
  ' ' = 'spc'; ':' = 'shift-semicolon'; '.' = 'dot'; '-' = 'minus'
  '\' = 'backslash'; '/' = 'slash'; ',' = 'comma'; '=' = 'equal'
  '_' = 'shift-minus'; '<' = 'shift-comma'; '>' = 'shift-dot'
  '?' = 'shift-slash'; '(' = 'shift-9'; ')' = 'shift-0'
  '*' = 'shift-8'; '%' = 'shift-5'; '"' = 'shift-apostrophe'
}

$c = New-Object System.Net.Sockets.TcpClient('127.0.0.1', $Port)
$ns = $c.GetStream()
$w = New-Object System.IO.StreamWriter($ns)
$w.NewLine = "`n"; $w.AutoFlush = $true

function Drain {
  $buf = New-Object byte[] 65536
  try { $ns.Read($buf, 0, $buf.Length) | Out-Null } catch {}
}
Drain

foreach ($ch in $Text.ToCharArray()) {
  if ($ch -match '[a-z0-9]') { $key = "$ch" }
  elseif ($ch -match '[A-Z]') { $key = "shift-$($ch.ToLower())" }
  elseif ($map.ContainsKey("$ch")) { $key = $map["$ch"] }
  else { Write-Warning "no key for '$ch'"; continue }
  $w.WriteLine("sendkey $key")
  Start-Sleep -Milliseconds 60
  Drain
}
if ($Enter) { $w.WriteLine('sendkey ret'); Start-Sleep -Milliseconds 60 }
$w.Close(); $c.Close()
