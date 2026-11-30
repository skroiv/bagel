# Builds bagel.exe with LLVM-MinGW (winget: MartinStorsjo.LLVM-MinGW.UCRT)
# -test builds and runs the self-check instead (exit code = failed checks).
param([string]$out = 'build/bagel.exe', [switch]$test)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$cxx = Get-Command clang++ -ErrorAction SilentlyContinue
if (-not $cxx) {
    $pkg = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Directory -Filter 'MartinStorsjo.LLVM-MinGW*' | Select-Object -First 1
    if (-not $pkg) { throw 'clang++ not found. Install it with: winget install MartinStorsjo.LLVM-MinGW.UCRT' }
    $bin = (Get-ChildItem $pkg.FullName -Recurse -Filter clang++.exe | Select-Object -First 1).DirectoryName
    $env:PATH = "$bin;$env:PATH"
}

New-Item -ItemType Directory -Force build | Out-Null
windres src/app.rc -O coff -o build/app.res
if ($LASTEXITCODE) { exit $LASTEXITCODE }

$extra = @()
if ($test) { $out = 'build/bagel-test.exe'; $extra = @('-DBAGEL_SELFTEST') }

# -Oz + LTO + per-function sections and --gc-sections drop unused code from the static CRT/libc++
# (about a third of the exe; -Oz -flto alone save ~36 KB over -Os). See also the __cxa_demangle stub in main.cpp.
clang++ -std=c++17 -Oz -flto -s -municode -mwindows -static -fno-exceptions -fno-rtti `
    -ffunction-sections -fdata-sections -Wall -Wno-unused-function @extra `
    src/main.cpp build/app.res -o $out '-Wl,--gc-sections' `
    -lole32 -loleaut32 -luuid -lcomctl32 -lshell32 -lshlwapi -lmfplat -lmfuuid -luxtheme -ldwmapi -lpropsys -lgdiplus
if ($LASTEXITCODE) { exit $LASTEXITCODE }

if ($test) {
    $p = Start-Process $out -Wait -PassThru
    Remove-Item $out   # rebuilt on every -test run; no need to keep it around
    if ($p.ExitCode) { "Self-check FAILED: $($p.ExitCode) check(s)"; exit 1 }
    'Self-check passed'
    exit 0
}

$size = (Get-Item $out).Length / 1KB
"Built $out ({0:N0} KB)" -f $size
