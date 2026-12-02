@echo off
setlocal enabledelayedexpansion

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VCVARS="
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvarsall.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvarsall.bat"
    )
)
if not defined VCVARS (
    echo ERROR: Visual Studio with C/C++ x86 build tools was not found.
    exit /b 1
)

call "%VCVARS%" x86
if errorlevel 1 exit /b 1

if not exist build mkdir build
cl /nologo /O2 /W4 /MT /LD src\dinput8_proxy.c src\dinput8.def /Fe:build\dinput8.dll /Fo:build\ /link /OUT:build\dinput8.dll /IMPLIB:build\dinput8.lib kernel32.lib
if errorlevel 1 exit /b 1

copy /Y TimeShiftCPUFix.ini build\TimeShiftCPUFix.ini >nul

cl /nologo /O2 /W4 /MT src\test_cpu_fix.c /Fe:build\test_cpu_fix.exe /Fo:build\ /link build\dinput8.lib kernel32.lib
if errorlevel 1 exit /b 1

echo.
echo Build succeeded: build\dinput8.dll
echo Running 32-bit verification harness...
build\test_cpu_fix.exe
