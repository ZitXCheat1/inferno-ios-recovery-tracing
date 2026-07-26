@echo off
REM Build the normal (production) Inferno QEMU binary.
REM Does NOT edit any tracked source files.
REM Output: build\qemu-system-aarch64.exe
setlocal enabledelayedexpansion

REM Resolve the Inferno root from this script's OWN location (this script
REM lives directly at the Inferno repo root) -- no hardcoded username, no
REM machine-specific absolute path.
set "INFERNO_ROOT=%~dp0"
if "%INFERNO_ROOT:~-1%"=="\" set "INFERNO_ROOT=%INFERNO_ROOT:~0,-1%"

where gcc >nul 2>nul
if errorlevel 1 (
    set "MSYS2_ROOT="
    for /d %%D in ("%USERPROFILE%\scoop\apps\msys2\*") do set "MSYS2_ROOT=%%D"
    if defined MSYS2_ROOT (
        set "PATH=!MSYS2_ROOT!\ucrt64\bin;!MSYS2_ROOT!\usr\bin;%PATH%"
    ) else (
        echo [build-normal] WARNING: gcc not found on PATH and no scoop MSYS2 install detected under "%USERPROFILE%\scoop\apps\msys2". Proceeding; ninja will fail if a toolchain truly isn't available.
    )
)

set "NORMAL_BUILD=%INFERNO_ROOT%\build"

if not exist "%NORMAL_BUILD%\build.ninja" (
    echo [build-normal] ERROR: "%NORMAL_BUILD%\build.ninja" not found.
    echo [build-normal] This wrapper does not auto-configure. Set up the normal
    echo [build-normal] build directory first, then re-run this script.
    exit /b 1
)

REM Touch qemu-version.h to force ninja to relink (proven bypass for stale regen)
touch "%INFERNO_ROOT%\scripts\qemu-version.h" 2>nul

echo [build-normal] Building normal binary (ENABLE_DATA_ENCRYPTION enabled)...
ninja -C "%NORMAL_BUILD%" -j8 qemu-system-aarch64.exe
set "NINJA_EXIT=%ERRORLEVEL%"
if not "%NINJA_EXIT%"=="0" (
    echo [build-normal] BUILD FAILED ^(ninja exit code %NINJA_EXIT%^)
    exit /b %NINJA_EXIT%
)

set "BINARY=%NORMAL_BUILD%\qemu-system-aarch64.exe"
if not exist "%BINARY%" (
    echo [build-normal] ERROR: ninja reported success but "%BINARY%" does not exist.
    exit /b 1
)

echo [build-normal] Build complete.
echo [build-normal] Binary: %BINARY%
for %%H in ("%BINARY%") do echo [build-normal] Size: %%~zH bytes

set "SHA256="
for /f "skip=1 tokens=*" %%S in ('certutil -hashfile "%BINARY%" SHA256 2^>nul') do (
    if not defined SHA256 set "SHA256=%%S"
)
if defined SHA256 (
    set "SHA256=!SHA256: =!"
    echo [build-normal] SHA-256: !SHA256!
) else (
    echo [build-normal] WARNING: could not compute SHA-256 ^(certutil unavailable or failed^)
)

endlocal
exit /b 0
