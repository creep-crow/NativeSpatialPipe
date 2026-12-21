param(
    [string]$Root = '',
    [string]$LlvmBin = '',
    [string]$Tool = 'clang.exe'
)
$ErrorActionPreference = 'Stop'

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

if (-not [string]::IsNullOrWhiteSpace($LlvmBin)) {
    $explicitDir = Resolve-CandidatePath $LlvmBin
    $explicitTool = Join-Path $explicitDir $Tool
    if (Test-Path -LiteralPath $explicitTool -PathType Leaf) {
        return (Resolve-Path -LiteralPath $explicitDir).Path
    }
    throw "LLVM toolchain binary '$Tool' not found in explicit -LlvmBin directory: $explicitDir"
}

$candidates = @()
if (-not [string]::IsNullOrWhiteSpace($env:NSP_LLVM_BIN)) {
    $candidates += Resolve-CandidatePath $env:NSP_LLVM_BIN
}
$candidates += Join-Path $resolvedRoot 'work/rust-bootstrap/llvm-fast/llvm-mingw-20261006-ucrt-x86_64/bin'
$candidates += Join-Path $resolvedRoot 'work/lsac-toolchain/llvm-mingw-20261006-ucrt-x86_64/bin'

foreach ($candidate in $candidates) {
    $toolPath = Join-Path $candidate $Tool
    if (Test-Path -LiteralPath $toolPath -PathType Leaf) {
        return (Resolve-Path -LiteralPath $candidate).Path
    }
}

$searched = $candidates -join ', '
throw "LLVM toolchain binary '$Tool' not found. Checked: $searched. Pass -LlvmBin, set NSP_LLVM_BIN, or run tools/ci/Prepare-Windows.ps1."
