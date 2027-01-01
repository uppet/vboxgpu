@echo off
setlocal
set "source=%~dp0."
set "helper=%TEMP%\VBoxGPU-%RANDOM%-%RANDOM%"
mkdir "%helper%" || exit /b 1
copy /b "%~dp0Maintenance.exe" "%helper%\Maintenance.exe" >nul || goto failed
cd /d "%helper%" || goto failed
(
 start "" /wait "%helper%\Maintenance.exe" install "%source%" "%~1"
 if errorlevel 1 goto failed
 cd /d "%TEMP%"
 del "%helper%\Maintenance.exe"
 rmdir "%helper%"
 exit /b 0
)
:failed
cd /d "%TEMP%"
del "%helper%\Maintenance.exe" 2>nul
rmdir "%helper%" 2>nul
echo VBoxGPU maintenance failed. Check the package and close running applications.
if /i not "%~1"=="--quiet" pause
exit /b 1
