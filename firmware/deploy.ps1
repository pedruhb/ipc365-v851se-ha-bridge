# Deploy IPC365-CFW to the Allwinner V851SE camera via ADB
# Usage:
#   .\deploy.ps1 -Target 192.168.3.23:5555              # Safe live test (no reboot)
#   .\deploy.ps1 -Target 192.168.3.23:5555 -InstallBoot # Also installs /media/debug.sh for auto-start on boot

param(
    [string]$Target = "192.168.3.23:5555",
    [switch]$InstallBoot
)

$ErrorActionPreference = "Stop"
$fwDir = $PSScriptRoot
$outDir = Join-Path $fwDir "out"

$adb = @(
    "C:\Program Files (x86)\Minimal ADB and Fastboot\adb.exe",
    "C:\Program Files\Minimal ADB and Fastboot\adb.exe",
    "C:\platform-tools\adb.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $adb) {
    $cmd = Get-Command adb -ErrorAction SilentlyContinue
    if ($cmd) { $adb = $cmd.Source }
}
if (-not $adb) { throw "adb.exe not found!" }

$binDaemon = Join-Path $outDir "ipc365d"
$binHook   = Join-Path $outDir "libipc365_hook.so"
$dbgScript = Join-Path $fwDir "sdcard\debug.sh"

if (-not (Test-Path $binDaemon) -or -not (Test-Path $binHook)) {
    throw "Binaries not found in $outDir. Run .\build.ps1 first!"
}

Write-Host "Connecting to $Target..." -ForegroundColor Cyan
& $adb connect $Target | Out-Host

Write-Host "Preparing /media/cfw on camera..." -ForegroundColor Cyan
& $adb -s $Target shell "mkdir -p /media/cfw" | Out-Host

Write-Host "Pushing ipc365d and libipc365_hook.so..." -ForegroundColor Cyan
& $adb -s $Target push $binDaemon /media/cfw/ipc365d | Out-Host
& $adb -s $Target push $binHook /media/cfw/libipc365_hook.so | Out-Host

if ($InstallBoot) {
    Write-Host "Installing safe SD boot hook (/media/debug.sh)..." -ForegroundColor Yellow
    & $adb -s $Target push $dbgScript /media/debug.sh | Out-Host
}

Write-Host "Starting ipc365d live on camera (HTTP :80 + RTSP :554)..." -ForegroundColor Green
& $adb -s $Target shell "rm -f /media/cfw/config.json.tmp; killall ipc365d cam_tcp_stream 2>/dev/null; sleep 1; rm -f /tmp/ipc365d /tmp/libipc365_hook.so; cp /media/cfw/ipc365d /tmp/ipc365d; cp /media/cfw/libipc365_hook.so /tmp/libipc365_hook.so; chmod 755 /tmp/ipc365d /tmp/libipc365_hook.so; setsid /tmp/ipc365d --config /media/cfw/config.json </dev/null >/tmp/ipc365d_stdout.log 2>&1 & sleep 2; pidof ipc365d; netstat -tln; tail -n 10 /tmp/ipc365d.log" | Out-Host

$ip = ($Target -split ":")[0]
Write-Host ""
Write-Host "=== IPC365-CFW ativo na camera! ===" -ForegroundColor Green
Write-Host "  Painel Web : http://$ip/"
Write-Host "  RTSP Cam 0 : rtsp://$($ip):554/cam0"
Write-Host "  RTSP Cam 1 : rtsp://$($ip):554/cam1"
Write-Host "  RTSP Cam 2 : rtsp://$($ip):554/cam2"
