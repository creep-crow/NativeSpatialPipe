param(
    [string]$Root = '',
    [string]$LlvmBin = '',
    [Alias('Tools')][string[]]$Tool = @('clang.exe')
)
$ErrorActionPreference = 'Stop'

$requiredTools = @($Tool | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | ForEach-Object { $_.Trim() } | Select-Object -Unique)
if ($requiredTools.Count -eq 0) {
    throw 'At least one LLVM toolchain binary name must be specified via -Tool.'
}

$resolvedRoot = if ([string]::IsNullOrWhiteSpace($Root)) {
    (Resolve-Path "$PSScriptRoot/..").Path
} else {
    (Resolve-Path -LiteralPath $Root).Path
}

function Resolve-CandidatePath([string]$Candidate) {
    if ([IO.Path]::IsPathRooted($Candidate)) {
        return $Candidate
    }
    return Join-Path $resolvedRoot $Candidate
}

function Get-MissingTools([string]$Directory, [string[]]$Tools) {
    foreach ($name in $Tools) {
        $toolPath = Join-Path $Directory $name
        if (-not (Test-Path -LiteralPath $toolPath -PathType Leaf)) {
            $name
        }
    }
}

if (-not [string]::IsNullOrWhiteSpace($LlvmBin)) {
    $explicitDir = Resolve-CandidatePath $LlvmBin
    $missing = @(Get-MissingTools $explicitDir $requiredTools)
    if ($missing.Count -eq 0) {
        return (Resolve-Path -LiteralPath $explicitDir).Path
    }
    $missingList = $missing -join ', '
    throw "LLVM toolchain directory '$explicitDir' specified via -LlvmBin is missing required tool(s): $missingList"
}

$candidates = @()
if (-not [string]::IsNullOrWhiteSpace($env:NSP_LLVM_BIN)) {
    $candidates += Resolve-CandidatePath $env:NSP_LLVM_BIN
}
$candidates += Join-Path $resolvedRoot 'work/rust-bootstrap/llvm-fast/llvm-mingw-20261006-ucrt-x86_64/bin'
$candidates += Join-Path $resolvedRoot 'work/lsac-toolchain/llvm-mingw-20261006-ucrt-x86_64/bin'

foreach ($candidate in $candidates) {
    $missing = @(Get-MissingTools $candidate $requiredTools)
    if ($missing.Count -eq 0) {
        return (Resolve-Path -LiteralPath $candidate).Path
    }
}

$requiredList = $requiredTools -join ', '
$searched = $candidates -join ', '
throw "LLVM toolchain directory containing required tool(s) ($requiredList) not found. Checked: $searched. Pass -LlvmBin, set NSP_LLVM_BIN, or run tools/ci/Prepare-Windows.ps1."
