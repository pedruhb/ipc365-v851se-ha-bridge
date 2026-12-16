@echo off
setlocal
for %%I in ("%~dp0..") do set "ROOT_DIR=%%~fI"
set "OUT_EXE=%ROOT_DIR%\go2rtc.exe"
set "ZIP_TMP=%TEMP%\go2rtc_win64.zip"

echo ==============================================
echo   Instalador automatico do go2rtc (Windows)
echo   Destino: %OUT_EXE%
echo ==============================================
echo.

powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$ErrorActionPreference='Stop'; " ^
  "$rel = Invoke-RestMethod 'https://api.github.com/repos/AlexxIT/go2rtc/releases/latest'; " ^
  "$asset = $rel.assets | Where-Object { $_.name -eq 'go2rtc_win64.zip' } | Select-Object -First 1; " ^
  "if (-not $asset) { throw 'Asset go2rtc_win64.zip nao encontrado no GitHub Releases' }; " ^
  "Write-Host ('Baixando ' + $asset.browser_download_url + '...'); " ^
  "Invoke-WebRequest -Uri $asset.browser_download_url -OutFile '%ZIP_TMP%'; " ^
  "Expand-Archive -Path '%ZIP_TMP%' -DestinationPath '%ROOT_DIR%' -Force; " ^
  "Remove-Item -Force '%ZIP_TMP%' -ErrorAction SilentlyContinue"

if errorlevel 1 (
    echo.
    echo [ERRO] Falha ao baixar o go2rtc. Voce tambem pode baixar manualmente em:
    echo   https://github.com/AlexxIT/go2rtc/releases
    pause
    exit /b 1
)

if exist "%OUT_EXE%" (
    echo.
    echo [OK] go2rtc.exe instalado com sucesso!
    echo Ao rodar start.bat, ele iniciara automaticamente expondo:
    echo   - RTSP  : rtsp://SEU_IP:8554/cam0  (cam1, cam2)
    echo   - WebRTC: http://SEU_IP:1984/
    echo   - Snap  : http://SEU_IP:1984/api/frame.jpeg?src=cam0
) else (
    echo [AVISO] Arquivo go2rtc.exe nao encontrado apos extracao. Verifique %ROOT_DIR%.
)
echo.
pause
