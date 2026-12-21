# Strict check-only native linting for first-party Rust, Zig, and PowerShell files.
param(
    [string]$CargoHome = $(if ($env:CARGO_HOME) { $env:CARGO_HOME } else { 'work/rust/cargo' }),
    [string]$Zig = $(if ($env:NSP_ZIG) { $env:NSP_ZIG } else { 'work/zig-bootstrap/zig-windows-x86_64-0.13.0/zig.exe' }),
    [string]$LlvmBin = $(if ($env:NSP_LLVM_BIN) { $env:NSP_LLVM_BIN } else { 'work/rust-bootstrap/llvm-fast/llvm-mingw-20261006-ucrt-x86_64/bin' })
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
Set-Location -LiteralPath $root

$cargoBin = if ([IO.Path]::IsPathRooted($CargoHome)) { Join-Path $CargoHome 'bin/cargo.exe' } else { Join-Path $root (Join-Path $CargoHome 'bin/cargo.exe') }
$zigBin = if ([IO.Path]::IsPathRooted($Zig)) { $Zig } else { Join-Path $root $Zig }
$llvmPath = if ([IO.Path]::IsPathRooted($LlvmBin)) { $LlvmBin } else { Join-Path $root $LlvmBin }

if (-not (Test-Path -LiteralPath $cargoBin)) { throw "Cargo binary not found: $cargoBin" }
if (-not (Test-Path -LiteralPath $zigBin)) { throw "Zig binary not found: $zigBin" }
if (Test-Path -LiteralPath $llvmPath) {
    $env:PATH = "$llvmPath;$env:PATH"
    $env:CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER = Join-Path $llvmPath 'clang.exe'
}

$toolchain = '+1.97.1-x86_64-pc-windows-gnullvm'
$target = 'x86_64-pc-windows-gnullvm'
$lintTargetRoot = Join-Path $root 'build/ci-lint'
New-Item -ItemType Directory -Force $lintTargetRoot | Out-Null

$crates = @(
    @{ Name = 'native-receiver'; Manifest = 'modules/native-receiver/Cargo.toml'; Config = @(); Env = @{} },
    @{ Name = 'croksor'; Manifest = 'modules/croksor/Cargo.toml'; Config = @('--config', "$root/tools/aoip/cargo-official-index.toml"); Env = @{} },
    @{ Name = 'lsac-adapter'; Manifest = 'modules/lsac-adapter/Cargo.toml'; Config = @(); Env = @{} },
    @{ Name = 'mf-decoder'; Manifest = 'modules/media-foundation/decoder/Cargo.toml'; Config = @(); Env = @{ HARLETTY_BUILD_OMNIPHONY_COMMIT = 'nsp-vendored-bridge-api-0.6.0' } }
)

foreach ($crate in $crates) {
    Write-Output "Checking Rust formatting: $($crate.Manifest)"
    $fmtArgs = @($toolchain, 'fmt', '--manifest-path', $crate.Manifest, '--', '--check')
    & $cargoBin @fmtArgs
    if ($LASTEXITCODE) { throw "Rust format check failed: $($crate.Manifest)" }

    $savedEnv = @{}
    foreach ($entry in $crate.Env.GetEnumerator()) {
        $savedEnv[$entry.Key] = [Environment]::GetEnvironmentVariable($entry.Key, 'Process')
        [Environment]::SetEnvironmentVariable($entry.Key, $entry.Value, 'Process')
    }
    try {
        Write-Output "Running Clippy: $($crate.Manifest)"
        $targetDir = Join-Path $lintTargetRoot $crate.Name
        $clippyArgs = @($toolchain, 'clippy') + @($crate.Config) + @(
            '--no-deps', '--locked', '--offline',
            '--target', $target,
            '--manifest-path', $crate.Manifest,
            '--target-dir', $targetDir,
            '--', '-D', 'warnings'
        )
        & $cargoBin @clippyArgs
        if ($LASTEXITCODE) { throw "Cargo clippy failed: $($crate.Manifest)" }
    } finally {
        foreach ($entry in $savedEnv.GetEnumerator()) {
            [Environment]::SetEnvironmentVariable($entry.Key, $entry.Value, 'Process')
        }
    }
}

Write-Output 'Checking Zig formatting: modules/zig-scheduler'
& $zigBin fmt --check modules/zig-scheduler
if ($LASTEXITCODE) { throw 'Zig format check failed: modules/zig-scheduler' }

Write-Output 'Checking PowerShell syntax on first-party scripts'
$excludedPrefixes = @(
    'modules/inferno-windows/',
    'modules/media-foundation/decoder/vendor/',
    'modules/audio-backends/third_party/',
    'modules/freesurround/vendor/'
)
$psFiles = & git ls-files '*.ps1'
if ($LASTEXITCODE) { throw 'Failed to list tracked PowerShell scripts' }

$syntaxFailures = @()
foreach ($relPath in $psFiles) {
    if (-not $relPath) { continue }
    $normalized = $relPath.Replace('\', '/')
    $skip = $false
    foreach ($prefix in $excludedPrefixes) {
        if ($normalized.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)) {
            $skip = $true
            break
        }
    }
    if ($skip) { continue }
    $fullPath = Join-Path $root $relPath
    $tokens = $null
    $parseErrors = $null
    [void][System.Management.Automation.Language.Parser]::ParseFile($fullPath, [ref]$tokens, [ref]$parseErrors)
    if ($parseErrors -and $parseErrors.Count -gt 0) {
        foreach ($err in $parseErrors) {
            $syntaxFailures += "${relPath}:$($err.Extent.StartLineNumber): $($err.Message)"
        }
    }
}

if ($syntaxFailures.Count -gt 0) {
    $syntaxFailures | ForEach-Object { Write-Error $_ }
    throw "PowerShell syntax check failed ($($syntaxFailures.Count) error(s))"
}

Write-Output 'Native Rust, Zig, and PowerShell lint checks passed.'
