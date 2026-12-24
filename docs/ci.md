# Public CI scope

The Windows workflow validates the cleaned public checkout using the current
`modules/` ownership and `tools/Build-Product.ps1` entry point. It is independent
of downstream development builds. Push and pull request validation runs on
public `main` and `alphadev`. Manual dispatch remains available, with read-only
repository permissions.

## Jobs and inputs

A fast Linux workflow (`.github/workflows/lint.yml`) runs on `ubuntu-latest`
with commit-pinned actions and read-only permissions to enforce `ruff check`,
`ruff format --check`, `node --check` on `modules/visualization-frontend/*.js`,
`tools/Check-MarkdownEncoding.py`, `pre-commit run --all-files`, and
`tools/ci/Verify-Candidate.py` without waiting for the Windows build.

The Windows workflow pins its actions by commit and prepares the recorded
LLVM-MinGW, Zig and Rust toolchains (including `rustfmt` and `clippy`), MinHook
and patched ROAR 1.1 sources. Cargo fetch and build use lockfiles and the same
registry configuration. Before building, `tools/ci/Lint-Windows.ps1` enforces
`cargo fmt --check`, `cargo clippy --no-deps --locked --offline -- -D warnings`
on the first-party Cargo manifests, `zig fmt --check` on
`modules/zig-scheduler`, and PowerShell syntax checks on first-party `.ps1`
scripts. Builds then use their prepared offline cache. Local equivalents for
every CI check are documented in [AGENTS.md](../AGENTS.md).

The job builds the core product, MFT, PCM, browser backend and WASAPI, then
FreeSurround 480/240. During `tools/Build-Product.ps1`, it executes the offline
Rust unit tests for `modules/native-receiver` and `modules/croksor` (skipping the
`#[ignore]` external-model test), the 67 offline Rust unit tests for
`modules/media-foundation/decoder` (`nsp-mf-decoder` and `bridge-family-dolby`,
without `--features upstream-fixtures`), the FSA build-time tests including
headless `popup-test.exe` (leaving hardware-dependent `profile-test.exe`
unexecuted), and the synthetic Media Foundation binaries `NspMixerTest.exe`,
`NspQueueTest.exe`, and `NspRecoveryTest.exe` (leaving hardware-dependent
`NspMftTest.exe` and `NspSpatialTest.exe` unexecuted). During
`tools/ci/Test-Candidate.ps1`, it runs Zig units, scheduler and web contracts,
the isolated `MediaFoundationDecoder` offline Rust suite (the 67
`nsp-mf-decoder` and `bridge-family-dolby` unit tests), Python `unittest` suites
across `modules/pipeline-init`, `modules/telemetry`, `modules/croksor`,
`tools/edid-probe`, and `modules/visualization-contract`, synthetic profile
extraction, `test-contrast.js`, all 22 offline frontend JavaScript tests via
`npm run test:offline` (excluding `test-navigation-fixture.js` and
replay-dependent `test-spatial-pattern.js`), and
`node --test modules/browser-identity/atomic-file.test.mjs`. It also runs the
source/boundary (`tools/ci/Verify-Candidate.py`) and Markdown checks before and
after the build. In `.github/workflows/windows-build.yml`, results and logs are
retained in `build/ci-logs/` with read-only permissions and no release is
published.

## Tag-triggered release workflow

`.github/workflows/windows-release.yml` runs on `push` tags matching `v*` and
manual `workflow_dispatch` (with an optional `dry_run` boolean input, defaulting
to `true`). It keeps top-level permissions read-only (`contents: read`) and
splits work into two least-privilege jobs with all actions pinned to full
40-character commit SHAs:

- `build-and-package` (`windows-2022`, `contents: read`): runs the same source
  verification, pinned bootstrap, product and FreeSurround build, isolated
  contracts, and post-build manifest verification, then runs
  `tools/ci/Package-Release.py` to produce deterministic binary and
  corresponding-source ZIP archives plus `SHA256SUMS`, uploads them under a
  run-scoped artifact name (`release-bundle-<run_id>-<run_attempt>`), and
  exports the uploaded artifact name and ID as job outputs.
- `publish-release` (`ubuntu-latest`, `contents: write`, `id-token: write`,
  `attestations: write`): downloads the staged artifact using the name exported
  by `build-and-package` (so re-running only a failed `publish-release` job
  still fetches the original bundle), verifies `SHA256SUMS` via
  `sha256sum -c SHA256SUMS`, attests both ZIP archives and `SHA256SUMS` with
  `actions/attest-build-provenance`, and on `v*` tag pushes (when not a dry
  run) creates a draft GitHub Release attaching both ZIP archives and
  `SHA256SUMS`.

Installer creation and audio hardware playback verification remain manual steps
outside hosted CI; see [release preparation](release.md).

Joint CPU/OpenVINO and inference models are outside this hosted job. The local
candidate full build additionally covered `-WasapiUpmix` using a prepared SDK.
Model availability, inference acceptance and device playback remain distinct.

## Verification status

The refreshed candidate completed the full local product build with MFT, PCM,
browser identity, WASAPI and CPU upmix. Local checks passed: 22 isolated
scheduler tests, 17 web-host contracts, 51 endpoint-preparation tests, 36
telemetry tests, synthetic CAB/MSU extraction and the selected frontend tests.
Zig units passed with one explicitly skipped fake-ASIO-ABI case. Two test-only
DLL paths were aligned with the actual product output; production algorithms
were not changed for those tests.

The subsequent shared-backend/frontend refresh passed the language and
configuration regressions and 18 web-host contracts for each of the default,
Chinese and unknown-language fallback cases. The public ORT CPU library built
with explicit development dependency paths. The shared Rust initialization
fallback fixture passed against the private implementation with identical
imported source. These checks leave the hosted inference scope unchanged.

The GitHub-hosted cold bootstrap, product build and isolated contracts passed
for implementation commit `c9b0eeb`; see the
[successful dev run](https://github.com/BestGreed/NativeSpatialPipe/actions/runs/44972768641).
Subsequent README and workflow-trigger edits leave the implementation unchanged.
Source checks, isolated contracts, device playback and installer acceptance
keep their own evidence.
