@echo off
setlocal
set "dest=%LOCALAPPDATA%\VBoxGPU\Manager"
pushd "%~dp0" || goto failed
if /i "%CD%"=="%dest%" goto shortcut
if not exist "%dest%" mkdir "%dest%" || goto failed
if exist "%dest%\VBoxGPU.Host.exe" (
 tasklist /fi "imagename eq VBoxGPU.Host.exe" /nh | findstr /i /c:"VBoxGPU.Host.exe" >nul && goto failed
)
for %%f in (VBoxGPU.Host.exe vbox_host_server.exe runtime.id README.md) do copy /b /y "%%f" "%dest%\%%f" >nul || goto failed
xcopy ".\Guest" "%dest%\Guest\" /e /i /y /q >nul
if errorlevel 1 goto failed
:shortcut
popd
cd /d "%dest%"
start "" /wait "%dest%\VBoxGPU.Host.exe" --shortcut
if errorlevel 1 goto failed
if /i not "%~1"=="--quiet" start "" "%dest%\VBoxGPU.Host.exe"
exit /b 0
:failed
echo Close VBoxGPU Host and retry. Check the installation folder and the desktop shortcut.
if /i not "%~1"=="--quiet" pause
exit /b 1
