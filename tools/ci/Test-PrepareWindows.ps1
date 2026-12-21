$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path "$PSScriptRoot/../..").Path
$prepareScript = Join-Path $repoRoot 'tools/ci/Prepare-Windows.ps1'

function Assert-FileContent([string]$Path, [string]$Expected, [string]$Message) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "$Message. Expected file to remain intact: $Path"
    }
    $actual = Get-Content -LiteralPath $Path -Raw
    if ($actual -ne $Expected) {
        throw "$Message. Unexpected file content at '$Path'. Expected '$Expected', got '$actual'."
    }
}

function Assert-PrepareRustThrows(
    [string]$WorkspaceRoot,
    [string]$RustupHome,
    [string]$CargoHome,
    [string[]]$ExpectedSubstrings,
    [string]$Message
) {
    $env:RUSTUP_HOME = $RustupHome
    $env:CARGO_HOME = $CargoHome
    $caught = $null
    Push-Location
    try {
        & $prepareScript -Stage Rust -Root $WorkspaceRoot | Out-Null
    } catch {
        $caught = $_.Exception.Message
    } finally {
        Pop-Location
    }
    if ($null -eq $caught) {
        throw "$Message. Expected an exception, but none was thrown."
    }
    foreach ($needle in $ExpectedSubstrings) {
        if ($caught -notlike "*$needle*") {
            throw "$Message. Expected error to contain '$needle', got: $caught"
        }
    }
}

function New-SentinelFile([string]$Path, [string]$Content) {
    $parent = Split-Path -Parent $Path
    if (-not [string]::IsNullOrWhiteSpace($parent)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }
    Set-Content -LiteralPath $Path -Value $Content -NoNewline
}

$savedRustupHome = $env:RUSTUP_HOME
$savedCargoHome = $env:CARGO_HOME
$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ('nsp-prepare-windows-' + [Guid]::NewGuid().ToString('N'))

try {
    New-Item -ItemType Directory -Path $tempRoot -Force | Out-Null

    $rootSentinel = Join-Path $tempRoot 'root-sentinel.txt'
    $workRoot = Join-Path $tempRoot 'work'
    $workSentinel = Join-Path $workRoot 'work-sentinel.txt'
    $roarDir = Join-Path $workRoot 'roar'
    $roarSentinel = Join-Path $roarDir 'src/lib.c'
    $managedRustupDir = Join-Path $workRoot 'rust/rustup'
    $managedRustupSentinel = Join-Path $managedRustupDir 'partial.txt'
    $managedCargoDir = Join-Path $workRoot 'rust/cargo'
    $managedCargoBinDir = Join-Path $managedCargoDir 'bin'
    $managedCargoBinSentinel = Join-Path $managedCargoBinDir 'partial.txt'
    $customRustupDir = Join-Path $tempRoot 'custom-rustup'
    $customRustupSentinel = Join-Path $customRustupDir 'sentinel.txt'
    $customCargoDir = Join-Path $tempRoot 'custom-cargo'
    $customCargoBinDir = Join-Path $customCargoDir 'bin'
    $customCargoBinSentinel = Join-Path $customCargoBinDir 'sentinel.txt'
    $customCargoStub = Join-Path $customCargoBinDir 'cargo.exe'

    New-SentinelFile $rootSentinel 'root-ok'
    New-SentinelFile $workSentinel 'work-ok'
    New-SentinelFile $roarSentinel '// roar-ok'
    New-SentinelFile $managedRustupSentinel 'managed-rustup-partial'
    New-SentinelFile $managedCargoBinSentinel 'managed-cargo-bin-partial'
    New-SentinelFile $customRustupSentinel 'custom-rustup-ok'
    New-SentinelFile $customCargoBinSentinel 'custom-cargo-bin-ok'
    # Non-executable stub ensures Test-ToolCommand exercises command failure without touching real toolchains.
    New-SentinelFile $customCargoStub 'not-a-valid-pe'

    function Assert-AllSentinelsIntact([string]$Context) {
        Assert-FileContent $rootSentinel 'root-ok' $Context
        Assert-FileContent $workSentinel 'work-ok' $Context
        Assert-FileContent $roarSentinel '// roar-ok' $Context
        Assert-FileContent $managedRustupSentinel 'managed-rustup-partial' $Context
        Assert-FileContent $managedCargoBinSentinel 'managed-cargo-bin-partial' $Context
        Assert-FileContent $customRustupSentinel 'custom-rustup-ok' $Context
        Assert-FileContent $customCargoBinSentinel 'custom-cargo-bin-ok' $Context
        Assert-FileContent $customCargoStub 'not-a-valid-pe' $Context
        $installer = Join-Path $tempRoot 'work/ci-toolchains/rustup-init.exe'
        if (Test-Path -LiteralPath $installer) {
            throw "$Context. Unexpected rustup-init.exe download artifact at: $installer"
        }
    }

    # 1. Workspace root itself (with and without trailing separator)
    Assert-PrepareRustThrows $tempRoot $tempRoot $managedCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'Workspace root RUSTUP_HOME must be rejected'
    Assert-AllSentinelsIntact 'After workspace root RUSTUP_HOME rejection'

    Assert-PrepareRustThrows $tempRoot ($tempRoot + '\') $managedCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'Workspace root with trailing separator must be rejected'
    Assert-AllSentinelsIntact 'After workspace root trailing-separator rejection'

    # 2. Workspace work\ directory itself (with and without trailing separator)
    Assert-PrepareRustThrows $tempRoot $workRoot $managedCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'work root RUSTUP_HOME must be rejected'
    Assert-AllSentinelsIntact 'After work root RUSTUP_HOME rejection'

    Assert-PrepareRustThrows $tempRoot ($workRoot + '\') $managedCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'work\ with trailing separator must be rejected'
    Assert-AllSentinelsIntact 'After work\ trailing-separator rejection'

    # 3. Sibling source directory under work/ (absolute and relative)
    Assert-PrepareRustThrows $tempRoot $roarDir $managedCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'Sibling source directory work\roar must be rejected'
    Assert-AllSentinelsIntact 'After absolute work\roar rejection'

    Assert-PrepareRustThrows $tempRoot 'work/roar' $managedCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'Relative sibling source directory work/roar must be rejected'
    Assert-AllSentinelsIntact 'After relative work/roar rejection'

    # 4. Atomic pre-validation: managed RUSTUP_HOME paired with unmanaged CARGO_HOME must not delete managed RUSTUP_HOME
    Assert-PrepareRustThrows $tempRoot $managedRustupDir $roarDir @('Refusing to clean unmanaged CARGO_HOME/bin', 'work\rust\cargo\bin') 'Unmanaged CARGO_HOME must abort before deleting managed RUSTUP_HOME'
    Assert-AllSentinelsIntact 'After managed RUSTUP_HOME + unmanaged CARGO_HOME rejection'

    # 5. Swapped managed directories must be rejected without deleting either directory
    Assert-PrepareRustThrows $tempRoot $managedCargoBinDir $managedRustupDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'Swapped managed directories must be rejected'
    Assert-AllSentinelsIntact 'After swapped managed directories rejection'

    # 6. Custom external paths with failing cargo.exe stub must remain untouched
    Assert-PrepareRustThrows $tempRoot $customRustupDir $customCargoDir @('Refusing to clean unmanaged RUSTUP_HOME', 'work\rust\rustup') 'Custom external RUSTUP_HOME/CARGO_HOME must be rejected'
    Assert-AllSentinelsIntact 'After custom external paths rejection'

    # 7. Managed RUSTUP_HOME paired with custom external CARGO_HOME (with failing cargo.exe stub) must preserve both
    Assert-PrepareRustThrows $tempRoot $managedRustupDir $customCargoDir @('Refusing to clean unmanaged CARGO_HOME/bin', 'work\rust\cargo\bin') 'Custom external CARGO_HOME must abort before deleting managed RUSTUP_HOME'
    Assert-AllSentinelsIntact 'After managed RUSTUP_HOME + custom external CARGO_HOME rejection'

    Write-Output 'Prepare-Windows.ps1 cleanup boundary regression tests passed.'
} finally {
    $env:RUSTUP_HOME = $savedRustupHome
    $env:CARGO_HOME = $savedCargoHome
    if (Test-Path -LiteralPath $tempRoot) {
        Remove-Item -LiteralPath $tempRoot -Recurse -Force
    }
}
