param(
    [switch]$PackAssets,
    [switch]$Test
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $RepoRoot

$VcVars           = $env:MAAEND_LITE_VCVARS
$CvtresExe        = $env:MAAEND_LITE_CVTRES
$ExtraIncludeDirs = @()
if ($env:MAAEND_LITE_EXTRA_INCLUDES) {
    $ExtraIncludeDirs = @($env:MAAEND_LITE_EXTRA_INCLUDES -split ';' | Where-Object { $_ })
}

$LocalCfg = Join-Path $RepoRoot "build.local.ps1"
if (Test-Path $LocalCfg) {
    . $LocalCfg
}

function Resolve-VsInstallPath {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($p -and (Test-Path $p)) { return ($p | Select-Object -First 1).Trim() }
    }
    foreach ($edition in @("Enterprise", "Professional", "Community", "BuildTools")) {
        foreach ($base in @($env:ProgramFiles, ${env:ProgramFiles(x86)})) {
            if (-not $base) { continue }
            $cand = Join-Path $base "Microsoft Visual Studio\2022\$edition"
            if (Test-Path (Join-Path $cand "VC\Auxiliary\Build\vcvars64.bat")) { return $cand }
        }
    }
    return $null
}

$VsInstall = $null
if (-not $VcVars -or -not (Test-Path $VcVars)) {
    $VsInstall = Resolve-VsInstallPath
    if ($VsInstall) { $VcVars = Join-Path $VsInstall "VC\Auxiliary\Build\vcvars64.bat" }
}
if (-not $VcVars -or -not (Test-Path $VcVars)) {
    throw "Could not locate MSVC vcvars64.bat. Install Visual Studio 2022 C++ Build Tools or configure MAAEND_LITE_VCVARS / build.local.ps1."
}

if (-not $CvtresExe -or -not (Test-Path $CvtresExe)) {
    if (-not $VsInstall) { $VsInstall = Resolve-VsInstallPath }
    if ($VsInstall) {
        $foundCvt = Get-ChildItem -Path (Join-Path $VsInstall "VC\Tools\MSVC") -Filter "cvtres.exe" -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "Hostx64\\x64\\cvtres\.exe$" } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($foundCvt) { $CvtresExe = $foundCvt.FullName }
    }
    if (-not $CvtresExe) {
        $cmdCvt = Get-Command cvtres.exe -ErrorAction SilentlyContinue
        if ($cmdCvt) { $CvtresExe = $cmdCvt.Source }
    }
}
if (-not $CvtresExe -or -not (Test-Path $CvtresExe)) {
    throw "Could not locate cvtres.exe. Set MAAEND_LITE_CVTRES or configure build.local.ps1."
}

$BuildDir = Join-Path $RepoRoot "build\obj"
$DistDir  = Join-Path $RepoRoot "dist"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
New-Item -ItemType Directory -Force -Path $DistDir  | Out-Null

$UpstreamDir   = Join-Path $RepoRoot "build\upstream\MaaEnd"
$UpstreamIface = Join-Path $UpstreamDir "assets\interface.json"
$PakFile       = Join-Path $DistDir "maaend.pak"

if ($PackAssets -or -not (Test-Path $PakFile)) {
    if (-not (Test-Path $UpstreamIface)) {
        Write-Host "[0/4] Fetching upstream MaaEnd assets (sparse-checkout) ..." -ForegroundColor Cyan
        New-Item -ItemType Directory -Force -Path $UpstreamDir | Out-Null
        & git -C $UpstreamDir init -q
        $remotes = & git -C $UpstreamDir remote
        if ($remotes -notcontains "origin") {
            & git -C $UpstreamDir remote add origin https://github.com/MaaEnd/MaaEnd.git
        }
        & git -C $UpstreamDir sparse-checkout init --cone
        & git -C $UpstreamDir sparse-checkout set assets
        & git -C $UpstreamDir fetch --depth 1 --filter=blob:none origin 774d11c426ba48d543f04b018a43207ea21cde3e
        if ($LASTEXITCODE -ne 0) {
            & git -C $UpstreamDir fetch --depth 1 --filter=blob:none origin v2
            if ($LASTEXITCODE -ne 0) { throw "Failed to fetch upstream MaaEnd assets" }
        }
        & git -C $UpstreamDir checkout -q FETCH_HEAD
    }

    Write-Host "[1/4] Compiling upstream MaaEnd assets -> dist\maaend.pak (MEPK v2) ..." -ForegroundColor Cyan
    & uv run --no-project --with pillow python tools/pack_maaend.py `
        --upstream build/upstream/MaaEnd `
        --out-pak dist/maaend.pak `
        --out-audit dist/slim_audit.json
    if ($LASTEXITCODE -ne 0) { throw "pack_maaend.py failed" }
}

$ResFile = Join-Path $BuildDir "maaend_lite.res"
$ResObj  = Join-Path $BuildDir "maaend_lite_res.obj"

Write-Host "[2/4] Generating Win32 PerMonitorV2 + UTF-8 manifest & icon object ..." -ForegroundColor Cyan
& pwsh -NoProfile -File (Join-Path $RepoRoot "tools\gen_res.ps1") `
    -OutResPath $ResFile -OutObjPath $ResObj -CvtresExe $CvtresExe
if ($LASTEXITCODE -ne 0) { throw "gen_res.ps1 failed" }

$CoreSources = @(
    "src\json_val.cpp", "src\pak_reader.cpp", "src\vision_avx2.cpp", "src\ocr_winrt.cpp",
    "src\win32_controller.cpp", "src\pipeline_runner.cpp", "src\custom_agents.cpp",
    "src\algos\essence_filter.cpp", "src\algos\puzzle_solver.cpp",
    "src\algos\nav_corridor_baker.cpp", "src\algos\skland_zipline.cpp"
)
$GuiSources = $CoreSources + @("src\ui\hud_overlay.cpp", "src\ui\zipline_dialog.cpp", "src\ui\main_window.cpp", "src\main.cpp")
$SysLibs = @(
    "user32.lib", "gdi32.lib", "shell32.lib", "ole32.lib", "shlwapi.lib",
    "windowscodecs.lib", "d2d1.lib", "dwrite.lib", "dwmapi.lib", "winhttp.lib", "windowsapp.lib"
)

$ExtraIncFlags = ($ExtraIncludeDirs | Where-Object { $_ -and (Test-Path $_) } | ForEach-Object { "/I`"$_`"" }) -join " "
$ClCommon = "/nologo /utf-8 /std:c++20 /EHsc /W4 /O2 /Oi /Gy /Gw /GL /MT /arch:AVX2 /DUNICODE /D_UNICODE /MP $ExtraIncFlags".Trim()
$LinkGui  = "/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /SUBSYSTEM:WINDOWS"

$SrcArgs = ($GuiSources | ForEach-Object { "`"$_`"" }) -join " "
$LibArgs = $SysLibs -join " "
$OutExe  = Join-Path $DistDir "maaend-lite.exe"

$CmdLine = "call `"$VcVars`" && cl.exe $ClCommon $SrcArgs `"$ResObj`" /Fo`"$BuildDir\\`" /Fe`"$OutExe`" /link $LinkGui $LibArgs"
Write-Host "[3/4] Compiling maaend-lite.exe (All-C++20 / AVX2 / WinRT OCR / LTCG / Static CRT) ..." -ForegroundColor Cyan
& cmd.exe /d /c $CmdLine
if ($LASTEXITCODE -ne 0) { throw "MSVC build of maaend-lite.exe failed" }

if ($Test) {
    Write-Host "[4/4] Linking & running full verification suite + offscreen Direct2D UI preview ..." -ForegroundColor Cyan
    $CoreObjArgs = ($CoreSources | ForEach-Object {
        $base = [System.IO.Path]::GetFileNameWithoutExtension($_)
        "`"$(Join-Path $BuildDir "$base.obj")`""
    }) -join " "
    $OutTestExe = Join-Path $BuildDir "maaend_lite_tests.exe"
    $TestCmd = "call `"$VcVars`" && cl.exe $ClCommon `"tests\maaend_lite_tests.cpp`" $CoreObjArgs /Fo`"$BuildDir\\`" /Fe`"$OutTestExe`" /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:CONSOLE $LibArgs psapi.lib"
    & cmd.exe /d /c $TestCmd
    if ($LASTEXITCODE -ne 0) { throw "MSVC build of maaend_lite_tests.exe failed" }
    & $OutTestExe (Join-Path $DistDir "maaend.pak") $OutExe
    if ($LASTEXITCODE -ne 0) { throw "Unit & benchmark suite failed" }
    & $OutExe --self-test --render-preview (Join-Path $DistDir "ui_preview.png")
    if ($LASTEXITCODE -ne 0) { throw "maaend-lite.exe --self-test --render-preview failed" }
}

$ExeItem = Get-Item $OutExe
$PakItem = Get-Item $PakFile
Write-Host ("`nBuild Succeeded! dist\maaend-lite.exe = {0:N0} bytes ({1:N2} KiB) | dist\maaend.pak = {2:N0} bytes ({3:N2} MiB)" -f `
    $ExeItem.Length, ($ExeItem.Length / 1KB), $PakItem.Length, ($PakItem.Length / 1MB)) -ForegroundColor Green
