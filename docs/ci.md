# Public CI scope

The Windows workflow validates the cleaned public checkout using the current
`modules/` ownership and `tools/Build-Product.ps1` entry point. It is independent
of downstream development builds. Push validation runs on public `alpha-dev`.
Promoting that validated commit to `main` does not repeat the workflow. Pull
requests to either branch and manual dispatch remain available, with read-only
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
FreeSurround 480/240. It runs the source/boundary and Markdown checks, FSA
build-time tests, Zig units, scheduler and web contracts, endpoint-preparation
and telemetry tests, synthetic profile extraction and frontend contracts.
Results and logs are retained; no runnable release is automatically published.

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
