@echo off
REM Verify that normal and diagnostic builds are distinct and correct.
REM Does NOT edit any files.
setlocal
set PATH=C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\ucrt64\bin;C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\usr\bin;%PATH%

set INFERNO_ROOT=%~dp0..
pushd "%INFERNO_ROOT%"

set NORMAL=build\qemu-system-aarch64.exe
set DIAG=build-diag\qemu-system-aarch64.exe

echo === Build Separation Verification ===
echo.

REM Check both binaries exist
if not exist "%NORMAL%" (
    echo FAIL: Normal binary not found: %NORMAL%
    echo Run build-normal.bat first.
    exit /b 1
)
if not exist "%DIAG%" (
    echo FAIL: Diagnostic binary not found: %DIAG%
    echo Run build-diagnostic.bat first.
    exit /b 1
)

REM Hash both
for %%H in ("%NORMAL%") do set NORMAL_SIZE=%%~zH
for %%H in ("%DIAG%") do set DIAG_SIZE=%%~zH

echo Normal binary:   %NORMAL% (%NORMAL_SIZE% bytes)
echo Diagnostic binary: %DIAG% (%DIAG_SIZE% bytes)
echo.

REM Check hashes are distinct
powershell -Command ^
    "$n=Get-FileHash 'build\qemu-system-aarch64.exe' -Algorithm SHA256; " ^
    "$d=Get-FileHash 'build-diag\qemu-system-aarch64.exe' -Algorithm SHA256; " ^
    "Write-Output ('Normal hash:   ' + $n.Hash); " ^
    "Write-Output ('Diagnostic hash: ' + $d.Hash); " ^
    "Write-Output ('Distinct: ' + ($n.Hash -ne $d.Hash))"

echo.

REM Check SEP guard string presence
echo Checking SEP guard string...
powershell -Command ^
    "$n=[System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes('build\qemu-system-aarch64.exe')); " ^
    "$d=[System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes('build-diag\qemu-system-aarch64.exe')); " ^
    "$needle='Simulated SEP cannot be used'; " ^
    "Write-Output ('Normal has SEP guard:      ' + ($n.IndexOf($needle) -ge 0)); " ^
    "Write-Output ('Diagnostic has SEP guard:  ' + ($d.IndexOf($needle) -ge 0))"

echo.

REM Check source tree is unchanged (boot.h should have ENABLE_DATA_ENCRYPTION)
echo Checking source tree integrity...
powershell -Command ^
    "$bh=Get-Content 'include\hw\arm\apple-silicon\boot.h' -Raw; " ^
    "$hasDef=$bh -match '#define ENABLE_DATA_ENCRYPTION'; " ^
    "$hasUndef=$bh -match 'TEMPORARILY DISABLED'; " ^
    "Write-Output ('boot.h has ENABLE_DATA_ENCRYPTION: ' + $hasDef); " ^
    "Write-Output ('boot.h has temp disable comment: ' + $hasUndef); " ^
    "if ($hasUndef) { Write-Output 'FAIL: boot.h was permanently edited!' }"

echo.
echo === Verification Complete ===
popd
endlocal
