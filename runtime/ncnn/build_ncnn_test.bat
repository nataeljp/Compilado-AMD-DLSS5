@echo off
set NCNN_DIR=%~dp0ncnn-20261020-windows-vs2022-shared\x64
copy /Y "%NCNN_DIR%\bin\ncnn.dll" "D:\AI_Claude\DLSS5-Overlay\bin\runtime\ncnn\ncnn.dll" >nul
for /f "usebackq tokens=*" %%i in (`"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not exist "%~dp0build" mkdir "%~dp0build"
copy /Y "%NCNN_DIR%\bin\ncnn.dll" "%~dp0build\ncnn.dll" >nul
cl /nologo /std:c++20 /O2 /MD /EHsc /I"%NCNN_DIR%\include" /I"C:\VulkanSDK\1.4.357.0\Include" "%~dp0test_ncnn_span.cpp" /Fo"%~dp0build\\" /Fe:"%~dp0build\test_ncnn_span.exe" /link "%NCNN_DIR%\lib\ncnn.lib" /LIBPATH:"C:\VulkanSDK\1.4.357.0\Lib" vulkan-1.lib
if errorlevel 1 exit /b 1
"%~dp0build\test_ncnn_span.exe"
