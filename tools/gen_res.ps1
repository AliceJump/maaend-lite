param(
    [Parameter(Mandatory = $true)][string]$OutResPath,
    [Parameter(Mandatory = $true)][string]$OutObjPath,
    [Parameter(Mandatory = $true)][string]$CvtresExe
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

function New-RoundedPath([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $r * 2.0
    $path.AddArc($x, $y, $d, $d, 180, 90)
    $path.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $path.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $path.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

function Render-MaaEndBitmap([int]$size) {
    $ss = if ($size -le 64) { $size * 2 } else { $size }
    $hi = New-Object System.Drawing.Bitmap($ss, $ss, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($hi)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)

    $pad = $ss * 0.0625
    $box = $ss - 2.0 * $pad
    $rad = $ss * 0.22
    $bgPath = New-RoundedPath $pad $pad $box $box $rad
    $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
        (New-Object System.Drawing.PointF(0, 0)),
        (New-Object System.Drawing.PointF($ss, $ss)),
        [System.Drawing.Color]::FromArgb(255, 24, 21, 18),
        [System.Drawing.Color]::FromArgb(255, 15, 13, 11)
    )
    $g.FillPath($bgBrush, $bgPath)

    $borderPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(140, 245, 182, 56), [Math]::Max(1.2, $ss * 0.035))
    $g.DrawPath($borderPen, $bgPath)

    $amberBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
        (New-Object System.Drawing.PointF(0, $ss * 0.2)),
        (New-Object System.Drawing.PointF(0, $ss * 0.82)),
        [System.Drawing.Color]::FromArgb(255, 255, 212, 96),
        [System.Drawing.Color]::FromArgb(255, 240, 162, 36)
    )
    $mPen = New-Object System.Drawing.Pen($amberBrush, [Math]::Max(2.2, $ss * 0.115))
    $mPen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $mPen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $mPen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round

    $pts = [System.Drawing.PointF[]]@(
        (New-Object System.Drawing.PointF(($ss * 0.25), ($ss * 0.70))),
        (New-Object System.Drawing.PointF(($ss * 0.25), ($ss * 0.28))),
        (New-Object System.Drawing.PointF(($ss * 0.50), ($ss * 0.54))),
        (New-Object System.Drawing.PointF(($ss * 0.75), ($ss * 0.28))),
        (New-Object System.Drawing.PointF(($ss * 0.75), ($ss * 0.70)))
    )
    $g.DrawLines($mPen, $pts)

    $barPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(235, 245, 182, 56), [Math]::Max(1.8, $ss * 0.065))
    $barPen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $barPen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $g.DrawLine($barPen, ($ss * 0.26), ($ss * 0.80), ($ss * 0.74), ($ss * 0.80))

    $barPen.Dispose(); $mPen.Dispose(); $amberBrush.Dispose(); $borderPen.Dispose(); $bgBrush.Dispose(); $bgPath.Dispose(); $g.Dispose()

    if ($ss -eq $size) { return $hi }
    $dst = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g2 = [System.Drawing.Graphics]::FromImage($dst)
    $g2.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g2.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g2.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g2.DrawImage($hi, 0, 0, $size, $size)
    $g2.Dispose(); $hi.Dispose()
    return $dst
}

function Convert-BitmapToIconFrame([System.Drawing.Bitmap]$bmp) {
    $w = $bmp.Width; $h = $bmp.Height
    if ($w -ge 256) {
        $msPng = New-Object System.IO.MemoryStream
        $bmp.Save($msPng, [System.Drawing.Imaging.ImageFormat]::Png)
        return ,$msPng.ToArray()
    }
    $andStride = [int]([Math]::Ceiling($w / 32.0) * 4)
    $imgSize = $w * $h * 4 + $andStride * $h
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([uint32]40); $bw.Write([int32]$w); $bw.Write([int32]($h * 2))
    $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]0)
    $bw.Write([uint32]$imgSize); $bw.Write([int32]0); $bw.Write([int32]0)
    $bw.Write([uint32]0); $bw.Write([uint32]0)
    $andMask = New-Object byte[] ($andStride * $h)
    for ($y = $h - 1; $y -ge 0; $y--) {
        $rowIdx = $h - 1 - $y
        for ($x = 0; $x -lt $w; $x++) {
            $c = $bmp.GetPixel($x, $y)
            $bw.Write([byte]$c.B); $bw.Write([byte]$c.G); $bw.Write([byte]$c.R); $bw.Write([byte]$c.A)
            if ($c.A -eq 0) {
                $byteIdx = $rowIdx * $andStride + [int][Math]::Floor($x / 8)
                $andMask[$byteIdx] = $andMask[$byteIdx] -bor (1 -shl (7 - ($x % 8)))
            }
        }
    }
    $bw.Write($andMask); $bw.Flush()
    return ,$ms.ToArray()
}

function Write-ResRecord {
    param([System.IO.BinaryWriter]$Writer, [uint16]$TypeId, [uint16]$NameId, [byte[]]$Data)
    $Writer.Write([uint32]$Data.Length)
    $Writer.Write([uint32]32)
    $Writer.Write([uint16]0xFFFF); $Writer.Write($TypeId)
    $Writer.Write([uint16]0xFFFF); $Writer.Write($NameId)
    $Writer.Write([uint32]0); $Writer.Write([uint16]0x1030); $Writer.Write([uint16]0x0409)
    $Writer.Write([uint32]0); $Writer.Write([uint32]0)
    $Writer.Write($Data)
    $pad = (4 - ($Data.Length % 4)) % 4
    for ($i = 0; $i -lt $pad; $i++) { $Writer.Write([byte]0) }
}

$manifestXml = @"
<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0" xmlns:asmv3="urn:schemas-microsoft-com:asm.v3">
  <assemblyIdentity version="1.0.0.0" processorArchitecture="amd64" name="AliceJump.MaaEndLite" type="win32"/>
  <application>
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
      <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
"@
$manifestBytes = [System.Text.Encoding]::UTF8.GetBytes($manifestXml)

$sizes = @(16, 20, 24, 32, 48, 64, 256)
$frames = @()
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $bmp = Render-MaaEndBitmap $sizes[$i]
    $bytes = Convert-BitmapToIconFrame $bmp
    $bmp.Dispose()
    $frames += [PSCustomObject]@{ Size = $sizes[$i]; Id = [uint16]($i + 1); Data = $bytes }
}

$grpMs = New-Object System.IO.MemoryStream
$grpBw = New-Object System.IO.BinaryWriter($grpMs)
$grpBw.Write([uint16]0); $grpBw.Write([uint16]1); $grpBw.Write([uint16]$frames.Count)
foreach ($f in $frames) {
    $dim = if ($f.Size -ge 256) { [byte]0 } else { [byte]$f.Size }
    $grpBw.Write($dim); $grpBw.Write($dim); $grpBw.Write([byte]0); $grpBw.Write([byte]0)
    $grpBw.Write([uint16]1); $grpBw.Write([uint16]32)
    $grpBw.Write([uint32]$f.Data.Length)
    $grpBw.Write([uint16]$f.Id)
}
$grpBw.Flush()
$grpBytes = $grpMs.ToArray()

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $OutResPath) | Out-Null
$fs = [System.IO.File]::Open($OutResPath, [System.IO.FileMode]::Create)
$rw = New-Object System.IO.BinaryWriter($fs)

$rw.Write([uint32]0); $rw.Write([uint32]32)
$rw.Write([uint16]0xFFFF); $rw.Write([uint16]0)
$rw.Write([uint16]0xFFFF); $rw.Write([uint16]0)
$rw.Write([uint32]0); $rw.Write([uint16]0); $rw.Write([uint16]0)
$rw.Write([uint32]0); $rw.Write([uint32]0)

foreach ($f in $frames) {
    Write-ResRecord -Writer $rw -TypeId 3 -NameId $f.Id -Data $f.Data
}
Write-ResRecord -Writer $rw -TypeId 14 -NameId 1 -Data $grpBytes
Write-ResRecord -Writer $rw -TypeId 24 -NameId 1 -Data $manifestBytes

$rw.Flush(); $fs.Close()

& $CvtresExe /NOLOGO /MACHINE:X64 "/OUT:$OutObjPath" "$OutResPath"
if ($LASTEXITCODE -ne 0) {
    throw "cvtres.exe failed with exit code $LASTEXITCODE"
}
