@echo off
setlocal enabledelayedexpansion

set "SCRIPT_DIR=%~dp0"
set "PORT=8088"
set "OPEN_BROWSER=1"
set "TARGET="

for %%A in (%*) do (
    if /I "%%~A"=="--no-browser" (
        set "OPEN_BROWSER=0"
    ) else (
        if "!TARGET!"=="" set "TARGET=%%~A"
    )
)

if "%TARGET%"=="" set "TARGET=%CAMERA_ADB%"
if not "%TARGET%"=="" (
    echo %TARGET% | findstr ":" >nul
    if errorlevel 1 set "TARGET=%TARGET%:5555"
)

where python >nul 2>&1
if %errorlevel%==0 (
    set "PY_CMD=python"
) else (
    where py >nul 2>&1
    if %errorlevel%==0 (
        set "PY_CMD=py -3"
    ) else (
        echo [ERRO] Python 3 nao encontrado no PATH.
        if "%OPEN_BROWSER%"=="1" pause
        exit /b 1
    )
)

echo ==============================================
echo   IPC365 / V851SE Camera Bridge (24/7)
echo   Painel  : http://localhost:%PORT%/
if not "%TARGET%"=="" echo   Alvo ADB: %TARGET%
if "%TARGET%"=="" echo   Alvo ADB: automatico (bridge_state.json / adb)
if exist "%SCRIPT_DIR%go2rtc.exe" echo   go2rtc  : detectado (RTSP :8554 / WebRTC :1984)
echo ==============================================
echo.

if exist "%SCRIPT_DIR%go2rtc.exe" (
    tasklist /FI "IMAGENAME eq go2rtc.exe" 2>nul | find /I "go2rtc.exe" >nul
    if errorlevel 1 (
        echo [INFO] Iniciando go2rtc.exe em segundo plano...
        if exist "%SCRIPT_DIR%config\go2rtc.yaml" (
            start "" /min "%SCRIPT_DIR%go2rtc.exe" -config "%SCRIPT_DIR%config\go2rtc.yaml"
        ) else (
            start "" /min "%SCRIPT_DIR%go2rtc.exe" -config "%SCRIPT_DIR%go2rtc.yaml"
        )
    )
)

if "%OPEN_BROWSER%"=="1" (
    start "" /b cmd /c "timeout /t 2 /nobreak >nul && start http://localhost:%PORT%/"
)

:loop
if "%TARGET%"=="" (
    %PY_CMD% "%SCRIPT_DIR%ipc365_bridge\bridge.py" --port %PORT% --data-dir "%SCRIPT_DIR%."
) else (
    %PY_CMD% "%SCRIPT_DIR%ipc365_bridge\bridge.py" --port %PORT% --data-dir "%SCRIPT_DIR%." --target "%TARGET%"
)

if not %errorlevel%==0 (
    echo [AVISO] Bridge encerrou com codigo (%errorlevel%). Reiniciando em 3s...
    timeout /t 3 /nobreak >nul
    goto loop
)

if "%OPEN_BROWSER%"=="1" (
    echo.
    pause
)
