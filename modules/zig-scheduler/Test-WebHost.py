"""Isolated HTTP contract tests; never starts a capture/renderer/ASIO session."""

import argparse
import hashlib
import http.client
import json
from pathlib import Path
import socket
import subprocess
import tempfile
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
                pcm = root / "build/pcm-capture-v1"
                for key, name in [
                    ("captureDll", "NSP.PcmCapture.dll"),
                    ("ingressDll", "NSP.PcmIngress.dll"),
                ]:
                    expected = pcm / name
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
                wasapi_switched = {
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
                        {"revision": current["revision"], "config": wasapi_switched}
                    ),
                    headers,
                )
                assert code == 200, body
                assert backup_path.read_bytes() == pre_wasapi_bytes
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
                            "dllPath": "C:/fixture/NSP.WasapiOutput.dll",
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
                    assert wasapi_valid["outputLayout"] == "7.1.4"
                    assert wasapi_valid["deviceOutputLayout"] == "2.0"
                    assert wasapi_valid["sourceChannels"] == 2
                    reloaded = get("/api/web/config/playback")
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
                for pcm, archive in (
                    (False, False),
                    (True, False),
                    (False, True),
                    (True, True),
                ):
                    current = get("/api/web/config/playback")
                    config["recording"] = {"pcm": pcm, "telemetrySnapshots": archive}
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
                        "captureDll": str(pcm / "NSP.PcmCapture.dll"),
                        "ingressDll": str(pcm / "NSP.PcmIngress.dll"),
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
