@echo off
rem Builds the Resolve PathMap Helper (core library + helper exe) with MSVC.
rem Note: the VS path holds "(x86)"; keep %VS% out of parenthesised ( ) blocks,
rem or the ")" inside it closes the block and cmd errors with "\Microsoft ...".
setlocal
cd /d "%~dp0"
set "VS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VS%" goto no_vs
call "%VS%" >nul

if not exist bin   mkdir bin
if not exist build mkdir build

echo Building core library...
cl /nologo /LD /EHsc /O2 /W3 /DUNICODE /D_UNICODE /Fo"build\\" src\core.cpp /Fe"bin\fl_pathmap_core.dll" /link ole32.lib
if errorlevel 1 goto fail

echo Building helper exe...
cl /nologo /EHsc /O2 /W3 /DUNICODE /D_UNICODE /Fo"build\\" src\app.cpp /Fe"bin\fl_pathmap.exe" /link psapi.lib
if errorlevel 1 goto fail

echo.
echo Done. Binaries in: %~dp0bin
endlocal
exit /b 0

:no_vs
echo Visual Studio 2022 Build Tools not found at:
echo   %VS%
endlocal
exit /b 1

:fail
echo Build failed.
endlocal
exit /b 1
