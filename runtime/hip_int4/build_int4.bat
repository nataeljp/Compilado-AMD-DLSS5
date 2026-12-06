@echo off
if not exist "D:\AI_Claude\DLSS5-Overlay\bin\runtime\hip_int4" mkdir "D:\AI_Claude\DLSS5-Overlay\bin\runtime\hip_int4"
"C:\Program Files\AMD\ROCm\7.1\bin\clang++.exe" -x hip --cuda-device-only --offload-arch=gfx1201 -nogpuinc -nogpulib -fshort-wchar -O3 "%~dp0ops_int4_gfx12.hip" -o "D:\AI_Claude\DLSS5-Overlay\bin\runtime\hip_int4\ops_int4_gfx12.hsaco"
if errorlevel 1 exit /b 1
echo OK: ops_int4_gfx12.hsaco

for /f "usebackq tokens=*" %%i in (`"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not exist "%~dp0build" mkdir "%~dp0build"
cl /nologo /std:c++20 /O2 /EHsc /MT /LD "%~dp0hip_int4_net.cpp" /Fo:"%~dp0build\\" /Fe:"D:\AI_Claude\DLSS5-Overlay\bin\runtime\hip_int4\hip_int4_net.dll"
if errorlevel 1 exit /b 1
echo OK: hip_int4_net.dll
