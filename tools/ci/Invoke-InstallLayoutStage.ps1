# Stages runtime artifacts into a disposable temporary directory with an
# admin-owned install-layout ACL (SYSTEM/Administrators:F, Users:RX,
# inheritance disabled) so elevated runtime ACL verification in
# module_guard.zig exercises the real install boundary without modifying
# the repository root or its existing build tree.
param(
    [Parameter(Mandatory = $true)][string]$RepoRoot,
    [Parameter(Mandatory = $true)][scriptblock]$Action,
    [string[]]$RelativePaths = @(
        'build/nsp-product/runtime/release/nsp_croksor.dll',
        'build/nsp-product/runtime/release/libunwind.dll',
        'build/nsp-product/receiver/release/nsp_native_receiver.dll',
        'build/nsp-product/receiver/release/libunwind.dll',
        'build/native-hook-managed-v2/nsp_managed_hook_v2.dll',
        'build/native-hook-managed-v2/nsp_hook_control.exe',
        'build/native-hook-managed-v2/nsp_fixture_host.exe',
        'build/native-send/nsp_native_send.dll',
        'build/capture-scheduler-mmcss/nsp_native_capture.dll',
        'build/capture-fixture/nsp_fixture.dll',
        'modules/telemetry',
        'modules/visualization-contract/contract.py',
        'contracts/output-layouts.json',
        'tools/zig-scheduler'
    ),
    [string]$StageParent = [IO.Path]::GetTempPath()
)

$ErrorActionPreference = 'Stop'

$excludedStageDirNames = @(
    '.fingerprint',
    'deps',
    'incremental',
    'build',
    'examples',
    '__pycache__',
    '.zig-cache'
)
$allowedBuildFileExtensions = @(
    '.dll',
    '.exe',
    '.json',
    '.onnx',
    '.ps1',
    '.py',
    '.mjs',
    '.js',
    '.html',
    '.css',
    '.svg',
    '.png',
    '.wasm'
)
$excludedNonBuildFileExtensions = @(
    '.pyc',
    '.pyo',
    '.obj',
    '.o',
    '.pdb',
    '.rlib'
)

function Copy-StagedDirectory([string]$SourceDir, [string]$DestinationDir, [bool]$BuildSubtree) {
    New-Item -ItemType Directory -Path $DestinationDir -Force | Out-Null
    foreach ($child in (Get-ChildItem -LiteralPath $SourceDir -Force)) {
        if ($child.PSIsContainer) {
            if ($excludedStageDirNames -contains $child.Name.ToLowerInvariant()) {
                continue
            }
            Copy-StagedDirectory -SourceDir $child.FullName -DestinationDir (Join-Path $DestinationDir $child.Name) -BuildSubtree $BuildSubtree
        } else {
            $ext = $child.Extension.ToLowerInvariant()
            if ($BuildSubtree) {
                if ($allowedBuildFileExtensions -notcontains $ext) {
                    continue
                }
            } elseif ($excludedNonBuildFileExtensions -contains $ext) {
                continue
            }
            Copy-Item -LiteralPath $child.FullName -Destination (Join-Path $DestinationDir $child.Name) -Force
        }
    }
}

$resolvedRepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path.TrimEnd('\', '/')
if (-not (Test-Path -LiteralPath $StageParent -PathType Container)) {
    throw "Disposable stage parent directory does not exist: $StageParent"
}
$resolvedStageParent = (Resolve-Path -LiteralPath $StageParent).Path.TrimEnd('\', '/')

# Refuse to stage inside the repository checkout itself so repo root and build/
# ACLs, owners, and inheritance can never be altered.
$repoPrefix = $resolvedRepoRoot + '\'
if ($resolvedStageParent.Equals($resolvedRepoRoot, [StringComparison]::OrdinalIgnoreCase) -or
    $resolvedStageParent.StartsWith($repoPrefix, [StringComparison]::OrdinalIgnoreCase)) {
    throw "Disposable stage parent '$resolvedStageParent' must be outside repository root '$resolvedRepoRoot'."
}

$stageRoot = Join-Path $resolvedStageParent ('nsp-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
$isElevated = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

try {
    New-Item -ItemType Directory -Path $stageRoot -Force | Out-Null

    if ($isElevated) {
        & icacls.exe $stageRoot /setowner '*S-1-5-32-544' /Q
        if ($LASTEXITCODE) { throw 'Failed to set disposable install-stage owner' }

        $adminSid = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
        $systemSid = [Security.Principal.SecurityIdentifier]::new('S-1-5-18')
        $usersSid = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-545')
        $inherit = [Security.AccessControl.InheritanceFlags]::ContainerInherit -bor [Security.AccessControl.InheritanceFlags]::ObjectInherit
        $propagate = [Security.AccessControl.PropagationFlags]::None
        $allow = [Security.AccessControl.AccessControlType]::Allow

        $acl = [Security.AccessControl.DirectorySecurity]::new()
        $acl.SetAccessRuleProtection($true, $false)
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($systemSid, [Security.AccessControl.FileSystemRights]::FullControl, $inherit, $propagate, $allow))
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($adminSid, [Security.AccessControl.FileSystemRights]::FullControl, $inherit, $propagate, $allow))
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($usersSid, [Security.AccessControl.FileSystemRights]::ReadAndExecute, $inherit, $propagate, $allow))
        Set-Acl -LiteralPath $stageRoot -AclObject $acl
    }

    $stageBuildRoot = Join-Path $stageRoot 'build'
    New-Item -ItemType Directory -Path (Join-Path $stageBuildRoot 'nsp-product') -Force | Out-Null

    foreach ($relPath in $RelativePaths) {
        if ([string]::IsNullOrWhiteSpace($relPath)) { continue }
        $normalizedRel = $relPath.Replace('\', '/').TrimStart('/')
        $source = Join-Path $resolvedRepoRoot $relPath
        if (-not (Test-Path -LiteralPath $source)) { continue }

        $destination = Join-Path $stageRoot $relPath
        $destParent = Split-Path -Parent $destination
        if ($destParent -and -not (Test-Path -LiteralPath $destParent)) {
            New-Item -ItemType Directory -Path $destParent -Force | Out-Null
        }

        if (Test-Path -LiteralPath $source -PathType Container) {
            $isBuildSubtree = $normalizedRel.Equals('build', [StringComparison]::OrdinalIgnoreCase) -or
                $normalizedRel.StartsWith('build/', [StringComparison]::OrdinalIgnoreCase)
            Copy-StagedDirectory -SourceDir $source -DestinationDir $destination -BuildSubtree $isBuildSubtree
        } else {
            Copy-Item -LiteralPath $source -Destination $destination -Force
        }
    }

    if ($isElevated) {
        & icacls.exe $stageRoot /setowner '*S-1-5-32-544' /T /Q
        if ($LASTEXITCODE) { throw 'Failed to set disposable install-stage tree owner' }
        & icacls.exe $stageBuildRoot /reset /T /Q
        if ($LASTEXITCODE) { throw 'Failed to reset disposable install-stage ACL inheritance' }
    }

    & $Action $stageRoot
} finally {
    if (Test-Path -LiteralPath $stageRoot) {
        Remove-Item -LiteralPath $stageRoot -Recurse -Force
    }
}
