$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path "$PSScriptRoot/..").Path
$resolver = Join-Path $repoRoot 'tools/Resolve-LlvmBin.ps1'

function Assert-PathEqual([string]$Actual, [string]$Expected, [string]$Message) {
    $normActual = (Resolve-Path -LiteralPath $Actual).Path
    $normExpected = (Resolve-Path -LiteralPath $Expected).Path
    if ($normActual -ne $normExpected) {
        throw "$Message. Expected '$normExpected', got '$normActual'."
    }
}

function Assert-Throws([scriptblock]$Action, [string[]]$ExpectedSubstrings, [string]$Message) {
    $caught = $null
    try {
        & $Action | Out-Null
    } catch {
        $caught = $_.Exception.Message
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

function New-FakeBin([string]$Directory, [string[]]$Files) {
    New-Item -ItemType Directory -Path $Directory -Force | Out-Null
    foreach ($name in $Files) {
        Set-Content -LiteralPath (Join-Path $Directory $name) -Value '' -NoNewline
    }
}

$savedEnv = $env:NSP_LLVM_BIN
$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ('nsp-resolve-llvm-' + [Guid]::NewGuid().ToString('N'))

try {
    New-Item -ItemType Directory -Path $tempRoot -Force | Out-Null
    $canonical = Join-Path $tempRoot 'work/rust-bootstrap/llvm-fast/llvm-mingw-20261006-ucrt-x86_64/bin'
    $legacy = Join-Path $tempRoot 'work/lsac-toolchain/llvm-mingw-20261006-ucrt-x86_64/bin'
    $clangOnlyEnv = Join-Path $tempRoot 'env-clang-only'
    $explicitPartial = Join-Path $tempRoot 'explicit-partial'
    $explicitComplete = Join-Path $tempRoot 'explicit-complete'

    # 1. Missing toolchain throws with required tool(s) and checked paths
    $env:NSP_LLVM_BIN = $null
    Assert-Throws { & $resolver -Root $tempRoot -Tool 'clang.exe','clang++.exe' } @('clang.exe', 'clang++.exe', 'Checked:') 'Missing toolchain should throw'

    # 2. Legacy fallback works when canonical is absent
    New-FakeBin $legacy @('clang.exe', 'clang++.exe', 'llvm-windres.exe', 'libunwind.dll')
    $resolved = & $resolver -Root $tempRoot -Tool 'clang.exe','clang++.exe'
    Assert-PathEqual $resolved $legacy 'Legacy fallback should resolve when canonical is absent'

    # 3. Multi-tool same-candidate check: canonical has only clang.exe, legacy has clang.exe + clang++.exe + llvm-windres.exe
    New-FakeBin $canonical @('clang.exe')
    $resolvedC = & $resolver -Root $tempRoot -Tool 'clang.exe'
    Assert-PathEqual $resolvedC $canonical 'Canonical with clang.exe should satisfy clang.exe-only request'

    $resolvedCpp = & $resolver -Root $tempRoot -Tool 'clang++.exe'
    Assert-PathEqual $resolvedCpp $legacy 'Canonical missing clang++.exe should fall back to legacy'

    $resolvedBoth = & $resolver -Root $tempRoot -Tool 'clang.exe','clang++.exe'
    Assert-PathEqual $resolvedBoth $legacy 'Multi-tool request requiring clang.exe and clang++.exe must match a single candidate containing both'

    $resolvedWindres = & $resolver -Root $tempRoot -Tool 'clang.exe','llvm-windres.exe'
    Assert-PathEqual $resolvedWindres $legacy 'Multi-tool request requiring clang.exe and llvm-windres.exe must match legacy'

    # 4. Regression test: NSP_LLVM_BIN has only clang.exe while canonical default has both clang.exe and clang++.exe
    New-FakeBin $canonical @('clang.exe', 'clang++.exe', 'llvm-readobj.exe', 'libunwind.dll')
    New-FakeBin $clangOnlyEnv @('clang.exe')
    $env:NSP_LLVM_BIN = $clangOnlyEnv

    $resolvedEnvC = & $resolver -Root $tempRoot -Tool 'clang.exe'
    Assert-PathEqual $resolvedEnvC $clangOnlyEnv 'clang.exe-only request should resolve NSP_LLVM_BIN'

    $resolvedEnvCpp = & $resolver -Root $tempRoot -Tool 'clang++.exe'
    Assert-PathEqual $resolvedEnvCpp $canonical 'clang++.exe request must skip clang.exe-only NSP_LLVM_BIN and hit canonical fallback'

    $resolvedEnvBoth = & $resolver -Root $tempRoot -Tool 'clang.exe','clang++.exe'
    Assert-PathEqual $resolvedEnvBoth $canonical 'clang.exe + clang++.exe request must skip clang.exe-only NSP_LLVM_BIN and hit canonical fallback'

    # 5. Relative NSP_LLVM_BIN and custom -Tool
    $env:NSP_LLVM_BIN = 'env-clang-only'
    $resolvedRelEnv = & $resolver -Root $tempRoot -Tool 'clang.exe'
    Assert-PathEqual $resolvedRelEnv $clangOnlyEnv 'Relative NSP_LLVM_BIN should resolve against -Root'

    $resolvedReadobj = & $resolver -Root $tempRoot -Tool 'llvm-readobj.exe'
    Assert-PathEqual $resolvedReadobj $canonical 'Custom -Tool llvm-readobj.exe should skip incomplete NSP_LLVM_BIN and resolve canonical'

    # 6. Explicit -LlvmBin pointing to an incomplete directory must report missing item(s) directly without falling back
    New-FakeBin $explicitPartial @('clang.exe')
    $caughtPartial = $null
    try {
        & $resolver -Root $tempRoot -LlvmBin $explicitPartial -Tool 'clang.exe','clang++.exe' | Out-Null
    } catch {
        $caughtPartial = $_.Exception.Message
    }
    if ($null -eq $caughtPartial) {
        throw 'Incomplete explicit -LlvmBin must throw instead of falling back'
    }
    if ($caughtPartial -notlike '*clang++.exe*') {
        throw "Incomplete explicit -LlvmBin error should mention missing 'clang++.exe', got: $caughtPartial"
    }
    if ($caughtPartial -like '*clang.exe*') {
        throw "Incomplete explicit -LlvmBin error should not report present 'clang.exe' as missing, got: $caughtPartial"
    }

    Assert-Throws { & $resolver -Root $tempRoot -LlvmBin 'missing-dir' -Tool 'clang.exe','clang++.exe' } @('clang.exe', 'clang++.exe') 'Missing explicit -LlvmBin directory should list all missing tools'

    # 7. Explicit rooted and relative -LlvmBin take precedence when complete; empty -LlvmBin falls through
    New-FakeBin $explicitComplete @('clang.exe', 'clang++.exe', 'libunwind.dll')
    $resolvedExplicitRooted = & $resolver -Root $tempRoot -LlvmBin $explicitComplete -Tool 'clang.exe','clang++.exe','libunwind.dll'
    Assert-PathEqual $resolvedExplicitRooted $explicitComplete 'Complete explicit rooted -LlvmBin should take precedence'

    $resolvedExplicitRel = & $resolver -Root $tempRoot -LlvmBin 'explicit-complete' -Tool 'clang.exe','clang++.exe'
    Assert-PathEqual $resolvedExplicitRel $explicitComplete 'Complete explicit relative -LlvmBin should resolve against -Root'

    $resolvedEmpty = & $resolver -Root $tempRoot -LlvmBin '' -Tool 'clang++.exe'
    Assert-PathEqual $resolvedEmpty $canonical 'Empty -LlvmBin should fall through to NSP_LLVM_BIN/default search'

    Write-Output 'Resolve-LlvmBin.ps1 regression tests passed.'
} finally {
    $env:NSP_LLVM_BIN = $savedEnv
    if (Test-Path -LiteralPath $tempRoot) {
        Remove-Item -LiteralPath $tempRoot -Recurse -Force
    }
}
