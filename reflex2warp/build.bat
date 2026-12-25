@echo off
rem Builds the Reflex2Warp ReShade add-on with MSVC + CMake + Ninja.
rem   build.bat            -> bin\reflex2warp.addon64 and bin\reflex2warp_input.exe
rem   build.bat --check    -> also run frame generation and GPU shader checks
rem   build.bat <folder>   -> the same files in <folder>
rem Needs Visual Studio 2022 (or Build Tools) with "Desktop development with C++" and the
rem "C++ CMake tools for Windows" component, plus Git. The first build fetches into deps\:
rem   - MinHook (BSD-2-Clause), pinned to commit 6c159f4e551edaff1bc00b4dd267fa53bfabca74
rem   - the NGX SDK headers (NVIDIA's licence) from NVIDIA's public Streamline repository, tag v2.12.0.
rem     Only external/ngx-sdk/include is checked out; no NVIDIA file is kept in this repository.
setlocal

set "DEPS=%~dp0deps"
where git >nul 2>nul || (echo Git was not found. Install Git for Windows. & exit /b 1)

set "STREAMLINE=%DEPS%\Streamline"
if not exist "%STREAMLINE%\external\ngx-sdk\include\nvsdk_ngx_defs.h" (
    echo Fetching the NGX SDK headers from NVIDIA's Streamline repository ...
    if exist "%STREAMLINE%" rmdir /s /q "%STREAMLINE%"
    git clone --quiet --depth 1 --branch v2.12.0 --filter=blob:none --sparse -c advice.detachedHead=false https://github.com/NVIDIA-RTX/Streamline.git "%STREAMLINE%" || exit /b 1
    git -C "%STREAMLINE%" sparse-checkout set external/ngx-sdk/include || exit /b 1
)

set "MINHOOK=%DEPS%\minhook"
if not exist "%MINHOOK%\include\MinHook.h" (
    echo Fetching MinHook ...
    if exist "%MINHOOK%" rmdir /s /q "%MINHOOK%"
    git init --quiet "%MINHOOK%" || exit /b 1
    git -C "%MINHOOK%" remote add origin https://github.com/TsudaKageyu/minhook.git || exit /b 1
    git -C "%MINHOOK%" fetch --quiet --depth 1 origin 6c159f4e551edaff1bc00b4dd267fa53bfabca74 || exit /b 1
    git -C "%MINHOOK%" -c advice.detachedHead=false checkout --quiet FETCH_HEAD || exit /b 1
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo Visual Studio was not found. Install Visual Studio 2022 or its Build Tools with the C++ workload.
    exit /b 1
)
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo No Visual Studio installation with the C++ tools was found.
    exit /b 1
)
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

set "OUT=%~1"
if /i "%~1"=="--check" set "OUT="
if "%OUT%"=="" set "OUT=%~dp0bin"
set "BUILD=%~dp0build"

cmake -S "%~dp0." -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="%OUT%" -DCMAKE_LIBRARY_OUTPUT_DIRECTORY="%OUT%" || exit /b 1
cmake --build "%BUILD%" || exit /b 1
if /i "%~1"=="--check" (
    cmake --build "%BUILD%" --target check || exit /b 1
)
echo.
echo Built %OUT%\reflex2warp.addon64 and %OUT%\reflex2warp_input.exe
