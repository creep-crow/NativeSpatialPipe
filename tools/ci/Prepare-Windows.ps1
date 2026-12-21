# Cold bootstrap for a GitHub-hosted Windows runner. No machine audio changes.
param(
    [ValidateSet('All','LLVM','Zig','Rust','Sources')][string]$Stage='All',
    [string]$Root=''
)
$ErrorActionPreference='Stop'
$ProgressPreference='SilentlyContinue'
$root=if([string]::IsNullOrWhiteSpace($Root)){(Resolve-Path "$PSScriptRoot/../..").Path}else{(Resolve-Path -LiteralPath $Root).Path}
Set-Location -LiteralPath $root
$tools=Join-Path $root 'work/ci-toolchains'
New-Item -ItemType Directory -Force $tools | Out-Null
function Get-NormalizedPath([string]$Path) {
    if([string]::IsNullOrWhiteSpace($Path)){throw 'Toolchain path cannot be empty'}
    $combined=if([IO.Path]::IsPathRooted($Path)){$Path}else{Join-Path $root $Path}
    $full=[IO.Path]::GetFullPath($combined)
    $pathRoot=[IO.Path]::GetPathRoot($full)
    if($full.Length -gt $pathRoot.Length) {
        $full=$full.TrimEnd([IO.Path]::DirectorySeparatorChar,[IO.Path]::AltDirectorySeparatorChar)
    }
    return $full
}
$managedLlvmLayout=Get-NormalizedPath (Join-Path $root 'work/rust-bootstrap/llvm-fast/llvm-mingw-20261006-ucrt-x86_64')
$managedLlvmStaging=Get-NormalizedPath (Join-Path $tools 'llvm-mingw-20261006-ucrt-x86_64')
$managedZigLayout=Get-NormalizedPath (Join-Path $root 'work/zig-bootstrap/zig-windows-x86_64-0.13.0')
$managedZigStaging=Get-NormalizedPath (Join-Path $tools 'zig-windows-x86_64-0.13.0')
$managedCargoHome=Get-NormalizedPath (Join-Path $root 'work/rust/cargo')
$managedCargoBin=Get-NormalizedPath (Join-Path $managedCargoHome 'bin')
$managedRustupHome=Get-NormalizedPath (Join-Path $root 'work/rust/rustup')
function Assert-WorkPath([string]$Path,[string]$Action) {
    $allowed=(Get-NormalizedPath (Join-Path $root 'work'))+[IO.Path]::DirectorySeparatorChar
    $normalized=Get-NormalizedPath $Path
    if(-not $normalized.StartsWith($allowed,[StringComparison]::OrdinalIgnoreCase)){throw "Toolchain $Action escapes workspace work directory: $Path"}
}
function Assert-ManagedCleanupTargets([object[]]$TargetPairs) {
    $validated=@()
    foreach($pair in $TargetPairs) {
        $actual=Get-NormalizedPath $pair.Actual
        $expected=Get-NormalizedPath $pair.Expected
        if(-not [string]::Equals($actual,$expected,[StringComparison]::OrdinalIgnoreCase)) {
            throw "Refusing to clean unmanaged $($pair.Name) directory '$actual'. Automatic cleanup is restricted to exact managed cache directory '$expected'."
        }
        $validated+=$actual
    }
    return $validated
}
function Remove-ManagedDirectories([object[]]$TargetPairs) {
    $validated=@(Assert-ManagedCleanupTargets $TargetPairs)
    foreach($dir in $validated) {
        if(Test-Path -LiteralPath $dir) {
            Remove-Item -LiteralPath $dir -Recurse -Force
        }
    }
}
function Move-Toolchain([string]$Source,[string]$Destination) {
    foreach($candidate in @($Source,$Destination)) {
        Assert-WorkPath $candidate 'move'
    }
    if(Test-Path -LiteralPath $Destination){throw 'Toolchain destination already exists'}
    Move-Item -LiteralPath $Source -Destination $Destination
}
function Test-ToolCommand([string]$Executable,[string[]]$Arguments) {
    if(-not (Test-Path -LiteralPath $Executable -PathType Leaf)){return $false}
    $previousErrorAction=$ErrorActionPreference
    $ErrorActionPreference='Continue'
    try {
        $global:LASTEXITCODE=0
        & $Executable @Arguments 2>&1 | Out-Host
        $ok=($LASTEXITCODE -eq 0)
        $global:LASTEXITCODE=0
        return $ok
    } catch {
        $global:LASTEXITCODE=0
        return $false
    } finally {
        $ErrorActionPreference=$previousErrorAction
    }
}
function Download-Verified([string]$Url,[string]$File,[string]$Sha256) {
    Write-Output "Downloading: $Url"
    & curl.exe --fail --location --silent --show-error --retry 2 --connect-timeout 30 --max-time 300 --output $File $Url
    if ($LASTEXITCODE) { throw "Download failed: $Url" }
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $File).Hash -ine $Sha256) {
        throw "Download hash mismatch: $Url"
    }
    Write-Output "Verified SHA256: $File"
}
if($Stage -in @('All','LLVM')) {
$layout=$managedLlvmLayout
$llvm=Join-Path $layout 'bin'
$clang=Join-Path $llvm 'clang.exe'
if(Test-ToolCommand $clang @('--version')) {
    Write-Output "Using cached LLVM-MinGW: $layout"
} else {
    if(Test-Path -LiteralPath $layout) {
        Write-Output "Cached LLVM-MinGW failed verification; removing partial directory: $layout"
    }
    Remove-ManagedDirectories @(
        @{ Name='LLVM layout'; Actual=$layout; Expected=$managedLlvmLayout },
        @{ Name='LLVM staging'; Actual=$managedLlvmStaging; Expected=$managedLlvmStaging }
    )
    Download-Verified 'https://github.com/mstorsjo/llvm-mingw/releases/download/20261006/llvm-mingw-20261006-ucrt-x86_64.zip' "$tools/llvm.zip" '317492c456aa27ee607a5919f1d2d38dcdc1112516a24d0bf4b00d078f52d17a'
    Write-Output 'Extracting LLVM-MinGW with Windows tar'
    & tar.exe -xf "$tools/llvm.zip" -C $tools
    if ($LASTEXITCODE) { throw 'LLVM extraction failed' }
    $extractedLlvm=Join-Path $tools 'llvm-mingw-20261006-ucrt-x86_64/bin'
    New-Item -ItemType Directory -Force (Split-Path $layout)|Out-Null
    Move-Toolchain (Split-Path $extractedLlvm) $layout
    & $clang --version
    if ($LASTEXITCODE) { throw 'LLVM clang is unavailable' }
}
$env:NSP_LLVM_BIN=$llvm
$env:PATH="$llvm;$env:PATH"
if($env:GITHUB_ENV) {
    "NSP_LLVM_BIN=$llvm" | Out-File -FilePath $env:GITHUB_ENV -Encoding utf8 -Append
}
if($env:GITHUB_PATH) {
    $llvm | Out-File -FilePath $env:GITHUB_PATH -Encoding utf8 -Append
}
}
if($Stage -in @('All','Zig')) {
$layout=$managedZigLayout
$zig=Join-Path $layout 'zig.exe'
if(Test-ToolCommand $zig @('version')) {
    Write-Output "Using cached Zig: $layout"
} else {
    if(Test-Path -LiteralPath $layout) {
        Write-Output "Cached Zig failed verification; removing partial directory: $layout"
    }
    Remove-ManagedDirectories @(
        @{ Name='Zig layout'; Actual=$layout; Expected=$managedZigLayout },
        @{ Name='Zig staging'; Actual=$managedZigStaging; Expected=$managedZigStaging }
    )
    Download-Verified 'https://ziglang.org/download/0.13.0/zig-windows-x86_64-0.13.0.zip' "$tools/zig.zip" 'd859994725ef9402381e557c60bb57497215682e355204d754ee3df75ee3c158'
    Write-Output 'Extracting Zig with Windows tar'
    & tar.exe -xf "$tools/zig.zip" -C $tools
    if ($LASTEXITCODE) { throw 'Zig extraction failed' }
    $extractedZig=Join-Path $tools 'zig-windows-x86_64-0.13.0/zig.exe'
    New-Item -ItemType Directory -Force (Split-Path $layout)|Out-Null
    Move-Toolchain (Split-Path $extractedZig) $layout
    & $zig version
    if ($LASTEXITCODE) { throw 'Zig is unavailable' }
}
$env:NSP_ZIG=$zig
if($env:GITHUB_ENV) {
    "NSP_ZIG=$zig" | Out-File -FilePath $env:GITHUB_ENV -Encoding utf8 -Append
}
}

if($Stage -in @('All','Rust')) {
$cargoHome=Get-NormalizedPath $(if(-not [string]::IsNullOrWhiteSpace($env:CARGO_HOME)){$env:CARGO_HOME}else{$managedCargoHome})
$rustupHome=Get-NormalizedPath $(if(-not [string]::IsNullOrWhiteSpace($env:RUSTUP_HOME)){$env:RUSTUP_HOME}else{$managedRustupHome})
$env:CARGO_HOME=$cargoHome
$env:RUSTUP_HOME=$rustupHome
$cargoBin=Get-NormalizedPath (Join-Path $cargoHome 'bin')
$rustup=Join-Path $cargoBin 'rustup.exe'
$cargo=Join-Path $cargoBin 'cargo.exe'
$rustToolchain='1.97.1-x86_64-pc-windows-gnullvm'
$rustCached=(Test-ToolCommand $cargo @('--version')) -and (Test-ToolCommand $cargo @("+$rustToolchain",'fmt','--version')) -and (Test-ToolCommand $cargo @("+$rustToolchain",'clippy','--version'))
if($rustCached) {
    Write-Output "Using cached Rust toolchain: $rustupHome"
} else {
    $rustCleanupTargets=@(
        @{ Name='RUSTUP_HOME'; Actual=$rustupHome; Expected=$managedRustupHome },
        @{ Name='CARGO_HOME/bin'; Actual=$cargoBin; Expected=$managedCargoBin }
    )
    $null=Assert-ManagedCleanupTargets $rustCleanupTargets
    if((Test-Path -LiteralPath $rustupHome) -or (Test-Path -LiteralPath $cargoBin)) {
        Write-Output "Cached Rust toolchain failed verification; removing partial directories: $rustupHome, $cargoBin"
        Remove-ManagedDirectories $rustCleanupTargets
    }
    Download-Verified 'https://static.rust-lang.org/rustup/archive/1.28.2/x86_64-pc-windows-gnu/rustup-init.exe' "$tools/rustup-init.exe" 'ccbfd951d8024856043b3a0c3903a59f39937bce8d3074768b0d3da55f21e817'
    $env:RUSTUP_INIT_SKIP_PATH_CHECK='yes'
    & "$tools/rustup-init.exe" -y --no-modify-path --profile minimal --default-host x86_64-pc-windows-gnullvm --default-toolchain 1.97.1
    if ($LASTEXITCODE) { throw 'Pinned Rust installation failed' }
    & $rustup component add --toolchain $rustToolchain rustfmt clippy
    if ($LASTEXITCODE) { throw 'Pinned Rust lint component installation failed' }
    & $cargo --version
    if ($LASTEXITCODE) { throw 'Cargo is unavailable' }
    & $cargo "+$rustToolchain" fmt --version
    if ($LASTEXITCODE) { throw 'rustfmt is unavailable' }
    & $cargo "+$rustToolchain" clippy --version
    if ($LASTEXITCODE) { throw 'clippy is unavailable' }
}
}

function Checkout-Pinned([string]$Url,[string]$Path,[string]$Revision) {
    New-Item -ItemType Directory -Force $Path | Out-Null
    & git -C $Path init -q
    if ($LASTEXITCODE) { throw 'Dependency init failed' }
    & git -C $Path remote add origin $Url
    if ($LASTEXITCODE) { throw 'Dependency remote failed' }
    & git -C $Path fetch --depth 1 origin $Revision
    if ($LASTEXITCODE) { throw "Dependency fetch failed: $Url" }
    & git -C $Path checkout --detach FETCH_HEAD
    if ($LASTEXITCODE) { throw 'Dependency checkout failed' }
    if ((& git -C $Path rev-parse HEAD).Trim() -ne $Revision) { throw 'Dependency revision mismatch' }
}
if($Stage -in @('All','Sources')) {
Checkout-Pinned 'https://github.com/TsudaKageyu/minhook.git' 'work/minhook' 'c3fcafdc10146beb5919319d0683e44e3c30d537'
Checkout-Pinned 'https://github.com/AOMediaCodec/roar.git' 'work/roar' 'b3051102efaab6a7c44399c9bc9f986a0f822a22'
& git clone --shared --no-checkout work/roar work/roar-product-1.1
if ($LASTEXITCODE) { throw 'ROAR product checkout failed' }
& git -C work/roar-product-1.1 checkout --detach b3051102efaab6a7c44399c9bc9f986a0f822a22
if ($LASTEXITCODE) { throw 'ROAR pin checkout failed' }
& git -C work/roar-product-1.1 apply --ignore-space-change "$root/modules/croksor/patches/roar-1.1-validated.patch"
if ($LASTEXITCODE) { throw 'ROAR product patch failed' }
$cargo=Join-Path $env:CARGO_HOME 'bin/cargo.exe'
foreach ($manifest in @('modules/native-receiver/Cargo.toml','modules/croksor/Cargo.toml','modules/lsac-adapter/Cargo.toml','modules/media-foundation/decoder/Cargo.toml')) {
    $registry=if($manifest -eq 'modules/croksor/Cargo.toml'){@('--config',"$root/tools/aoip/cargo-official-index.toml")}else{@()}
    & $cargo +1.97.1-x86_64-pc-windows-gnullvm @registry fetch --locked --target x86_64-pc-windows-gnullvm --manifest-path $manifest
    if ($LASTEXITCODE) { throw "Locked dependency fetch failed: $manifest" }
}
}
