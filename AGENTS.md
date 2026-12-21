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

Individual contract suites:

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
