@echo off
setlocal
set "dest=%LOCALAPPDATA%\VBoxGPU\Tools"
pushd "%~dp0" || goto failed
if not exist "%dest%" mkdir "%dest%" || goto failed
if not exist "%dest%\VBoxGPU.exe" goto install
start "" /wait "%dest%\VBoxGPU.exe" recover
if errorlevel 1 goto failed
:install
for %%d in (x86 x64 licenses) do (
 xcopy ".\%%d" "%dest%\%%d\" /e /i /y /q >nul
 if errorlevel 1 goto failed
)
for %%f in (runtime.txt VBoxGPU.exe) do copy /b /y "%%f" "%dest%\%%f" >nul || goto failed
popd
cd /d "%dest%"
start "" /wait "%dest%\VBoxGPU.exe" setup
if errorlevel 1 goto failed
if /i not "%~1"=="--quiet" start "" "%dest%\VBoxGPU.exe"
exit /b 0
:failed
echo VBoxGPU setup failed. Close all apps and Guest Tools. Check %%LOCALAPPDATA%%\VBoxGPU\Guest\desktop.log
if /i not "%~1"=="--quiet" pause
exit /b 1
