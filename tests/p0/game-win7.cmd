@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "out=\\VBOXSVR\vgo@TAG@"
if not exist "%out%\" exit /b 1
set "work=%TEMP%\vg-app-@TAG@"
mkdir "%work%" || goto failed
cd /d "%work%" || goto failed
> "%out%\path.txt" echo %CD%
if "@GAME@"=="heaven" (
 xcopy /e /i /q /y "C:\Apps\Heaven Benchmark 4.0" . >"%out%\copy.log" || goto failed
 cd bin || goto failed
 if not exist Heaven.exe goto failed
) else (
 for %%d in (MonoBleedingEdge ULTRAKILL_Data Saves) do if exist "C:\moded\ultrakill\%%d" (
  xcopy /e /i /q /y "C:\moded\ultrakill\%%d" "%%d" >>"%out%\copy.log" || goto failed
 )
 for %%f in (ULTRAKILL.exe UnityPlayer.dll UnityCrashHandler64.exe) do copy /y /b "C:\moded\ultrakill\%%f" . >>"%out%\copy.log" || goto failed
)
for %%f in ("%~dp0*.dll" "%~dp0vbox_icd.json") do (
 copy /y /b "%%~f" . >>"%out%\copy.log" || goto failed
 fc /b "%%~f" "%%~nxf" >nul || goto failed
)
set "VG_LAB_DIR="
if exist "%~dp0lab\VgLab.dll" (
 fc /b "ULTRAKILL_Data\Managed\Assembly-CSharp.dll" "%~dp0lab\original.bin" >nul || goto mismatch
 for %%f in (VgLab.dll Assembly-CSharp.dll) do (
  copy /y /b "%~dp0lab\%%f" "ULTRAKILL_Data\Managed\%%f" >nul || goto failed
  fc /b "ULTRAKILL_Data\Managed\%%f" "%~dp0lab\%%f" >nul || goto failed
 )
 set "VG_LAB_DIR=%out%\lab"
)
del /q *.log 2>nul
set "VK_ICD_FILENAMES=%CD%\vbox_icd.json"
set "VK_DRIVER_FILES="
set "VK_LOADER_LAYERS_DISABLE=*"
set "DXVK_LOG_PATH=%CD%"
set "VBOXGPU_ICD_LOG=%CD%\icd.log"
set "VBOXGPU_BULK_DIR=%out%"
set "VBOXGPU_DXVK_BATCH=1"
set "VBOXGPU_BLIT_STATS=1"
set "VBOX_GPU_HOST=10.0.2.2"
set "VBOX_GPU_PORT=19837"
set "DXVK_FRAME_RATE=60"
set "VBOXGPU_WIN7_BASIC=@BASIC@"
set "VBOXGPU_OVERLAY=@OVERLAY@"
> "%out%\ready" echo %CD%
if "@GAME@"=="heaven" (
 Heaven.exe -data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -sound_app openal -video_app direct3d11 -video_mode -1 -video_width 1280 -video_height 720 -video_fullscreen 0 -extern_define RELEASE
) else (
 ULTRAKILL.exe -force-d3d11 -screen-fullscreen 0 -screen-width 1280 -screen-height 720 -logFile "%CD%\unity.log"
)
set "rc=%ERRORLEVEL%"
for %%f in (*.log log.html) do if exist "%%f" copy /y "%%f" "%out%\" >nul
if exist Saves (
 xcopy /e /i /q /y Saves "%out%\Saves" >nul || goto failed
)
cd /d "%TEMP%" || goto failed
if exist "%work%\bin\Heaven.exe" rmdir /s /q "%work%"
if exist "%work%\ULTRAKILL.exe" rmdir /s /q "%work%"
goto finish
:mismatch
> "%out%\lab-error.txt" echo Assembly-CSharp.dll mismatch
:failed
set "rc=11"
:finish
> "%out%\exit.tmp" echo %rc%
move /y "%out%\exit.tmp" "%out%\exit.txt" >nul
exit /b %rc%
