@echo off
setlocal
cd /d "%~dp0"
where cl.exe >nul 2>&1
if not errorlevel 1 goto build
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto missing
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT goto missing
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1
:build
cl.exe /nologo /W4 /EHsc /O2 /std:c++17 probe.cpp /Fe:probe.exe /link d3d12.lib dxgi.lib d3dcompiler.lib onecore.lib
exit /b %errorlevel%
:missing
echo Visual Studio C++ Build Tools and a recent Windows SDK are required.
exit /b 1
