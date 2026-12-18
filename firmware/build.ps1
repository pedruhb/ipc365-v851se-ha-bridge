# Build IPC365-CFW (ipc365d + libipc365_hook.so) for Allwinner V851SE (ARMv7 musl 1.1.24 armhf)
# Uses official arm32v7/alpine:3.11 container whose libc is literally musl 1.1.24 armhf (100% ABI match!).

$ErrorActionPreference = "Stop"
$fwDir = $PSScriptRoot
$outDir = Join-Path $fwDir "out"
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Path $outDir | Out-Null }

# Normalize shell scripts to Unix LF line endings
foreach ($rel in @("sdcard\debug.sh", "build_inside_docker.sh")) {
    $p = Join-Path $fwDir $rel
    if (Test-Path $p) {
        $txt = [System.IO.File]::ReadAllText($p).Replace("`r`n", "`n")
        [System.IO.File]::WriteAllText($p, $txt, (New-Object System.Text.UTF8Encoding($false)))
    }
}

Write-Host "Building IPC365-CFW inside Docker (linux/arm/v7 alpine:3.11)..." -ForegroundColor Cyan
docker run --rm --platform linux/arm/v7 -v "${fwDir}:/src" alpine:3.11 sh /src/build_inside_docker.sh
if ($LASTEXITCODE -ne 0) {
    throw "Docker build failed with exit code $LASTEXITCODE"
}

if (-not (Test-Path (Join-Path $outDir "ipc365d")) -or -not (Test-Path (Join-Path $outDir "libipc365_hook.so"))) {
    throw "Expected binaries were not created in $outDir"
}

Write-Host "Build complete! Artifacts in $outDir" -ForegroundColor Green
