@echo off
REM Build the diagnostic Inferno QEMU binary (no ENABLE_DATA_ENCRYPTION).
REM Uses a SEPARATE, pre-configured build directory (build-diag/) to avoid
REM contaminating the normal build. Does NOT edit any tracked source files.
REM Does NOT run meson setup -- if build-diag/build.ninja is missing, this
REM fails with a clear message instead of guessing at a reconfigure.
REM Output: build-diag\qemu-system-aarch64.exe
setlocal enabledelayedexpansion

REM Resolve the Inferno root from this script's OWN location (this script
REM lives directly at the Inferno repo root) -- no hardcoded username, no
REM machine-specific absolute path. %~dp0 always ends in a backslash;
REM strip it for clean path joins below.
set "INFERNO_ROOT=%~dp0"
if "%INFERNO_ROOT:~-1%"=="\" set "INFERNO_ROOT=%INFERNO_ROOT:~0,-1%"

REM Locate an MSYS2 UCRT64 toolchain without hardcoding a username or a
REM specific MSYS2 release directory: skip entirely if gcc is already on
REM PATH, otherwise search the current user's scoop install.
where gcc >nul 2>nul
if errorlevel 1 (
    set "MSYS2_ROOT="
    for /d %%D in ("%USERPROFILE%\scoop\apps\msys2\*") do set "MSYS2_ROOT=%%D"
    if defined MSYS2_ROOT (
        set "PATH=!MSYS2_ROOT!\ucrt64\bin;!MSYS2_ROOT!\usr\bin;%PATH%"
    ) else (
        echo [build-diag] WARNING: gcc not found on PATH and no scoop MSYS2 install detected under "%USERPROFILE%\scoop\apps\msys2". Proceeding; ninja will fail if a toolchain truly isn't available.
    )
)

set "DIAG_BUILD=%INFERNO_ROOT%\build-diag"

if not exist "%DIAG_BUILD%\build.ninja" (
    echo [build-diag] ERROR: "%DIAG_BUILD%\build.ninja" not found.
    echo [build-diag] This wrapper does not auto-configure. Set up the diagnostic
    echo [build-diag] build directory first ^(meson setup "%DIAG_BUILD%" --cross-file ...^),
    echo [build-diag] then re-run this script.
    exit /b 1
)

REM Touch the version header to force ninja to relink (proven bypass for
REM stale regen -- see build-normal.bat's identical step).
touch "%INFERNO_ROOT%\scripts\qemu-version.h" 2>nul

echo [build-diag] Building diagnostic binary...
ninja -C "%DIAG_BUILD%" -j8 qemu-system-aarch64.exe
set "NINJA_EXIT=%ERRORLEVEL%"
if not "%NINJA_EXIT%"=="0" (
    echo [build-diag] BUILD FAILED ^(ninja exit code %NINJA_EXIT%^)
    exit /b %NINJA_EXIT%
)

set "BINARY=%DIAG_BUILD%\qemu-system-aarch64.exe"
if not exist "%BINARY%" (
    echo [build-diag] ERROR: ninja reported success but "%BINARY%" does not exist.
    exit /b 1
)

echo [build-diag] Build complete.
echo [build-diag] Binary: %BINARY%
for %%H in ("%BINARY%") do echo [build-diag] Size: %%~zH bytes

set "SHA256="
for /f "skip=1 tokens=*" %%S in ('certutil -hashfile "%BINARY%" SHA256 2^>nul') do (
    if not defined SHA256 set "SHA256=%%S"
)
if defined SHA256 (
    set "SHA256=!SHA256: =!"
    echo [build-diag] SHA-256: !SHA256!
) else (
    echo [build-diag] WARNING: could not compute SHA-256 ^(certutil unavailable or failed^)
)

endlocal
exit /b 0
