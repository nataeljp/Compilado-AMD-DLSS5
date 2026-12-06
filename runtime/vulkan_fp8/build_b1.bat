@echo off
C:\Users\natael\AppData\Local\Programs\Python\Python312\python.exe "%~dp0shaders\gen_fp8_spv.py"
if errorlevel 1 exit /b 1
for /f "usebackq tokens=*" %%i in (`"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not exist "%~dp0build" mkdir "%~dp0build"
cl /nologo /std:c++20 /O2 /EHsc /I"%~dp0src" /I"C:\VulkanSDK\1.4.357.0\Include" "%~dp0src\vk_device.cpp" "%~dp0src\vk_weights.cpp" "%~dp0src\test_b1.cpp" /Fo"%~dp0build\\" /Fe:"%~dp0build\test_b1.exe" /link /LIBPATH:"C:\VulkanSDK\1.4.357.0\Lib" vulkan-1.lib d3d12.lib dxgi.lib
if errorlevel 1 exit /b 1
"%~dp0build\test_b1.exe"
