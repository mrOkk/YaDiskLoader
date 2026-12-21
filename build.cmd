@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%I"
)
if not defined VSINSTALL (
    >&2 echo Visual Studio Build Tools with MSVC x64 and a Windows SDK are required.
    exit /b 1
)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

pushd "%~dp0"
if errorlevel 1 exit /b 1
if not exist build mkdir build
if not exist build (
    popd
    exit /b 1
)
rc /nologo /fo build\ui.res src\ui.rc
if errorlevel 1 (
    popd
    exit /b 1
)
cl /nologo /std:c++20 /utf-8 /EHsc /W4 /O1 /MT /DUNICODE /D_UNICODE ^
    /DNOMINMAX /Ithird_party /Fobuild\ /Febuild\YandexLoader.exe ^
    src\main.cpp src\app_support.cpp src\settings.cpp src\disk.cpp build\ui.res ^
    /link /SUBSYSTEM:WINDOWS /MACHINE:X64 /MANIFEST:EMBED ^
    user32.lib gdi32.lib ole32.lib comctl32.lib uuid.lib winhttp.lib shell32.lib
set "BUILD_EXIT=%ERRORLEVEL%"
popd
exit /b %BUILD_EXIT%
