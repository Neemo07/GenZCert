<#
.SYNOPSIS
    Configure, build, and test GenZCert with the CMake presets.

.DESCRIPTION
    Runs the phase-gate matrix:
      debug   - MSVC x64 Debug, warnings as errors
      release - MSVC x64 Release, warnings as errors
      mingw   - MinGW portable core (Ninja)

    Each target configures with `cmake --preset`, builds with
    `cmake --build --preset`, and tests with `ctest --preset`. The script stops at
    the first failure and returns a non-zero exit code.

    Presets write to build/<preset>, for example build/msvc-debug. The server
    binary is GenZCert.exe, the test binary is GenZCert_tests.exe.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File build.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File build.ps1 -Target debug -SkipTests

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File build.ps1 -Target mingw
#>
[CmdletBinding()]
param(
    [ValidateSet('all', 'debug', 'release', 'mingw')]
    [string]$Target = 'all',

    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$projectRoot = $PSScriptRoot

$targets = switch ($Target) {
    'all' { @('debug', 'release', 'mingw') }
    default { @($Target) }
}

$presetFor = @{
    debug   = 'msvc-debug'
    release = 'msvc-release'
    mingw   = 'mingw'
}

$elapsed = [System.Diagnostics.Stopwatch]::StartNew()

function Invoke-Checked {
    param(
        [Parameter(Mandatory)][string]$Label,
        [Parameter(Mandatory)][scriptblock]$Action
    )

    Write-Host ''
    Write-Host "==> $Label"
    & $Action
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        throw "$Label failed with exit code $code"
    }
}

Push-Location $projectRoot
try {
    foreach ($name in $targets) {
        $preset = $presetFor[$name]

        Invoke-Checked -Label "configure $name" -Action { cmake --preset $preset }
        Invoke-Checked -Label "build $name" -Action { cmake --build --preset $preset }

        if (-not $SkipTests) {
            Invoke-Checked -Label "test $name" -Action { ctest --preset $preset }
        }
    }
}
catch {
    Write-Host ''
    Write-Host "FAILED: $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
finally {
    Pop-Location
}

$elapsed.Stop()
Write-Host ''
Write-Host ("OK: {0} in {1:n1}s" -f ($targets -join ', '), $elapsed.Elapsed.TotalSeconds)
exit 0
