param(
 [Parameter(Mandatory=$true)][string]$Python,
 [ValidateSet('All','Core','Wasapi','SincResampler','NativeCapture','Asio','SpatialRenderer','FreeSurround','LsacAdapter','MediaFoundationDecoder','PackageRelease')]
 [string[]]$Suite = @('All')
)
$ErrorActionPreference='Stop'
$root=(Resolve-Path "$PSScriptRoot/../..").Path
Set-Location -LiteralPath $root
New-Item -ItemType Directory -Force build/ci-logs | Out-Null
New-Item -ItemType Directory -Force build/zig-scheduler | Out-Null
New-Item -ItemType Directory -Force build/ci-test | Out-Null

function Test-ShouldRun([string]$Name) {
 return ($Suite -contains 'All') -or ($Suite -contains $Name)
}

Start-Transcript build/ci-logs/contracts.txt
try {
 $needsCargo = (Test-ShouldRun 'Core') -or (Test-ShouldRun 'LsacAdapter') -or (Test-ShouldRun 'MediaFoundationDecoder')
 $needsLlvm = $needsCargo -or (Test-ShouldRun 'Wasapi') -or (Test-ShouldRun 'SincResampler') -or (Test-ShouldRun 'NativeCapture') -or (Test-ShouldRun 'Asio') -or (Test-ShouldRun 'SpatialRenderer') -or (Test-ShouldRun 'FreeSurround')

 if (Test-ShouldRun 'Core') {
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Test-ResolveLlvmBin.ps1
  if($LASTEXITCODE){throw 'LLVM toolchain resolver regression tests failed'}
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/ci/Test-PrepareWindows.ps1
  if($LASTEXITCODE){throw 'Windows toolchain preparation cleanup regression tests failed'}
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/ci/Test-InstallLayoutStage.ps1 -Python $Python
  if($LASTEXITCODE){throw 'Disposable install-layout staging regression tests failed'}
 }

 $cargoBin = $null
 if ($needsCargo) {
  $cargoHome = if ($env:CARGO_HOME) { $env:CARGO_HOME } else { 'work/rust/cargo' }
  $cargoBin = if ([IO.Path]::IsPathRooted($cargoHome)) { Join-Path $cargoHome 'bin/cargo.exe' } else { Join-Path $root (Join-Path $cargoHome 'bin/cargo.exe') }
  if (-not (Test-Path -LiteralPath $cargoBin)) { throw "Cargo binary not found: $cargoBin" }
 }

 $llvmPath = $null
 $clangExe = $null
 $clangxxExe = $null
 if ($needsLlvm) {
  $llvmPath = & "$root/tools/Resolve-LlvmBin.ps1" -Root $root -Tool 'clang.exe','clang++.exe','libunwind.dll'
  $env:PATH = "$llvmPath;$env:PATH"
  $clangExe = Join-Path $llvmPath 'clang.exe'
  $clangxxExe = Join-Path $llvmPath 'clang++.exe'
  $env:CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER = $clangExe
 }

 if (Test-ShouldRun 'Core') {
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
  $identity=[Security.Principal.WindowsIdentity]::GetCurrent()
  $principal=[Security.Principal.WindowsPrincipal]::new($identity)
  if($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
   # Stage elevated runtime tests in a disposable temp directory with install-layout
   # ACLs so module_guard.zig exercises the real admin-owned boundary without ever
   # altering the repository root or existing build tree.
   $savedTestRoot=$env:NSP_SCHEDULER_TEST_ROOT
   $savedTestExe=$env:NSP_SCHEDULER_TEST_EXE
   $savedBridgeDll=$env:NSP_RENDER_BRIDGE_TEST_DLL
   try {
    & "$root/tools/ci/Invoke-InstallLayoutStage.ps1" -RepoRoot $root -Action {
     param($stageRoot)
     Push-Location -LiteralPath $stageRoot
     try {
      & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'modules/zig-scheduler/Build.ps1') -TargetDirectory (Join-Path $stageRoot 'build/nsp-product')
      if($LASTEXITCODE){throw 'Zig unit tests failed'}
     } finally { Pop-Location }
     New-Item -ItemType Directory -Force (Join-Path $root 'build/nsp-product') | Out-Null
     Copy-Item -LiteralPath (Join-Path $stageRoot 'build/nsp-product/nsp-scheduler.exe') -Destination (Join-Path $root 'build/nsp-product/nsp-scheduler.exe') -Force
     $env:NSP_SCHEDULER_TEST_ROOT=$stageRoot
     $env:NSP_SCHEDULER_TEST_EXE=Join-Path $stageRoot 'build/nsp-product/nsp-scheduler.exe'
     $env:NSP_RENDER_BRIDGE_TEST_DLL=Join-Path $stageRoot 'build/nsp-product/runtime/release/nsp_croksor.dll'
     & $Python (Join-Path $root 'modules/zig-scheduler/Test-Scheduler.py')
     if($LASTEXITCODE){throw 'Scheduler lifecycle contracts failed'}
    }
   } finally {
    $env:NSP_SCHEDULER_TEST_ROOT=$savedTestRoot
    $env:NSP_SCHEDULER_TEST_EXE=$savedTestExe
    $env:NSP_RENDER_BRIDGE_TEST_DLL=$savedBridgeDll
   }
   $env:NSP_SCHEDULER_TEST_EXE=Join-Path $root 'build/nsp-product/nsp-scheduler.exe'
   $env:NSP_RENDER_BRIDGE_TEST_DLL=Join-Path $root 'build/nsp-product/runtime/release/nsp_croksor.dll'
  } else {
   & powershell.exe -NoProfile -ExecutionPolicy Bypass -File modules/zig-scheduler/Build.ps1 -TargetDirectory build/nsp-product
   if($LASTEXITCODE){throw 'Zig unit tests failed'}
   $env:NSP_SCHEDULER_TEST_EXE=Join-Path $root 'build/nsp-product/nsp-scheduler.exe'
   $env:NSP_RENDER_BRIDGE_TEST_DLL=Join-Path $root 'build/nsp-product/runtime/release/nsp_croksor.dll'
   & $Python modules/zig-scheduler/Test-Scheduler.py
   if($LASTEXITCODE){throw 'Scheduler lifecycle contracts failed'}
  }
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/ci/Test-WebHostUser.ps1 -Python $Python -HostExecutable $env:NSP_SCHEDULER_TEST_EXE
  if($LASTEXITCODE){throw 'Web host contracts failed'}
 }

 if (Test-ShouldRun 'LsacAdapter') {
  Write-Output 'Running offline suite: LsacAdapter'
  $lsacTestArgs = @(
   '+1.97.1-x86_64-pc-windows-gnullvm', 'test',
   '--lib', '--locked', '--offline',
   '--target', 'x86_64-pc-windows-gnullvm',
   '--manifest-path', 'modules/lsac-adapter/Cargo.toml',
   '--target-dir', (Join-Path $root 'build/ci-test/lsac-adapter')
  )
  & $cargoBin @lsacTestArgs
  if($LASTEXITCODE){throw 'Offline suite failed: LsacAdapter (modules/lsac-adapter/Cargo.toml)'}
 }

 if (Test-ShouldRun 'MediaFoundationDecoder') {
  Write-Output 'Running offline suite: MediaFoundationDecoder'
  $savedOmniphonyCommit = [Environment]::GetEnvironmentVariable('HARLETTY_BUILD_OMNIPHONY_COMMIT', 'Process')
  [Environment]::SetEnvironmentVariable('HARLETTY_BUILD_OMNIPHONY_COMMIT', 'nsp-vendored-bridge-api-0.6.0', 'Process')
  try {
   $mfDecoderTargetDir = Join-Path $root 'build/ci-test/media-foundation-decoder'
   $mfDecoderTestArgs = @(
    '+1.97.1-x86_64-pc-windows-gnullvm', 'test',
    '--lib', '--locked', '--offline',
    '--target', 'x86_64-pc-windows-gnullvm',
    '--manifest-path', 'modules/media-foundation/decoder/Cargo.toml',
    '--target-dir', $mfDecoderTargetDir
   )
   & $cargoBin @mfDecoderTestArgs
   if($LASTEXITCODE){throw 'Offline suite failed: MediaFoundationDecoder (nsp-mf-decoder)'}
   $dolbyBridgeTestArgs = $mfDecoderTestArgs + @('-p', 'bridge-family-dolby')
   & $cargoBin @dolbyBridgeTestArgs
   if($LASTEXITCODE){throw 'Offline suite failed: MediaFoundationDecoder (bridge-family-dolby)'}
  } finally {
   [Environment]::SetEnvironmentVariable('HARLETTY_BUILD_OMNIPHONY_COMMIT', $savedOmniphonyCommit, 'Process')
  }
 }

 if (Test-ShouldRun 'Wasapi') {
  Write-Output 'Running offline suite: Wasapi'
  $wasapiOut = Join-Path $root 'build/ci-test/wasapi'
  New-Item -ItemType Directory -Force $wasapiOut | Out-Null
  $wasapiExe = Join-Path $wasapiOut 'wasapi_pool_tests.exe'
  & $clangxxExe -std=c++20 -O2 -DNSP_WASAPI_MOCK_TEST -DNOMINMAX `
   -Imodules/audio-backends/src -Imodules/audio-backends/tests `
   modules/audio-backends/tests/wasapi_pool_tests.cpp `
   modules/audio-backends/src/wasapi_pool.cpp `
   modules/audio-backends/src/sinc_resampler.cpp `
   -o $wasapiExe
  if($LASTEXITCODE){throw 'Offline suite build failed: Wasapi (wasapi_pool_tests.cpp)'}
  & $wasapiExe
  if($LASTEXITCODE){throw 'Offline suite failed: Wasapi (wasapi_pool_tests.exe)'}
 }

 if (Test-ShouldRun 'SincResampler') {
  Write-Output 'Running offline suite: SincResampler'
  $sincOut = Join-Path $root 'build/ci-test/sinc-resampler'
  New-Item -ItemType Directory -Force $sincOut | Out-Null
  $sincExe = Join-Path $sincOut 'sinc_resampler_tests.exe'
  & $clangxxExe -std=c++20 -O2 -DNOMINMAX `
   -Imodules/audio-backends/src `
   modules/audio-backends/tests/sinc_resampler_tests.cpp `
   modules/audio-backends/src/sinc_resampler.cpp `
   -o $sincExe
  if($LASTEXITCODE){throw 'Offline suite build failed: SincResampler (sinc_resampler_tests.cpp)'}
  & $sincExe --deterministic
  if($LASTEXITCODE){throw 'Offline suite failed: SincResampler (sinc_resampler_tests.exe)'}
 }

 if (Test-ShouldRun 'NativeCapture') {
  Write-Output 'Running offline suite: NativeCapture'
  $captureOut = Join-Path $root 'build/ci-test/native-capture'
  New-Item -ItemType Directory -Force $captureOut | Out-Null
  $captureExe = Join-Path $captureOut 'test_capture_recovery.exe'
  & $clangExe -O2 -fms-extensions -Wall -Wextra -Imodules/native-capture `
   modules/native-capture/test_capture_recovery.c `
   -o $captureExe
  if($LASTEXITCODE){throw 'Offline suite build failed: NativeCapture (test_capture_recovery.c)'}
  & $captureExe
  if($LASTEXITCODE){throw 'Offline suite failed: NativeCapture (test_capture_recovery.exe)'}
 }

 if (Test-ShouldRun 'Asio') {
  Write-Output 'Running offline suite: Asio'
  $asioOut = Join-Path $root 'build/ci-test/asio'
  New-Item -ItemType Directory -Force $asioOut | Out-Null
  & $Python tools/asio-output/Test-DeviceModule.py --compiler $clangxxExe --output $asioOut --host-abi
  if($LASTEXITCODE){throw 'Offline suite failed: Asio (tools/asio-output/Test-DeviceModule.py)'}
 }

 if (Test-ShouldRun 'SpatialRenderer') {
  Write-Output 'Running offline suite: SpatialRenderer'
  $spatialOut = Join-Path $root 'build/ci-test/spatial-renderer'
  New-Item -ItemType Directory -Force $spatialOut | Out-Null
  $spatialExe = Join-Path $spatialOut 'native_scene_gain_ramp_tests.exe'
  & $clangxxExe -std=c++20 -O2 -DUNICODE -D_UNICODE -DNOMINMAX `
   -Imodules/audio-backends/src `
   modules/audio-backends/tests/native_scene_gain_ramp_tests.cpp `
   modules/audio-backends/src/native_scene.cpp `
   modules/audio-backends/src/metadata_renderer.cpp `
   modules/audio-backends/src/point_geometry.cpp `
   modules/audio-backends/src/speaker_identity.cpp `
   -o $spatialExe
  if($LASTEXITCODE){throw 'Offline suite build failed: SpatialRenderer (native_scene_gain_ramp_tests.cpp)'}
  & $spatialExe
  if($LASTEXITCODE){throw 'Offline suite failed: SpatialRenderer (native_scene_gain_ramp_tests.exe)'}
  $spatialPlanarExe = Join-Path $spatialOut 'spatial_renderer_planar_soa_tests.exe'
  & $clangxxExe -std=c++20 -O2 -DUNICODE -D_UNICODE -DNOMINMAX `
   -Imodules/audio-backends/src `
   modules/audio-backends/tests/spatial_renderer_planar_soa_tests.cpp `
   modules/audio-backends/src/spatial_renderer_c.cpp `
   modules/audio-backends/src/native_scene.cpp `
   modules/audio-backends/src/metadata_renderer.cpp `
   modules/audio-backends/src/point_geometry.cpp `
   modules/audio-backends/src/speaker_identity.cpp `
   -o $spatialPlanarExe
  if($LASTEXITCODE){throw 'Offline suite build failed: SpatialRenderer (spatial_renderer_planar_soa_tests.cpp)'}
  & $spatialPlanarExe
  if($LASTEXITCODE){throw 'Offline suite failed: SpatialRenderer (spatial_renderer_planar_soa_tests.exe)'}
 }

 if (Test-ShouldRun 'FreeSurround') {
  Write-Output 'Running offline suite: FreeSurround'
  $fsOut = Join-Path $root 'build/ci-test/freesurround'
  New-Item -ItemType Directory -Force $fsOut | Out-Null
  $fftObj = Join-Path $fsOut 'fft.o'
  $fftrObj = Join-Path $fsOut 'fftr.o'
  $fsExe = Join-Path $fsOut 'test_fidelity.exe'
  & $clangExe -O2 -c modules/freesurround/vendor/kissfft/kiss_fft.c -o $fftObj
  if($LASTEXITCODE){throw 'Offline suite build failed: FreeSurround (kiss_fft.c)'}
  & $clangExe -O2 -c modules/freesurround/vendor/kissfft/kiss_fftr.c -o $fftrObj
  if($LASTEXITCODE){throw 'Offline suite build failed: FreeSurround (kiss_fftr.c)'}
  & $clangxxExe -std=c++20 -O2 -DTARGET_WINDOWS -DNSP_FS_WINDOW=480 -DNSP_FS_HALF_HOP `
   modules/freesurround/test_fidelity.cpp `
   modules/freesurround/freesurround.cpp `
   modules/freesurround/vendor/FreeSurroundDecoder.cpp `
   modules/freesurround/vendor/ChannelMaps.cpp `
   $fftObj $fftrObj `
   -o $fsExe
  if($LASTEXITCODE){throw 'Offline suite build failed: FreeSurround (test_fidelity.cpp)'}
  & $fsExe
  if($LASTEXITCODE){throw 'Offline suite failed: FreeSurround (test_fidelity.exe)'}
 }

 $pythonTestDirs = @()
 if (Test-ShouldRun 'Core') {
  $pythonTestDirs += @('modules/pipeline-init','modules/telemetry','modules/croksor','tools/edid-probe','modules/visualization-contract')
 }
 if (Test-ShouldRun 'PackageRelease') {
  $pythonTestDirs += 'tools/ci'
 }
 foreach($directory in $pythonTestDirs){
  & $Python -m unittest discover -s $directory -p 'test_*.py' -v
  if($LASTEXITCODE){throw "Python contracts failed: $directory"}
 }

 if (Test-ShouldRun 'Core') {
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
 }
 Write-Output 'Public candidate source/build/isolated checks completed; no device playback or package acceptance claimed.'
} finally { Stop-Transcript }
