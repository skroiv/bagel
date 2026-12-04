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

# Size rules, checked before compiling (see the block after the includes in main.cpp): each of these
# either links libc++'s prebuilt library code (~50 KB) or stamps out another copy of an algorithm.
$banned = @(
    @{ Pattern = '\bstd::(sort|stable_sort|partial_sort|nth_element)\s*\('; Use = 'SortIds' },
    @{ Pattern = '\b(unordered_map|unordered_set|unordered_multimap|unordered_multiset)\b'; Use = 'HashIndex' },
    @{ Pattern = '\bstd::to_w?string\s*\('; Use = 'Num' },
    @{ Pattern = '\bstd::sto(i|l|ll|ul|ull|f|d|ld)\s*\('; Use = '_wtoi (or wcstol)' }
)
$broken = foreach ($rule in $banned) {
    Select-String -Path src/main.cpp -Pattern $rule.Pattern | Where-Object { $_.Line -notmatch '^\s*//' } |
        ForEach-Object { "  src/main.cpp:$($_.LineNumber): $($_.Line.Trim())`n    -> use $($rule.Use) instead" }
}
if ($broken) {
    'Size rule broken (see the block after the includes in main.cpp):'
    $broken
    exit 1
}

# -Oz + LTO + per-function sections and --gc-sections drop unused code from the static CRT/libc++
# (-Oz -flto alone save ~36 KB over -Os). See the "keeping libc++'s prebuilt library code out" block in main.cpp.
clang++ -std=c++17 -Oz -flto -s -municode -mwindows -static -fno-exceptions -fno-rtti -fno-threadsafe-statics `
    -ffunction-sections -fdata-sections -Wall -Wno-unused-function @extra `
    src/main.cpp build/app.res -o $out '-Wl,--gc-sections' '-Wl,-Map=build/bagel.map' `
    -lole32 -loleaut32 -luuid -lcomctl32 -lshell32 -lshlwapi -lmfplat -lmfuuid -luxtheme -ldwmapi -lpropsys -lgdiplus -lwinhttp
if ($LASTEXITCODE) { exit $LASTEXITCODE }

# Size guard, read from the linker map:
# - a prebuilt libc++/libunwind object (*.cpp.obj / *.c.obj) in the link means something now calls into
#   libc++'s library code, which drags in exception support and printf (~50 KB) without any error;
# - libc++'s sort / hash table templates compiled into Bagel itself, however they were spelled
#   (`using namespace std; sort(...)` gets past the source check above): use SortIds and HashIndex.
function Get-LinkedLibcxx($map) {
    Select-String -Path $map -Pattern '\S+\.(cpp|c)\.obj(?=:\()' -AllMatches |
        ForEach-Object { $_.Matches.Value } | Sort-Object -Unique
}
function Get-LibcxxTemplates($map) {
    Select-String -Path $map -Pattern '_ZN\w*St3__1\d+__(introsort|stable_sort|insertion_sort|partial_sort|nth_element|inplace_merge|pdqsort|sort\d|hash_table)\w*' -AllMatches |
        ForEach-Object { $_.Matches | ForEach-Object { 'std::__' + $_.Groups[1].Value } } | Sort-Object -Unique
}
$linked = Get-LinkedLibcxx build/bagel.map
if ($linked) {
    Remove-Item $out
    "Size guard FAILED: libc++ library code got linked: $($linked -join ', ')"
    'Find what calls into it (build/bagel.map is kept for that) and see the block after the includes in main.cpp.'
    exit 1
}
$copies = Get-LibcxxTemplates build/bagel.map
if ($copies) {
    Remove-Item $out
    "Size guard FAILED: libc++ templates got compiled in: $($copies -join ', ') (use SortIds / HashIndex)."
    exit 1
}
Remove-Item build/bagel.map   # only needed when the guard fails

if ($test) {
    # The guard reads libc++'s internal names, which a toolchain update could change. So build a canary
    # that breaks every rule and make sure the guard still sees it.
    Set-Content build/canary.cpp -Encoding ascii -Value @'
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>
int main(int argc, char**) {
    std::vector<int> v(argc + 20, argc);
    std::sort(v.begin(), v.end(), [](int a, int b) { return a > b; });
    std::unordered_map<int, int> m;
    m[argc] = 1;
    return (int)std::to_wstring(argc).size() + (int)m.size() + v[0];
}
'@
    clang++ -std=c++17 -Oz -flto -s -static -fno-exceptions -fno-rtti -fno-threadsafe-statics `
        -ffunction-sections -fdata-sections build/canary.cpp -o build/canary.exe '-Wl,--gc-sections' '-Wl,-Map=build/canary.map'
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    $objs = @(Get-LinkedLibcxx build/canary.map)   # unordered_map shows up as hash.cpp.obj
    $seen = ($objs -contains 'string.cpp.obj') -and ($objs -contains 'hash.cpp.obj') -and
            (@(Get-LibcxxTemplates build/canary.map) -contains 'std::__introsort')
    Remove-Item build/canary.cpp, build/canary.exe, build/canary.map
    if (-not $seen) {
        Remove-Item $out
        'Size guard FAILED its own check: a canary that uses std::sort, unordered_map and std::to_wstring'
        'got past it, so libc++ (the toolchain) names things differently now. Update the patterns in build.ps1.'
        exit 1
    }

    $p = Start-Process $out -Wait -PassThru
    Remove-Item $out   # rebuilt on every -test run; no need to keep it around
    if ($p.ExitCode) { "Self-check FAILED: $($p.ExitCode) check(s)"; exit 1 }
    'Self-check passed'
    exit 0
}

$size = (Get-Item $out).Length / 1KB
"Built $out ({0:N0} KB)" -f $size

# Size budget: catches growth the guards above can't name (a toolchain update, a heavy new API).
# Locally it only warns, so work in progress isn't blocked; CI (which builds the releases) fails.
# When a change is worth the bytes, raise this on purpose in the same commit.
$budgetKB = 144   # 128 -> 136: Check for updates (WinHTTP) landed at exactly 128; 136 -> 144: full view
if ($size -gt $budgetKB) {
    "Size budget: {0:N1} KB is over the {1} KB budget. Find what grew (link with -Wl,-Map=...)," -f $size, $budgetKB
    "or raise `$budgetKB in build.ps1 if the growth is intended."
    if ($env:CI) { 'FAILED (CI)'; exit 1 }
    'Warning only (local build); CI will fail it.'
}
