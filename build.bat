@echo off
rem ============================================================
rem  build.bat - build NG4 Guard HUD (MSVC x64)
rem  Works with VS2015/2017/2019/2022 + any Windows 10/11 SDK.
rem  Sets INCLUDE/LIB directly (no vcvarsall, no reg.exe needed).
rem ============================================================
setlocal enabledelayedexpansion

rem ---- already inside a configured toolchain (CI, VS developer prompt) ----
if defined INCLUDE if defined LIB (
    where cl >nul 2>&1
    if not errorlevel 1 goto :build
)

rem ---- locate MSVC (edit the list if yours is elsewhere) ----
set "VCDIR="
for %%v in (
  "C:\Program Files\Microsoft Visual Studio\2022\Community\VC"
  "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC"
  "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC"
  "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC"
  "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC"
  "C:\Program Files (x86)\Microsoft Visual Studio 14.0\VC"
) do if not defined VCDIR if exist "%%~v\bin\amd64\cl.exe" set "VCDIR=%%~v"

set "KITS=C:\Program Files (x86)\Windows Kits\10"
set "SDKINC=%KITS%\Include"
set "SDKLIB=%KITS%\Lib"

if not defined VCDIR goto :novc
if not exist "%SDKINC%" goto :nosdk

rem pick newest SDK version by name (descending)
set "SDKVER="
for /f "delims=" %%d in ('dir /b /ad /o-n "%SDKINC%" 2^>nul') do if not defined SDKVER set "SDKVER=%%d"
if not defined SDKVER goto :nosdk

set "PATH=%VCDIR%\bin\amd64;%PATH%"
set "INCLUDE=%VCDIR%\include;%SDKINC%\%SDKVER%\ucrt;%SDKINC%\%SDKVER%\shared;%SDKINC%\%SDKVER%\um"
set "LIB=%VCDIR%\lib\amd64;%SDKLIB%\%SDKVER%\ucrt\x64;%SDKLIB%\%SDKVER%\um\x64"

:build
cd /d "%~dp0"

cl /nologo /O2 /MT /EHsc /DUNICODE /D_UNICODE /W3 /utf-8 src\guard_hud.c /TP ^
   /Fo:src\ /link /SUBSYSTEM:WINDOWS /OUT:NG4GuardHUD.exe ^
   user32.lib gdi32.lib gdiplus.lib shell32.lib
if errorlevel 1 goto :badbuild

del /q src\guard_hud.obj >nul 2>&1
echo.
if defined SDKVER (echo [OK] NG4GuardHUD.exe  ^(SDK %SDKVER%^)) else (echo [OK] NG4GuardHUD.exe)
exit /b 0

:novc
echo [!] cl.exe not found. Edit the VCDIR list in build.bat to point at your VC folder.
exit /b 1

:nosdk
echo [!] Windows SDK not found under: %SDKINC%
exit /b 1

:badbuild
echo.
echo [!] BUILD FAILED
exit /b 1
