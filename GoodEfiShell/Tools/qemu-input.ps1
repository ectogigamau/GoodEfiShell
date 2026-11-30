<#
.SYNOPSIS
  Inject mouse input into the running QEMU guest through QMP (virtio tablet).

.DESCRIPTION
  The GoodEfiShell QEMU setup exposes the pointer as an absolute device, so the
  plain monitor's mouse_move cannot drive it. This helper talks QMP on
  -Port+1 (run-qemu.ps1 opens it next to the monitor port) and sends
  input-send-event abs/btn records. Coordinates are guest screen pixels
  (1024x768) mapped into the 0..32767 device range.

  The QMP dialogue runs through a generated Python helper (dropped in the
  system temp dir): PowerShell 5.1 strips embedded quotes from multi-line
  "python -c" payloads, which corrupts the event records.

.EXAMPLE
  GoodEfiShell\Tools\qemu-input.ps1 -Move "512,748"         # move only
  GoodEfiShell\Tools\qemu-input.ps1 -Click "512,748"        # move + left click
  GoodEfiShell\Tools\qemu-input.ps1 -Click "512,748" -Button right
  GoodEfiShell\Tools\qemu-input.ps1 -Down                   # button down at current pos
  GoodEfiShell\Tools\qemu-input.ps1 -Up                     # button up
#>
param(
  [int]$Port = 5559,
  [string]$Move,
  [string]$Click,
  [ValidateSet('left','right')][string]$Button = 'left',
  [switch]$Down,
  [switch]$Up,
  [string]$Python = 'python'
)

$ErrorActionPreference = 'Stop'
$py = @'
import socket, json, sys, time

port, actions = int(sys.argv[1]), sys.argv[2]
s = socket.create_connection(('127.0.0.1', port), 5)
s.settimeout(2)

def rd():
    time.sleep(0.06)
    try:
        return s.recv(65536).decode('utf-8', 'replace')
    except socket.timeout:
        return ''

rd()
s.sendall(b'{"execute": "qmp_capabilities"}\n'); rd()

def ev(events):
    s.sendall(json.dumps({'execute': 'input-send-event',
                          'arguments': {'events': events}}).encode() + b'\n')
    r = rd()
    if '"error"' in r:
        print('QMP error:', r.strip()); sys.exit(1)

def abs_xy(x, y):
    dx = int(round(x * 32767 / 1023)); dy = int(round(y * 32767 / 767))
    dx = max(0, min(32767, dx)); dy = max(0, min(32767, dy))
    ev([{'type': 'abs', 'data': {'axis': 'x', 'value': dx}}])
    ev([{'type': 'abs', 'data': {'axis': 'y', 'value': dy}}])

def btn(name, down):
    ev([{'type': 'btn', 'data': {'button': name, 'down': down}}])

for a in actions.split(';'):
    if not a:
        continue
    op, _, arg = a.partition(':')
    if op == 'move':
        x, y = map(int, arg.split(','))
        abs_xy(x, y)
    elif op == 'click':
        xy, name = arg.rsplit(':', 1)
        x, y = xy.split(',')
        abs_xy(int(x), int(y))
        btn(name, True)
        # OVMF's virtio ABS driver keeps only the newest sample: a press and
        # its release sent back-to-back can merge into one "never pressed"
        # state between two polls. Hold the button like a real click would
        # (a busy repaint can swallow a shorter press).
        time.sleep(0.35)
        btn(name, False)
    elif op == 'down':
        btn(arg, True)
    elif op == 'up':
        btn(arg, False)
s.close()
'@

function Get-CsvPos([string]$Spec) {
  # Accept "x,y" or "x y": -File argument passing mangles bare 512,748 tokens.
  $nums = @($Spec -split '[,\s]+' | Where-Object { $_ } | ForEach-Object { [int]$_ })
  if ($nums.Count -ne 2) { throw "coordinate pair expected, got [$Spec]" }
  return ($nums -join ',')
}

$actions = @()
if ($Move)  { $actions += "move:$(Get-CsvPos $Move)" }
if ($Click) { $actions += "click:$(Get-CsvPos $Click):$Button" }
if ($Down)  { $actions += "down:$Button" }
if ($Up)    { $actions += "up:$Button" }
if (-not $actions) { throw 'nothing to do: pass -Move x,y or -Click x,y or -Down/-Up' }

$tmp = Join-Path $env:TEMP 'goodefiqemu-input.py'
[IO.File]::WriteAllText($tmp, $py.Replace("`r`n", "`n"))
& $Python $tmp ($Port + 1) ($actions -join ';')
if ($LASTEXITCODE -ne 0) { throw "qemu-input failed ($LASTEXITCODE)" }
