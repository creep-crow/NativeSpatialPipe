"""Isolated HTTP contract tests; never starts a capture/renderer/ASIO session."""

import argparse
import hashlib
import http.client
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True)
    parser.add_argument("--report", required=True)
    parser.add_argument("--language")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    checks = []
    with tempfile.TemporaryDirectory(prefix="web-", dir=root / "build") as directory:
        fixture = Path(directory)
        home = fixture / "backend"
        ini = fixture / "fsa.ini"
        ini.write_text("[NSP]\nScheduler=Zig\n", encoding="utf-8")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        command = [
            str(Path(args.host).resolve()),
            "web-host",
            "--root",
            str(root),
            "--home",
            str(home),
            "--fsa-config",
            str(ini),
            "--port",
            str(port),
        ]
        if args.language is not None:
            command.extend(["--ui-language", args.language])

        def request(method, path, body=None, headers=None):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            connection.request(method, path, body=body, headers=headers or {})
            response = connection.getresponse()
            data = response.read()
            result = (response.status, data, dict(response.getheaders()))
            connection.close()
            return result

        def get(path):
            code, body, _ = request("GET", path)
            assert code == 200, (code, body)
            return json.loads(body)

        with subprocess.Popen(
            command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE
        ) as host:
            try:
                for _ in range(100):
                    if host.poll() is not None:
                        raise RuntimeError(host.stderr.read().decode(errors="replace"))
                    try:
                        bootstrap = get("/api/web/bootstrap")
                        break
                    except OSError:
                        time.sleep(0.05)
                else:
                    raise RuntimeError("Web host did not start")
                token = bootstrap["token"]
                assert bootstrap["control"] is False
                expected = "zh" if args.language == "zh" else "en"
                assert bootstrap["language"] == expected
                code, script, _ = request("GET", "/ui-language.js")
                assert (
                    code == 200
                    and ('"zh-CN"' if expected == "zh" else '"en"').encode() in script
                )
                checks.append("startup-language-and-parser-bootstrap")
                headers = {
                    "Content-Type": "application/json",
                    "X-NSP-Token": token,
                    "Origin": f"http://127.0.0.1:{port}",
                }
                status = get("/api/web/status")
                assert status["backend"] is None and status["control"] is False
                empty_presets = get("/api/web/presets")
                assert empty_presets["presets"] == []
                assert empty_presets["sessionRunning"] is False
                assert not home.exists(), "State reads must not start/create backend"
                checks.append("status-read-does-not-start-backend")
                page_code, page, _ = request("GET", "/")
                assert page_code == 200 and b"configuration.html" in page
                assert request("GET", "/configuration.html")[0] == 200
                for path in [
                    "/../fsa.ini",
                    "/%2e%2e/fsa.ini",
                    "/api/backend/status",
                    "/api/web/config/anything",
                    "/api/web/config/playback?path=x",
                ]:
                    assert request("GET", path)[0] >= 400, path
                checks.append("static-page-and-path-allowlist")
                for path in [
                    "/api/backend/start-session",
                    "/api/backend/stop-session",
                    "/api/web/start",
                    "/api/web/configure",
                    "/api/web/edid",
                ]:
                    assert request("POST", path, "{}", headers)[0] == 405, path
                checks.append("runtime-control-is-not-exposed")
                assert (
                    request(
                        "GET", "/api/web/bootstrap", headers={"Host": "evil.example"}
                    )[0]
                    == 403
                )
                assert (
                    request(
                        "GET",
                        "/api/web/bootstrap",
                        headers={"Origin": "https://evil.example"},
                    )[0]
                    == 403
                )
                assert (
                    request(
                        "GET",
                        "/api/web/bootstrap",
                        headers={"Sec-Fetch-Site": "cross-site"},
                    )[0]
                    == 403
                )
                checks.append("host-origin-and-cross-site-protection")
                initial = get("/api/web/config/playback")
                paths = initial["formDefaults"]
                pcm_dir = root / "build/pcm-capture-v1"
                for key, name in [
                    ("captureDll", "NSP.PcmCapture.dll"),
                    ("ingressDll", "NSP.PcmIngress.dll"),
                ]:
                    expected = pcm_dir / name
                    supplied = paths["pcmCapture"][key]
                    assert (Path(supplied) if supplied else None) == (
                        expected if expected.is_file() else None
                    )
                for key, relative in [
                    ("dllPath", "build/semantic-joint480-cpu/NSP.Joint480.dll"),
                    ("modelPath", "work/stemgen-vocal/vocals.onnx"),
                    (
                        "freeSurroundDll",
                        "build/freesurround-mature480/NSP.FreeSurround.dll",
                    ),
                ]:
                    expected = root / relative
                    supplied = paths["wasapiUpmix"][key]
                    assert (Path(supplied) if supplied else None) == (
                        expected if expected.is_file() else None
                    )
                assert paths["wasapiUpmix"]["cpuFallbackDll"] is None
                assert not initial["exists"] and not (home / "playback.json").exists()
                config = initial["config"]
                config["driver"] = "asio:{00000000-0000-0000-0000-000000000000}"
                payload = json.dumps(
                    {"revision": initial["revision"], "config": config}
                )
                assert (
                    request(
                        "PUT",
                        "/api/web/config/playback",
                        payload,
                        {"Content-Type": "application/json"},
                    )[0]
                    == 403
                )
                assert (
                    request(
                        "PUT",
                        "/api/web/config/playback",
                        payload,
                        {**headers, "Origin": "null"},
                    )[0]
                    == 403
                )
                assert not (home / "playback.json").exists()
                checks.append("writes-require-nonce-and-same-origin")
                code, body, _ = request(
                    "PUT", "/api/web/config/playback", payload, headers
                )
                assert code == 200, (code, body)
                saved = json.loads(body)
                saved_path = Path(saved["path"])
                assert saved_path == home / "playback.json" and saved_path.is_file()
                backup_path = home / "playback.json.bak"
                assert not backup_path.exists(), (
                    "First-time save must not create a backup file"
                )
                assert "PlaybackConfig=" not in ini.read_text(encoding="utf-8")
                assert (
                    saved["revision"]
                    == hashlib.sha256(saved_path.read_bytes()).hexdigest()
                )
                assert not (home / "runtime.json").exists(), (
                    "Config save must not start backend"
                )
                checks.append(
                    "atomic-user-playback-save-without-installation-ini-write-or-start"
                )
                assert (
                    request("PUT", "/api/web/config/playback", payload, headers)[0]
                    == 409
                )
                assert json.loads(saved_path.read_text()) == config
                checks.append("stale-revision-cannot-overwrite")
                before = saved_path.read_bytes()
                for change in [
                    {"bufferFrames": -1},
                    {"extraUnknown": True},
                    {"outputProcessing": {"trim": [1]}},
                    {
                        "renderer": "lira",
                        "positionMapping": {"mode": "scaled", "reference": 1},
                    },
                    {"recording": {"pcm": "true"}},
                    {"recording": {"unknown": True}},
                ]:
                    invalid = {**config, **change}
                    body = json.dumps(
                        {"revision": saved["revision"], "config": invalid}
                    )
                    assert (
                        request("PUT", "/api/web/config/playback", body, headers)[0]
                        == 400
                    ), change
                    assert saved_path.read_bytes() == before
                assert (
                    request("PUT", "/api/web/config/playback", "{bad", headers)[0]
                    == 400
                )
                assert (
                    request("PUT", "/api/web/config/playback", "x" * 65537, headers)[0]
                    == 413
                )
                checks.append("shared-validation-and-bounded-body-preserve-file")
                config["outputProcessing"] = {
                    "bypass": True,
                    "limiter": {"enabled": True, "lookaheadFrames": 96},
                }
                config["channelOrder"] = "dvs-speakers"
                config["routing"] = {"physicalChannels": list(range(12))}
                body = json.dumps({"revision": saved["revision"], "config": config})
                code, body, _ = request(
                    "PUT", "/api/web/config/playback", body, headers
                )
                assert code == 200, body
                assert json.loads(body)["config"]["outputProcessing"]["bypass"] is True
                assert backup_path.is_file() and backup_path.read_bytes() == before
                checks.append("existing-dsp-routing-contract-roundtrip")
                current = get("/api/web/config/playback")
                asio_trims = [round(0.75 + i * 0.02, 2) for i in range(12)]
                asio_delays = [i * 3 + 1 for i in range(12)]
                reversed_channels = list(reversed(range(12)))
                asio_calibrated = {
                    **config,
                    "outputBackend": "asio",
                    "outputLayout": "7.1.4",
                    "channelOrder": "dvs-speakers",
                    "outputProcessing": {
                        "bypass": False,
                        "trim": asio_trims,
                        "delayFrames": asio_delays,
                    },
                    "routing": {"physicalChannels": reversed_channels},
                }
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps(
                        {"revision": current["revision"], "config": asio_calibrated}
                    ),
                    headers,
                )
                assert code == 200, body
                pre_wasapi_bytes = saved_path.read_bytes()
                current = get("/api/web/config/playback")
                wasapi_dll = (
                    root
                    / "build/audio-backends/wasapi-exclusive-v1/NSP.WasapiOutput.dll"
                )
                untrusted_wasapi = {
                    **asio_calibrated,
                    "outputBackend": "wasapi",
                    "sampleRate": 48000,
                    "wasapi": {
                        "dllPath": "C:/fixture/NSP.WasapiOutput.dll",
                        "endpointId": "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}",
                        "mode": "shared",
                        "periodFrames": 480,
                    },
                    "lsac": {
                        "enabled": True,
                        "filterFile": "C:/fixture/filters.nbf",
                        "trim": [0.85, 0.9],
                        "delayFrames": [2, 5],
                    },
                }
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps(
                        {"revision": current["revision"], "config": untrusted_wasapi}
                    ),
                    headers,
                )
                assert code == 400, body
                assert json.loads(body)["error"] == "UntrustedModulePath", body
                assert saved_path.read_bytes() == pre_wasapi_bytes
                checks.append("wasapi-external-dll-path-rejected")
                wasapi_switched = {
                    **untrusted_wasapi,
                    "wasapi": {
                        **untrusted_wasapi["wasapi"],
                        "dllPath": str(wasapi_dll),
                    },
                }
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps(
                        {"revision": current["revision"], "config": wasapi_switched}
                    ),
                    headers,
                )
                assert code == 200, body
                assert backup_path.read_bytes() == pre_wasapi_bytes
                for bad_period in (127, 1921):
                    current = get("/api/web/config/playback")
                    invalid_period = {
                        **current["config"],
                        "wasapi": {
                            **current["config"]["wasapi"],
                            "mode": "exclusive",
                            "periodFrames": bad_period,
                        },
                    }
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {
                                "revision": current["revision"],
                                "config": invalid_period,
                            }
                        ),
                        headers,
                    )
                    assert code == 400, (bad_period, body)
                    detail = json.loads(body)
                    assert detail["error"] == "InvalidWasapiPeriod", detail
                    assert detail["field"] == "wasapi.periodFrames", detail
                    assert detail["expected"] == "128..1920", detail
                for good_period in (128, 143, 1920):
                    current = get("/api/web/config/playback")
                    valid_period = {
                        **current["config"],
                        "wasapi": {
                            **current["config"]["wasapi"],
                            "mode": "exclusive",
                            "periodFrames": good_period,
                        },
                    }
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {
                                "revision": current["revision"],
                                "config": valid_period,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (good_period, body)
                    assert (
                        json.loads(body)["config"]["wasapi"]["periodFrames"]
                        == good_period
                    )
                checks.append("wasapi-period-frames-boundary-validation")
                current = get("/api/web/config/playback")
                asio_restored = {
                    **current["config"],
                    "outputBackend": "asio",
                    "lsac": {**current["config"]["lsac"], "enabled": False},
                }
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps(
                        {"revision": current["revision"], "config": asio_restored}
                    ),
                    headers,
                )
                assert code == 200, body
                readback = get("/api/web/config/playback")["config"]
                assert readback["outputProcessing"]["trim"] == asio_trims
                assert readback["outputProcessing"]["delayFrames"] == asio_delays
                assert readback["routing"]["physicalChannels"] == reversed_channels
                checks.append("pre-save-backup-and-wasapi-asio-calibration-roundtrip")

                def run_validate_playback(config_path):
                    proc = subprocess.run(
                        [
                            str(Path(args.host).resolve()),
                            "validate-playback",
                            "--playback-config",
                            str(config_path),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=15,
                    )
                    assert proc.returncode == 0, (proc.returncode, proc.stderr)
                    validated = json.loads(proc.stdout)
                    assert validated["valid"] is True, validated
                    return validated

                for layout_id, count, edited_index in (
                    ("5.1.2", 8, 7),
                    ("9.1.6", 16, 14),
                ):
                    layout_trims = [round(0.72 + i * 0.015, 3) for i in range(count)]
                    layout_trims[edited_index] = 0.68
                    layout_delays = [i * 2 + 3 for i in range(count)]
                    layout_routing = list(reversed(range(count)))
                    current = get("/api/web/config/playback")
                    asio_layout = {
                        **config,
                        "outputBackend": "asio",
                        "outputLayout": layout_id,
                        "channelOrder": "olr",
                        "outputProcessing": {
                            "bypass": False,
                            "trim": layout_trims,
                            "delayFrames": layout_delays,
                        },
                        "routing": {"physicalChannels": layout_routing},
                    }
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {"revision": current["revision"], "config": asio_layout}
                        ),
                        headers,
                    )
                    assert code == 200, (layout_id, body)
                    pre_switch_bytes = saved_path.read_bytes()
                    current = get("/api/web/config/playback")
                    wasapi_layout = {
                        **asio_layout,
                        "outputBackend": "wasapi",
                        "outputLayout": "7.1.4",
                        "preservedOutputLayout": layout_id,
                        "sampleRate": 48000,
                        "wasapi": {
                            "endpointId": "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}",
                            "mode": "shared",
                            "periodFrames": 480,
                        },
                        "lsac": {
                            "enabled": True,
                            "filterFile": "C:/fixture/filters.nbf",
                            "trim": [0.77, 1.0],
                            "delayFrames": [0, 6],
                        },
                    }
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {"revision": current["revision"], "config": wasapi_layout}
                        ),
                        headers,
                    )
                    assert code == 200, (layout_id, body)
                    assert backup_path.read_bytes() == pre_switch_bytes
                    wasapi_valid = run_validate_playback(saved_path)
                    assert (
                        Path(wasapi_valid["playback"]["wasapi"]["dllPath"]).resolve()
                        == (
                            Path(args.host).resolve().parents[2]
                            / "build/audio-backends/wasapi-exclusive-v1/NSP.WasapiOutput.dll"
                        ).resolve()
                    ), wasapi_valid["playback"]["wasapi"]
                    assert wasapi_valid["outputLayout"] == "7.1.4"
                    assert wasapi_valid["deviceOutputLayout"] == "2.0"
                    assert wasapi_valid["sourceChannels"] == 2
                    reloaded = get("/api/web/config/playback")
                    assert reloaded["validationError"] is None, reloaded
                    assert "dllPath" not in reloaded["config"]["wasapi"], reloaded[
                        "config"
                    ]["wasapi"]
                    assert reloaded["config"]["preservedOutputLayout"] == layout_id
                    restored_cfg = {
                        **reloaded["config"],
                        "outputBackend": "asio",
                        "outputLayout": reloaded["config"]["preservedOutputLayout"],
                        "lsac": {**reloaded["config"]["lsac"], "enabled": False},
                    }
                    restored_cfg.pop("preservedOutputLayout", None)
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {"revision": reloaded["revision"], "config": restored_cfg}
                        ),
                        headers,
                    )
                    assert code == 200, (layout_id, body)
                    asio_valid = run_validate_playback(saved_path)
                    assert asio_valid["outputLayout"] == layout_id
                    assert asio_valid["deviceOutputLayout"] == layout_id
                    assert asio_valid["sourceChannels"] == count
                    assert (
                        asio_valid["effectiveOutputProcessing"]["trim"] == layout_trims
                    )
                    assert (
                        asio_valid["effectiveOutputProcessing"]["delayFrames"]
                        == layout_delays
                    )
                    assert asio_valid["physicalChannelIndices"] == layout_routing
                checks.append(
                    "non-714-layout-wasapi-asio-roundtrip-and-validate-playback"
                )
                for record_pcm, archive in (
                    (False, False),
                    (True, False),
                    (False, True),
                    (True, True),
                ):
                    current = get("/api/web/config/playback")
                    config["recording"] = {
                        "pcm": record_pcm,
                        "telemetrySnapshots": archive,
                    }
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps({"revision": current["revision"], "config": config}),
                        headers,
                    )
                    assert code == 200, body
                    assert (
                        get("/api/web/config/playback")["config"]["recording"]
                        == config["recording"]
                    )
                    assert not (home / "runtime.json").exists()
                checks.append("independent-recording-flags-save-without-audio-start")
                current = get("/api/web/config/playback")
                unified = {
                    **config,
                    "sourcePolicy": "unified",
                    "sourceStream": 0,
                    "unifiedSlotProfile": "dtsxHtCompact",
                    "unifiedPrimaryPolicy": "objectCount",
                }
                for rejected in (
                    {**unified, "sourcePolicy": "fixed"},
                    {**unified, "unifiedSlotProfile": "invalid"},
                ):
                    assert (
                        request(
                            "PUT",
                            "/api/web/config/playback",
                            json.dumps(
                                {"revision": current["revision"], "config": rejected}
                            ),
                            headers,
                        )[0]
                        == 400
                    )
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps({"revision": current["revision"], "config": unified}),
                    headers,
                )
                assert code == 200, body
                assert get("/api/web/config/playback")["config"] == unified
                assert not (home / "runtime.json").exists()
                checks.append("unified-slot-profile-and-primary-policy-roundtrip")
                current = get("/api/web/config/playback")
                unified_pcm = {
                    **unified,
                    "pcmCapture": {
                        "enabled": True,
                        "captureDll": str(pcm_dir / "NSP.PcmCapture.dll"),
                        "ingressDll": str(pcm_dir / "NSP.PcmIngress.dll"),
                    },
                }
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps(
                        {"revision": current["revision"], "config": unified_pcm}
                    ),
                    headers,
                )
                assert code == 200, body
                current = get("/api/web/config/playback")
                assert current["config"] == unified_pcm
                assert "inputEndpointId" not in current["config"]["pcmCapture"]
                independent = {**unified_pcm, "sourcePolicy": "fixed"}
                independent.pop("unifiedSlotProfile")
                independent.pop("unifiedPrimaryPolicy")
                assert (
                    request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {"revision": current["revision"], "config": independent}
                        ),
                        headers,
                    )[0]
                    == 400
                )
                assert not (home / "runtime.json").exists()
                checks.append(
                    "unified-pcm-follow-endpoint-save-and-independent-required-endpoint"
                )
                for preset in json.loads(
                    (root / "contracts/output-layouts.json").read_text()
                )["layouts"]:
                    count = len(preset["channels"])
                    selected = {
                        **config,
                        "outputLayout": preset["id"],
                        "channelOrder": "olr",
                        "outputProcessing": {
                            "trim": [1] * count,
                            "delayFrames": [0] * count,
                        },
                        "routing": {"physicalChannels": list(range(count))},
                    }
                    current = get("/api/web/config/playback")
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {"revision": current["revision"], "config": selected}
                        ),
                        headers,
                    )
                    assert code == 200, (preset["id"], body)
                    assert json.loads(body)["config"]["outputLayout"] == preset["id"]
                current = get("/api/web/config/playback")
                selected["outputLayout"] = "roar-custom-6dof"
                assert (
                    request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {"revision": current["revision"], "config": selected}
                        ),
                        headers,
                    )[0]
                    == 400
                )
                checks.append(
                    "seven-output-layouts-roundtrip-and-reserved-6dof-rejection"
                )
                backend_config = get("/api/web/config/backend")
                body = json.dumps(
                    {
                        "revision": backend_config["revision"],
                        "config": {
                            "version": 1,
                            "spatialFormat": "DTSXForHomeTheater",
                            "fullTiming": True,
                        },
                    }
                )
                code, body, _ = request("PUT", "/api/web/config/backend", body, headers)
                assert code == 200 and json.loads(body)["apply"] == "backend-restart", (
                    body
                )
                assert not (home / "runtime.json").exists()
                checks.append("backend-default-save-without-controller")
                listing = get("/api/web/drivers")
                assert isinstance(listing["drivers"], list)
                checks.append("registry-only-driver-enumeration")
                ep_started = time.monotonic()
                endpoint_listing = get("/api/web/endpoints")
                ep_elapsed_ms = (time.monotonic() - ep_started) * 1000.0
                assert isinstance(endpoint_listing["endpoints"], list), endpoint_listing
                for item in endpoint_listing["endpoints"]:
                    assert isinstance(item["id"], str) and item["id"].startswith(
                        "{0.0.0.00000000}."
                    ), item
                    assert isinstance(item["name"], str) and len(item["name"]) > 0, item
                    assert isinstance(item["isDefault"], bool), item
                assert ep_elapsed_ms < 2000.0, f"endpoints took {ep_elapsed_ms:.1f} ms"
                assert not (home / "runtime.json").exists(), (
                    "Endpoint enumeration must not start backend"
                )
                checks.append("read-only-wasapi-endpoint-enumeration")
                minimal_asio = {
                    "outputBackend": "asio",
                    "driver": "asio:test",
                    "master": 0.5,
                }
                saved_path.write_text(json.dumps(minimal_asio), encoding="utf-8")
                minimal_read = get("/api/web/config/playback")
                assert minimal_read["validationError"] is None, minimal_read
                assert minimal_read["config"] == minimal_asio
                updated_minimal = {**minimal_asio, "master": 0.75}
                code, body, _ = request(
                    "PUT",
                    "/api/web/config/playback",
                    json.dumps(
                        {
                            "revision": minimal_read["revision"],
                            "config": updated_minimal,
                        }
                    ),
                    headers,
                )
                assert code == 200, (code, body)
                saved_minimal = json.loads(body)
                assert saved_minimal["validationError"] is None, saved_minimal
                assert saved_minimal["config"] == updated_minimal
                reread_minimal = get("/api/web/config/playback")
                assert reread_minimal["validationError"] is None, reread_minimal
                assert reread_minimal["config"] == updated_minimal
                assert "bridgeDll" not in reread_minimal["config"]
                assert "asioDll" not in reread_minimal["config"]
                before_untrusted = saved_path.read_bytes()
                assert (
                    request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {
                                "revision": reread_minimal["revision"],
                                "config": {
                                    **updated_minimal,
                                    "bridgeDll": "C:/fixture/evil.dll",
                                },
                            }
                        ),
                        headers,
                    )[0]
                    == 400
                )
                assert saved_path.read_bytes() == before_untrusted
                checks.append(
                    "minimal-asio-read-save-reread-and-untrusted-path-rejection"
                )
                saved_path.write_text("{broken", encoding="utf-8")
                broken = get("/api/web/config/playback")
                assert broken["raw"] == "{broken" and broken["config"] is None
                assert saved_path.read_text() == "{broken"
                checks.append("invalid-existing-json-is-readable-for-repair")

                # Live DSP apply endpoint: auth, revision conflict, offline fallback,
                # structural-change rejection, and activeConfigurationRevision reporting.
                saved_path.write_text(json.dumps(config), encoding="utf-8")
                current = get("/api/web/config/playback")
                dsp_payload = json.dumps(
                    {
                        "revision": current["revision"],
                        "config": {**config, "master": 0.8},
                    }
                )
                assert (
                    request(
                        "POST",
                        "/api/web/dsp/apply",
                        dsp_payload,
                        {"Content-Type": "application/json"},
                    )[0]
                    == 403
                )
                assert (
                    request(
                        "POST",
                        "/api/web/dsp/apply",
                        dsp_payload,
                        {**headers, "Origin": "https://evil.example"},
                    )[0]
                    == 403
                )
                assert (
                    request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": "0" * 64,
                                "config": {**config, "master": 0.8},
                            }
                        ),
                        headers,
                    )[0]
                    == 409
                )
                code, body, _ = request(
                    "POST", "/api/web/dsp/apply", dsp_payload, headers
                )
                assert code == 200, (code, body)
                offline_apply = json.loads(body)
                assert (
                    offline_apply["appliedLive"] is False
                    and offline_apply["activeConfigurationRevision"] is None
                    and offline_apply["config"]["master"] == 0.8
                )
                assert not (home / "runtime.json").exists()
                checks.append("dsp-apply-auth-conflict-and-offline-fallback")

                # Mock running backend to verify pending, failed, consecutive, and
                # confirmed live DSP reload + activeConfigurationRevision tracking.
                mock_state = {
                    "session_state": "running",
                    "active_rev": offline_apply["revision"],
                    "pending_rev": None,
                    "dsp_error": None,
                    "playback": offline_apply["config"],
                    "reloads": [],
                    "starts": [],
                    "mode": "pending",
                }
                mock_token = "mock-backend-token"

                class MockBackendHandler(http.server.BaseHTTPRequestHandler):
                    protocol_version = "HTTP/1.1"

                    def log_message(self, format, *args):
                        return

                    def do_POST(self):
                        self.close_connection = True
                        auth = self.headers.get("Authorization")
                        if auth != f"Bearer {mock_token}":
                            self.send_response(403)
                            self.send_header("Content-Length", "0")
                            self.send_header("Connection", "close")
                            self.end_headers()
                            return
                        length = int(self.headers.get("Content-Length", "0"))
                        raw = self.rfile.read(length) if length else b"{}"
                        payload_obj = json.loads(raw.decode("utf-8"))
                        if self.path == "/api/backend/status":
                            reply = {
                                "backend": "ready",
                                "scheduler": "zig",
                                "sessionState": mock_state["session_state"],
                                "session": {
                                    "id": "mock-session",
                                    "playback": mock_state["playback"],
                                    "activeConfigurationRevision": mock_state[
                                        "active_rev"
                                    ],
                                    "pendingConfigurationRevision": mock_state[
                                        "pending_rev"
                                    ],
                                    "dspReloadError": mock_state["dsp_error"],
                                },
                            }
                        elif self.path == "/api/backend/start-session":
                            mock_state["starts"].append(payload_obj)
                            mock_state["session_state"] = "starting"
                            mock_state["playback"] = payload_obj.get("playback")
                            mock_state["active_rev"] = payload_obj.get(
                                "playbackRevision"
                            )
                            mock_state["pending_rev"] = None
                            mock_state["dsp_error"] = None
                            reply = {
                                "backend": "ready",
                                "scheduler": "zig",
                                "sessionState": mock_state["session_state"],
                                "session": {
                                    "id": "mock-session",
                                    "playback": mock_state["playback"],
                                    "activeConfigurationRevision": mock_state[
                                        "active_rev"
                                    ],
                                    "pendingConfigurationRevision": mock_state[
                                        "pending_rev"
                                    ],
                                    "dspReloadError": mock_state["dsp_error"],
                                },
                            }
                        elif self.path == "/api/backend/reload-dsp":
                            mock_state["reloads"].append(payload_obj)
                            if mock_state["mode"] == "pending":
                                mock_state["pending_rev"] = payload_obj["revision"]
                                mock_state["dsp_error"] = None
                            elif mock_state["mode"] == "fail":
                                mock_state["pending_rev"] = None
                                mock_state["dsp_error"] = "NoDspPipelineAvailable"
                            else:
                                mock_state["playback"] = payload_obj["playback"]
                                mock_state["active_rev"] = payload_obj["revision"]
                                mock_state["pending_rev"] = None
                                mock_state["dsp_error"] = None
                            reply = {
                                "backend": "ready",
                                "scheduler": "zig",
                                "sessionState": "running",
                                "session": {
                                    "id": "mock-session",
                                    "playback": mock_state["playback"],
                                    "activeConfigurationRevision": mock_state[
                                        "active_rev"
                                    ],
                                    "pendingConfigurationRevision": mock_state[
                                        "pending_rev"
                                    ],
                                    "dspReloadError": mock_state["dsp_error"],
                                },
                            }
                        elif self.path == "/api/backend/test-signal-start":
                            mock_state["test_signal"] = {
                                "active": True,
                                "running": True,
                                "channelCount": 12,
                                "waveform": payload_obj.get("waveform", "pink"),
                                "channel": payload_obj.get("channel", 0),
                                "frequencyHz": payload_obj.get("frequencyHz", 1000.0),
                                "levelDbfs": payload_obj.get("levelDbfs", -20.0),
                                "remainingSeconds": 60,
                                "leaseSeconds": 60,
                                "error": None,
                            }
                            reply = mock_state["test_signal"]
                        elif self.path == "/api/backend/test-signal-stop":
                            if mock_state.get("fail_test_signal_stop"):
                                self.send_response(500)
                                self.send_header("Content-Length", "0")
                                self.send_header("Connection", "close")
                                self.end_headers()
                                return
                            mock_state["test_signal"] = {
                                "active": False,
                                "running": True,
                                "channelCount": 12,
                                "waveform": "pink",
                                "channel": 0,
                                "frequencyHz": 1000.0,
                                "levelDbfs": -20.0,
                                "remainingSeconds": 0,
                                "leaseSeconds": 60,
                                "error": None,
                            }
                            reply = mock_state["test_signal"]
                        elif self.path == "/api/backend/test-signal-status":
                            if mock_state.get("fail_test_signal_status"):
                                self.send_response(500)
                                self.send_header("Content-Length", "0")
                                self.send_header("Connection", "close")
                                self.end_headers()
                                return
                            reply = mock_state.get(
                                "test_signal",
                                {
                                    "active": False,
                                    "running": True,
                                    "channelCount": 12,
                                    "waveform": "pink",
                                    "channel": 0,
                                    "frequencyHz": 1000.0,
                                    "levelDbfs": -20.0,
                                    "remainingSeconds": 0,
                                    "leaseSeconds": 60,
                                    "error": None,
                                },
                            )
                        else:
                            self.send_response(404)
                            self.send_header("Content-Length", "0")
                            self.send_header("Connection", "close")
                            self.end_headers()
                            return
                        encoded_reply = json.dumps(reply).encode("utf-8")
                        self.send_response(200)
                        self.send_header("Content-Type", "application/json")
                        self.send_header("Content-Length", str(len(encoded_reply)))
                        self.send_header("Connection", "close")
                        self.end_headers()
                        self.wfile.write(encoded_reply)

                mock_server = http.server.HTTPServer(
                    ("127.0.0.1", 0), MockBackendHandler
                )
                mock_thread = threading.Thread(
                    target=mock_server.serve_forever, daemon=True
                )
                mock_thread.start()
                try:
                    (home / "runtime.json").write_text(
                        json.dumps(
                            {
                                "pid": 1,
                                "scheduler": "zig",
                                "port": mock_server.server_address[1],
                                "token": mock_token,
                            }
                        ),
                        encoding="utf-8",
                    )
                    live_status = get("/api/web/status")
                    assert (
                        live_status["activeConfigurationRevision"]
                        == offline_apply["revision"]
                    )
                    assert live_status["pendingConfigurationRevision"] is None
                    assert live_status["dspReloadError"] is None

                    # Structural edit must be rejected by live apply with 409.
                    structural_cfg = {
                        **offline_apply["config"],
                        "driver": "asio:{11111111-1111-1111-1111-111111111111}",
                    }
                    code, body, _ = request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": offline_apply["revision"],
                                "config": structural_cfg,
                            }
                        ),
                        headers,
                    )
                    assert code == 409, (code, body)
                    assert json.loads(body)["error"] == (
                        "RestartRequiredForStructuralChange"
                    )
                    assert len(mock_state["reloads"]) == 0

                    # Live-safe DSP edit before host confirmation returns live-pending
                    # and keeps activeConfigurationRevision on prior revision.
                    live_cfg = {
                        **offline_apply["config"],
                        "master": 0.65,
                        "outputProcessing": {
                            "bypass": False,
                            "limiter": {
                                "enabled": True,
                                "ceiling": 0.9,
                                "releaseMs": 40,
                                "lookaheadFrames": 120,
                            },
                        },
                    }
                    code, body, _ = request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": offline_apply["revision"],
                                "config": live_cfg,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    pending = json.loads(body)
                    assert pending["apply"] == "live-pending"
                    assert pending["appliedLive"] is False
                    assert pending["pendingLive"] is True
                    assert (
                        pending["activeConfigurationRevision"]
                        == offline_apply["revision"]
                    )
                    assert (
                        pending["pendingConfigurationRevision"] == pending["revision"]
                    )
                    assert pending["dspReloadError"] is None
                    assert len(mock_state["reloads"]) == 1
                    pending_status = get("/api/web/status")
                    assert (
                        pending_status["activeConfigurationRevision"]
                        == offline_apply["revision"]
                    )
                    assert (
                        pending_status["pendingConfigurationRevision"]
                        == pending["revision"]
                    )

                    # Consecutive second live save while first is pending, then host confirms second.
                    mock_state["mode"] = "apply"
                    live_cfg_v2 = {**live_cfg, "master": 0.55}
                    code, body, _ = request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": pending["revision"],
                                "config": live_cfg_v2,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    applied = json.loads(body)
                    assert applied["apply"] == "live-applied"
                    assert applied["appliedLive"] is True
                    assert applied["pendingLive"] is False
                    assert applied["activeConfigurationRevision"] == applied["revision"]
                    assert applied["pendingConfigurationRevision"] is None
                    assert len(mock_state["reloads"]) == 2
                    assert (
                        get("/api/web/status")["activeConfigurationRevision"]
                        == applied["revision"]
                    )

                    # Failed live apply preserves prior activeConfigurationRevision and reports error.
                    mock_state["mode"] = "fail"
                    failed_cfg = {**live_cfg_v2, "master": 0.45}
                    code, body, _ = request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": applied["revision"],
                                "config": failed_cfg,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    failed_apply = json.loads(body)
                    assert failed_apply["apply"] == "live-failed"
                    assert failed_apply["appliedLive"] is False
                    assert failed_apply["pendingLive"] is False
                    assert (
                        failed_apply["activeConfigurationRevision"]
                        == applied["revision"]
                    )
                    assert failed_apply["dspReloadError"] == "NoDspPipelineAvailable"
                    failed_status = get("/api/web/status")
                    assert (
                        failed_status["activeConfigurationRevision"]
                        == applied["revision"]
                    )
                    assert failed_status["dspReloadError"] == "NoDspPipelineAvailable"

                    # Save-only structural edit keeps activeConfigurationRevision on prior rev.
                    code, body, _ = request(
                        "PUT",
                        "/api/web/config/playback",
                        json.dumps(
                            {
                                "revision": failed_apply["revision"],
                                "config": structural_cfg,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    drifted = json.loads(body)
                    assert drifted["revision"] != applied["revision"]
                    assert (
                        get("/api/web/status")["activeConfigurationRevision"]
                        == applied["revision"]
                    )
                    checks.append("live-dsp-apply-and-active-revision-tracking")

                    # Live WASAPI calibration edits (lsac.trim and lsac.delayFrames) must apply live
                    # with HTTP 200 while structural WASAPI edits still return HTTP 409.
                    wasapi_live_base = {
                        "outputBackend": "wasapi",
                        "outputLayout": "7.1.4",
                        "sampleRate": 48000,
                        "renderer": "roar",
                        "mode": "olr",
                        "wasapi": {
                            "endpointId": "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}",
                            "mode": "shared",
                            "periodFrames": 480,
                        },
                        "lsac": {
                            "enabled": True,
                            "filterFile": "C:/fixture/filters.nbf",
                            "trim": [1.0, 1.0],
                            "delayFrames": [0, 0],
                        },
                    }
                    saved_path.write_text(
                        json.dumps(wasapi_live_base), encoding="utf-8"
                    )
                    wasapi_web = get("/api/web/config/playback")
                    assert wasapi_web["validationError"] is None, wasapi_web
                    mock_state["session_state"] = "running"
                    mock_state["mode"] = "apply"
                    mock_state["active_rev"] = wasapi_web["revision"]
                    mock_state["pending_rev"] = None
                    mock_state["dsp_error"] = None
                    mock_state["playback"] = {
                        **wasapi_live_base,
                        "bridgeDll": str(
                            root / "build/nsp-product/runtime/release/nsp_croksor.dll"
                        ),
                        "wasapi": {
                            **wasapi_live_base["wasapi"],
                            "dllPath": str(wasapi_dll),
                        },
                    }
                    reloads_before_wasapi = len(mock_state["reloads"])
                    wasapi_calibrated = {
                        **wasapi_live_base,
                        "lsac": {
                            **wasapi_live_base["lsac"],
                            "trim": [0.95, 1.0],
                            "delayFrames": [4, 2],
                        },
                    }
                    code, body, _ = request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": wasapi_web["revision"],
                                "config": wasapi_calibrated,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    wasapi_applied = json.loads(body)
                    assert wasapi_applied["apply"] == "live-applied", wasapi_applied
                    assert wasapi_applied["appliedLive"] is True, wasapi_applied
                    assert (
                        wasapi_applied["activeConfigurationRevision"]
                        == wasapi_applied["revision"]
                    )
                    assert len(mock_state["reloads"]) == reloads_before_wasapi + 1
                    assert mock_state["reloads"][-1]["playback"]["lsac"]["trim"] == [
                        0.95,
                        1.0,
                    ]
                    assert mock_state["reloads"][-1]["playback"]["lsac"][
                        "delayFrames"
                    ] == [4, 2]
                    for structural_delta in (
                        {
                            "wasapi": {
                                **wasapi_calibrated["wasapi"],
                                "endpointId": "{0.0.0.00000000}.{11111111-1111-1111-1111-111111111111}",
                            }
                        },
                        {
                            "wasapi": {
                                **wasapi_calibrated["wasapi"],
                                "mode": "exclusive",
                            }
                        },
                        {
                            "wasapi": {
                                **wasapi_calibrated["wasapi"],
                                "periodFrames": 240,
                            }
                        },
                        {
                            "lsac": {
                                **wasapi_calibrated["lsac"],
                                "filterFile": "C:/fixture/other.nbf",
                            }
                        },
                    ):
                        code, body, _ = request(
                            "POST",
                            "/api/web/dsp/apply",
                            json.dumps(
                                {
                                    "revision": wasapi_applied["revision"],
                                    "config": {**wasapi_calibrated, **structural_delta},
                                }
                            ),
                            headers,
                        )
                        assert code == 409, (structural_delta, code, body)
                        assert (
                            json.loads(body)["error"]
                            == "RestartRequiredForStructuralChange"
                        ), (structural_delta, body)
                    checks.append(
                        "wasapi-live-calibration-apply-and-structural-rejection"
                    )

                    # Minimal config omitting module paths starts cleanly via control.zig
                    # and reports its first activeConfigurationRevision equal to Web's raw file revision.
                    minimal_raw = (
                        '{\n  "outputBackend": "asio",\n'
                        '  "driver": "asio:test",\n'
                        '  "master": 0.5\n}\n'
                    )
                    saved_path.write_text(minimal_raw, encoding="utf-8")
                    minimal_web = get("/api/web/config/playback")
                    assert minimal_web["validationError"] is None, minimal_web
                    minimal_web_rev = minimal_web["revision"]
                    assert (
                        minimal_web_rev
                        == hashlib.sha256(saved_path.read_bytes()).hexdigest()
                    )
                    mock_state["session_state"] = "idle"
                    mock_state["active_rev"] = None
                    mock_state["pending_rev"] = None
                    mock_state["dsp_error"] = None
                    mock_state["playback"] = None
                    inferred_root = Path(args.host).resolve().parents[2]
                    start_res = subprocess.run(
                        [
                            str(Path(args.host).resolve()),
                            "start",
                            "--owner-pid",
                            str(os.getpid()),
                            "--endpoint",
                            "fixture",
                            "--playback-config",
                            str(saved_path),
                            "--root",
                            str(inferred_root),
                            "--home",
                            str(home),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=15,
                    )
                    assert start_res.returncode == 11, (
                        start_res.returncode,
                        start_res.stdout,
                        start_res.stderr,
                    )
                    assert len(mock_state["starts"]) == 1
                    started_payload = mock_state["starts"][0]
                    assert started_payload["playbackRevision"] == minimal_web_rev
                    assert (
                        Path(started_payload["playback"]["bridgeDll"]).resolve()
                        == (
                            inferred_root
                            / "build/nsp-product/runtime/release/nsp_croksor.dll"
                        ).resolve()
                    )
                    assert (
                        Path(started_payload["playback"]["asioDll"]).resolve()
                        == (
                            inferred_root
                            / "build/backend-relocation-20261022/asio/NSP.AsioOutput.dll"
                        ).resolve()
                    )
                    first_status = get("/api/web/status")
                    assert (
                        first_status["activeConfigurationRevision"] == minimal_web_rev
                    )

                    # Live DSP apply also supports omitted module paths and rejects untrusted paths.
                    mock_state["session_state"] = "running"
                    mock_state["mode"] = "apply"
                    mock_state["playback"] = {
                        **started_payload["playback"],
                        "bridgeDll": str(
                            root / "build/nsp-product/runtime/release/nsp_croksor.dll"
                        ),
                        "asioDll": str(
                            root
                            / "build/backend-relocation-20261022/asio/NSP.AsioOutput.dll"
                        ),
                    }
                    code, body, _ = request(
                        "POST",
                        "/api/web/dsp/apply",
                        json.dumps(
                            {
                                "revision": minimal_web_rev,
                                "config": {
                                    "outputBackend": "asio",
                                    "driver": "asio:test",
                                    "master": 0.65,
                                },
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    applied_minimal = json.loads(body)
                    assert applied_minimal["apply"] == "live-applied"
                    assert (
                        applied_minimal["activeConfigurationRevision"]
                        == applied_minimal["revision"]
                    )
                    assert (
                        request(
                            "POST",
                            "/api/web/dsp/apply",
                            json.dumps(
                                {
                                    "revision": applied_minimal["revision"],
                                    "config": {
                                        "outputBackend": "asio",
                                        "bridgeDll": "C:/fixture/evil.dll",
                                        "driver": "asio:test",
                                        "master": 0.6,
                                    },
                                }
                            ),
                            headers,
                        )[0]
                        == 400
                    )
                    checks.append(
                        "minimal-config-start-revision-parity-and-live-dsp-confinement"
                    )

                    # Named DSP presets: auth, path traversal/reserved name/untrusted DLL rejection,
                    # CRUD, live-compatible activation via reload-dsp, and structural restart-required activation.
                    daytime_cfg = {
                        "outputBackend": "asio",
                        "driver": "asio:test",
                        "master": 0.9,
                        "outputProcessing": {
                            "bypass": False,
                            "limiter": {
                                "enabled": True,
                                "ceiling": 0.99,
                                "releaseMs": 50,
                                "lookaheadFrames": 0,
                            },
                        },
                    }
                    late_night_cfg = {
                        "outputBackend": "asio",
                        "driver": "asio:test",
                        "master": 0.55,
                        "outputProcessing": {
                            "bypass": False,
                            "limiter": {
                                "enabled": True,
                                "ceiling": 0.85,
                                "releaseMs": 120,
                                "lookaheadFrames": 48,
                            },
                        },
                    }
                    structural_preset_cfg = {
                        "outputBackend": "asio",
                        "driver": "asio:{22222222-2222-2222-2222-222222222222}",
                        "master": 0.7,
                    }
                    # Auth & Origin enforcement on PUT / POST / DELETE preset routes.
                    assert (
                        request(
                            "PUT",
                            "/api/web/presets/Daytime",
                            json.dumps({"config": daytime_cfg}),
                            {"Content-Type": "application/json"},
                        )[0]
                        == 403
                    )
                    assert (
                        request(
                            "PUT",
                            "/api/web/presets/Daytime",
                            json.dumps({"config": daytime_cfg}),
                            {**headers, "Origin": "https://evil.example"},
                        )[0]
                        == 403
                    )
                    assert (
                        request(
                            "DELETE",
                            "/api/web/presets/Daytime",
                            "",
                            {"Content-Type": "application/json"},
                        )[0]
                        == 403
                    )
                    assert (
                        request(
                            "POST",
                            "/api/web/presets/Daytime/activate",
                            "{}",
                            {"Content-Type": "application/json"},
                        )[0]
                        == 403
                    )
                    # Reject path traversal, control chars, reserved Windows names, and untrusted DLL paths.
                    for bad_name in (
                        "..",
                        "../escape",
                        "%2e%2e",
                        "foo%2fbar",
                        "foo%5cbar",
                        "bad%0aname",
                        "CON",
                        "nul.json",
                        "COM1",
                    ):
                        code, body, _ = request(
                            "PUT",
                            f"/api/web/presets/{bad_name}",
                            json.dumps({"config": daytime_cfg}),
                            headers,
                        )
                        assert code == 400, (bad_name, code, body)
                        assert json.loads(body)["error"] == "InvalidPresetName", (
                            bad_name,
                            body,
                        )
                    code, body, _ = request(
                        "PUT",
                        "/api/web/presets/Untrusted",
                        json.dumps(
                            {
                                "config": {
                                    **daytime_cfg,
                                    "bridgeDll": "C:/fixture/evil.dll",
                                }
                            }
                        ),
                        headers,
                    )
                    assert code == 400, (code, body)
                    assert json.loads(body)["error"] == "UntrustedModulePath", body
                    assert not (home / "presets" / "Untrusted.json").exists()

                    # Save three presets: Daytime, Late-Night Limiter, and Structural.
                    for pname, pcfg in (
                        ("Daytime", daytime_cfg),
                        ("Late-Night%20Limiter", late_night_cfg),
                        ("Structural", structural_preset_cfg),
                    ):
                        code, body, _ = request(
                            "PUT",
                            f"/api/web/presets/{pname}",
                            json.dumps({"config": pcfg}),
                            headers,
                        )
                        assert code == 200, (pname, code, body)

                    # Create-only semantics: duplicate and case-only collisions return 409 without modifying existing file.
                    daytime_path = home / "presets" / "Daytime.json"
                    daytime_before = daytime_path.read_bytes()
                    for dup_name in ("Daytime", "daytime", "DAYTIME"):
                        code, body, _ = request(
                            "PUT",
                            f"/api/web/presets/{dup_name}",
                            json.dumps({"config": {**daytime_cfg, "master": 0.42}}),
                            headers,
                        )
                        assert code == 409, (dup_name, code, body)
                        assert json.loads(body)["error"] == "PresetAlreadyExists", (
                            dup_name,
                            body,
                        )
                        assert daytime_path.read_bytes() == daytime_before
                    # Explicit overwrite=true updates the existing preset.
                    code, body, _ = request(
                        "PUT",
                        "/api/web/presets/Daytime",
                        json.dumps(
                            {
                                "config": {**daytime_cfg, "master": 0.92},
                                "overwrite": True,
                            }
                        ),
                        headers,
                    )
                    assert code == 200, (code, body)
                    assert json.loads(daytime_path.read_text())["master"] == 0.92
                    # Restore Daytime master back to 0.9 with explicit overwrite.
                    code, body, _ = request(
                        "PUT",
                        "/api/web/presets/Daytime",
                        json.dumps({"config": daytime_cfg, "overwrite": True}),
                        headers,
                    )
                    assert code == 200, (code, body)

                    fetched = get("/api/web/presets/Late-Night%20Limiter")
                    assert fetched["name"] == "Late-Night Limiter"
                    assert fetched["config"]["master"] == 0.55
                    assert fetched["validationError"] is None

                    listed = get("/api/web/presets")
                    assert listed["sessionRunning"] is True
                    by_name = {item["name"]: item for item in listed["presets"]}
                    assert set(by_name.keys()) == {
                        "Daytime",
                        "Late-Night Limiter",
                        "Structural",
                    }
                    assert by_name["Daytime"]["liveCompatible"] is True
                    assert by_name["Late-Night Limiter"]["liveCompatible"] is True
                    assert by_name["Structural"]["liveCompatible"] is False

                    # Stale revision activation is rejected with 409 before modifying playback.json or playback.json.bak.
                    reloads_before_stale = len(mock_state["reloads"])
                    playback_before_stale = saved_path.read_bytes()
                    backup_before_stale = (
                        backup_path.read_bytes() if backup_path.exists() else None
                    )
                    code, body, _ = request(
                        "POST",
                        "/api/web/presets/Late-Night%20Limiter/activate",
                        json.dumps({"revision": "0" * 64}),
                        headers,
                    )
                    assert code == 409, (code, body)
                    assert json.loads(body)["error"] == "RevisionConflict", body
                    assert saved_path.read_bytes() == playback_before_stale
                    assert (
                        backup_path.read_bytes() if backup_path.exists() else None
                    ) == backup_before_stale
                    assert len(mock_state["reloads"]) == reloads_before_stale

                    # Missing revision body is rejected with 400 before modifying either file.
                    code, body, _ = request(
                        "POST",
                        "/api/web/presets/Late-Night%20Limiter/activate",
                        "{}",
                        headers,
                    )
                    assert code == 400, (code, body)
                    assert saved_path.read_bytes() == playback_before_stale
                    assert (
                        backup_path.read_bytes() if backup_path.exists() else None
                    ) == backup_before_stale
                    assert len(mock_state["reloads"]) == reloads_before_stale

                    # Activate live-compatible preset -> backs up playback.json, writes preset, calls reload-dsp.
                    current_playback = get("/api/web/config/playback")
                    reloads_before = len(mock_state["reloads"])
                    before_activate_bytes = saved_path.read_bytes()
                    code, body, _ = request(
                        "POST",
                        "/api/web/presets/Late-Night%20Limiter/activate",
                        json.dumps({"revision": current_playback["revision"]}),
                        headers,
                    )
                    assert code == 200, (code, body)
                    activated = json.loads(body)
                    assert activated["apply"] == "live-applied"
                    assert activated["appliedLive"] is True
                    assert activated["requiresRestart"] is False
                    assert activated["preset"] == "Late-Night Limiter"
                    assert (
                        activated["activeConfigurationRevision"]
                        == activated["revision"]
                    )
                    assert len(mock_state["reloads"]) == reloads_before + 1
                    assert backup_path.read_bytes() == before_activate_bytes
                    assert json.loads(saved_path.read_text())["master"] == 0.55

                    # Active flag reflects the newly active preset.
                    listed_after = get("/api/web/presets")
                    by_name_after = {
                        item["name"]: item for item in listed_after["presets"]
                    }
                    assert by_name_after["Late-Night Limiter"]["active"] is True
                    assert by_name_after["Daytime"]["active"] is False

                    # Activate structurally different preset -> writes playback.json, does NOT call reload-dsp.
                    reloads_before_struct = len(mock_state["reloads"])
                    code, body, _ = request(
                        "POST",
                        "/api/web/presets/Structural/activate",
                        json.dumps({"revision": activated["revision"]}),
                        headers,
                    )
                    assert code == 200, (code, body)
                    struct_res = json.loads(body)
                    assert struct_res["apply"] == "restart-required"
                    assert struct_res["appliedLive"] is False
                    assert struct_res["requiresRestart"] is True
                    assert struct_res["liveCompatible"] is False
                    assert len(mock_state["reloads"]) == reloads_before_struct
                    assert (
                        json.loads(saved_path.read_text())["driver"]
                        == "asio:{22222222-2222-2222-2222-222222222222}"
                    )

                    # Delete preset and verify 404 thereafter.
                    code, body, _ = request(
                        "DELETE", "/api/web/presets/Structural", "", headers
                    )
                    assert code == 200 and json.loads(body)["deleted"] is True
                    assert request("GET", "/api/web/presets/Structural")[0] == 404
                    assert (
                        request("DELETE", "/api/web/presets/Structural", "", headers)[0]
                        == 404
                    )
                    checks.append("named-dsp-presets-crud-live-reload-and-guardrails")

                    # Test-signal routes: auth + origin enforcement, start/status/stop, ceiling validation, zero playback.json writes.
                    saved_before_test = saved_path.read_text(encoding="utf-8")
                    assert request("GET", "/api/web/test-signal/status")[0] == 403
                    assert (
                        request(
                            "POST",
                            "/api/web/test-signal/start",
                            json.dumps(
                                {
                                    "waveform": "pink",
                                    "channel": 2,
                                    "levelDbfs": -20.0,
                                }
                            ),
                            {"Content-Type": "application/json"},
                        )[0]
                        == 403
                    )
                    assert (
                        request(
                            "POST",
                            "/api/web/test-signal/stop",
                            "{}",
                            {"Content-Type": "application/json"},
                        )[0]
                        == 403
                    )
                    assert (
                        request(
                            "GET",
                            "/api/web/test-signal/status",
                            "",
                            {**headers, "Origin": "https://evil.example"},
                        )[0]
                        == 403
                    )
                    assert (
                        request(
                            "POST",
                            "/api/web/test-signal/start",
                            json.dumps(
                                {
                                    "waveform": "pink",
                                    "channel": 2,
                                    "levelDbfs": -5.0,
                                }
                            ),
                            headers,
                        )[0]
                        == 400
                    )
                    code, body, _ = request(
                        "POST",
                        "/api/web/test-signal/start",
                        json.dumps(
                            {
                                "waveform": "pink",
                                "channel": 2,
                                "frequencyHz": 1000.0,
                                "levelDbfs": -20.0,
                            }
                        ),
                        headers,
                    )
                    assert code == 200
                    started_sig = json.loads(body)
                    assert started_sig["active"] is True
                    assert started_sig["channel"] == 2
                    code, body, _ = request(
                        "GET", "/api/web/test-signal/status", "", headers
                    )
                    assert code == 200 and json.loads(body)["active"] is True
                    # Stop IPC failure while session is running must return 503 (never 200 active=false).
                    mock_state["fail_test_signal_stop"] = True
                    code, body, _ = request(
                        "POST", "/api/web/test-signal/stop", "{}", headers
                    )
                    assert code == 503
                    assert json.loads(body)["error"] == "TestSignalStopFailed"
                    code, body, _ = request(
                        "GET", "/api/web/test-signal/status", "", headers
                    )
                    assert code == 200 and json.loads(body)["active"] is True
                    # Status IPC failure must also return 503 instead of fabricating active=false.
                    mock_state["fail_test_signal_status"] = True
                    code, body, _ = request(
                        "GET", "/api/web/test-signal/status", "", headers
                    )
                    assert code == 503
                    assert json.loads(body)["error"] == "TestSignalUnavailable"
                    # Retry Stop after backend IPC recovers -> confirmed 200 active=false.
                    mock_state["fail_test_signal_stop"] = False
                    mock_state["fail_test_signal_status"] = False
                    code, body, _ = request(
                        "POST", "/api/web/test-signal/stop", "{}", headers
                    )
                    assert code == 200 and json.loads(body)["active"] is False
                    assert saved_path.read_text(encoding="utf-8") == saved_before_test
                    checks.append("test-signal-routes-auth-and-transient-isolation")
                finally:
                    mock_server.shutdown()
                    mock_server.server_close()
                    mock_thread.join(timeout=2)
                    (home / "runtime.json").unlink(missing_ok=True)
                # Absent backend/session (no runtime.json) confirms silence with HTTP 200 active=false.
                code, body, _ = request(
                    "POST", "/api/web/test-signal/stop", "{}", headers
                )
                assert code == 200
                absent_stop = json.loads(body)
                assert (
                    absent_stop["active"] is False and absent_stop["running"] is False
                )
                checks.append("test-signal-stop-failure-retry-and-absent-session")
            finally:
                host.terminate()
                host.wait(timeout=5)
        # No persistent orphan when its FSA owner exits (uses a harmless child).
        owner = subprocess.Popen(["python", "-c", "import time; time.sleep(30)"])
        try:
            with subprocess.Popen(
                command + ["--owner-pid", str(owner.pid)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            ) as host:
                try:
                    for _ in range(60):
                        try:
                            get("/api/web/bootstrap")
                            break
                        except OSError:
                            time.sleep(0.05)
                    owner.terminate()
                    owner.wait(timeout=5)
                    assert host.wait(timeout=5) == 0, host.stderr.read()
                    checks.append("host-exits-with-owner")
                finally:
                    if host.poll() is None:
                        host.terminate()
                        host.wait(timeout=5)
        finally:
            if owner.poll() is None:
                owner.terminate()
                owner.wait(timeout=5)
    result = {
        "passed": True,
        "count": len(checks),
        "checks": checks,
        "audioDevicesOpened": False,
    }
    Path(args.report).write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
