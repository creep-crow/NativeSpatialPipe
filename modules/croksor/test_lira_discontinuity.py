"""Real-library LIRA discontinuity resync and fatal input guardrail tests."""

import ctypes as C
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
AUDIO_BACKENDS_SRC = ROOT / "modules/audio-backends/src"
SPATIAL_SOURCES = [
    "spatial_renderer_c.cpp",
    "native_scene.cpp",
    "metadata_renderer.cpp",
    "point_geometry.cpp",
    "speaker_identity.cpp",
]
WINDOWS_LIRA_DLL = (
    ROOT / "build/backend-relocation-20261022/lira/NSP.SpatialRenderer.dll"
)
WINDOWS_CROKSOR_DLL = ROOT / "build/nsp-product/runtime/release/nsp_croksor.dll"


def _make_packet(
    seq: int, frames: int = 480, gain: float = 0.5, nan_pcm: bool = False
) -> bytes:
    prop = struct.pack("<4I4f", 1, frames, 1, 7, 0.3, 0.6, -0.8, gain)
    samples = [
        float("nan")
        if (nan_pcm and frame == 0)
        else 0.25 * math.sin((seq * frames + frame) * 0.03)
        for frame in range(frames)
    ]
    return prop + struct.pack(f"<{frames}f", *samples)


def _load_spatial_library(path: Path) -> C.CDLL:
    if os.name == "nt":
        lib = C.CDLL(str(path), winmode=0x1100)
    else:
        lib = C.CDLL(str(path))
    lib.nsp_spatial_abi.restype = C.c_uint32
    lib.nsp_spatial_create.restype = C.c_void_p
    lib.nsp_spatial_create_layout.argtypes = [C.c_uint32]
    lib.nsp_spatial_create_layout.restype = C.c_void_p
    lib.nsp_spatial_process.argtypes = [
        C.c_void_p,
        C.c_uint64,
        C.c_uint32,
        C.c_uint32,
        C.c_void_p,
        C.c_void_p,
        C.c_void_p,
    ]
    lib.nsp_spatial_process.restype = C.c_int
    lib.nsp_spatial_flush.argtypes = [C.c_void_p, C.c_void_p, C.c_uint32]
    lib.nsp_spatial_flush.restype = C.c_int
    lib.nsp_spatial_destroy.argtypes = [C.c_void_p]
    lib.nsp_spatial_error.restype = C.c_char_p
    return lib


def _load_croksor_library(path: Path) -> C.CDLL:
    lib = C.CDLL(str(path))
    lib.nsp_pipeline_create_spatial.argtypes = [
        C.c_uint32,
        C.c_uint32,
        C.c_char_p,
        C.c_char_p,
    ]
    lib.nsp_pipeline_create_spatial.restype = C.c_void_p
    lib.nsp_pipeline_submit.argtypes = [
        C.c_void_p,
        C.c_uint64,
        C.c_uint32,
        C.c_char_p,
        C.c_size_t,
    ]
    lib.nsp_pipeline_submit.restype = C.c_int
    lib.nsp_pipeline_finish.argtypes = [C.c_void_p, C.c_void_p, C.c_size_t]
    lib.nsp_pipeline_finish.restype = C.c_size_t
    lib.nsp_pipeline_destroy.argtypes = [C.c_void_p]
    return lib


class LiraDiscontinuityTests(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory[str] | None = None
    _renderer_path: Path | None = None

    @classmethod
    def setUpClass(cls) -> None:
        env_path = os.environ.get("NSP_SPATIAL_RENDERER_DLL")
        if env_path and Path(env_path).is_file():
            cls._renderer_path = Path(env_path)
            return
        if WINDOWS_LIRA_DLL.is_file():
            cls._renderer_path = WINDOWS_LIRA_DLL
            return
        if os.name != "nt":
            compiler = shutil.which("g++") or shutil.which("clang++")
            if compiler:
                cls._tmpdir = tempfile.TemporaryDirectory(prefix="nsp-lira-test-")
                so_path = Path(cls._tmpdir.name) / "libNSP.SpatialRenderer.so"
                cmd = [
                    compiler,
                    "-std=c++20",
                    "-O2",
                    "-fPIC",
                    "-shared",
                    "-DNSP_SPATIAL_BUILD",
                    f"-I{AUDIO_BACKENDS_SRC}",
                    *[str(AUDIO_BACKENDS_SRC / src) for src in SPATIAL_SOURCES],
                    "-o",
                    str(so_path),
                ]
                subprocess.run(cmd, check=True)
                cls._renderer_path = so_path

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._tmpdir is not None:
            cls._tmpdir.cleanup()
            cls._tmpdir = None

    def _require_renderer(self) -> Path:
        if self._renderer_path is None:
            if os.environ.get("CI"):
                self.fail("Real NSP.SpatialRenderer library is required in CI")
            self.skipTest(
                "NSP.SpatialRenderer library not built and no C++20 compiler found"
            )
        return self._renderer_path

    def test_real_renderer_recovers_across_skipped_packet_and_flushes(self) -> None:
        lib = _load_spatial_library(self._require_renderer())
        self.assertEqual(lib.nsp_spatial_abi(), 1)
        handle = lib.nsp_spatial_create()
        self.assertTrue(handle)
        try:
            frames = 480
            out = (C.c_float * (frames * 12))()
            post_gap_energy = 0.0
            # Consecutive packets (0..3), skip seq 4, then consecutive packets (5..10).
            for seq in [*range(4), *range(5, 11)]:
                raw = _make_packet(seq, frames=frames)
                rc = lib.nsp_spatial_process(
                    handle,
                    seq,
                    1,
                    frames,
                    C.c_char_p(raw[:32]),
                    C.c_char_p(raw[32:]),
                    out,
                )
                self.assertEqual(
                    rc,
                    0,
                    f"seq {seq} failed unexpectedly: {lib.nsp_spatial_error()}",
                )
                self.assertTrue(all(math.isfinite(s) for s in out))
                if seq >= 7:
                    post_gap_energy += sum(abs(s) for s in out)
            self.assertGreater(post_gap_energy, 0.1)
            tail = (C.c_float * (512 * 12))()
            self.assertEqual(lib.nsp_spatial_flush(handle, tail, 512), 512)
            self.assertTrue(all(math.isfinite(s) for s in tail))
        finally:
            lib.nsp_spatial_destroy(handle)

    def test_real_renderer_rejects_fatal_inputs_and_latches_failed_state(self) -> None:
        lib = _load_spatial_library(self._require_renderer())
        frames = 480
        good0 = _make_packet(0, frames=frames)
        good_after = _make_packet(3, frames=frames)

        cases = [
            ("nonfinite-pcm", _make_packet(2, frames=frames, nan_pcm=True), 1),
            ("negative-gain", _make_packet(2, frames=frames, gain=-1.0), 1),
            ("zero-objects", _make_packet(2, frames=frames), 0),
        ]
        for label, bad_raw, objects in cases:
            with self.subTest(case=label):
                handle = lib.nsp_spatial_create()
                self.assertTrue(handle)
                try:
                    out = (C.c_float * (frames * 12))()
                    self.assertEqual(
                        lib.nsp_spatial_process(
                            handle,
                            0,
                            1,
                            frames,
                            C.c_char_p(good0[:32]),
                            C.c_char_p(good0[32:]),
                            out,
                        ),
                        0,
                    )
                    rc = lib.nsp_spatial_process(
                        handle,
                        2,
                        objects,
                        frames,
                        C.c_char_p(bad_raw[:32]),
                        C.c_char_p(bad_raw[32:]),
                        out,
                    )
                    self.assertEqual(rc, -1)
                    self.assertTrue(lib.nsp_spatial_error())
                    # Subsequent valid packet and flush must fail because r->failed is latched.
                    self.assertEqual(
                        lib.nsp_spatial_process(
                            handle,
                            3,
                            1,
                            frames,
                            C.c_char_p(good_after[:32]),
                            C.c_char_p(good_after[32:]),
                            out,
                        ),
                        -1,
                    )
                    tail = (C.c_float * (512 * 12))()
                    self.assertEqual(lib.nsp_spatial_flush(handle, tail, 512), -1)
                finally:
                    lib.nsp_spatial_destroy(handle)

    def test_croksor_lira_pipeline_end_to_end_when_windows_dlls_present(self) -> None:
        if os.name != "nt" or not (
            WINDOWS_LIRA_DLL.is_file() and WINDOWS_CROKSOR_DLL.is_file()
        ):
            self.skipTest(
                "Windows nsp_croksor.dll and NSP.SpatialRenderer.dll not present"
            )
        bridge = _load_croksor_library(WINDOWS_CROKSOR_DLL)
        frames = 480
        with tempfile.TemporaryDirectory(prefix="nsp-lira-e2e-") as tmp:
            # 1. Consecutive packets -> skip one packet -> subsequent consecutive packets.
            out_path = Path(tmp) / "recovered.f32"
            pipe = bridge.nsp_pipeline_create_spatial(
                frames,
                64,
                str(WINDOWS_LIRA_DLL).encode(),
                str(out_path).encode(),
            )
            self.assertTrue(pipe)
            try:
                seqs = [*range(4), *range(5, 11)]
                for seq in seqs:
                    raw = _make_packet(seq, frames=frames)
                    self.assertEqual(
                        bridge.nsp_pipeline_submit(pipe, seq, 1, raw, len(raw)),
                        0,
                    )
                size = bridge.nsp_pipeline_finish(pipe, None, 0)
                self.assertGreater(size, 0)
                buf = C.create_string_buffer(size)
                bridge.nsp_pipeline_finish(pipe, buf, size)
                report = json.loads(buf.value)
                self.assertTrue(report["passed"], report)
                self.assertEqual(report["renderer"], "lira")
                self.assertEqual(report["discontinuities"], 1)
                self.assertEqual(report["resyncCount"], 1)
                self.assertEqual(report["outputFrames"], len(seqs) * frames + 512)
                pcm_bytes = out_path.read_bytes()
                samples = struct.unpack(f"<{len(pcm_bytes) // 4}f", pcm_bytes)
                self.assertTrue(all(math.isfinite(s) for s in samples))
                # First frame of the discontinuity block (index 4) must be faded to 0.0.
                disc_start = 4 * frames * 12
                self.assertTrue(
                    all(s == 0.0 for s in samples[disc_start : disc_start + 12])
                )
                # Post-delay blocks must carry non-zero energy.
                tail_energy = sum(abs(s) for s in samples[7 * frames * 12 :])
                self.assertGreater(tail_energy, 0.1)
            finally:
                bridge.nsp_pipeline_destroy(pipe)

            # 2. Fatal negative-gain packet on a discontinuity must fail with resyncCount == 0.
            bad_path = Path(tmp) / "fatal.f32"
            pipe = bridge.nsp_pipeline_create_spatial(
                frames,
                64,
                str(WINDOWS_LIRA_DLL).encode(),
                str(bad_path).encode(),
            )
            self.assertTrue(pipe)
            try:
                raw0 = _make_packet(0, frames=frames)
                self.assertEqual(
                    bridge.nsp_pipeline_submit(pipe, 0, 1, raw0, len(raw0)),
                    0,
                )
                bad2 = _make_packet(2, frames=frames, gain=-1.0)
                bridge.nsp_pipeline_submit(pipe, 2, 1, bad2, len(bad2))
                size = bridge.nsp_pipeline_finish(pipe, None, 0)
                self.assertGreater(size, 0)
                buf = C.create_string_buffer(size)
                bridge.nsp_pipeline_finish(pipe, buf, size)
                report = json.loads(buf.value)
                self.assertFalse(report["passed"], report)
                self.assertEqual(report["discontinuities"], 1)
                self.assertEqual(report["resyncCount"], 0)
            finally:
                bridge.nsp_pipeline_destroy(pipe)


if __name__ == "__main__":
    sys.exit(unittest.main())
