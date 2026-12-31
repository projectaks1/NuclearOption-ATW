param(
    [string]$Version = "0.10.2"
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
Add-Type -AssemblyName System.IO.Compression.FileSystem

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$parentDir = Split-Path -Parent $scriptDir
$buildRoot = if (Test-Path (Join-Path $scriptDir "NuclearOptionWarpBridge\bin\Release\NuclearOptionWarpBridge.dll")) { $scriptDir } else { $parentDir }
$distRoot  = Join-Path $buildRoot "dist"
$pkgName   = "NuclearOption-ATW-v$Version"
$stageDir  = Join-Path $distRoot $pkgName
$zipPath   = Join-Path $distRoot "$pkgName-win-x64.zip"

$bridgeDll = Join-Path $buildRoot "NuclearOptionWarpBridge\bin\Release\NuclearOptionWarpBridge.dll"
$nativeDll = Join-Path $buildRoot "reflex2warp\bin\NoAtwNative.dll"
$inputExe  = Join-Path $buildRoot "reflex2warp\bin\reflex2warp_input.exe"
$relDir    = Join-Path $scriptDir "release"

foreach ($req in @($bridgeDll, $nativeDll, $inputExe, "$relDir\README.md", "$relDir\LICENSE", "$relDir\THIRD_PARTY_NOTICES.md")) {
    if (-not (Test-Path $req)) {
        throw "Required release artifact missing: $req"
    }
}

if (Test-Path $stageDir) { Remove-Item -Recurse -Force $stageDir }
if (Test-Path $zipPath)  { Remove-Item -Force $zipPath }

# v0.10.2: 100% self-contained single BepInEx plugin folder (zero game-root files, 1-click NOMM compatible).
$pluginStage = Join-Path $stageDir "BepInEx\plugins\NuclearOptionWarpBridge"
New-Item -ItemType Directory -Force -Path $pluginStage | Out-Null

Copy-Item -Force $bridgeDll $pluginStage
Copy-Item -Force $nativeDll $pluginStage
Copy-Item -Force $inputExe  $pluginStage
Copy-Item -Force "$relDir\README.md"              $stageDir
Copy-Item -Force "$relDir\LICENSE"                $stageDir
Copy-Item -Force "$relDir\THIRD_PARTY_NOTICES.md" $stageDir

# Guardrail: verify no proprietary NVIDIA DLLs, ReShade proxies, logs, or personal configs slipped in.
$forbidden = Get-ChildItem -Recurse -File $stageDir | Where-Object {
    $_.Name -match '^(nvngx_|sl\.|dxgi\.dll|d3d12\.dll|winhttp\.dll|ReShade\.ini|reflex2warp\.addon64|.*\.log|.*\.cfg|.*\.pdb)$'
}
if ($forbidden) {
    throw "Forbidden file(s) found in release stage: $($forbidden.FullName -join ', ')"
}

# Generate SHA256SUMS.txt with relative POSIX paths.
$sumLines = Get-ChildItem -Recurse -File $stageDir | Sort-Object FullName | ForEach-Object {
    $hash = (Get-FileHash -Path $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $rel  = $_.FullName.Substring($stageDir.Length + 1).Replace('\', '/')
    "$hash  $rel"
}
Set-Content -Path (Join-Path $stageDir "SHA256SUMS.txt") -Value $sumLines -Encoding ASCII

[System.IO.Compression.ZipFile]::CreateFromDirectory($stageDir, $zipPath, [System.IO.Compression.CompressionLevel]::Optimal, $false)
$zipHash = (Get-FileHash -Path $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()

Write-Output "Packaged: $zipPath"
Write-Output "Zip SHA256: $zipHash"
Write-Output ""
Write-Output "Contents:"
Get-ChildItem -Recurse -File $stageDir | Select-Object @{N='RelativePath';E={$_.FullName.Substring($stageDir.Length + 1)}}, Length | Format-Table -AutoSize
