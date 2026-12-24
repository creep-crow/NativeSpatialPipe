# AGENTS.md

This file documents the local lint, format, build, test, and source-manifest
commands required by CI for contributors and coding agents working in
`NativeSpatialPipe`.

## Repository Scope and Vendored Exclusions

Production modules live under `modules/`, and supporting scripts live under
`tools/`. Root linters and formatters exclude vendored third-party trees to
avoid upstream merge conflicts and unnecessary manifest churn:

- `modules/inferno-windows/`
- `modules/media-foundation/decoder/vendor/`
- `modules/audio-backends/third_party/`
- `modules/freesurround/vendor/`

Do not strip trailing whitespace or rewrite line endings in `.patch` files.

## Pre-commit Setup

Install the pinned hooks once per clone (Python 3.12+):

```bash
python -m pip install ruff==0.17.6 pre-commit==4.7.0
pre-commit install
```

Run all default hooks (hygiene, Ruff lint/format, Markdown encoding, and source
manifest verification):

```bash
pre-commit run --all-files
```

When Rust and Zig 0.13.0 are on `PATH`, you can also run the manual native
format hooks:

```bash
pre-commit run --hook-stage manual --all-files
```

## Fast Static Checks (Linux CI: `.github/workflows/lint.yml`)

Every push and pull request to `main` or `alphadev` runs these strict check-only
commands on `ubuntu-latest`:

```bash
ruff check tools modules
ruff format --check tools modules
while IFS= read -r -d '' file; do
  case "$file" in
    modules/inferno-windows/*|modules/media-foundation/decoder/vendor/*|modules/audio-backends/third_party/*|modules/freesurround/vendor/*) continue ;;
  esac
  node --check "$file"
done < <(git ls-files -z '*.js' '*.mjs')
python tools/Check-MarkdownEncoding.py .
python -m unittest discover -s tools/ci -p 'test_*.py' -v
pre-commit run --all-files
python tools/ci/Verify-Candidate.py
```

To auto-format first-party Python files locally before committing:

```bash
ruff format tools modules
```

## Native Windows Lint Checks (Windows CI: `.github/workflows/windows-build.yml`)

After bootstrapping pinned toolchains with `./tools/ci/Prepare-Windows.ps1 -Stage All`,
Windows CI runs strict check-only native linting via `./tools/ci/Lint-Windows.ps1`:

```powershell
./tools/ci/Lint-Windows.ps1
```

This script executes:

1. **Rust formatting** (`rustfmt` on pinned Rust `1.97.1-x86_64-pc-windows-gnullvm`):
   ```powershell
   cargo +1.97.1-x86_64-pc-windows-gnullvm fmt --manifest-path modules/native-receiver/Cargo.toml '--' --check
   cargo +1.97.1-x86_64-pc-windows-gnullvm fmt --manifest-path modules/croksor/Cargo.toml '--' --check
   cargo +1.97.1-x86_64-pc-windows-gnullvm fmt --manifest-path modules/lsac-adapter/Cargo.toml '--' --check
   cargo +1.97.1-x86_64-pc-windows-gnullvm fmt --manifest-path modules/media-foundation/decoder/Cargo.toml '--' --check
   ```
2. **Rust linting** (`clippy` offline with lockfiles, warnings denied):
   ```powershell
   cargo +1.97.1-x86_64-pc-windows-gnullvm clippy --no-deps --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/native-receiver/Cargo.toml '--' -D warnings
   cargo +1.97.1-x86_64-pc-windows-gnullvm clippy --config tools/aoip/cargo-official-index.toml --no-deps --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/croksor/Cargo.toml '--' -D warnings
   cargo +1.97.1-x86_64-pc-windows-gnullvm clippy --no-deps --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/lsac-adapter/Cargo.toml '--' -D warnings
   $env:HARLETTY_BUILD_OMNIPHONY_COMMIT = 'nsp-vendored-bridge-api-0.6.0'
   cargo +1.97.1-x86_64-pc-windows-gnullvm clippy --no-deps --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/media-foundation/decoder/Cargo.toml '--' -D warnings
   ```
3. **Zig formatting** (pinned Zig `0.13.0`):
   ```powershell
   & $env:NSP_ZIG fmt --check modules/zig-scheduler
   ```
4. **PowerShell syntax check**:
   Parses every first-party tracked `.ps1` file with
   `[System.Management.Automation.Language.Parser]::ParseFile` and fails on any
   syntax error.

## Build and Isolated Contract Tests

Windows CI builds the product and runs isolated contracts with:

```powershell
./tools/Build-Product.ps1 -Python (Get-Command python.exe).Source -MediaFoundation -PcmCapture -BrowserIdentity -Wasapi
./modules/freesurround/Build.ps1 -TargetDirectory build/freesurround-mature480 -Window 480 -HalfHop
./tools/ci/Test-Candidate.ps1 -Python (Get-Command python.exe).Source
```

`tools/ci/Test-Candidate.ps1` runs all suites by default (`-Suite All`) and keeps
all compiled test artifacts under `build/ci-test/`. To run one or more suites
locally, pass `-Suite` with any combination of `Core`, `Wasapi`, `SincResampler`,
`NativeCapture`, `Asio`, `SpatialRenderer`, `FreeSurround`, `LsacAdapter`,
`MediaFoundationDecoder`, or `PackageRelease`:

```powershell
./tools/ci/Test-Candidate.ps1 -Python (Get-Command python.exe).Source -Suite Wasapi
./tools/ci/Test-Candidate.ps1 -Python (Get-Command python.exe).Source -Suite Asio,SpatialRenderer
```

Individual offline suites (exact CI commands):

```powershell
$llvm = ./tools/Resolve-LlvmBin.ps1 -Tool 'clang.exe','clang++.exe','libunwind.dll'
$env:PATH = "$llvm;$env:PATH"

# 1. Mock-WASAPI C++20 suite
New-Item -ItemType Directory -Force build/ci-test/wasapi | Out-Null
& "$llvm/clang++.exe" -std=c++20 -O2 -DNSP_WASAPI_MOCK_TEST -DNOMINMAX -Imodules/audio-backends/src -Imodules/audio-backends/tests modules/audio-backends/tests/wasapi_pool_tests.cpp modules/audio-backends/src/wasapi_pool.cpp modules/audio-backends/src/sinc_resampler.cpp -o build/ci-test/wasapi/wasapi_pool_tests.exe
./build/ci-test/wasapi/wasapi_pool_tests.exe

# 2. Sinc resampler C++20 deterministic suite
New-Item -ItemType Directory -Force build/ci-test/sinc-resampler | Out-Null
& "$llvm/clang++.exe" -std=c++20 -O2 -DNOMINMAX -Imodules/audio-backends/src modules/audio-backends/tests/sinc_resampler_tests.cpp modules/audio-backends/src/sinc_resampler.cpp -o build/ci-test/sinc-resampler/sinc_resampler_tests.exe
./build/ci-test/sinc-resampler/sinc_resampler_tests.exe --deterministic

# 3. Native-capture synthetic 48 kHz recovery suite
New-Item -ItemType Directory -Force build/ci-test/native-capture | Out-Null
& "$llvm/clang.exe" -O2 -fms-extensions -Wall -Wextra -Imodules/native-capture modules/native-capture/test_capture_recovery.c -o build/ci-test/native-capture/test_capture_recovery.exe
./build/ci-test/native-capture/test_capture_recovery.exe

# 4. ASIO fake-driver & Zig host-ABI suite + spatial-renderer gain-ramp & planar-SoA suites
python tools/asio-output/Test-DeviceModule.py --compiler "$llvm/clang++.exe" --output build/ci-test/asio --host-abi
New-Item -ItemType Directory -Force build/ci-test/spatial-renderer | Out-Null
& "$llvm/clang++.exe" -std=c++20 -O2 -DUNICODE -D_UNICODE -DNOMINMAX -Imodules/audio-backends/src modules/audio-backends/tests/native_scene_gain_ramp_tests.cpp modules/audio-backends/src/native_scene.cpp modules/audio-backends/src/metadata_renderer.cpp modules/audio-backends/src/point_geometry.cpp modules/audio-backends/src/speaker_identity.cpp -o build/ci-test/spatial-renderer/native_scene_gain_ramp_tests.exe
./build/ci-test/spatial-renderer/native_scene_gain_ramp_tests.exe
& "$llvm/clang++.exe" -std=c++20 -O2 -DUNICODE -D_UNICODE -DNOMINMAX -Imodules/audio-backends/src modules/audio-backends/tests/spatial_renderer_planar_soa_tests.cpp modules/audio-backends/src/spatial_renderer_c.cpp modules/audio-backends/src/native_scene.cpp modules/audio-backends/src/metadata_renderer.cpp modules/audio-backends/src/point_geometry.cpp modules/audio-backends/src/speaker_identity.cpp -o build/ci-test/spatial-renderer/spatial_renderer_planar_soa_tests.exe
./build/ci-test/spatial-renderer/spatial_renderer_planar_soa_tests.exe

# 5. FreeSurround 480-sample half-hop fidelity suite
New-Item -ItemType Directory -Force build/ci-test/freesurround | Out-Null
& "$llvm/clang.exe" -O2 -c modules/freesurround/vendor/kissfft/kiss_fft.c -o build/ci-test/freesurround/fft.o
& "$llvm/clang.exe" -O2 -c modules/freesurround/vendor/kissfft/kiss_fftr.c -o build/ci-test/freesurround/fftr.o
& "$llvm/clang++.exe" -std=c++20 -O2 -DTARGET_WINDOWS -DNSP_FS_WINDOW=480 -DNSP_FS_HALF_HOP modules/freesurround/test_fidelity.cpp modules/freesurround/freesurround.cpp modules/freesurround/vendor/FreeSurroundDecoder.cpp modules/freesurround/vendor/ChannelMaps.cpp build/ci-test/freesurround/fft.o build/ci-test/freesurround/fftr.o -o build/ci-test/freesurround/test_fidelity.exe
./build/ci-test/freesurround/test_fidelity.exe

# 6. LSAC adapter Rust unit tests
cargo +1.97.1-x86_64-pc-windows-gnullvm test --lib --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/lsac-adapter/Cargo.toml --target-dir build/ci-test/lsac-adapter

# 7. Media Foundation decoder Rust unit tests (nsp-mf-decoder + bridge-family-dolby)
$env:HARLETTY_BUILD_OMNIPHONY_COMMIT = 'nsp-vendored-bridge-api-0.6.0'
cargo +1.97.1-x86_64-pc-windows-gnullvm test --lib --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/media-foundation/decoder/Cargo.toml --target-dir build/ci-test/media-foundation-decoder
cargo +1.97.1-x86_64-pc-windows-gnullvm test --lib --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/media-foundation/decoder/Cargo.toml --target-dir build/ci-test/media-foundation-decoder -p bridge-family-dolby

# 8. Release packaging Python unit tests (also runs on Linux in lint.yml)
python -m unittest discover -s tools/ci -p 'test_*.py' -v
```

Other individual contract suites:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Test-ResolveLlvmBin.ps1
cargo +1.97.1-x86_64-pc-windows-gnullvm test --config tools/aoip/cargo-official-index.toml --lib --locked --offline --target x86_64-pc-windows-gnullvm --manifest-path modules/croksor/Cargo.toml
./modules/zig-scheduler/Build.ps1 -TargetDirectory build/nsp-product
$env:NSP_SCHEDULER_TEST_EXE = "$PWD/build/nsp-product/nsp-scheduler.exe"
$env:NSP_RENDER_BRIDGE_TEST_DLL = "$PWD/build/nsp-product/runtime/release/nsp_croksor.dll"
python modules/zig-scheduler/Test-Scheduler.py
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/ci/Test-WebHostUser.ps1 -Python (Get-Command python.exe).Source -HostExecutable $env:NSP_SCHEDULER_TEST_EXE
python -m unittest discover -s modules/pipeline-init -p 'test_*.py' -v
python -m unittest discover -s modules/telemetry -p 'test_*.py' -v
python -m unittest discover -s modules/croksor -p 'test_*.py' -v
python -m unittest discover -s tools/edid-probe -p 'test_*.py' -v
python -m unittest discover -s modules/visualization-contract -p 'test_*.py' -v
python tools/capture-profile/test_extract.py
```

Node contract tests (cross-platform with Node 22):

```bash
node modules/visualization-frontend/test-contrast.js
(cd modules/visualization-frontend && npm run test:offline)
node --test modules/browser-identity/atomic-file.test.mjs
```

## Updating `docs/core-source-manifest.json`

Every tracked file in git (except `docs/core-source-manifest.json` itself) must
be listed in `docs/core-source-manifest.json` with its LF-normalized SHA-256
hash (`raw.replace(b'\r\n', b'\n')`).

Whenever you add, modify, or remove tracked files:

1. Register newly added repository/CI/documentation files with
   `"origin": "public-maintained"` and the current `"publicBaseRevision"`.
2. Refresh `"sha256"` entries for all modified tracked files.
3. Verify zero problems:

```bash
python tools/ci/Verify-Candidate.py
```

See also [CONTRIBUTING.md](CONTRIBUTING.md), [docs/development.md](docs/development.md),
and [docs/ci.md](docs/ci.md).
