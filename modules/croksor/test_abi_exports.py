"""Unit tests for modules/croksor/Check-AbiExports.py."""

from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import unittest

MODULE_DIR = Path(__file__).resolve().parent
SPEC = spec_from_file_location("check_abi_exports", MODULE_DIR / "Check-AbiExports.py")
MOD = module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MOD)


def _format_coff(names: list[str]) -> str:
    blocks = []
    for idx, name in enumerate(names, start=1):
        blocks.append(
            f"  Export {{\n    Ordinal: {idx}\n    Name: {name}\n    RVA: 0x{idx:04X}\n  }}"
        )
    return "\n".join(blocks)


class AbiExportsContractTests(unittest.TestCase):
    def test_source_and_manifest_match(self) -> None:
        result = MOD.verify_source(MODULE_DIR)
        self.assertEqual(result["problems"], [])
        self.assertEqual(result["crateVersion"], "0.2.0")
        self.assertEqual(result["abiVersion"], 2)
        self.assertEqual(result["coreExports"], 36)
        self.assertEqual(result["featureExports"].get("aoip-output"), 10)
        self.assertEqual(result["removedExports"], 12)
        manifest = MOD.load_manifest(MODULE_DIR)
        core_exports = set(manifest["coreExports"])
        aoip_exports = set(manifest["featureExports"]["aoip-output"])
        self.assertIn("nsp_pipeline_update_output_dsp", core_exports)
        self.assertIn("nsp_pipeline_set_output_convolution", core_exports)
        self.assertIn("nsp_output_dsp_set_convolution", core_exports)
        self.assertIn("nsp_convolution_validate", core_exports)
        self.assertIn("nsp_aoip_standby_status", aoip_exports)
        self.assertIn("nsp_aoip_standby_status_v2", aoip_exports)
        self.assertEqual(len(MOD.expected_exports(manifest, ["aoip-output"])), 46)

    def test_coff_export_table_exact_match_passes(self) -> None:
        manifest = MOD.load_manifest(MODULE_DIR)
        expected = sorted(MOD.expected_exports(manifest, ["aoip-output"]))
        self.assertEqual(len(expected), 46)
        # Include a non-nsp runtime symbol to confirm only nsp_* exports are policed strictly.
        coff_text = _format_coff(expected + ["rust_eh_personality"])
        self.assertEqual(
            MOD.verify_coff_exports(coff_text, manifest, ["aoip-output"]), []
        )

    def test_coff_export_table_rejects_missing_symbol(self) -> None:
        manifest = MOD.load_manifest(MODULE_DIR)
        expected = sorted(MOD.expected_exports(manifest, ["aoip-output"]))
        expected.remove("nsp_pipeline_create_unified_v3")
        problems = MOD.verify_coff_exports(
            _format_coff(expected), manifest, ["aoip-output"]
        )
        self.assertTrue(
            any(
                "Missing DLL exports" in p and "nsp_pipeline_create_unified_v3" in p
                for p in problems
            )
        )

    def test_coff_export_table_rejects_removed_legacy_symbol(self) -> None:
        manifest = MOD.load_manifest(MODULE_DIR)
        expected = sorted(MOD.expected_exports(manifest, ["aoip-output"]))
        problems = MOD.verify_coff_exports(
            _format_coff(expected + ["nsp_create"]), manifest, ["aoip-output"]
        )
        self.assertTrue(
            any("Removed legacy exports" in p and "nsp_create" in p for p in problems)
        )

    def test_coff_export_table_rejects_undeclared_nsp_symbol(self) -> None:
        manifest = MOD.load_manifest(MODULE_DIR)
        expected = sorted(MOD.expected_exports(manifest, ["aoip-output"]))
        problems = MOD.verify_coff_exports(
            _format_coff(expected + ["nsp_unexpected_symbol"]),
            manifest,
            ["aoip-output"],
        )
        self.assertTrue(
            any(
                "Undeclared nsp_* DLL exports" in p and "nsp_unexpected_symbol" in p
                for p in problems
            )
        )


if __name__ == "__main__":
    unittest.main()
