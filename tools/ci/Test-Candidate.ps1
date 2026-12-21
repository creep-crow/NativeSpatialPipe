param([Parameter(Mandatory=$true)][string]$Python)
$ErrorActionPreference='Stop'
$root=(Resolve-Path "$PSScriptRoot/../..").Path
Set-Location -LiteralPath $root
New-Item -ItemType Directory -Force build/ci-logs | Out-Null
New-Item -ItemType Directory -Force build/zig-scheduler | Out-Null
Start-Transcript build/ci-logs/contracts.txt
try {
 & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Test-ResolveLlvmBin.ps1
 if($LASTEXITCODE){throw 'LLVM toolchain resolver regression tests failed'}
 & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/ci/Test-PrepareWindows.ps1
 if($LASTEXITCODE){throw 'Windows toolchain preparation cleanup regression tests failed'}
 $cargoHome = if ($env:CARGO_HOME) { $env:CARGO_HOME } else { 'work/rust/cargo' }
 $cargoBin = if ([IO.Path]::IsPathRooted($cargoHome)) { Join-Path $cargoHome 'bin/cargo.exe' } else { Join-Path $root (Join-Path $cargoHome 'bin/cargo.exe') }
 if (-not (Test-Path -LiteralPath $cargoBin)) { throw "Cargo binary not found: $cargoBin" }
 $llvmPath = & "$root/tools/Resolve-LlvmBin.ps1" -Root $root -Tool 'clang.exe','libunwind.dll'
 $env:PATH = "$llvmPath;$env:PATH"
 $env:CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER = Join-Path $llvmPath 'clang.exe'
 $croksorTestArgs = @(
  '+1.97.1-x86_64-pc-windows-gnullvm', 'test',
  '--config', "$root/tools/aoip/cargo-official-index.toml",
  '--lib', '--locked', '--offline',
  '--target', 'x86_64-pc-windows-gnullvm',
  '--manifest-path', 'modules/croksor/Cargo.toml',
  '--target-dir', (Join-Path $root 'build/ci-test/croksor')
 )
 & $cargoBin @croksorTestArgs
 if($LASTEXITCODE){throw 'Croksor Rust unit tests failed'}
 & powershell.exe -NoProfile -ExecutionPolicy Bypass -File modules/zig-scheduler/Build.ps1 -TargetDirectory build/nsp-product
 if($LASTEXITCODE){throw 'Zig unit tests failed'}
 $env:NSP_SCHEDULER_TEST_EXE=Join-Path $root 'build/nsp-product/nsp-scheduler.exe'
 $env:NSP_RENDER_BRIDGE_TEST_DLL=Join-Path $root 'build/nsp-product/runtime/release/nsp_croksor.dll'
 & $Python modules/zig-scheduler/Test-Scheduler.py
 if($LASTEXITCODE){throw 'Scheduler lifecycle contracts failed'}
 & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/ci/Test-WebHostUser.ps1 -Python $Python -HostExecutable $env:NSP_SCHEDULER_TEST_EXE
 if($LASTEXITCODE){throw 'Web host contracts failed'}
 foreach($directory in @('modules/pipeline-init','modules/telemetry','modules/croksor','tools/edid-probe','modules/visualization-contract')){
  & $Python -m unittest discover -s $directory -p 'test_*.py' -v
  if($LASTEXITCODE){throw "Python contracts failed: $directory"}
 }
 & $Python tools/capture-profile/test_extract.py
 if($LASTEXITCODE){throw 'Synthetic capture-profile extraction failed'}
 & node modules/visualization-frontend/test-contrast.js
 if($LASTEXITCODE){throw 'Frontend contrast contract failed'}
 Push-Location modules/visualization-frontend
 try {
  $env:NPM_CONFIG_UPDATE_NOTIFIER='false'
  & npm run test:offline
  if($LASTEXITCODE){throw 'Frontend offline contracts failed'}
 } finally { Pop-Location }
 & node --test modules/browser-identity/atomic-file.test.mjs
 if($LASTEXITCODE){throw 'Browser identity atomic-file contract failed'}
 Write-Output 'Public candidate source/build/isolated checks completed; no device playback or package acceptance claimed.'
} finally { Stop-Transcript }
