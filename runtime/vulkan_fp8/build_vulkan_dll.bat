@echo off
for /f "usebackq tokens=*" %%i in (`"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not exist "%~dp0build" mkdir "%~dp0build"
cl /nologo /std:c++20 /O2 /EHsc /MT /LD ^
   /I"D:\AI_Claude\DLSS5-Overlay\runtime\lmxxf\fonte\include" ^
   /I"D:\AI_Claude\DLSS5-Overlay\runtime\vulkan_fp8\src" ^
   /I"C:\VulkanSDK\1.4.357.0\Include" ^
   "D:\AI_Claude\DLSS5-Overlay\runtime\vulkan_fp8\src\vk_device.cpp" ^
   "D:\AI_Claude\DLSS5-Overlay\runtime\vulkan_fp8\src\vk_weights.cpp" ^
   "D:\AI_Claude\DLSS5-Overlay\runtime\vulkan_fp8\src\vk_network.cpp" ^
   "D:\AI_Claude\DLSS5-Overlay\runtime\vulkan_fp8\src\lmxxf_vulkan.cpp" ^
   /Fe:"D:\AI_Claude\DLSS5-Overlay\bin\runtime\lmxxf_vulkan.dll" ^
   /Fo:"%~dp0build\\" ^
   /link /LIBPATH:"C:\VulkanSDK\1.4.357.0\Lib" vulkan-1.lib d3d12.lib dxgi.lib d3dcompiler.lib
