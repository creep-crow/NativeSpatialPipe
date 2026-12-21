"""Verify nsp-croksor C ABI export manifest against Rust source and PE/COFF DLL exports."""

from pathlib import Path
import argparse
import json
import re
import subprocess

MODULE_DIR = Path(__file__).resolve().parent
EXPORT_PATTERN = re.compile(
    r'((?:#\[[^\]]*\]\s*|///[^\n]*\n\s*)*?)pub\s+(?:unsafe\s+)?extern\s+"C"\s+fn\s+([A-Za-z0-9_]+)'
)
CARGO_VERSION_PATTERN = re.compile(r'(?m)^version\s*=\s*"([^"]+)"\s*$')
LOCK_PACKAGE_PATTERN = re.compile(
    r'\[\[package\]\]\s*\nname\s*=\s*"nsp-croksor"\s*\nversion\s*=\s*"([^"]+)"'
)
COFF_NAME_PATTERN = re.compile(r"^\s*Name:\s*(\S+)\s*$", re.MULTILINE)


def load_manifest(module_dir: Path = MODULE_DIR) -> dict:
    return json.loads((module_dir / "abi-exports.json").read_text(encoding="utf-8"))


def scan_source_exports(src_dir: Path) -> tuple[set[str], dict[str, set[str]]]:
    core: set[str] = set()
    features: dict[str, set[str]] = {"aoip-output": set()}
    for path in sorted(src_dir.rglob("*.rs")):
        text = path.read_text(encoding="utf-8")
        for match in EXPORT_PATTERN.finditer(text):
            prefix, name = match.group(1), match.group(2)
            if "no_mangle" not in prefix:
                continue
            if "aoip-output" in prefix or path.name == "aoip.rs":
                features["aoip-output"].add(name)
            else:
                core.add(name)
    return core, features


def parse_coff_exports(text: str) -> set[str]:
    return set(COFF_NAME_PATTERN.findall(text))


def expected_exports(manifest: dict, enabled_features: list[str]) -> set[str]:
    expected = set(manifest["coreExports"])
    feature_map = manifest.get("featureExports", {})
    for feat in enabled_features:
        if feat not in feature_map:
            raise ValueError(f"Unknown ABI feature: {feat}")
        expected.update(feature_map[feat])
    return expected


def verify_source(module_dir: Path = MODULE_DIR) -> dict:
    manifest = load_manifest(module_dir)
    problems: list[str] = []

    cargo_text = (module_dir / "Cargo.toml").read_text(encoding="utf-8")
    cargo_match = CARGO_VERSION_PATTERN.search(cargo_text)
    cargo_version = cargo_match.group(1) if cargo_match else None
    if cargo_version != manifest["crateVersion"]:
        problems.append(
            f"Cargo.toml version mismatch: expected {manifest['crateVersion']}, found {cargo_version}"
        )

    lock_path = module_dir / "Cargo.lock"
    if lock_path.is_file():
        lock_text = lock_path.read_text(encoding="utf-8")
        lock_match = LOCK_PACKAGE_PATTERN.search(lock_text)
        lock_version = lock_match.group(1) if lock_match else None
        if lock_version != manifest["crateVersion"]:
            problems.append(
                f"Cargo.lock version mismatch: expected {manifest['crateVersion']}, found {lock_version}"
            )

    core_actual, feat_actual = scan_source_exports(module_dir / "src")
    core_expected = set(manifest["coreExports"])
    if core_actual != core_expected:
        missing = sorted(core_expected - core_actual)
        extra = sorted(core_actual - core_expected)
        if missing:
            problems.append(f"Missing core source exports: {', '.join(missing)}")
        if extra:
            problems.append(f"Undeclared core source exports: {', '.join(extra)}")

    all_supported = set(core_expected)
    for feat, symbols in manifest.get("featureExports", {}).items():
        feat_expected = set(symbols)
        all_supported.update(feat_expected)
        actual = feat_actual.get(feat, set())
        if actual != feat_expected:
            missing = sorted(feat_expected - actual)
            extra = sorted(actual - feat_expected)
            if missing:
                problems.append(f"Missing {feat} source exports: {', '.join(missing)}")
            if extra:
                problems.append(f"Undeclared {feat} source exports: {', '.join(extra)}")

    removed = {entry["symbol"] for entry in manifest.get("removedExports", [])}
    overlap = sorted(all_supported & removed)
    if overlap:
        problems.append(
            f"Symbols listed as both supported and removed: {', '.join(overlap)}"
        )

    for path in sorted((module_dir / "src").rglob("*.rs")):
        text = path.read_text(encoding="utf-8")
        for sym in sorted(removed):
            if re.search(rf"\b{re.escape(sym)}\b", text):
                problems.append(
                    f"Removed ABI symbol still referenced in source: {sym} ({path.relative_to(module_dir)})"
                )

    return {
        "crateVersion": manifest["crateVersion"],
        "abiVersion": manifest["abiVersion"],
        "coreExports": len(core_expected),
        "featureExports": {
            k: len(v) for k, v in manifest.get("featureExports", {}).items()
        },
        "removedExports": len(removed),
        "problems": problems,
    }


def verify_coff_exports(
    coff_text: str,
    manifest: dict,
    enabled_features: list[str],
) -> list[str]:
    problems: list[str] = []
    exported = parse_coff_exports(coff_text)
    expected = expected_exports(manifest, enabled_features)
    removed = {entry["symbol"] for entry in manifest.get("removedExports", [])}

    missing = sorted(expected - exported)
    if missing:
        problems.append(f"Missing DLL exports: {', '.join(missing)}")

    leaked_removed = sorted(removed & exported)
    if leaked_removed:
        problems.append(
            f"Removed legacy exports still present in DLL: {', '.join(leaked_removed)}"
        )

    nsp_exported = {name for name in exported if name.startswith("nsp_")}
    unexpected = sorted(nsp_exported - expected)
    if unexpected:
        problems.append(f"Undeclared nsp_* DLL exports: {', '.join(unexpected)}")

    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify nsp-croksor C ABI export table."
    )
    parser.add_argument("--module-dir", type=Path, default=MODULE_DIR)
    parser.add_argument("--dll", type=Path, help="Path to built nsp_croksor.dll")
    parser.add_argument("--readobj", type=Path, help="Path to llvm-readobj executable")
    parser.add_argument(
        "--coff-exports",
        type=Path,
        help="Optional pre-captured llvm-readobj --coff-exports text file",
    )
    parser.add_argument(
        "--features",
        default="",
        help="Comma-separated Cargo features enabled for the DLL build (e.g. aoip-output)",
    )
    args = parser.parse_args(argv)

    result = verify_source(args.module_dir)
    manifest = load_manifest(args.module_dir)
    enabled_features = [f.strip() for f in args.features.split(",") if f.strip()]

    if args.dll is not None:
        if args.readobj is None:
            parser.error("--readobj is required when --dll is specified")
        completed = subprocess.run(
            [str(args.readobj), "--coff-exports", str(args.dll)],
            check=False,
            capture_output=True,
            text=True,
        )
        if completed.returncode != 0:
            result["problems"].append(
                f"Failed to read COFF exports from {args.dll}: {completed.stderr.strip()}"
            )
        else:
            result["dll"] = str(args.dll)
            result["dllFeatures"] = enabled_features
            result["problems"].extend(
                verify_coff_exports(completed.stdout, manifest, enabled_features)
            )
    elif args.coff_exports is not None:
        coff_text = args.coff_exports.read_text(encoding="utf-8")
        result["coffExportsFile"] = str(args.coff_exports)
        result["dllFeatures"] = enabled_features
        result["problems"].extend(
            verify_coff_exports(coff_text, manifest, enabled_features)
        )

    print(json.dumps(result, indent=2))
    return 1 if result["problems"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
