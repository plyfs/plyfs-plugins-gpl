@echo off
REM Build wrap_dwarfs.dll with MSVC
REM Requires: Visual Studio 2022+ with "Desktop development with C++"

if not defined DWARFS_ROOT set "DWARFS_ROOT=%~dp0..\..\..\dwarfs"
set "SRC_DIR=%~dp0."
set "OUT_DIR=%~dp0..\.."

REM Find MSVC compiler via vcvarsall
if defined VCINSTALLDIR goto :compile

REM Try to find vcvarsall.bat in common locations
set VSWHERE="%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist %VSWHERE% (
    for /f "usebackq tokens=*" %%i in (`%VSWHERE% -latest -property installationPath`) do (
        set VSINST=%%i
    )
)
if defined VSINST (
    call "%VSINST%\VC\Auxiliary\Build\vcvarsall.bat" x64
    goto :compile
)

REM Fallback: try common paths
call "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" x64 2>nul && goto :compile
call "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" x64 2>nul && goto :compile
call "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvarsall.bat" x64 2>nul && goto :compile

echo ERROR: Cannot find Visual Studio. Please run from a Developer Command Prompt.
exit /b 1

:compile
echo === Compiling wrap_dwarfs.dll ===
cl.exe /nologo /O2 /EHsc /MD /DWIN32 /DNDEBUG /I"%DWARFS_ROOT%\include" /I"%SRC_DIR%" /c "%SRC_DIR%\wrap_dwarfs.cpp" /Fo"%OUT_DIR%\wrap_dwarfs.obj"
if %ERRORLEVEL% neq 0 exit /b %ERRORLEVEL%

link.exe /nologo /DLL /OUT:"%OUT_DIR%\wrap_dwarfs.dll" "%OUT_DIR%\wrap_dwarfs.obj" "%DWARFS_ROOT%\lib\dwarfs_reader.lib" "%DWARFS_ROOT%\lib\dwarfs_common.lib"
if %ERRORLEVEL% neq 0 exit /b %ERRORLEVEL%

echo === Success ===
echo Output: %OUT_DIR%\wrap_dwarfs.dll
dir "%OUT_DIR%\wrap_dwarfs.dll"
