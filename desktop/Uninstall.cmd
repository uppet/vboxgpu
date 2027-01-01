@echo off
setlocal
set "helper=%TEMP%\VBoxGPU-%RANDOM%-%RANDOM%"
mkdir "%helper%" || exit /b 1
copy /b "%~dp0Maintenance.exe" "%helper%\Maintenance.exe" >nul || exit /b 1
cd /d "%TEMP%" || exit /b 1
rem Leave the batch file before removing its directory. Preserve the result for CALL.
(goto) 2>nul & (
 start "" /wait "%helper%\Maintenance.exe" remove "%~dp0." "%~1"
 if errorlevel 1 (
  del "%helper%\Maintenance.exe"
  rmdir "%helper%"
  "%ComSpec%" /d /c exit 1
 ) else (
  del "%helper%\Maintenance.exe"
  rmdir "%helper%"
  "%ComSpec%" /d /c exit 0
 )
)
