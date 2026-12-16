@echo off
setlocal
for %%I in ("%~dp0..") do set "ROOT_DIR=%%~fI"
set "TASK_NAME=IPC365_Camera_Bridge"

echo Removendo tarefa agendada "%TASK_NAME%"...
schtasks /Delete /F /TN "%TASK_NAME%"
if exist "%ROOT_DIR%\run_hidden.vbs" del /f /q "%ROOT_DIR%\run_hidden.vbs"

echo [OK] Autostart removido.
pause
