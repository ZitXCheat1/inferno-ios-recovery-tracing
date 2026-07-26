$env:PATH = "C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\ucrt64\bin;C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\usr\bin;" + $env:PATH

$buildDir = "C:\Users\IShowVexo\Desktop\BUSSNISES\IOSEmulator\tools\external\Inferno\build-diag"
$ccJson = Get-Content "$buildDir\compile_commands.json" -Raw | ConvertFrom-Json

$targets = @(
    "*inferno-pc-probe.c",
    "*inferno-pc-probe-helper.c",
    "*translate-a64.c",
    "*t8030.c",
    "*inferno-ramdisk-probe.c"
)

foreach ($pattern in $targets) {
    $entry = $ccJson | Where-Object { $_.file -like $pattern } | Select-Object -First 1
    if ($null -eq $entry) {
        Write-Host "NOT FOUND: $pattern"
        continue
    }
    
    # Replace "cc" with full path
    $cmd = $entry.command -replace '^"cc"', '"C:\Users\IShowVexo\scoop\apps\msys2\2026-06-11\ucrt64\bin\cc.exe"'
    
    Write-Host "=== Compiling: $($entry.file) ==="
    
    # Write to a temp .cmd file and run it with full Windows cmd path
    $tempBat = "$buildDir\_temp_compile.cmd"
    $fullCmd = "cd /d `"$buildDir`" && $cmd"
    Set-Content -Path $tempBat -Value $fullCmd -Encoding ASCII
    
    & "C:\WINDOWS\system32\cmd.exe" /c $tempBat 2>&1 | Select-Object -Last 5
    if ($LASTEXITCODE -ne 0) {
        Write-Host "FAILED: $($entry.file)"
        exit 1
    }
    Write-Host "OK: $($entry.file)"
}

Write-Host ""
Write-Host "=== All changed files compiled ==="
