@echo off
setlocal
for %%I in ("%~dp0..") do set "ROOT_DIR=%%~fI"
set "TASK_NAME=IPC365_Camera_Bridge"
set "VBS_PATH=%ROOT_DIR%\run_hidden.vbs"

(
echo Set WshShell = CreateObject("WScript.Shell"^)
echo WshShell.Run """%ROOT_DIR%\start.bat"" --no-browser", 0, False
) > "%VBS_PATH%"

echo Registrando tarefa agendada "%TASK_NAME%" para iniciar automaticamente no logon do Windows...
schtasks /Create /F /TN "%TASK_NAME%" /SC ONLOGON /TR "wscript.exe \"%VBS_PATH%\"" /RL LIMITED
if errorlevel 1 (
    echo [ERRO] Nao foi possivel registrar a tarefa agendada.
    pause
    exit /b 1
)

echo.
echo [OK] Autostart instalado com sucesso!
echo O bridge vai iniciar silenciosamente toda vez que voce entrar no Windows.
echo Para iniciar em segundo plano agora mesmo, execute:
echo   schtasks /Run /TN "%TASK_NAME%"
echo Para remover depois, execute scripts\uninstall_autostart.bat.
echo.
pause
