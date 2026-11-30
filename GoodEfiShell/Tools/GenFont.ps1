# Tools/GenFont.ps1 - rasterizes system fonts into 2-bit-alpha bitmap fonts
# for the UEFI shell: GoodEfiShell/Library/GoodEfiUiLib/GoodEfiFontData.c
# + Include/Generated/GoodEfiFontData.h
# Run from anywhere: powershell -ExecutionPolicy Bypass -File GoodEfiShell\Tools\GenFont.ps1
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$outC = Join-Path $root 'GoodEfiShell\Library\GoodEfiUiLib\GoodEfiFontData.c'
$outH = Join-Path $root 'GoodEfiShell\Include\Generated\GoodEfiFontData.h'
New-Item -ItemType Directory -Force -Path (Split-Path $outC) | Out-Null

$bmp = New-Object System.Drawing.Bitmap(64, 64, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($bmp)
# TextRenderingHint enum is not always type-resolvable in PS - set it via reflection
$trhProp = $g.GetType().GetProperty('TextRenderingHint')
$trhVal = [Enum]::Parse($trhProp.PropertyType, 'AntiAliasGridFit')
$trhProp.SetValue($g, $trhVal)
$fmt = [System.Drawing.StringFormat]::GenericTypographic
$brush = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::White)

#
# Advance widths come from GDI GetCharWidth32W: GDI+ MeasureString measures the
# ink box and reports ~0 for a space, which broke word spacing and monospace.
#
Add-Type -Namespace GoodEfiGen -Name Native -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("gdi32.dll")]
public static extern IntPtr CreateDCW([MarshalAs(UnmanagedType.LPWStr)] string d, [MarshalAs(UnmanagedType.LPWStr)] string dev, [MarshalAs(UnmanagedType.LPWStr)] string o, IntPtr dm);
[System.Runtime.InteropServices.DllImport("gdi32.dll")]
public static extern IntPtr CreateFontIndirectW(ref LOGFONTW lf);
[System.Runtime.InteropServices.DllImport("gdi32.dll")]
public static extern IntPtr SelectObject(IntPtr hdc, IntPtr hg);
[System.Runtime.InteropServices.DllImport("gdi32.dll")]
public static extern bool DeleteObject(IntPtr ho);
[System.Runtime.InteropServices.DllImport("gdi32.dll", EntryPoint="GetCharWidth32W")]
public static extern bool GetCharWidths(IntPtr hdc, uint f, uint l, [Out] int[] buf);
[System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential, CharSet=System.Runtime.InteropServices.CharSet.Unicode)]
public struct LOGFONTW {
  public int lfHeight; public int lfWidth; public int lfEscapement; public int lfOrientation;
  public int lfWeight; public byte lfItalic; public byte lfUnderline; public byte lfStrikeOut;
  public byte lfCharSet; public byte lfOutPrecision; public byte lfClipPrecision; public byte lfQuality;
  public byte lfPitchAndFamily;
  [MarshalAs(UnmanagedType.ByValTStr, SizeConst=32)] public string lfFaceName;
}
'@
$hDc = [GoodEfiGen.Native]::CreateDCW('Display', $null, $null, [IntPtr]::Zero)
if ($hDc -eq [IntPtr]::Zero) { throw 'CreateDCW(Display) failed' }

function Gen-Font([string]$var, [string]$label, [string]$family, [int]$px, [int]$styleFlag) {
  $style = if ($styleFlag) { [System.Drawing.FontStyle]::Bold } else { [System.Drawing.FontStyle]::Regular }
  $font = New-Object System.Drawing.Font($family, $px, $style, [System.Drawing.GraphicsUnit]::Pixel)
  $ff = $font.FontFamily
  $emH = $ff.GetEmHeight($style)
  $ascPx = $font.Size * $ff.GetCellAscent($style) / $emH
  $descPx = $font.Size * $ff.GetCellDescent($style) / $emH
  $ascent = [Math]::Max(1, [Math]::Ceiling($ascPx))
  $lineH  = [Math]::Ceiling($ascPx) + [Math]::Ceiling($descPx)

  $adv = @(); $offX = @(); $offY = @(); $inkW = @(); $inkH = @()
  $data = New-Object 'System.Collections.Generic.List[byte]'
  $dataOff = @()
  $maxAdv = 0; $cellW = 0; $cellH = 0

  #
  # Advances from GDI font metrics at the same pixel size the glyphs are
  # rasterized at (screen is 96 DPI, so lfHeight = -px matches GDI+ pixels).
  #
  $lf = [GoodEfiGen.Native+LOGFONTW]::new()
  $lf.lfHeight = -$px
  $lf.lfWeight = 400
  $lf.lfCharSet = 1
  $lf.lfFaceName = $family
  $hGdi = [GoodEfiGen.Native]::CreateFontIndirectW([ref]$lf)
  $oldObj = [GoodEfiGen.Native]::SelectObject($hDc, $hGdi)
  $cw = New-Object 'int[]' 95
  $cwOk = [GoodEfiGen.Native]::GetCharWidths($hDc, 32, 126, $cw)
  [GoodEfiGen.Native]::SelectObject($hDc, $oldObj) | Out-Null
  [GoodEfiGen.Native]::DeleteObject($hGdi) | Out-Null
  if (-not $cwOk) { throw "GetCharWidth32W failed for $label" }

  for ($cp = 32; $cp -le 126; $cp++) {
    $ch = [string][char]$cp
    $advance = [Math]::Max(1, $cw[$cp - 32])
    # render into scratch
    $g.Clear([System.Drawing.Color]::Transparent)
    $drawX = 8.0; $drawY = 8.0
    $g.DrawString($ch, $font, $brush, [single]$drawX, [single]$drawY, $fmt) | Out-Null
    # ink bbox (baseline = drawY + ascPx)
    $minX = 999; $minY = 999; $maxX = -1; $maxY = -1
    for ($yy = 0; $yy -lt 64; $yy++) {
      for ($xx = 0; $xx -lt 64; $xx++) {
        if ($bmp.GetPixel($xx, $yy).A -gt 24) {
          if ($xx -lt $minX) { $minX = $xx }; if ($xx -gt $maxX) { $maxX = $xx }
          if ($yy -lt $minY) { $minY = $yy }; if ($yy -gt $maxY) { $maxY = $yy }
        }
      }
    }
    $dataOff += $data.Count
    if ($maxX -lt 0) {
      # empty glyph (space): GDI advance, no ink
      $adv += $advance
      $offX += 0; $offY += 0; $inkW += 0; $inkH += 0
      if ($advance -gt $maxAdv) { $maxAdv = $advance }
      continue
    }
    $w = $maxX - $minX + 1; $h = $maxY - $minY + 1
    $adv  += $advance
    $offX += ($minX - [Math]::Round($drawX))
    $offY += ($minY - ([Math]::Round($drawY) + $ascent))
    $inkW += $w; $inkH += $h
    if ($advance -gt $maxAdv) { $maxAdv = $advance }
    if ($w -gt $cellW) { $cellW = $w }
    if ($h -gt $cellH) { $cellH = $h }
    $rowBytes = [int][Math]::Ceiling($w / 4.0)
    for ($yy = 0; $yy -lt $h; $yy++) {
      for ($b = 0; $b -lt $rowBytes; $b++) {
        $byte = 0
        for ($k = 0; $k -lt 4; $k++) {
          $xx = $b*4 + $k
          if ($xx -lt $w) {
            $a = $bmp.GetPixel($minX + $xx, $minY + $yy).A
            $q = 0
            if ($a -gt 191) { $q = 3 } elseif ($a -gt 95) { $q = 2 } elseif ($a -gt 31) { $q = 1 }
            $byte = $byte -bor ($q -shl (6 - 2*$k))
          }
        }
        $data.Add([byte]$byte)
      }
    }
  }
  $dataOff += $data.Count
  $font.Dispose()

  # emit C
  $lines = @()
  $lines += "STATIC CONST UINT8  ${var}Adv[]   = { $(($adv    | ForEach-Object { '0x{0:x2}' -f $_ }) -join ',') };"
  $lines += "STATIC CONST INT8   ${var}OffX[]  = { $(($offX   | ForEach-Object { '{0}' -f $_ }) -join ',') };"
  $lines += "STATIC CONST INT8   ${var}OffY[]  = { $(($offY   | ForEach-Object { '{0}' -f $_ }) -join ',') };"
  $lines += "STATIC CONST UINT8  ${var}InkW[]  = { $(($inkW   | ForEach-Object { '0x{0:x2}' -f $_ }) -join ',') };"
  $lines += "STATIC CONST UINT8  ${var}InkH[]  = { $(($inkH   | ForEach-Object { '0x{0:x2}' -f $_ }) -join ',') };"
  $lines += "STATIC CONST UINT32 ${var}DataOff[] = { $(($dataOff | ForEach-Object { '0x{0:x}' -f $_ }) -join ',') };"
  $lines += "STATIC CONST UINT8  ${var}Alpha[] = {"
  # 20 bytes per line
  $hex = $data | ForEach-Object { '0x{0:x2}' -f $_ }
  for ($i = 0; $i -lt $hex.Count; $i += 20) {
    $chunk = $hex[$i..([Math]::Min($hex.Count-1, $i+19))]
    $lines += ('  ' + ($chunk -join ',') + ',')
  }
  $lines += '};'
  $mono = if ($family -eq 'Consolas') { 1 } else { 0 }
  $lines += "UI_FONT $var = { `"$label`", 32, 95, $lineH, $ascent, $cellW, $cellH, $maxAdv, $mono,"
  $lines += "  ${var}Adv, ${var}OffX, ${var}OffY, ${var}InkW, ${var}InkH, ${var}DataOff, ${var}Alpha };"
  $lines += ''
  Write-Host ("{0}: lineH={1} ascent={2} maxAdv={3} alpha={4}B" -f $label, $lineH, $ascent, $maxAdv, $data.Count)
  return $lines
}

$all = @()
$all += Gen-Font 'gFontUi'   'Segoe UI 15'      'Segoe UI' 15 0
$all += Gen-Font 'gFontUiSm' 'Segoe UI 12'      'Segoe UI' 12 0
$all += Gen-Font 'gFontUiMd' 'Segoe UI Semibold 15' 'Segoe UI Semibold' 15 0
$all += Gen-Font 'gFontMono' 'Consolas 13'      'Consolas' 13 0

$hdrC = @(
  '/** AUTO-GENERATED by GoodEfiShell/Tools/GenFont.ps1 - DO NOT EDIT. */',
  '#include <UiLib.h>',
  ''
) + $all
$hdrH = @(
  '/** AUTO-GENERATED by GoodEfiShell/Tools/GenFont.ps1 - DO NOT EDIT.',
  ' * Bitmap fonts: extern declarations live in UiLib.h.',
  ' */',
  '#ifndef __GOOD_EFI_FONT_DATA_H__',
  '#define __GOOD_EFI_FONT_DATA_H__',
  '#endif'
)
[IO.File]::WriteAllText($outC, (($hdrC -join "`r`n") + "`r`n"))
[IO.File]::WriteAllText($outH, (($hdrH -join "`r`n") + "`r`n"))
Write-Host "generated: $outC"
