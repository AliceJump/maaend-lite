param(
    [Parameter(Mandatory = $true)][string]$OutResPath,
    [Parameter(Mandatory = $true)][string]$OutObjPath,
    [Parameter(Mandatory = $true)][string]$CvtresExe
)

$ErrorActionPreference = "Stop"

function New-AppIconBytes {
    $w = 32; $h = 32
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)

    $bw.Write([uint32]40)
    $bw.Write([int32]$w)
    $bw.Write([int32]($h * 2))
    $bw.Write([uint16]1)
    $bw.Write([uint16]32)
    $bw.Write([uint32]0)
    $bw.Write([uint32]($w * $h * 4 + 128))
    $bw.Write([int32]0); $bw.Write([int32]0)
    $bw.Write([uint32]0); $bw.Write([uint32]0)

    for ($y = $h - 1; $y -ge 0; $y--) {
        for ($x = 0; $x -lt $w; $x++) {
            $inside = ($x -ge 2 -and $x -le 29 -and $y -ge 2 -and $y -le 29)
            if (-not $inside) {
                $bw.Write([byte]0); $bw.Write([byte]0); $bw.Write([byte]0); $bw.Write([byte]0)
                continue
            }
            $isLeft   = ($x -ge 7 -and $x -le 10 -and $y -ge 8 -and $y -le 23)
            $isRight  = ($x -ge 21 -and $x -le 24 -and $y -ge 8 -and $y -le 23)
            $isDiagL  = ([math]::Abs(($x - 8) - ($y - 8) * 0.75) -le 1.8 -and $y -ge 8 -and $y -le 18 -and $x -le 16)
            $isDiagR  = ([math]::Abs((23 - $x) - ($y - 8) * 0.75) -le 1.8 -and $y -ge 8 -and $y -le 18 -and $x -ge 15)
            $isBar    = ($y -ge 25 -and $y -le 26 -and $x -ge 7 -and $x -le 24)

            if ($isLeft -or $isRight -or $isDiagL -or $isDiagR -or $isBar) {
                $bw.Write([byte]0x38); $bw.Write([byte]0xB6); $bw.Write([byte]0xF5); $bw.Write([byte]0xFF)
            } else {
                $bw.Write([byte]0x1E); $bw.Write([byte]0x17); $bw.Write([byte]0x13); $bw.Write([byte]0xFF)
            }
        }
    }
    $bw.Write((New-Object byte[] 128))
    $bw.Flush()
    return ,$ms.ToArray()
}

function Write-ResRecord {
    param(
        [System.IO.BinaryWriter]$Writer,
        [uint16]$TypeId,
        [uint16]$NameId,
        [byte[]]$Data
    )
    $dataSize = [uint32]$Data.Length
    $headerSize = [uint32]32
    $Writer.Write($dataSize)
    $Writer.Write($headerSize)
    $Writer.Write([uint16]0xFFFF); $Writer.Write($TypeId)
    $Writer.Write([uint16]0xFFFF); $Writer.Write($NameId)
    $Writer.Write([uint32]0)
    $Writer.Write([uint16]0x1030)
    $Writer.Write([uint16]0x0409)
    $Writer.Write([uint32]0)
    $Writer.Write([uint32]0)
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
$iconImageBytes = New-AppIconBytes

$grpMs = New-Object System.IO.MemoryStream
$grpBw = New-Object System.IO.BinaryWriter($grpMs)
$grpBw.Write([uint16]0); $grpBw.Write([uint16]1); $grpBw.Write([uint16]1)
$grpBw.Write([byte]32); $grpBw.Write([byte]32); $grpBw.Write([byte]0); $grpBw.Write([byte]0)
$grpBw.Write([uint16]1); $grpBw.Write([uint16]32)
$grpBw.Write([uint32]$iconImageBytes.Length)
$grpBw.Write([uint16]1)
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

Write-ResRecord -Writer $rw -TypeId 3 -NameId 1 -Data $iconImageBytes
Write-ResRecord -Writer $rw -TypeId 14 -NameId 1 -Data $grpBytes
Write-ResRecord -Writer $rw -TypeId 24 -NameId 1 -Data $manifestBytes

$rw.Flush()
$fs.Close()

& $CvtresExe /NOLOGO /MACHINE:X64 "/OUT:$OutObjPath" "$OutResPath"
if ($LASTEXITCODE -ne 0) {
    throw "cvtres.exe failed with exit code $LASTEXITCODE"
}
