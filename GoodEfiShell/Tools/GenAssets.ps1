# Tools/GenAssets.ps1 - generates GoodEfi UI assets (icons, cursors, noise)
# into GoodEfiShell/Library/GoodEfiUiLib/GoodEfiAssets.c + Include/Generated/GoodEfiAssets.h
# Run from the edk2 root:  powershell -ExecutionPolicy Bypass -File GoodEfiShell\Tools\GenAssets.ps1
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$root   = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)  # .../edk2
$outC   = Join-Path $root 'GoodEfiShell\Library\GoodEfiUiLib\GoodEfiAssets.c'
$outH   = Join-Path $root 'GoodEfiShell\Include\Generated\GoodEfiAssets.h'

function New-Canvas([int]$w, [int]$h) {
  $bmp = New-Object System.Drawing.Bitmap($w, $h, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
  $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
  return @($bmp, $g)
}
function Round-Path([int]$x, [int]$y, [int]$w, [int]$h, [int]$r) {
  $p = New-Object System.Drawing.Drawing2D.GraphicsPath
  $d = 2 * $r
  $p.AddArc($x, $y, $d, $d, 180, 90)
  $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
  $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
  $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
  $p.CloseFigure()
  return $p
}
function C([string]$hex) {
  $r = [Convert]::ToInt32($hex.Substring(1,2),16); $gg=[Convert]::ToInt32($hex.Substring(3,2),16); $b=[Convert]::ToInt32($hex.Substring(5,2),16)
  return [System.Drawing.Color]::FromArgb(255,$r,$gg,$b)
}
function CA([string]$hex,[int]$a) {
  $c = C $hex; return [System.Drawing.Color]::FromArgb($a,$c.R,$c.G,$c.B)
}

# ---------------------------------------------------------------- icons ----
$icons = @{}   # name -> @{w;h;px=UINT32[]}

function Add-Icon([string]$name, $bmp) {
  $w = $bmp.Width; $h = $bmp.Height
  $px = New-Object 'System.Collections.Generic.List[string]'
  for ($y = 0; $y -lt $h; $y++) {
    $row = @()
    for ($x = 0; $x -lt $w; $x++) {
      $c = $bmp.GetPixel($x, $y)
      # store straight alpha 0xAARRGGBB
      # NB: PS -shl truncates to the operand type ([byte] here), so cast to [int] first
      $v = (([int]$c.A) -shl 24) -bor (([int]$c.R) -shl 16) -bor (([int]$c.G) -shl 8) -bor [int]$c.B
      $row += ('0x{0:x8}u' -f ($v -band 0xFFFFFFFF))
    }
    $px += ('  ' + ($row -join ',') + ',')
  }
  $script:icons[$name] = @{ w = $w; h = $h; body = ($px -join "`n") }
}

function Icon-Folder([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $tabP = Round-Path (6*$s/48) (10*$s/48) (18*$s/48) (12*$s/48) (3*$s/48)
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#D99E2B')), $tabP)
  $bodyP = Round-Path (5*$s/48) (15*$s/48) (38*$s/48) (26*$s/48) (4*$s/48)
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#F2BE4E')), $bodyP)
  $br = New-Object System.Drawing.Drawing2D.LinearGradientBrush `
        ([System.Drawing.Rectangle]::FromLTRB(5*$s/48, 18*$s/48, 0, 24*$s/48), (C '#FFDA7E'), (C '#F6C55C'), 0)
  $frontP = Round-Path (5*$s/48) (18*$s/48) (38*$s/48) (23*$s/48) (4*$s/48)
  $g.FillPath($br, $frontP)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#B98528'), 1.4)), $frontP)
  Add-Icon $name $bmp
}
function Icon-Drive([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 7 13 34 23 4
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#CBD2DB')), $p)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#93A0B0'), 1.4)), $p)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#6E7A8A')), 12, 19, 24, 4)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#35C8F5')), 33, 28, 5, 5)
  Add-Icon $name $bmp
}
function Icon-File([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $page = @( (New-Object System.Drawing.PointF(13,7)), (New-Object System.Drawing.PointF(29,7)),
             (New-Object System.Drawing.PointF(37,15)), (New-Object System.Drawing.PointF(37,41)),
             (New-Object System.Drawing.PointF(13,41)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#F3F6FA')), $page)
  $g.DrawPolygon((New-Object System.Drawing.Pen((C '#AAB4C2'), 1.4)), $page)
  $fold = @( (New-Object System.Drawing.PointF(29,7)), (New-Object System.Drawing.PointF(37,15)),
             (New-Object System.Drawing.PointF(29,15)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#D7DEE8')), $fold)
  $pen = New-Object System.Drawing.Pen((C '#9FB0C2'), 1.8)
  $g.DrawLine($pen, 17, 22, 33, 22); $g.DrawLine($pen, 17, 27, 33, 27); $g.DrawLine($pen, 17, 32, 27, 32)
  Add-Icon $name $bmp
}
function Icon-Exe([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 8 10 32 28 4
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#F2F4F7')), $p)
  $clip = $p
  $g.SetClip($clip)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4CC2FF')), 8, 10, 32, 9)
  $g.ResetClip()
  $g.DrawPath((New-Object System.Drawing.Pen((C '#8E9AAB'), 1.4)), $p)
  $wb = New-Object System.Drawing.SolidBrush (C '#FFFFFF')
  $g.FillEllipse($wb, 12, 13, 3.5, 3.5); $g.FillEllipse($wb, 17, 13, 3.5, 3.5)
  $ab = New-Object System.Drawing.SolidBrush (C '#3B82F6')
  $gp = New-Object System.Drawing.Drawing2D.GraphicsPath
  $gp.AddPolygon(@( (New-Object System.Drawing.PointF(19,23)), (New-Object System.Drawing.PointF(31,29)), (New-Object System.Drawing.PointF(19,35)) ))
  $g.FillPath($ab, $gp)
  Add-Icon $name $bmp
}
function Icon-Gear([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $path = New-Object System.Drawing.Drawing2D.GraphicsPath
  $cx = $s/2; $cy = $s/2
  for ($i = 0; $i -lt 8; $i++) {
    $state = $g.Save()
    $g.TranslateTransform([single]$cx, [single]$cy)
    $g.RotateTransform($i * 45.0)
    $rect = New-Object System.Drawing.RectangleF(-3.2, -19, 6.4, 8)
    $path.AddRectangle($rect)
    [void]$g.Restore($state)
  }
  $path.AddEllipse([single]($cx-12.5), [single]($cy-12.5), 25, 25)
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#5D6B7B')), $path)
  $g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
  $g.FillEllipse((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::Transparent)), [single]($cx-5.5), [single]($cy-5.5), 11, 11)
  Add-Icon $name $bmp
}
function Icon-Term([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 6 8 36 32 6
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#17212E')), $p)
  $pen = New-Object System.Drawing.Pen((C '#E8F0F8'), 3)
  $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
  $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $g.DrawLines($pen, @( (New-Object System.Drawing.PointF(13,18)), (New-Object System.Drawing.PointF(19,24)), (New-Object System.Drawing.PointF(13,30)) ))
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#E8F0F8')), 23, 28, 11, 3)
  Add-Icon $name $bmp
}
function Icon-Info([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#4CC2FF')), 8, 8, 32, 32)
  $wb = New-Object System.Drawing.SolidBrush (C '#FFFFFF')
  $g.FillEllipse($wb, 21.5, 13, 5, 5)
  $g.FillRectangle($wb, 22, 20, 4, 15)
  Add-Icon $name $bmp
}
function Icon-Hello([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 6 6 36 36 8
  $br = New-Object System.Drawing.Drawing2D.LinearGradientBrush `
        ([System.Drawing.Rectangle]::FromLTRB(6,6,0,42), (C '#53CCFF'), (C '#2B7FE3'), 90)
  $g.FillPath($br, $p)
  $wb = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(235,255,255,255))
  $g.FillRectangle($wb, 12, 12, 11, 11); $g.FillRectangle($wb, 25, 12, 11, 11)
  $g.FillRectangle($wb, 12, 25, 11, 11); $g.FillRectangle($wb, 25, 25, 11, 11)
  Add-Icon $name $bmp
}
function Icon-Start([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $wb = New-Object System.Drawing.SolidBrush (C '#E9EDF2')
  $g.FillRectangle($wb, 13, 13, 10, 10); $g.FillRectangle($wb, 25, 13, 10, 10)
  $g.FillRectangle($wb, 13, 25, 10, 10); $g.FillRectangle($wb, 25, 25, 10, 10)
  Add-Icon $name $bmp
}
function Icon-Power([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $pen = New-Object System.Drawing.Pen((C '#E5E9F0'), 4)
  $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $g.DrawArc($pen, 12, 13, 24, 24, 240, 300)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#E5E9F0')), 22, 9, 4, 13)
  Add-Icon $name $bmp
}
function Icon-Search([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $pen = New-Object System.Drawing.Pen((C '#DDE3EA'), 4)
  $g.DrawEllipse($pen, 10, 10, 21, 21)
  $pen.EndCap = 'Round'
  $g.DrawLine($pen, 29, 29, 37, 37)
  Add-Icon $name $bmp
}
function Icon-Refresh([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $pen = New-Object System.Drawing.Pen((C '#DDE3EA'), 3.5)
  $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $g.DrawArc($pen, 12, 12, 24, 24, 60, 260)
  $ah = @( (New-Object System.Drawing.PointF(31.5,9.5)), (New-Object System.Drawing.PointF(37.5,13.5)), (New-Object System.Drawing.PointF(30.5,16.5)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#DDE3EA')), $ah)
  Add-Icon $name $bmp
}
function Icon-Up([string]$name, [int]$s = 48) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $pen = New-Object System.Drawing.Pen((C '#DDE3EA'), 4)
  $pen.LineJoin = 'Round'; $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $g.DrawLines($pen, @( (New-Object System.Drawing.PointF(14,28)), (New-Object System.Drawing.PointF(24,17)), (New-Object System.Drawing.PointF(34,28)) ))
  Add-Icon $name $bmp
}
function Icon-Bios([string]$name, [int]$s = 48) {
  # CPU chip: gold pins on four sides, dark body, blue die
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $gb = New-Object System.Drawing.SolidBrush (C '#E8B84B')
  foreach ($t in @(17.5, 22.75, 28)) {
    $g.FillRectangle($gb, 8,    $t, 5.5, 2.5)          # left
    $g.FillRectangle($gb, 34.5, $t, 5.5, 2.5)          # right
    $g.FillRectangle($gb, $t,  8,    2.5, 5.5)         # top
    $g.FillRectangle($gb, $t,  34.5, 2.5, 5.5)         # bottom
  }
  $p = Round-Path 13 13 22 22 3
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#2A3542')), $p)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#55637A'), 1.4)), $p)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4CC2FF')), 20, 20, 8, 8)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#8899B0')), 15.5, 15.5, 3.5, 3.5)
  Add-Icon $name $bmp
}
function Icon-Hw([string]$name, [int]$s = 48) {
  # hardware monitor: dark panel with a green pulse line
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 6 11 36 26 4
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#17212E')), $p)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#3C4A5C'), 1.4)), $p)
  $pen = New-Object System.Drawing.Pen((C '#35D07F'), 2.4)
  $pen.LineJoin = 'Round'; $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $g.DrawLines($pen, @( (New-Object System.Drawing.PointF(11,24)), (New-Object System.Drawing.PointF(17,24)),
                        (New-Object System.Drawing.PointF(20.5,17)), (New-Object System.Drawing.PointF(24.5,31)),
                        (New-Object System.Drawing.PointF(28,24)), (New-Object System.Drawing.PointF(37,24)) ))
  Add-Icon $name $bmp
}
function Icon-Board([string]$name, [int]$s = 48) {
  # system overview: monitor with colored bar chart
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4B5563')), 21, 34, 6, 5)
  $base = Round-Path 14 38 20 4 2
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#374151')), $base)
  $frame = Round-Path 7 9 34 26 3
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#4B5563')), $frame)
  $scr = Round-Path 10 12 28 20 2
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#0F1B2A')), $scr)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4CC2FF')), 13, 24, 4, 6)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#35D07F')), 19, 20, 4, 10)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#E8B84B')), 25, 16, 4, 14)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#F26D6D')), 31, 22, 4, 8)
  Add-Icon $name $bmp
}
function Icon-Panels([string]$name, [int]$s = 48) {
  # dual file panels side by side with accent title strips
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $l = Round-Path 6 10 17 28 3
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#33415A')), $l)
  $g.SetClip($l)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4CC2FF')), 6, 10, 17, 5)
  $g.ResetClip()
  $g.DrawPath((New-Object System.Drawing.Pen((C '#43536B'), 1.3)), $l)
  $rt = Round-Path 25 10 17 28 3
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#4A5B75')), $rt)
  $g.SetClip($rt)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#E8B84B')), 25, 10, 17, 5)
  $g.ResetClip()
  $g.DrawPath((New-Object System.Drawing.Pen((C '#43536B'), 1.3)), $rt)
  $rb = New-Object System.Drawing.SolidBrush (C '#93A6C2')
  foreach ($y in @(21, 26, 31)) {
    $g.FillRectangle($rb, 9,  $y, 11, 2)
    $g.FillRectangle($rb, 28, $y, 11, 2)
  }
  Add-Icon $name $bmp
}
function Icon-ListMenu([string]$name, [int]$s = 48) {
  # boot menu card: bulleted list rows
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $card = Round-Path 9 7 30 34 4
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#F3F6FA')), $card)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#AAB4C2'), 1.4)), $card)
  $bb = New-Object System.Drawing.SolidBrush (C '#4CC2FF')
  $lb = New-Object System.Drawing.SolidBrush (C '#9FB0C2')
  foreach ($y in @(12.5, 21.5, 30.5)) {
    $g.FillEllipse($bb, 13, $y, 5, 5)
  }
  $g.FillRectangle($lb, 21, 13.5, 13, 3)
  $g.FillRectangle($lb, 21, 22.5, 13, 3)
  $g.FillRectangle($lb, 21, 31.5, 9, 3)
  Add-Icon $name $bmp
}
function Icon-EfiShell([string]$name, [int]$s = 48) {
  # console window: blue title strip + green prompt
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 7 8 34 32 4
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#101826')), $p)
  $g.SetClip($p)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#2B7FE3')), 7, 8, 34, 8)
  $g.ResetClip()
  $g.DrawPath((New-Object System.Drawing.Pen((C '#3C4A5C'), 1.4)), $p)
  $db = New-Object System.Drawing.SolidBrush (C '#8FB8E8')
  $g.FillEllipse($db, 11, 10.5, 3, 3); $g.FillEllipse($db, 16, 10.5, 3, 3); $g.FillEllipse($db, 21, 10.5, 3, 3)
  $pen = New-Object System.Drawing.Pen((C '#6EE7A0'), 2.6)
  $pen.LineJoin = 'Round'; $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $g.DrawLines($pen, @( (New-Object System.Drawing.PointF(13,22)), (New-Object System.Drawing.PointF(17.5,25.5)), (New-Object System.Drawing.PointF(13,29)) ))
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#6EE7A0')), 21, 28, 10, 2.6)
  Add-Icon $name $bmp
}
function Icon-Photo([string]$name, [int]$s = 48) {
  # photo frame: sun over mountains
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $frame = Round-Path 7 9 34 30 4
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#F3F6FA')), $frame)
  $inner = New-Object System.Drawing.Drawing2D.GraphicsPath
  $inner.AddRectangle((New-Object System.Drawing.RectangleF(10,12,28,24)))
  $g.SetClip($inner)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#BFE3FF')), 10, 12, 28, 24)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#F2BE4E')), 13.5, 15, 7, 7)
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#3E7CB1')), @( (New-Object System.Drawing.PointF(10,36)), (New-Object System.Drawing.PointF(20,21)), (New-Object System.Drawing.PointF(29,36)) ))
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#2B6DE0')), @( (New-Object System.Drawing.PointF(22,36)), (New-Object System.Drawing.PointF(31,24)), (New-Object System.Drawing.PointF(38,36)) ))
  $g.ResetClip()
  $g.DrawRectangle((New-Object System.Drawing.Pen((C '#AAB4C2'), 1.2)), 10, 12, 28, 24)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#AAB4C2'), 1.4)), $frame)
  Add-Icon $name $bmp
}
function Icon-Ram([string]$name, [int]$s = 48) {
  # memory module: green PCB, dark chips, gold edge connector with notch
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $p = Round-Path 5 13 38 20 3
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#2E7D5B')), $p)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#1F5A41'), 1.4)), $p)
  $cb = New-Object System.Drawing.SolidBrush (C '#10201A')
  foreach ($x in @(9, 16, 23, 30, 37)) { $g.FillRectangle($cb, $x - 2, 17, 4, 9) }
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#C9A227')), 8, 28, 32, 3)
  $g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
  $g.FillRectangle((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::Transparent)), 22, 27, 2.5, 5)
  $g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceOver
  Add-Icon $name $bmp
}
function Icon-Camera([string]$name, [int]$s = 48) {
  # screenshot camera: body, lens, flash
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $bump = Round-Path 17 10 13 8 2
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#44566C')), $bump)
  $body = Round-Path 6 14 36 24 5
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#44566C')), $body)
  $g.DrawPath((New-Object System.Drawing.Pen((C '#22303F'), 1.4)), $body)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#DDE3EA')), 15, 17, 18, 18)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#1A2634')), 19, 21, 10, 10)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#FFFFFF')), 21, 23, 3, 3)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#F2BE4E')), 34, 18, 4, 4)
  Add-Icon $name $bmp
}
function Icon-Edit([string]$name, [int]$s = 48) {
  # text document with a pencil across the corner
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $page = @( (New-Object System.Drawing.PointF(11,7)), (New-Object System.Drawing.PointF(27,7)),
             (New-Object System.Drawing.PointF(35,15)), (New-Object System.Drawing.PointF(35,41)),
             (New-Object System.Drawing.PointF(11,41)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#F3F6FA')), $page)
  $g.DrawPolygon((New-Object System.Drawing.Pen((C '#AAB4C2'), 1.4)), $page)
  $fold = @( (New-Object System.Drawing.PointF(27,7)), (New-Object System.Drawing.PointF(35,15)),
             (New-Object System.Drawing.PointF(27,15)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#D7DEE8')), $fold)
  $pen = New-Object System.Drawing.Pen((C '#9FB0C2'), 1.8)
  $g.DrawLine($pen, 15, 22, 31, 22); $g.DrawLine($pen, 15, 27, 31, 27); $g.DrawLine($pen, 15, 32, 24, 32)
  # pencil along the 45 deg diagonal into the bottom-right corner
  $state = $g.Save()
  $g.TranslateTransform(31, 30); $g.RotateTransform(45)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#E8B84B')), -2.5, -8, 5, 13)
  $g.DrawRectangle((New-Object System.Drawing.Pen((C '#8A6E2A'), 1.2)), -2.5, -8, 5, 13)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#F26D6D')), -2.5, -10.5, 5, 2.5)
  $tip = @( (New-Object System.Drawing.PointF(-2.5,5)), (New-Object System.Drawing.PointF(2.5,5)), (New-Object System.Drawing.PointF(0,9.5)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#3A2E12')), $tip)
  [void]$g.Restore($state)
  Add-Icon $name $bmp
}
function Icon-Pc([string]$name, [int]$s = 96) {
  $r = New-Canvas $s $s; $bmp = $r[0]; $g = $r[1]
  $frame = Round-Path 12 16 72 48 5
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#4B5563')), $frame)
  $scrBr = New-Object System.Drawing.Drawing2D.LinearGradientBrush `
        ([System.Drawing.Rectangle]::FromLTRB(16,20,0,48), (C '#4CC2FF'), (C '#2B6DE0'), 90)
  $scr = Round-Path 16 20 64 40 3
  $g.FillPath($scrBr, $scr)
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4B5563')), 42, 64, 12, 9)
  $base = Round-Path 28 73 40 7 3
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#374151')), $base)
  Add-Icon $name $bmp
}

Icon-Folder 'Folder'; Icon-Drive 'Drive'; Icon-File 'File'; Icon-Exe 'Exe'
Icon-Gear 'Gear'; Icon-Term 'Term'; Icon-Info 'Info'; Icon-Hello 'Hello'
Icon-Start 'Start'; Icon-Power 'Power'; Icon-Search 'Search'; Icon-Refresh 'Refresh'
Icon-Up 'Up'; Icon-Pc 'Pc'
Icon-Bios 'Bios'; Icon-Hw 'Hw'; Icon-Board 'Board'; Icon-Panels 'Panels'
Icon-ListMenu 'ListMenu'; Icon-EfiShell 'EfiShell'; Icon-Photo 'Photo'
Icon-Ram 'Ram'; Icon-Camera 'Camera'; Icon-Edit 'Edit'

# -------------------------------------------------------------- cursors ----
# Drawn white on black outline; extracted into two 2-bit alpha masks.
$cursors = @{}  # name -> @{w;h;hx;hy;white;black}

function Add-Cursor([string]$name, [int]$hw, [int]$hh, $bmp) {
  $w = $bmp.Width; $h = $bmp.Height
  $wm = New-Object 'System.Collections.Generic.List[byte]'
  $bm = New-Object 'System.Collections.Generic.List[byte]'
  for ($i = 0; $i -lt $w*$h; $i++) { $wm.Add(0); $bm.Add(0) }
  $q = { param($a) if ($a -gt 192) { return 3 } elseif ($a -gt 96) { return 2 } elseif ($a -gt 24) { return 1 } else { return 0 } }
  for ($y = 0; $y -lt $h; $y++) {
    for ($x = 0; $x -lt $w; $x++) {
      $c = $bmp.GetPixel($x, $y)
      if ($c.A -le 8) { continue }
      $lum = ([int]$c.R + [int]$c.G + [int]$c.B) / 3
      $idx = $y*$w + $x
      if ($lum -gt 128) { $wm[$idx] = & $q $c.A } else { $bm[$idx] = & $q $c.A }
    }
  }
  # pack 2bpp, rows padded to bytes
  $rowBytes = [int][Math]::Ceiling($w / 4.0)
  function Pack($list) {
    $out = @()
    for ($y = 0; $y -lt $h; $y++) {
      for ($b = 0; $b -lt $rowBytes; $b++) {
        $byte = 0
        for ($k = 0; $k -lt 4; $k++) {
          $x = $b*4 + $k
          if ($x -lt $w) { $byte = $byte -bor (($list[$y*$w + $x] -band 3) -shl (6 - 2*$k)) }
        }
        $out += ('0x{0:x2}' -f $byte)
      }
    }
    return $out
  }
  $script:cursors[$name] = @{ w=$w; h=$h; hx=$hw; hy=$hh; white=(Pack $wm); black=(Pack $bm) }
}

function Cursor-Arrow() {
  $r = New-Canvas 22 24; $bmp = $r[0]; $g = $r[1]
  $pts = @( (New-Object System.Drawing.PointF(3,2)), (New-Object System.Drawing.PointF(3,19)),
            (New-Object System.Drawing.PointF(7,15)), (New-Object System.Drawing.PointF(9.5,20.5)),
            (New-Object System.Drawing.PointF(12,19.5)), (New-Object System.Drawing.PointF(9.5,14.5)),
            (New-Object System.Drawing.PointF(15,14.5)) )
  $g.FillPolygon((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::White)), $pts)
  $pen = New-Object System.Drawing.Pen([System.Drawing.Color]::Black, 2)
  $pen.LineJoin = 'Miter'
  $g.DrawPolygon($pen, $pts)
  Add-Cursor 'Arrow' 3 2 $bmp
}
function Cursor-Hand() {
  $r = New-Canvas 26 26; $bmp = $r[0]; $g = $r[1]
  $wb = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::White)
  $pen = New-Object System.Drawing.Pen([System.Drawing.Color]::Black, 2)
  $paths = @()
  $p1 = Round-Path 9 3 5 11 2;  $paths += $p1          # index finger
  $p2 = Round-Path 14 6 4 9 2;  $paths += $p2
  $p3 = Round-Path 18 8 4 8 2;  $paths += $p3
  $p4 = Round-Path 8 11 13 11 5; $paths += $p4          # palm
  $p5 = Round-Path 4 12 6 6 3;  $paths += $p5           # thumb
  foreach ($p in $paths) { $g.FillPath($wb, $p) }
  foreach ($p in $paths) { $g.DrawPath($pen, $p) }
  # clear inner outline overlap: refill interiors, then re-stroke palm + thumb
  foreach ($p in $paths) { $g.FillPath($wb, $p) }
  $g.DrawPath($pen, $paths[3])
  $g.DrawPath($pen, $paths[4])
  Add-Cursor 'Hand' 9 3 $bmp
}
function Cursor-IBeam() {
  $r = New-Canvas 22 24; $bmp = $r[0]; $g = $r[1]
  $blk = New-Object System.Drawing.Pen([System.Drawing.Color]::Black, 6)
  $blk.StartCap='Flat'; $blk.EndCap='Flat'
  $wh  = New-Object System.Drawing.Pen([System.Drawing.Color]::White, 3)
  foreach ($pen in @($blk,$wh)) {
    $g.DrawLine($pen, 7, 5, 15, 5); $g.DrawLine($pen, 11, 5, 11, 19)
    $g.DrawLine($pen, 7, 19, 15, 19)
  }
  Add-Cursor 'IBeam' 11 12 $bmp
}
function Cursor-Size([string]$name, [double]$angle) {
  $r = New-Canvas 26 26; $bmp = $r[0]; $g = $r[1]
  $state = $g.Save()
  $g.TranslateTransform(13, 13); $g.RotateTransform($angle)
  $wb = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::White)
  $pen = New-Object System.Drawing.Pen([System.Drawing.Color]::Black, 2)
  $l = @( (New-Object System.Drawing.PointF(-10,0)), (New-Object System.Drawing.PointF(-4,-5)), (New-Object System.Drawing.PointF(-4,5)) )
  $rt = @( (New-Object System.Drawing.PointF(10,0)), (New-Object System.Drawing.PointF(4,-5)), (New-Object System.Drawing.PointF(4,5)) )
  $bar = New-Object System.Drawing.RectangleF(-5, -1.5, 10, 3)
  foreach ($shp in @($l,$rt)) { $g.FillPolygon($wb,$shp); $g.DrawPolygon($pen,$shp) }
  $g.FillRectangle($wb, $bar); $g.DrawRectangle($pen, $bar.X, $bar.Y, $bar.Width, $bar.Height)
  [void]$g.Restore($state)
  Add-Cursor $name 13 13 $bmp
}
function Cursor-Wait() {
  $r = New-Canvas 26 30; $bmp = $r[0]; $g = $r[1]
  $wb = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::White)
  $pen = New-Object System.Drawing.Pen([System.Drawing.Color]::Black, 2)
  $t = @( (New-Object System.Drawing.PointF(6,4)), (New-Object System.Drawing.PointF(20,4)), (New-Object System.Drawing.PointF(13,14)) )
  $b = @( (New-Object System.Drawing.PointF(13,16)), (New-Object System.Drawing.PointF(20,26)), (New-Object System.Drawing.PointF(6,26)) )
  $g.FillPolygon($wb,$t); $g.FillPolygon($wb,$b)
  $g.DrawPolygon($pen,$t); $g.DrawPolygon($pen,$b)
  $g.FillRectangle($wb, 4, 2, 18, 3); $g.DrawRectangle($pen, 4, 2, 18, 3)
  $g.FillRectangle($wb, 4, 25, 18, 3); $g.DrawRectangle($pen, 4, 25, 18, 3)
  Add-Cursor 'Wait' 13 15 $bmp
}

Cursor-Arrow
Cursor-Hand
Cursor-IBeam
Cursor-Size 'SizeWE'   0
Cursor-Size 'SizeNS'   90
Cursor-Size 'SizeNWSE' 45
Cursor-Size 'SizeNESW' 135
Cursor-Wait

# --------------------------------------------------------------- noise -----
$noiseW = 128; $noiseH = 128
$s = 12345
$nvals = @()
for ($i = 0; $i -lt $noiseW*$noiseH; $i++) {
  $s = ($s * 1103515245 + 12345) -band 0x7FFFFFFF
  $nvals += ('0x{0:x2}' -f (($s -shr 16) -band 0xFF))
}

# --------------------------------------------------------------- emit ------
$sbC = New-Object System.Text.StringBuilder
$sbH = New-Object System.Text.StringBuilder
[void]$sbC.AppendLine('/** AUTO-GENERATED by GoodEfiShell/Tools/GenAssets.ps1 - DO NOT EDIT. */')
[void]$sbC.AppendLine('#include <Generated/GoodEfiAssets.h>')
[void]$sbC.AppendLine('')

foreach ($name in $icons.Keys | Sort-Object) {
  $i = $icons[$name]
  [void]$sbC.AppendLine("STATIC CONST UINT32  mIcon${name}Px[] = {")
  [void]$sbC.AppendLine($i.body)
  [void]$sbC.AppendLine('};')
  [void]$sbC.AppendLine("CONST UI_SPRITE  gIcon${name} = { $($i.w), $($i.h), mIcon${name}Px };")
  [void]$sbC.AppendLine('')
}
foreach ($name in $cursors.Keys | Sort-Object) {
  $c = $cursors[$name]
  [void]$sbC.AppendLine("STATIC CONST UINT8  mCursor${name}W[] = { $($c.white -join ',') };")
  [void]$sbC.AppendLine("STATIC CONST UINT8  mCursor${name}B[] = { $($c.black -join ',') };")
  [void]$sbC.AppendLine("CONST UI_CURSOR  gCursor${name} = { $($c.w), $($c.h), $($c.hx), $($c.hy), mCursor${name}W, mCursor${name}B };")
  [void]$sbC.AppendLine('')
}
[void]$sbC.AppendLine("CONST UINT8  gNoiseTexture[$($noiseW)*$($noiseH)] = {")
[void]$sbC.AppendLine('  ' + ($nvals -join ','))
[void]$sbC.AppendLine('};')

[void]$sbH.AppendLine('/** AUTO-GENERATED by GoodEfiShell/Tools/GenAssets.ps1 - DO NOT EDIT.')
[void]$sbH.AppendLine(' * Flat GoodEfi-style icons (32bpp straight alpha 0xAARRGGBB),')
[void]$sbH.AppendLine(' * 2-bit-alpha cursors (white fill mask + black outline mask) and')
[void]$sbH.AppendLine(' * a 128x128 noise texture for acrylic effects.')
[void]$sbH.AppendLine(' */')
[void]$sbH.AppendLine('#ifndef __GOOD_EFI_ASSETS_H__')
[void]$sbH.AppendLine('#define __GOOD_EFI_ASSETS_H__')
[void]$sbH.AppendLine('#include <Uefi.h>')
[void]$sbH.AppendLine('typedef struct { UINT32 W, H; CONST UINT32 *Px; } UI_SPRITE;')
[void]$sbH.AppendLine('typedef struct { UINT32 W, H, HotX, HotY; CONST UINT8 *White, *Black; } UI_CURSOR;')
foreach ($name in $icons.Keys | Sort-Object)  { [void]$sbH.AppendLine("extern CONST UI_SPRITE  gIcon${name};   // $($icons[$name].w)x$($icons[$name].h)") }
foreach ($name in $cursors.Keys | Sort-Object) { [void]$sbH.AppendLine("extern CONST UI_CURSOR  gCursor${name};  // $($cursors[$name].w)x$($cursors[$name].h)") }
[void]$sbH.AppendLine('extern CONST UINT8  gNoiseTexture[128*128];')
[void]$sbH.AppendLine('#endif')

New-Item -ItemType Directory -Force -Path (Split-Path $outC) | Out-Null
New-Item -ItemType Directory -Force -Path (Split-Path $outH) | Out-Null
[IO.File]::WriteAllText($outC, $sbC.ToString().Replace("`r`n","`n").Replace("`n","`r`n"))
[IO.File]::WriteAllText($outH, $sbH.ToString().Replace("`r`n","`n").Replace("`n","`r`n"))
Write-Host "generated: $outC"
Write-Host "generated: $outH"
Write-Host ("icons: " + $icons.Keys.Count + " cursors: " + $cursors.Keys.Count)
