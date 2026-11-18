# Builds and runs the out-of-tree fuzz harnesses with MSVC + AddressSanitizer.
#
#   .\tools\fuzz\run.ps1                        # build, then fuzz T1 until Ctrl+C
#   .\tools\fuzz\run.ps1 -Iterations 200000     # bounded run
#   .\tools\fuzz\run.ps1 -Target t2 -Sweep      # parse every real seed once
#   .\tools\fuzz\run.ps1 -Replay build\fuzz\last_input.bin
#
# This script is tooling, not product code: it is not part of any CMake preset
# and nothing under src/ includes it. See README.md beside this file.

param(
  [string]$Target = "t1",
  [uint64]$Iterations = 0,
  [uint64]$Rng = 1,
  [string]$Replay = "",
  [switch]$Sweep,
  [switch]$BuildOnly
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$out = Join-Path $root "build\fuzz"
New-Item -ItemType Directory -Force -Path $out | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $out "obj") | Out-Null

$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found; Visual Studio is required." }
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw "no Visual Studio installation with the C++ toolset was found." }
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

$targets = @{
  "t1" = @{
    Name = "fuzz_t1_security"
    Seeds = "tests\golden"
    Libs = @("bcrypt.lib")
    Sources = @(
      "tools\fuzz\fuzz_t1_security.cpp",
      "tools\fuzz\fuzz_common.cpp",
      "src\common\net\security_manager.cpp",
      "src\common\net\packet.cpp",
      "src\common\net\transfer_buffer.cpp",
      "src\common\crypto\blowfish.cpp",
      "src\common\rng.cpp"
    )
  }
  "t2" = @{
    Name = "fuzz_t2_text"
    Seeds = "tools\fuzz\seeds\text"
    Libs = @("bcrypt.lib", "crypt32.lib")
    Sources = @(
      "tools\fuzz\fuzz_t2_text.cpp",
      "tools\fuzz\fuzz_common.cpp",
      "src\common\billing\http_request.cpp",
      "src\common\config\json.cpp",
      "src\common\config\certification_config.cpp",
      "src\common\db\connection_string.cpp",
      "src\common\secret.cpp"
    )
  }
}
if (-not $targets.ContainsKey($Target)) { throw "unknown target '$Target' (known: $($targets.Keys -join ', '))" }
$spec = $targets[$Target]
$exe = Join-Path $out ($spec.Name + ".exe")
$seeds = Join-Path $root $spec.Seeds

$sourceArgs = ($spec.Sources | ForEach-Object { '"' + (Join-Path $root $_) + '"' }) -join " "
$libraryArgs = ($spec.Libs | ForEach-Object { '"' + $_ + '"' }) -join " "
$compile = "cd /d `"$root`" && cl /nologo /std:c++20 /W4 /permissive- /EHsc /fsanitize=address /Zi /Od " +
  "/I `"$root\src`" /Fo:`"$out\obj\\`" /Fe:`"$exe`" $sourceArgs $libraryArgs"
cmd /c "`"$vcvars`" >nul 2>&1 && $compile"
if ($LASTEXITCODE -ne 0) { throw "build failed (exit $LASTEXITCODE)" }
Write-Host "built $exe"

# The ASan runtime is a DLL; the loader looks beside the executable.
foreach ($dll in @("clang_rt.asan_dbg_dynamic-x86_64.dll", "clang_rt.asan_dynamic-x86_64.dll")) {
  $found = Get-ChildItem (Join-Path $vsPath "VC\Tools\MSVC") -Recurse -Filter $dll -ErrorAction SilentlyContinue |
    Select-Object -First 1
  if ($found) { Copy-Item $found.FullName $out -Force }
}

if ($BuildOnly) { exit 0 }

$env:ASAN_OPTIONS = "symbolize=1:abort_on_error=1:detect_leaks=0"
$slot = Join-Path $out "last_input.bin"
if ($Replay -ne "") {
  & $exe --replay $Replay --seeds $seeds
  exit $LASTEXITCODE
}
if ($Sweep) {
  & $exe --sweep --seeds $seeds
  exit $LASTEXITCODE
}

& $exe --iterations $Iterations --rng $Rng --seeds $seeds --slot $slot
exit $LASTEXITCODE
