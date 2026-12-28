param(
    [string]$OutDir = "",
    [string]$ObjDir = ""
)

# 不经过 CMake、直接用 MSYS2 UCRT64 gcc/g++ 静态构建 SlimeFinderBase-cli.exe。
# 产物不依赖 libgcc/libstdc++/libwinpthread DLL，可以直接复制给别人运行；
# threshold.json 会一起复制到输出目录（CLI 会在 exe 旁边找它）。

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $OutDir) { $OutDir = Join-Path $Root "build\cli" }
if (-not $ObjDir) { $ObjDir = Join-Path $Root "build\cli-obj" }

$MsysRoot = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { "C:\msys64" }
$MsysBin = Join-Path $MsysRoot "ucrt64\bin"
$Gcc = Join-Path $MsysBin "gcc.exe"
$Gxx = Join-Path $MsysBin "g++.exe"

if (-not (Test-Path $Gcc) -or -not (Test-Path $Gxx)) {
    throw "MSYS2 gcc/g++ not found under $MsysBin (set MSYS2_ROOT if it is elsewhere)"
}

$Radar = Join-Path $Root "slimeradar"
$Optimizer = Join-Path $Root "slimeoptimizer"
$Cubiomes = Join-Path $Root "cubiomes"

foreach ($check in @(
        @("SlimeRadar", (Join-Path $Radar "src\cpu_search.c")),
        @("SlimeOptimizer", (Join-Path $Optimizer "include\geometry.hpp")),
        @("cubiomes", (Join-Path $Cubiomes "generator.c")))) {
    if (-not (Test-Path $check[1])) {
        throw "$($check[0]) submodule not found at $($check[1]). Run 'git submodule update --init --recursive' first."
    }
}

New-Item -ItemType Directory -Force -Path $OutDir, $ObjDir | Out-Null
$env:PATH = "$MsysBin;$(Join-Path $MsysRoot 'usr\bin');$env:PATH"

# 逐位一致的硬性要求：-ffp-contract=off，绝不可加 -ffast-math。
$CFlags = @("-O3", "-DNDEBUG", "-fwrapv", "-mpopcnt", "-ffp-contract=off")
$CxxFlags = @("-O3", "-DNDEBUG", "-fwrapv", "-ffp-contract=off", "-funroll-loops",
              "-std=c++17", "-Wall", "-Wextra")
$Includes = @(
    "-I$Root",
    "-I$(Join-Path $Root 'src')",
    "-I$(Join-Path $Radar 'src')",
    "-I$(Join-Path $Optimizer 'include')"
)

$CubiomesSources = @(
    "generator.c", "layers.c", "biomenoise.c", "biomes.c",
    "noise.c", "terrainnoise.c", "util.c", "xrms.c", "quadbase.c"
)
$RadarSources = @("cpu_search.c", "cpu_simd_avx2.c")
$OptimizerSources = @("geometry.cpp", "slime_check.cpp", "java_random.cpp")
$LocalCppSources = @("main.cpp", "slime_farm.cpp", "threshold.cpp", "biome_provider.cpp")

$Objs = @()

foreach ($src in $CubiomesSources) {
    $obj = Join-Path $ObjDir ("cubiomes_" + [IO.Path]::GetFileNameWithoutExtension($src) + ".o")
    Write-Host "CC  cubiomes\$src"
    $cmd = @() + $CFlags + @("-I$Cubiomes", "-c", (Join-Path $Cubiomes $src), "-o", $obj)
    & $Gcc @cmd
    if ($LASTEXITCODE -ne 0) { throw "gcc failed on cubiomes/$src" }
    $Objs += $obj
}

foreach ($src in $RadarSources) {
    $obj = Join-Path $ObjDir ("radar_" + [IO.Path]::GetFileNameWithoutExtension($src) + ".o")
    Write-Host "CC  slimeradar\src\$src"
    $cmd = @() + $CFlags
    if ($src -eq "cpu_simd_avx2.c") { $cmd += "-mavx2" }
    $cmd += @("-I$(Join-Path $Radar 'src')", "-c", (Join-Path $Radar "src\$src"), "-o", $obj)
    & $Gcc @cmd
    if ($LASTEXITCODE -ne 0) { throw "gcc failed on slimeradar/src/$src" }
    $Objs += $obj
}

foreach ($src in $OptimizerSources) {
    $obj = Join-Path $ObjDir ("optimizer_" + [IO.Path]::GetFileNameWithoutExtension($src) + ".o")
    Write-Host "CXX slimeoptimizer\src\$src"
    $cmd = @() + $CxxFlags + @("-I$(Join-Path $Optimizer 'include')", "-c",
                               (Join-Path $Optimizer "src\$src"), "-o", $obj)
    & $Gxx @cmd
    if ($LASTEXITCODE -ne 0) { throw "g++ failed on slimeoptimizer/src/$src" }
    $Objs += $obj
}

foreach ($src in $LocalCppSources) {
    $obj = Join-Path $ObjDir ("src_" + [IO.Path]::GetFileNameWithoutExtension($src) + ".o")
    Write-Host "CXX src\$src"
    $cmd = @() + $CxxFlags + $Includes + @("-c", (Join-Path $Root "src\$src"), "-o", $obj)
    & $Gxx @cmd
    if ($LASTEXITCODE -ne 0) { throw "g++ failed on src/$src" }
    $Objs += $obj
}

$Exe = Join-Path $OutDir "SlimeFinderBase-cli.exe"
Write-Host "LINK $Exe"
$link = @("-static", "-static-libgcc", "-static-libstdc++", "-o", $Exe) + $Objs
& $Gxx @link
if ($LASTEXITCODE -ne 0) { throw "link failed" }

Copy-Item (Join-Path $Root "threshold.json") (Join-Path $OutDir "threshold.json") -Force

Write-Host "Built $Exe"
Get-Item $Exe | Format-List FullName, Length, LastWriteTime
