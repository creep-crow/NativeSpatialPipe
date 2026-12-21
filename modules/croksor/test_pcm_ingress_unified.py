"""End-to-end unified-mode contract test: NSP.PcmIngress.dll -> nsp_croksor.dll.

Exercises synthetic 14-channel (9.1.6-14ch, 0x2d6ff) and 16-channel (9.1.6-16ch,
0x3f6ff) PCM inputs through the real shared-memory PcmRing, NSP.PcmIngress.dll
(`nsp_pcm_ingress_open_leased`), and `nsp_croksor.dll` (`nsp_pipeline_create_unified_v3`
+ `nsp_pipeline_submit_input_leased`), followed by an unsupported speaker mask and
subsequent stereo PCM audio to verify uninterrupted rendering.
"""

from __future__ import annotations

import ctypes
import json
import math
import os
from pathlib import Path
import struct
import sys
import tempfile
import time
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
INGRESS_DLL = REPO_ROOT / "build/pcm-capture-v1/NSP.PcmIngress.dll"
CROKSOR_DLL = REPO_ROOT / "build/nsp-product/runtime/release/nsp_croksor.dll"

PCM_MAGIC = 0x314D4350
PCM_RING_VERSION = 3
PCM_SLOTS = 16
PCM_MAX_CHANNELS = 16
PCM_MAX_FRAMES = 4096
PCM_LANE_0 = 8


class BrowserIdentityTag(ctypes.Structure):
    _fields_ = [
        ("browserPid", ctypes.c_uint32),
        ("tabId", ctypes.c_uint32),
        ("windowId", ctypes.c_uint32),
        ("generation", ctypes.c_uint32),
        ("sourceKeyHi", ctypes.c_uint64),
        ("sourceKeyLo", ctypes.c_uint64),
    ]


class PcmDescriptor(ctypes.Structure):
    _fields_ = [
        ("size", ctypes.c_uint32),
        ("sourcePid", ctypes.c_uint32),
        ("hostPid", ctypes.c_uint32),
        ("generation", ctypes.c_uint32),
        ("sampleRate", ctypes.c_uint32),
        ("channels", ctypes.c_uint32),
        ("channelMask", ctypes.c_uint32),
        ("frames", ctypes.c_uint32),
        ("streamId", ctypes.c_uint64),
        ("firstSourceFrame", ctypes.c_uint64),
        ("observedQpcNs", ctypes.c_uint64),
        ("copyDoneQpcNs", ctypes.c_uint64),
        ("windowsReadFrame", ctypes.c_uint64),
        ("flags", ctypes.c_uint32),
        ("reserved", ctypes.c_uint32),
        ("browser", BrowserIdentityTag),
    ]


class PcmSlot(ctypes.Structure):
    _fields_ = [
        ("ready", ctypes.c_long),
        ("descriptor", PcmDescriptor),
        ("pcm", ctypes.c_float * (PCM_MAX_FRAMES * PCM_MAX_CHANNELS)),
    ]


class PcmRing(ctypes.Structure):
    _fields_ = [
        ("magic", ctypes.c_uint32),
        ("version", ctypes.c_uint32),
        ("slots", ctypes.c_uint32),
        ("slotBytes", ctypes.c_uint32),
        ("blocks", PcmSlot * PCM_SLOTS),
    ]


def _wait_until(predicate, timeout_s: float = 5.0) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.01)
    return predicate()


def _build_tone_buffer(channels: int, first_frame: int, amplitude: float):
    buf = (ctypes.c_float * (480 * channels))()
    for frame in range(480):
        phase = 2.0 * math.pi * 440.0 * (first_frame + frame) / 48000.0
        val = amplitude * math.sin(phase)
        base = frame * channels
        for ch in range(channels):
            buf[base + ch] = val
    return buf


@unittest.skipUnless(
    sys.platform == "win32" and INGRESS_DLL.is_file() and CROKSOR_DLL.is_file(),
    "Requires built Windows NSP.PcmIngress.dll and nsp_croksor.dll",
)
class PcmIngressUnifiedRenderTests(unittest.TestCase):
    def _run_unified_session(self, out_name: str, scenario) -> tuple[dict, bytes]:
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateFileMappingW.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_wchar_p,
        ]
        kernel32.CreateFileMappingW.restype = ctypes.c_void_p
        kernel32.MapViewOfFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_size_t,
        ]
        kernel32.MapViewOfFile.restype = ctypes.c_void_p
        kernel32.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
        kernel32.CreateEventW.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_wchar_p,
        ]
        kernel32.CreateEventW.restype = ctypes.c_void_p
        kernel32.SetEvent.argtypes = [ctypes.c_void_p]
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel32.GetProcAddress.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        kernel32.GetProcAddress.restype = ctypes.c_void_p

        ingress_lib = ctypes.CDLL(str(INGRESS_DLL))
        croksor_lib = ctypes.CDLL(str(CROKSOR_DLL))

        croksor_lib.nsp_pipeline_create_unified_v3.argtypes = [
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_double,
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_double,
            ctypes.c_double,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
        ]
        croksor_lib.nsp_pipeline_create_unified_v3.restype = ctypes.c_void_p
        croksor_lib.nsp_pipeline_input.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        croksor_lib.nsp_pipeline_input.restype = ctypes.c_void_p
        croksor_lib.nsp_pipeline_unified_stats.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_size_t,
        ]
        croksor_lib.nsp_pipeline_unified_stats.restype = ctypes.c_size_t
        croksor_lib.nsp_pipeline_finish.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_size_t,
        ]
        croksor_lib.nsp_pipeline_finish.restype = ctypes.c_size_t
        croksor_lib.nsp_pipeline_destroy.argtypes = [ctypes.c_void_p]

        ingress_lib.nsp_pcm_ingress_open_leased.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_wchar_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
        ]
        ingress_lib.nsp_pcm_ingress_open_leased.restype = ctypes.c_void_p
        ingress_lib.nsp_pcm_ingress_stats.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_uint32,
        ]
        ingress_lib.nsp_pcm_ingress_close.argtypes = [ctypes.c_void_p]

        submit_leased_addr = kernel32.GetProcAddress(
            ctypes.c_void_p(croksor_lib._handle), b"nsp_pipeline_submit_input_leased"
        )
        self.assertTrue(submit_leased_addr)

        with tempfile.TemporaryDirectory() as tmpdir:
            out_path = Path(tmpdir) / out_name
            pipeline = croksor_lib.nsp_pipeline_create_unified_v3(
                64,
                0,
                1.0,
                None,
                str(out_path).encode("utf-8"),
                1,
                0,
                0.0,
                80.0,
                714,
                None,
                1,  # compact unified profile
            )
            self.assertTrue(pipeline)

            mapping_name = (
                f"Local\\NSP-Unified-{out_name}-{os.getpid()}-{time.time_ns()}"
            )
            event_name = f"{mapping_name}-ready"
            ring_bytes = ctypes.sizeof(PcmRing)
            mapping = kernel32.CreateFileMappingW(
                ctypes.c_void_p(-1),
                None,
                0x04,  # PAGE_READWRITE
                (ring_bytes >> 32) & 0xFFFFFFFF,
                ring_bytes & 0xFFFFFFFF,
                mapping_name,
            )
            self.assertTrue(mapping)
            view = kernel32.MapViewOfFile(mapping, 0x000F001F, 0, 0, ring_bytes)
            self.assertTrue(view)
            event = kernel32.CreateEventW(None, 0, 0, event_name)
            self.assertTrue(event)

            ingress = None
            try:
                ctypes.memset(view, 0, ring_bytes)
                ring = PcmRing.from_address(view)
                ring.magic = PCM_MAGIC
                ring.version = PCM_RING_VERSION
                ring.slots = PCM_SLOTS
                ring.slotBytes = ctypes.sizeof(PcmSlot)

                lane_handle = croksor_lib.nsp_pipeline_input(pipeline, PCM_LANE_0)
                self.assertTrue(lane_handle)
                ingress = ingress_lib.nsp_pcm_ingress_open_leased(
                    mapping_name, event_name, lane_handle, submit_leased_addr
                )
                self.assertTrue(ingress)

                def read_ingress_stats() -> dict:
                    buf = ctypes.create_string_buffer(4096)
                    ingress_lib.nsp_pcm_ingress_stats(ingress, buf, len(buf))
                    return json.loads(buf.value.decode("utf-8"))

                def read_unified_stats() -> dict:
                    buf = ctypes.create_string_buffer(16384)
                    written = croksor_lib.nsp_pipeline_unified_stats(
                        pipeline, buf, len(buf)
                    )
                    self.assertGreater(written, 0)
                    return json.loads(buf.raw[:written].decode("utf-8"))

                def wait_for(
                    description: str, predicate, timeout_s: float = 5.0
                ) -> None:
                    if not _wait_until(predicate, timeout_s=timeout_s):
                        self.fail(
                            f"Timed out waiting for {description}; "
                            f"ingress={read_ingress_stats()}, "
                            f"unified={read_unified_stats()}"
                        )

                slot_index = 0

                def stage_block(
                    generation: int,
                    sample_rate: int,
                    channels: int,
                    mask: int,
                    first_frame: int,
                    amplitude: float,
                ) -> PcmSlot:
                    nonlocal slot_index
                    slot = ring.blocks[slot_index % PCM_SLOTS]
                    wait_for(
                        f"ring slot {slot_index % PCM_SLOTS} free",
                        lambda: slot.ready == 0,
                    )
                    desc = slot.descriptor
                    desc.size = ctypes.sizeof(PcmDescriptor)
                    desc.sourcePid = os.getpid()
                    desc.hostPid = os.getpid()
                    desc.generation = generation
                    desc.sampleRate = sample_rate
                    desc.channels = channels
                    desc.channelMask = mask
                    desc.frames = 480
                    desc.streamId = 100
                    desc.firstSourceFrame = first_frame
                    tone = _build_tone_buffer(channels, first_frame, amplitude)
                    ctypes.memmove(slot.pcm, tone, ctypes.sizeof(tone))
                    slot_index += 1
                    return slot

                def publish_block(
                    generation: int,
                    sample_rate: int,
                    channels: int,
                    mask: int,
                    first_frame: int,
                    amplitude: float,
                ) -> None:
                    slot = stage_block(
                        generation, sample_rate, channels, mask, first_frame, amplitude
                    )
                    slot.ready = 1
                    kernel32.SetEvent(event)

                def publish_burst(
                    blocks: list[tuple[int, int, int, int, int, float]],
                ) -> None:
                    self.assertLessEqual(len(blocks), PCM_SLOTS)
                    staged = [stage_block(*spec) for spec in blocks]
                    # Mark slots ready in reverse order so PcmIngress cannot begin
                    # consuming slot 0 until every block in the burst is staged.
                    for slot in reversed(staged):
                        slot.ready = 1
                    kernel32.SetEvent(event)

                scenario(
                    publish_block,
                    publish_burst,
                    read_ingress_stats,
                    read_unified_stats,
                    wait_for,
                )
            finally:
                if ingress:
                    ingress_lib.nsp_pcm_ingress_close(ingress)
                report_buf = ctypes.create_string_buffer(16384)
                report_len = croksor_lib.nsp_pipeline_finish(
                    pipeline, report_buf, len(report_buf)
                )
                croksor_lib.nsp_pipeline_destroy(pipeline)
                kernel32.CloseHandle(event)
                kernel32.UnmapViewOfFile(view)
                kernel32.CloseHandle(mapping)

            self.assertGreater(report_len, 0)
            report = json.loads(report_buf.value.decode("utf-8"))
            return report, out_path.read_bytes()

    def test_14ch_16ch_and_subsequent_audio_render_end_to_end(self) -> None:
        def scenario(
            publish_block,
            _publish_burst,
            read_ingress_stats,
            read_unified_stats,
            wait_for,
        ) -> None:
            # 1. Synthetic 14-channel (9.1.6-14ch) input: wait for both blocks to
            #    render before switching generations (a new lease purges queued blocks).
            for block in range(2):
                publish_block(1, 48000, 14, 0x2D6FF, block * 480, 0.2)
            wait_for(
                "14ch ingress submission (2 blocks)",
                lambda: read_ingress_stats()["submittedBlocks"] >= 2,
            )
            wait_for(
                "14ch unified render (2 blocks)",
                lambda: read_unified_stats()["pcmBlocks"] >= 2,
            )
            istats = read_ingress_stats()
            ustats = read_unified_stats()
            self.assertEqual(istats["error"], 0, istats)
            self.assertEqual(istats["submittedBlocks"], 2, istats)
            self.assertEqual(istats["downmixedBlocks"], 2, istats)
            self.assertEqual(ustats["discardedBlocks"], 0, ustats)
            self.assertGreaterEqual(ustats["pcmBlocksByLane"][0], 2, ustats)

            # 2. Synthetic 16-channel (9.1.6-16ch) input: wait for both blocks to render.
            for block in range(2):
                publish_block(2, 48000, 16, 0x3F6FF, block * 480, 0.2)
            wait_for(
                "16ch ingress submission (4 blocks)",
                lambda: read_ingress_stats()["submittedBlocks"] >= 4,
            )
            wait_for(
                "16ch unified render (4 blocks)",
                lambda: read_unified_stats()["pcmBlocks"] >= 4,
            )
            istats = read_ingress_stats()
            ustats = read_unified_stats()
            self.assertEqual(istats["error"], 0, istats)
            self.assertEqual(istats["submittedBlocks"], 4, istats)
            self.assertEqual(istats["downmixedBlocks"], 4, istats)
            self.assertEqual(ustats["discardedBlocks"], 0, ustats)
            self.assertGreaterEqual(ustats["pcmBlocksByLane"][0], 4, ustats)

            # 3. Unsupported speaker mask (0x40000) rejected without killing worker.
            publish_block(3, 48000, 1, 0x40000, 0, 0.2)
            wait_for(
                "unsupported speaker mask rejection",
                lambda: read_ingress_stats()["unsupported"] >= 1,
            )

            # 4. Subsequent stereo PCM audio continues cleanly.
            for block in range(2):
                publish_block(4, 48000, 2, 0x3, block * 480, 0.25)
            wait_for(
                "stereo ingress submission (6 blocks)",
                lambda: read_ingress_stats()["submittedBlocks"] >= 6,
            )
            istats = read_ingress_stats()
            self.assertEqual(istats["error"], 0, istats)
            self.assertEqual(istats["submittedBlocks"], 6, istats)
            self.assertEqual(istats["downmixedBlocks"], 4, istats)
            self.assertEqual(istats["unsupported"], 1, istats)

            wait_for(
                "stereo unified render (6 blocks)",
                lambda: read_unified_stats()["pcmBlocks"] >= 6,
            )
            ustats = read_unified_stats()
            self.assertFalse(ustats["rendererFailed"], ustats)
            self.assertEqual(ustats["queueRejected"], 0, ustats)
            self.assertEqual(ustats["discardedBlocks"], 0, ustats)
            self.assertGreaterEqual(ustats["pcmBlocks"], 6, ustats)
            self.assertGreaterEqual(ustats["pcmBlocksByLane"][0], 6, ustats)

        report, pcm_bytes = self._run_unified_session("unified-pcm-14-16.f32", scenario)
        self.assertTrue(report["passed"], report)
        self.assertEqual(report["inputPacketsConsumed"], 6, report)
        self.assertEqual(report["ingressDiscarded"], 0, report)
        self.assertGreaterEqual(len(pcm_bytes), 6 * 480 * 12 * 4)
        samples = struct.unpack(f"<{len(pcm_bytes) // 4}f", pcm_bytes)
        self.assertTrue(all(math.isfinite(s) for s in samples))
        self.assertTrue(any(abs(s) > 1e-4 for s in samples))

    def test_rapid_source_switch_discards_unrendered_previous_generation(self) -> None:
        def scenario(
            _publish_block,
            publish_burst,
            read_ingress_stats,
            read_unified_stats,
            wait_for,
        ) -> None:
            # Stage a single burst containing 6 blocks of gen 1 (14ch), 2 blocks of
            # gen 2 (16ch), and 2 blocks of gen 3 (stereo). PcmIngress increments the
            # source lease on each switch, so unified_input.rs purges unrendered queued
            # blocks from earlier generations while rendering the latest generation.
            burst: list[tuple[int, int, int, int, int, float]] = []
            for block in range(6):
                burst.append((1, 48000, 14, 0x2D6FF, block * 480, 0.2))
            for block in range(2):
                burst.append((2, 48000, 16, 0x3F6FF, block * 480, 0.2))
            for block in range(2):
                burst.append((3, 48000, 2, 0x3, block * 480, 0.25))
            publish_burst(burst)

            wait_for(
                "rapid switch ingress submission (10 blocks)",
                lambda: read_ingress_stats()["submittedBlocks"] >= 10,
            )
            istats = read_ingress_stats()
            self.assertEqual(istats["error"], 0, istats)
            self.assertEqual(istats["submittedBlocks"], 10, istats)
            self.assertEqual(istats["downmixedBlocks"], 8, istats)
            self.assertEqual(istats["unsupported"], 0, istats)

            def all_accounted() -> bool:
                ustats = read_unified_stats()
                return (
                    ustats["pcmBlocks"] >= 2
                    and ustats["pcmBlocks"] + ustats["discardedBlocks"] >= 10
                )

            wait_for(
                "rapid switch unified drain (latest rendered, stale discarded)",
                all_accounted,
            )
            ustats = read_unified_stats()
            self.assertFalse(ustats["rendererFailed"], ustats)
            self.assertEqual(ustats["queueRejected"], 0, ustats)
            self.assertGreater(ustats["discardedBlocks"], 0, ustats)
            self.assertGreaterEqual(ustats["pcmBlocks"], 2, ustats)
            self.assertLess(ustats["pcmBlocks"], 10, ustats)
            self.assertEqual(
                ustats["pcmBlocks"] + ustats["discardedBlocks"], 10, ustats
            )
            self.assertEqual(ustats["pcmBlocksByLane"][0], ustats["pcmBlocks"], ustats)

        report, pcm_bytes = self._run_unified_session(
            "unified-pcm-rapid-switch.f32", scenario
        )
        self.assertTrue(report["passed"], report)
        self.assertGreater(report["ingressDiscarded"], 0, report)
        self.assertGreaterEqual(report["inputPacketsConsumed"], 2, report)
        self.assertEqual(
            report["inputPacketsConsumed"] + report["ingressDiscarded"], 10, report
        )
        self.assertGreaterEqual(len(pcm_bytes), 2 * 480 * 12 * 4)
        samples = struct.unpack(f"<{len(pcm_bytes) // 4}f", pcm_bytes)
        self.assertTrue(all(math.isfinite(s) for s in samples))
        self.assertTrue(any(abs(s) > 1e-4 for s in samples))


if __name__ == "__main__":
    unittest.main()
