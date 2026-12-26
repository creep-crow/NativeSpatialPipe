# Croksor

Croksor, which means Crossover, is responsible for NSp’s real-time audio processing and output handover. The Rust crate is named `nsp-croksor`, and the Windows product is `nsp_croksor.dll`.

| Source code location | Responsibilities |
| --- | --- |
| `src/input/` | Capture data interpretation, unified input alignment, deadlines and render wake-up |
| `src/render/` | Rendering backend dispatch, ROAR OLR input adaptation, LIRA DLL adaptation and layout definition |
| `src/dsp/` | Common output processing, limiting, optional upmixing and LSAC adaptation |
| `src/output/` | Pool block leasing and returning, output routing and AoIP handover |
| `src/observability/` | Telemetry tap and recording bypass |
| `src/packet.rs` | Real-time processing of assemblies, workers and existing C ABIs |

Build individually using [Build.ps1](Build.ps1). The fixed version and patches of ROAR 1.1 are verified by the build entry, and Inferno uses the built-in source code of the warehouse. `bridgeDll` in the product configuration should point to `nsp_croksor.dll` in this build.

## C ABI contract (v0.2.0 / ABI v2)

`nsp-croksor` `0.2.0` introduces **ABI v2**, a breaking C ABI cleanup that removes 12 unreferenced prototype and notebook-audition `extern "C"` exports from `nsp_croksor.dll`. The authoritative machine-checked export manifest is [abi-exports.json](abi-exports.json).

### Supported exports

- **Output DSP (5):** `nsp_output_dsp_create`, `nsp_output_dsp_process`, `nsp_output_dsp_set_convolution`, `nsp_output_dsp_destroy`, `nsp_convolution_validate`
- **Offline packet rendering (3):** `nsp_packet_create`, `nsp_packet_render`, `nsp_packet_destroy`
- **Pipeline creation & lifecycle (11):** `nsp_pipeline_create`, `nsp_pipeline_create_with_position_mapping`, `nsp_pipeline_create_spatial`, `nsp_pipeline_create_layout`, `nsp_pipeline_create_live`, `nsp_pipeline_create_lsac_live`, `nsp_pipeline_create_unified_v2`, `nsp_pipeline_create_unified_v3`, `nsp_pipeline_progress`, `nsp_pipeline_finish`, `nsp_pipeline_destroy`
- **Pipeline input & lane control (6):** `nsp_pipeline_submit`, `nsp_pipeline_submit_timed`, `nsp_pipeline_input`, `nsp_pipeline_submit_input_leased`, `nsp_pipeline_request_primary_lane`, `nsp_pipeline_unified_stats`
- **Pipeline output & telemetry (11):** `nsp_pipeline_set_output_sink`, `nsp_pipeline_set_pool_output`, `nsp_pipeline_set_native_pool_output`, `nsp_pipeline_set_native_pool_output_v2`, `nsp_pipeline_update_output_dsp`, `nsp_pipeline_set_output_convolution`, `nsp_pipeline_set_hardware_volume_db`, `nsp_pipeline_telemetry_enable`, `nsp_pipeline_telemetry_read`, `nsp_pipeline_tap_read`, `nsp_pipeline_object_tap_read`
- **`aoip-output` feature exports (10, enabled in product builds):** `nsp_aoip_route_create`, `nsp_aoip_route_destroy`, `nsp_aoip_route_select`, `nsp_aoip_standby_create`, `nsp_aoip_standby_destroy`, `nsp_aoip_standby_status`, `nsp_aoip_standby_status_v2`, `nsp_pipeline_set_aoip_output`, `nsp_pipeline_set_aoip_route`, `nsp_pipeline_aoip_fault`

### Migration from v0.1.0 (ABI v1)

| Removed symbol (`0.2.0`) | Migration path |
| --- | --- |
| `nsp_create`, `nsp_destroy` | Use `nsp_packet_create` / `nsp_packet_destroy` (offline blocks) or `nsp_pipeline_create_live` / `nsp_pipeline_create_unified_v3` + `nsp_pipeline_destroy` (live pipeline). |
| `nsp_add`, `nsp_remove`, `nsp_position`, `nsp_render` | Pass per-block elements and coordinates to `nsp_packet_render` (offline) or `nsp_pipeline_submit_input_leased` with a configured output sink/pool (live). |
| `nsp_pipeline_submit_input`, `nsp_pipeline_submit_input_timed` | Call `nsp_pipeline_submit_input_leased` (pass `capture_ns = 0` and/or `source_lease = 0` when untimed/unleased). |
| `nsp_pipeline_create_unified` | Call `nsp_pipeline_create_unified_v2` (explicit layout `code` and optional `UnifiedUpmix*`) or `nsp_pipeline_create_unified_v3` (adds `spatial_profile`). |
| `nsp_pipeline_create_notebook_live`, `nsp_pipeline_create_notebook_live_v2`, `nsp_pipeline_create_notebook_lira_live` | Call `nsp_pipeline_create_lsac_live` (with optional LIRA `renderer` DLL) or `nsp_pipeline_create_unified_v3` with explicit `filters`. |

### Export-table verification

- Source & manifest check: `python modules/croksor/Check-AbiExports.py`
- Unit tests: `python -m unittest discover -s modules/croksor -p "test_*.py"`
- Build-time PE/COFF DLL export-table check: `tools/Build-Product.ps1` invokes `Check-AbiExports.py --dll <nsp_croksor.dll> --readobj <llvm-readobj> --features aoip-output`, verifying that all 46 declared symbols are present, all 12 removed symbols are absent, and no undeclared `nsp_*` symbols are exported.
