param(
    [string]$Python
)

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path "$PSScriptRoot/../..").Path
$stageHelper = Join-Path $repoRoot 'tools/ci/Invoke-InstallLayoutStage.ps1'

function Resolve-PythonExecutable([string]$ExplicitPython) {
    if (-not [string]::IsNullOrWhiteSpace($ExplicitPython)) {
        return $ExplicitPython
    }
    foreach ($candidate in @('python.exe', 'python', 'python3')) {
        $cmd = Get-Command $candidate -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
    }
    throw 'Unable to locate a Python executable for the staged telemetry import smoke check.'
}

function Get-SecuritySnapshot([string]$Path) {
    $acl = Get-Acl -LiteralPath $Path
    $ownerSid = $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value
    $rules = @(
        $acl.Access | ForEach-Object {
            $sid = $_.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value
            "$sid|$($_.AccessControlType)|$($_.FileSystemRights)|$($_.InheritanceFlags)|$($_.PropagationFlags)|$($_.IsInherited)"
        } | Sort-Object
    ) -join ';'
    return [PSCustomObject]@{
        OwnerSid  = $ownerSid
        Protected = $acl.AreAccessRulesProtected
        Sddl      = $acl.Sddl
        Rules     = $rules
    }
}

function Assert-SecurityUnchanged($Before, $After, [string]$Label) {
    if ($Before.OwnerSid -ne $After.OwnerSid) {
        throw "$Label owner changed. Expected '$($Before.OwnerSid)', got '$($After.OwnerSid)'."
    }
    if ($Before.Protected -ne $After.Protected) {
        throw "$Label inheritance protection changed. Expected '$($Before.Protected)', got '$($After.Protected)'."
    }
    if ($Before.Rules -ne $After.Rules) {
        throw "$Label access rules changed. Expected '$($Before.Rules)', got '$($After.Rules)'."
    }
    if ($Before.Sddl -ne $After.Sddl) {
        throw "$Label SDDL changed. Expected '$($Before.Sddl)', got '$($After.Sddl)'."
    }
}

function Assert-StageInstallAcl([string]$StageRoot, [string]$StagedFile) {
    $rootSnap = Get-SecuritySnapshot $StageRoot
    if ($rootSnap.OwnerSid -ne 'S-1-5-32-544') {
        throw "Disposable stage root owner should be BUILTIN\Administrators (S-1-5-32-544), got '$($rootSnap.OwnerSid)'."
    }
    if (-not $rootSnap.Protected) {
        throw 'Disposable stage root must disable ACL inheritance.'
    }
    $rootAcl = Get-Acl -LiteralPath $StageRoot
    $allowedWriteSids = @('S-1-5-18', 'S-1-5-32-544')
    $readExecMask = [int][Security.AccessControl.FileSystemRights]::ReadAndExecute
    $expectedUsersMask = $readExecMask -bor [int][Security.AccessControl.FileSystemRights]::Synchronize
    foreach ($rule in $rootAcl.Access) {
        $sid = $rule.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value
        if ($sid -eq 'S-1-5-32-545') {
            $rightsMask = [int]$rule.FileSystemRights
            if (($rightsMask -band (-bnot $expectedUsersMask)) -ne 0 -or
                ($rightsMask -band $readExecMask) -ne $readExecMask) {
                throw "Disposable stage root Users rule should be ReadAndExecute only, got '$($rule.FileSystemRights)'."
            }
        } elseif ($allowedWriteSids -notcontains $sid) {
            throw "Unexpected SID '$sid' on disposable stage root."
        }
    }

    $fileSnap = Get-SecuritySnapshot $StagedFile
    if ($fileSnap.OwnerSid -ne 'S-1-5-32-544') {
        throw "Staged file owner should be BUILTIN\Administrators (S-1-5-32-544), got '$($fileSnap.OwnerSid)'."
    }
    if ($fileSnap.Protected) {
        throw 'Staged file should inherit ACLs from the disposable stage root.'
    }
    $fileAcl = Get-Acl -LiteralPath $StagedFile
    foreach ($rule in $fileAcl.Access) {
        $sid = $rule.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value
        if ($sid -eq 'S-1-5-32-545') {
            $rightsMask = [int]$rule.FileSystemRights
            if (($rightsMask -band (-bnot $expectedUsersMask)) -ne 0 -or
                ($rightsMask -band $readExecMask) -ne $readExecMask) {
                throw "Staged file Users rule should be ReadAndExecute only, got '$($rule.FileSystemRights)'."
            }
        } elseif ($allowedWriteSids -notcontains $sid) {
            throw "Unexpected SID '$sid' on staged file."
        }
    }
}

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
$isElevated = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

$testSandbox = Join-Path ([IO.Path]::GetTempPath()) ('nsp-t-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))

try {
    $fakeRepo = Join-Path $testSandbox 'r'
    $fakeBuild = Join-Path $fakeRepo 'build'
    $fakeRuntime = Join-Path $fakeBuild 'nsp-product/runtime/release'
    $fakeDll = Join-Path $fakeRuntime 'nsp_croksor.dll'
    $fakePdb = Join-Path $fakeRuntime 'nsp_croksor.pdb'
    $fakeFingerprintDir = Join-Path $fakeRuntime '.fingerprint/nsp-native-receiver-44f7c5178dc0bb1a'
    $fakeFingerprintFile = Join-Path $fakeFingerprintDir 'dep-lib-nsp_native_receiver'
    $fakeDepsDir = Join-Path $fakeRuntime 'deps'
    $fakeBuildMarker = Join-Path $fakeBuild 'existing-marker.txt'
    $stageParent = Join-Path $testSandbox 'p'

    New-Item -ItemType Directory -Path $fakeRuntime -Force | Out-Null
    New-Item -ItemType Directory -Path $fakeFingerprintDir -Force | Out-Null
    New-Item -ItemType Directory -Path $fakeDepsDir -Force | Out-Null
    New-Item -ItemType Directory -Path $stageParent -Force | Out-Null
    Set-Content -LiteralPath $fakeDll -Value 'fixture-dll-payload' -NoNewline
    Set-Content -LiteralPath $fakePdb -Value 'fixture-pdb-intermediate' -NoNewline
    Set-Content -LiteralPath $fakeFingerprintFile -Value 'fixture-cargo-fingerprint' -NoNewline
    Set-Content -LiteralPath (Join-Path $fakeDepsDir 'fixture.rlib') -Value 'fixture-rlib' -NoNewline
    Set-Content -LiteralPath $fakeBuildMarker -Value 'existing-build-artifact' -NoNewline

    if ($isElevated) {
        # Give the simulated repo checkout a developer-writable ACL with inheritance
        # enabled so any accidental mutation of the repo root or build tree is caught.
        & icacls.exe $fakeRepo /grant '*S-1-5-32-545:(OI)(CI)M' /Q
        if ($LASTEXITCODE) { throw 'Failed to prepare developer-writable fixture checkout ACL' }
    }

    $trackedPaths = @(
        @{ Label = 'Fake repo root'; Path = $fakeRepo },
        @{ Label = 'Existing build directory'; Path = $fakeBuild },
        @{ Label = 'Existing build marker file'; Path = $fakeBuildMarker },
        @{ Label = 'Existing build DLL'; Path = $fakeDll }
    )
    $baseline = @{}
    foreach ($item in $trackedPaths) {
        $baseline[$item.Label] = Get-SecuritySnapshot $item.Path
    }

    # 1. Staging inside the repository checkout or its build tree must be rejected.
    foreach ($forbiddenParent in @($fakeRepo, $fakeBuild)) {
        $caughtForbidden = $null
        try {
            & $stageHelper -RepoRoot $fakeRepo -StageParent $forbiddenParent -Action { param($stageRoot) } | Out-Null
        } catch {
            $caughtForbidden = $_.Exception.Message
        }
        if ($null -eq $caughtForbidden) {
            throw "Staging under '$forbiddenParent' must be rejected."
        }
    }

    # 2. Success path: disposable stage receives staged files + install-layout ACL,
    #    is removed afterward, and leaves repo root and existing build untouched.
    $observed = @{
        SuccessStage = $null
        FailureStage = $null
    }

    & $stageHelper -RepoRoot $fakeRepo -StageParent $stageParent -RelativePaths @('build/nsp-product/runtime/release') -Action {
        param($stageRoot)
        $observed['SuccessStage'] = $stageRoot
        if (-not (Test-Path -LiteralPath $stageRoot -PathType Container)) {
            throw "Expected disposable stage directory '$stageRoot' to exist during action."
        }
        $stagedDll = Join-Path $stageRoot 'build/nsp-product/runtime/release/nsp_croksor.dll'
        if (-not (Test-Path -LiteralPath $stagedDll -PathType Leaf)) {
            throw "Expected staged DLL '$stagedDll' to exist."
        }
        $payload = Get-Content -LiteralPath $stagedDll -Raw
        if ($payload -ne 'fixture-dll-payload') {
            throw "Unexpected staged DLL content: $payload"
        }
        foreach ($forbiddenRel in @(
            'build/nsp-product/runtime/release/.fingerprint',
            'build/nsp-product/runtime/release/deps',
            'build/nsp-product/runtime/release/nsp_croksor.pdb'
        )) {
            $forbiddenPath = Join-Path $stageRoot $forbiddenRel
            if (Test-Path -LiteralPath $forbiddenPath) {
                throw "Build intermediate '$forbiddenRel' must not be copied into disposable stage."
            }
        }
        if ($isElevated) {
            Assert-StageInstallAcl -StageRoot $stageRoot -StagedFile $stagedDll
        }
    }

    if (-not $observed['SuccessStage']) {
        throw 'Success path action did not execute.'
    }
    if (Test-Path -LiteralPath $observed['SuccessStage']) {
        throw "Disposable stage directory '$($observed['SuccessStage'])' was not cleaned up after success."
    }
    foreach ($item in $trackedPaths) {
        $afterSuccess = Get-SecuritySnapshot $item.Path
        Assert-SecurityUnchanged -Before $baseline[$item.Label] -After $afterSuccess -Label "$($item.Label) (after success)"
    }

    # 3. Failure path: action throws mid-run, exception propagates, disposable stage
    #    is still removed, and repo root + existing build remain completely untouched.
    $caughtFailure = $null
    try {
        & $stageHelper -RepoRoot $fakeRepo -StageParent $stageParent -RelativePaths @('build/nsp-product/runtime/release') -Action {
            param($stageRoot)
            $observed['FailureStage'] = $stageRoot
            $stagedDll = Join-Path $stageRoot 'build/nsp-product/runtime/release/nsp_croksor.dll'
            if ($isElevated) {
                Assert-StageInstallAcl -StageRoot $stageRoot -StagedFile $stagedDll
            }
            throw 'Simulated mid-run contract failure'
        }
    } catch {
        $caughtFailure = $_.Exception.Message
    }

    if ($null -eq $caughtFailure -or $caughtFailure -notlike '*Simulated mid-run contract failure*') {
        throw "Expected simulated failure to propagate, got: $caughtFailure"
    }
    if (-not $observed['FailureStage']) {
        throw 'Failure path action did not execute.'
    }
    if (Test-Path -LiteralPath $observed['FailureStage']) {
        throw "Disposable stage directory '$($observed['FailureStage'])' was not cleaned up after failure."
    }
    foreach ($item in $trackedPaths) {
        $afterFailure = Get-SecuritySnapshot $item.Path
        Assert-SecurityUnchanged -Before $baseline[$item.Label] -After $afterFailure -Label "$($item.Label) (after failure)"
    }

    # 4. Default manifest import-only smoke check: stage the real repository using
    #    Invoke-InstallLayoutStage.ps1's default RelativePaths and import
    #    modules/telemetry/standalone.py without calling main() or starting any
    #    service so missing staged dependencies fail with the exact filename.
    $pythonExe = Resolve-PythonExecutable $Python
    $repoRootBaseline = Get-SecuritySnapshot $repoRoot
    $observed['DefaultSmokeStage'] = $null
    $importSmokeCode = @'
import importlib.util
import pathlib
import sys

standalone = pathlib.Path(sys.argv[1]).resolve()
stage_root = pathlib.Path(sys.argv[2]).resolve()
sys.path.insert(0, str(standalone.parent))
spec = importlib.util.spec_from_file_location("nsp_telemetry_standalone_smoke", standalone)
if spec is None or spec.loader is None:
    raise RuntimeError(f"Failed to create import spec for {standalone}")
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
if not callable(getattr(mod, "main", None)) or not callable(getattr(mod, "run", None)):
    raise RuntimeError("Imported standalone.py is missing expected entrypoints")
import engine
contract_path = pathlib.Path(engine.contract.__file__).resolve()
try:
    contract_path.relative_to(stage_root)
except ValueError as exc:
    raise RuntimeError(f"Contract resolved outside stage root: {contract_path}") from exc
'@

    $smokeScriptPath = Join-Path $testSandbox 'telemetry-import-smoke.py'
    [IO.File]::WriteAllText($smokeScriptPath, $importSmokeCode, [Text.UTF8Encoding]::new($false))

    & $stageHelper -RepoRoot $repoRoot -StageParent $stageParent -Action {
        param($stageRoot)
        $observed['DefaultSmokeStage'] = $stageRoot
        $stagedStandalone = Join-Path $stageRoot 'modules/telemetry/standalone.py'
        if (-not (Test-Path -LiteralPath $stagedStandalone -PathType Leaf)) {
            throw "Expected staged telemetry entrypoint '$stagedStandalone' to exist."
        }
        $forbiddenStageDirs = Get-ChildItem -LiteralPath $stageRoot -Directory -Recurse -Force -ErrorAction SilentlyContinue |
            Where-Object { @('.fingerprint', 'deps', 'incremental', '__pycache__') -contains $_.Name.ToLowerInvariant() }
        if ($forbiddenStageDirs) {
            $found = ($forbiddenStageDirs | ForEach-Object { $_.FullName }) -join ', '
            throw "Default manifest stage must not contain build/cache intermediate directories: $found"
        }
        if ($isElevated) {
            Assert-StageInstallAcl -StageRoot $stageRoot -StagedFile $stagedStandalone
        }
        $prevErrorAction = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            $smokeOutput = & $pythonExe -I -B $smokeScriptPath $stagedStandalone $stageRoot 2>&1
            $smokeExit = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevErrorAction
        }
        if ($smokeExit -ne 0) {
            $details = ($smokeOutput | ForEach-Object { "$_" }) -join [Environment]::NewLine
            throw "Staged telemetry import smoke check failed (exit $smokeExit):`n$details"
        }
    }

    if (-not $observed['DefaultSmokeStage']) {
        throw 'Default manifest telemetry import smoke check did not execute.'
    }
    if (Test-Path -LiteralPath $observed['DefaultSmokeStage']) {
        throw "Disposable stage directory '$($observed['DefaultSmokeStage'])' was not cleaned up after default manifest smoke check."
    }
    $repoRootAfterSmoke = Get-SecuritySnapshot $repoRoot
    Assert-SecurityUnchanged -Before $repoRootBaseline -After $repoRootAfterSmoke -Label 'Repository root (after default manifest smoke check)'

    Write-Output 'Invoke-InstallLayoutStage.ps1 regression tests passed.'
} finally {
    if (Test-Path -LiteralPath $testSandbox) {
        Remove-Item -LiteralPath $testSandbox -Recurse -Force
    }
}
