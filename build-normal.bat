@echo off
REM Build the normal (production) Inferno QEMU binary.
REM Does NOT edit any tracked source files.
REM Output: build\qemu-system-aarch64.exe
setlocal
set PATH=C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\ucrt64\bin;C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\usr\bin;%PATH%

set INFERNO_ROOT=%~dp0..
pushd "%INFERNO_ROOT%"

REM Touch qemu-version.h to force ninja to relink (proven bypass for stale regen)
touch scripts\qemu-version.h 2>nul

echo [build-normal] Building normal binary (ENABLE_DATA_ENCRYPTION enabled)...
ninja -j8 qemu-system-aarch64.exe
if %ERRORLEVEL% neq 0 (
    echo [build-normal] BUILD FAILED
    exit /b 1
)

echo [build-normal] Build complete.
echo [build-normal] Binary: build\qemu-system-aarch64.exe
for %%H in (build\qemu-system-aarch64.exe) do echo [build-normal] Size: %%~zH bytes

popd
endlocal
