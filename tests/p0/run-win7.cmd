@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "OUT=\\VBOXSVR\vgr%~1"
if not exist "%OUT%\" exit /b 10
set "work=%TEMP%\vgp0-%RANDOM%-%RANDOM%"
mkdir "%work%" || goto :copyfailed
for %%F in (d3d11.dll dxgi.dll d3dcompiler_47.dll vulkan-1.dll vbox_vulkan.dll vbox_icd.json dx11_resize_test.exe) do (
    copy /b "%~dp0%%F" "%work%\%%F" >nul || goto :copyfailed
    fc /b "%~dp0%%F" "%work%\%%F" >nul || goto :copyfailed
)
cd /d "%work%" || goto :copyfailed
ver > "%OUT%\version.log"
echo %CD% >> "%OUT%\version.log"
set "VK_ICD_FILENAMES=%CD%\vbox_icd.json"
set "VK_DRIVER_FILES="
set "VK_LOADER_LAYERS_DISABLE=*"
set "VBOXGPU_ICD_LOG=%CD%\icd.log"
set "VBOX_GPU_HOST=10.0.2.2"
set "VBOX_GPU_PORT=19837"
set "VBOXGPU_CHECK_FRAMES=1"
set "VBOXGPU_TEST_RESIZE_FAIL="
set "DXVK_LOG_PATH=%CD%"
dx11_resize_test.exe 24 30 > "%OUT%\test.log" 2>&1
set "rc=%ERRORLEVEL%"
for %%F in (*.log) do copy /y "%%F" "%OUT%\" >nul
>"%OUT%\exit.tmp" echo %rc%
move /y "%OUT%\exit.tmp" "%OUT%\exit.txt" >nul
exit /b %rc%
:copyfailed
> "%OUT%\exit.txt" echo 11
exit /b 11
