"""Unit tests for tools/ci/Package-Release.py."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import zipfile

SCRIPT_PATH = Path(__file__).resolve().parent / "Package-Release.py"
SPEC = importlib.util.spec_from_file_location("package_release", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
PKG = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PKG)


def create_synthetic_workspace(base: Path) -> tuple[Path, Path, Path]:
    repo = base / "repo"
    repo.mkdir()
    subprocess.check_call(["git", "init", "-q"], cwd=repo)
    subprocess.check_call(["git", "config", "user.email", "ci@example.com"], cwd=repo)
    subprocess.check_call(["git", "config", "user.name", "CI"], cwd=repo)

    # Tracked source & license files
    tracked_files = {
        "LICENSE": "Apache-2.0\n",
        "LICENSING.md": "# Licensing\n",
        "NOTICE": "Notice\n",
        "PATENTS": "Patents\n",
        "THIRD_PARTY_NOTICES.md": "# Notices\n",
        "licenses/MinHook-LICENSE.txt": "MinHook BSD\n",
        "licenses/ROAR-LICENSE": "ROAR BSD\n",
        "licenses/ROAR-PATENTS": "ROAR Patents\n",
        "modules/audio-backends/LICENSING.md": "GPL-3.0-only\n",
        "modules/audio-backends/third_party/asio/LICENSE.txt": "ASIO GPL\n",
        "modules/inferno-windows/test/dockerized_trx/LICENSE": "Test-only license\n",
        "src/main.c": "int main(void) { return 0; }\n",
    }
    for rel, content in tracked_files.items():
        target = repo / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8")

    subprocess.check_call(["git", "add", "."], cwd=repo)
    subprocess.check_call(["git", "commit", "-q", "-m", "init"], cwd=repo)

    # Expected compiled binaries
    for rel in PKG.EXPECTED_BINARIES:
        target = repo / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(f"binary:{rel}".encode("utf-8"))

    # Forbidden compiler intermediates & test fixtures that must be excluded
    excluded_files = (
        "build/nsp-product/receiver/release/deps/foo.rlib",
        "build/nsp-product/receiver/release/incremental/cache.bin",
        "build/nsp-product/receiver/release/.fingerprint/meta",
        "build/nsp-product/runtime/release/nsp_croksor.pdb",
        "build/freesurround-mature480/fft.o",
        "build/fsa-integration/bin/fsa-resource.o",
        "build/fsa-integration/bin/resolver-test.exe",
        "build/nsp-product/control-tests.exe",
        "build/pcm-capture-v1/test_multi_capture.exe",
        "build/pcm-capture-v1/profile-select-test.exe",
        "build/native-hook-managed-v2/nsp_fixture_host.exe",
        "build/capture-fixture/nsp_fixture.dll",
        "build/capture-fixture-delay/nsp_fixture.dll",
        "build/capture-fixture-abi/nsp_fixture.dll",
        "build/ci-logs/product-build.txt",
    )
    for rel in excluded_files:
        target = repo / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b"excluded")

    # Web assets & web test scripts
    for rel, content in (
        ("build/nsp-product/web/index.html", "<html></html>\n"),
        ("build/nsp-product/web/app.js", 'console.log("ok");\n'),
        ("build/nsp-product/web/assets/model.json", "{}\n"),
        ("build/nsp-product/web/test-data.js", "assert(true);\n"),
    ):
        target = repo / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8")

    # Profiles
    profile = repo / "build/nsp-product/profiles/capture-profiles.json"
    profile.parent.mkdir(parents=True, exist_ok=True)
    profile.write_text('{"profiles": []}\n', encoding="utf-8")

    # External pinned sources
    for dep in ("minhook", "roar-product-1.1"):
        dep_dir = repo / "work" / dep
        (dep_dir / ".git").mkdir(parents=True)
        (dep_dir / ".git" / "HEAD").write_text(
            "ref: refs/heads/main\n", encoding="utf-8"
        )
        (dep_dir / "src").mkdir(parents=True)
        (dep_dir / "src" / "lib.c").write_text(f"// {dep}\n", encoding="utf-8")

    # Fake Cargo registry
    cargo_home = base / "cargo"
    crate_dir = cargo_home / "registry/src/index.crates.io-test/serde-1.0.0"
    (crate_dir / "src").mkdir(parents=True)
    (crate_dir / "src" / "lib.rs").write_text("// serde\n", encoding="utf-8")
    (crate_dir / "LICENSE-APACHE").write_text("Apache-2.0\n", encoding="utf-8")
    (crate_dir / "LICENSE-MIT").write_text("MIT\n", encoding="utf-8")

    # Fake LLVM-MinGW
    llvm_root = base / "llvm-mingw"
    llvm_bin = llvm_root / "bin"
    llvm_bin.mkdir(parents=True)
    (llvm_root / "LICENSE.TXT").write_text(
        "LLVM Apache-2.0 with Exception\n", encoding="utf-8"
    )
    (llvm_root / "COPYING.MinGW-w64-runtime.txt").write_text(
        "MinGW-w64 runtime\n", encoding="utf-8"
    )

    return repo, cargo_home, llvm_bin


class PackageReleaseTests(unittest.TestCase):
    def test_deterministic_packaging_and_exclusions(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            repo, cargo_home, llvm_bin = create_synthetic_workspace(base)
            commit = (
                subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo)
                .decode()
                .strip()
            )

            out1 = base / "out1"
            out2 = base / "out2"
            summary1 = PKG.package_release(
                repo, out1, "v0.1.0", commit, "12345", cargo_home, llvm_bin
            )
            summary2 = PKG.package_release(
                repo, out2, "v0.1.0", commit, "12345", cargo_home, llvm_bin
            )

            self.assertEqual(summary1["sha256"], summary2["sha256"])
            self.assertEqual(
                (out1 / "SHA256SUMS").read_bytes(), (out2 / "SHA256SUMS").read_bytes()
            )

            bin_zip = out1 / "NativeSpatialPipe-v0.1.0-windows-x64.zip"
            src_zip = out1 / "NativeSpatialPipe-v0.1.0-corresponding-source.zip"
            self.assertEqual(bin_zip.read_bytes(), (out2 / bin_zip.name).read_bytes())
            self.assertEqual(src_zip.read_bytes(), (out2 / src_zip.name).read_bytes())

            with zipfile.ZipFile(bin_zip) as zf:
                names = zf.namelist()
                self.assertEqual(names, sorted(names))
                for info in zf.infolist():
                    self.assertEqual(info.date_time, PKG.FIXED_ZIP_TIMESTAMP)
                for expected in PKG.EXPECTED_BINARIES:
                    self.assertIn(expected, names)
                self.assertIn("build/nsp-product/web/index.html", names)
                self.assertIn("build/nsp-product/web/app.js", names)
                self.assertIn("build/nsp-product/profiles/capture-profiles.json", names)
                self.assertIn("RELEASE-MANIFEST.json", names)
                self.assertIn("notices/llvm-mingw/LICENSE.TXT", names)
                self.assertIn("notices/llvm-mingw/COPYING.MinGW-w64-runtime.txt", names)
                self.assertIn(
                    "notices/cargo/index.crates.io-test/serde-1.0.0/LICENSE-APACHE",
                    names,
                )
                self.assertIn("notices/cargo-dependencies.json", names)
                self.assertIn("modules/audio-backends/LICENSING.md", names)
                self.assertNotIn(
                    "modules/inferno-windows/test/dockerized_trx/LICENSE", names
                )
                self.assertNotIn("build/nsp-product/web/test-data.js", names)
                for name in names:
                    self.assertFalse(
                        PKG.is_forbidden_binary_archive_path(name),
                        f"Forbidden entry: {name}",
                    )
                manifest = json.loads(zf.read("RELEASE-MANIFEST.json").decode("utf-8"))
                self.assertEqual(manifest["version"], "v0.1.0")
                self.assertEqual(manifest["commit"], commit)
                self.assertEqual(manifest["archiveType"], "windows-x64")

            with zipfile.ZipFile(src_zip) as zf:
                names = zf.namelist()
                self.assertEqual(names, sorted(names))
                self.assertIn("src/main.c", names)
                self.assertIn("work/minhook/src/lib.c", names)
                self.assertIn("work/roar-product-1.1/src/lib.c", names)
                self.assertIn(
                    "dependency-sources/cargo/index.crates.io-test/serde-1.0.0/src/lib.rs",
                    names,
                )
                self.assertIn(
                    "dependency-sources/llvm-runtime-notices/LICENSE.TXT", names
                )
                self.assertIn("RELEASE-MANIFEST.json", names)
                self.assertFalse(any(".git" in Path(n).parts for n in names))

            if shutil.which("sha256sum"):
                subprocess.check_call(["sha256sum", "-c", "SHA256SUMS"], cwd=out1)

    def test_missing_expected_binary_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            repo, cargo_home, llvm_bin = create_synthetic_workspace(base)
            commit = (
                subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo)
                .decode()
                .strip()
            )
            (repo / "build/nsp-product/nsp-scheduler.exe").unlink()
            with self.assertRaises(FileNotFoundError) as ctx:
                PKG.package_release(
                    repo, base / "out", "v0.1.0", commit, "1", cargo_home, llvm_bin
                )
            self.assertIn("build/nsp-product/nsp-scheduler.exe", str(ctx.exception))

    def test_invalid_version_rejected(self) -> None:
        with self.assertRaises(ValueError):
            PKG.validate_version("../evil")
        with self.assertRaises(ValueError):
            PKG.validate_version("v1.0.0; rm -rf /")


if __name__ == "__main__":
    unittest.main()
