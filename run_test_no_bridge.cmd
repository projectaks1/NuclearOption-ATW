@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if %errorlevel% neq 0 exit /b %errorlevel%

set "CMAKE=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "ROOT=%~dp0reflex2warp"
set "BUILD=%ROOT%\build"
set "OBJDIR=%~dp0test_obj"
if not exist "%OBJDIR%" mkdir "%OBJDIR%"

echo === REBUILDING reflex2warp.addon64 ===
"%CMAKE%" --build "%BUILD%" --target reflex2warp
if %errorlevel% neq 0 exit /b %errorlevel%

echo === COMPILING AND RUNNING test_no_bridge.exe ===
cl /nologo /std:c++17 /EHsc /O2 /MT /Z7 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DUNICODE /D_UNICODE ^
  /I"%~dp0." ^
  /I"%~dp0shared" ^
  /I"%ROOT%\src" ^
  /I"%ROOT%\third_party\reshade\include" ^
  /I"%ROOT%\third_party\imgui" ^
  "%~dp0test_no_bridge.cpp" ^
  "%ROOT%\src\no_bridge.cpp" ^
  "%ROOT%\src\settings.cpp" ^
  /Fe:"%~dp0test_no_bridge.exe" ^
  /Fo:"%OBJDIR%\\" ^
  /link mincore.lib
if %errorlevel% neq 0 exit /b %errorlevel%

"%~dp0test_no_bridge.exe"
if %errorlevel% neq 0 exit /b %errorlevel%

echo TEST_NO_BRIDGE_OK

