# Native Spatial Pipe

English · [简体中文](README.zh-CN.md)

Native Spatial Pipe (NSP) routes Windows spatial audio to a multichannel playback system. It combines audio objects and their position metadata with PCM input, then renders the scene for ASIO, audio over IP (AoIP) or experimental stereo playback over WASAPI.

**[Windows x64 developer preview · v0.1.0-preview.2](https://github.com/creep-crow/NativeSpatialPipe/releases/tag/v0.1.0-preview.2)** · [Build guide](docs/build.md) · [Capture compatibility](docs/capture-compatibility.md) · [Documentation](docs/README.md)

![Spatial Audio Observatory showing objects and channel levels](docs/assets/spatial-audio-preview-hd.png)

## Downloads

This preview includes staged build files for developers. **There is no installer.** Installation, upgrades, device routing and audible playback have not been verified on physical hardware. Extract the archives into separate empty directories and keep existing installations intact.

| File | Contents |
| --- | --- |
| [Windows x64 build](https://github.com/creep-crow/NativeSpatialPipe/releases/download/v0.1.0-preview.2/NativeSpatialPipe-v0.1.0-preview.2-windows-x64.zip) | Native binaries, web assets, capture profiles, release manifest and notices |
| [Corresponding source](https://github.com/creep-crow/NativeSpatialPipe/releases/download/v0.1.0-preview.2/NativeSpatialPipe-v0.1.0-preview.2-corresponding-source.zip) | Project source plus dependency sources including MinHook, patched ROAR and Cargo crates |
| [SHA256SUMS](https://github.com/creep-crow/NativeSpatialPipe/releases/download/v0.1.0-preview.2/SHA256SUMS) | SHA-256 digests for both ZIP files |

To verify a download, run the following in PowerShell from the download directory. Compare the hash for each filename with its entry in `SHA256SUMS`.

```powershell
Get-FileHash .\NativeSpatialPipe-v0.1.0-preview.2-*.zip -Algorithm SHA256
Get-Content .\SHA256SUMS
```

## Explore the visualizer

You can explore the Spatial Audio Observatory with simulated objects and meters before setting up a device. From the source directory containing `modules` and `contracts`, run the read-only preview server with Python 3.

```powershell
python .\modules\visualization-frontend\serve.py
```

Open [the demo](http://127.0.0.1:8765/#demo) in a browser. Press Ctrl+C in the terminal to stop the server. The demo uses simulated data and does not start audio capture.

For a configured runtime, use **Open Web UI** or **Configuration** in the Final Spatial Audio (FSA) tray menu. The Observatory opens in live mode and shows the connection state when telemetry is unavailable. The configuration page can apply supported DSP changes during playback and shows which settings are active.

## Audio paths in this preview

| Path | Behavior |
| --- | --- |
| Capture and rendering | PCM input at 44.1, 48 or 96 kHz feeds the 48 kHz renderer. Supported 14- and 16-channel layouts fold into a 7.1.4 bed. Croksor integrates the patched ROAR 1.1 renderer. LIRA is an alternative backend. |
| ASIO | Use the device manufacturer's driver. Clock tracking accounts for underruns, and output ramps smooth transitions into and out of silence. |
| Inferno AoIP | Configure the receiver subscriptions for your network. Adaptive resampling compensates for clock differences between endpoints. |
| WASAPI | The experimental LSAC path renders 7.1.4 to stereo using a measurement filter matched to your setup. Exclusive mode accepts periods of 128–1920 frames. |
| Output processing | The limiter uses true-peak detection. Integer conversion to 16-bit output applies TPDF dither. |

See the [routing guide](docs/user-guide.md), [LSAC requirements](docs/lsac-adapter.md) and [runtime architecture](docs/runtime-details.md) for details.

## Build from source

Prepare the pinned dependencies in the [Windows build guide](docs/build.md). From the repository root, use an x64 Python executable on Windows.

```powershell
./tools/Build-Product.ps1 -Python (Get-Command python.exe).Source -MediaFoundation -PcmCapture -BrowserIdentity -Wasapi
```

The build stages the scheduler and web assets under `build/nsp-product` and FSA under `build/fsa-integration/bin`. Keep the source tree and prepared dependencies available. Browser identity uses Node.js from `PATH` or `-NodeExe`. The optional `-WasapiUpmix` build requires OpenVINO. Inference models and LSAC measurement filters are supplied separately.

![Native Spatial Pipe architecture](docs/assets/architecture.svg#gh-light-mode-only)
![Native Spatial Pipe architecture](docs/assets/architecture-dark.svg#gh-dark-mode-only)

## Credits and licensing

This fork is based on [BestGreed/NativeSpatialPipe](https://github.com/BestGreed/NativeSpatialPipe). Original NSP code and documentation use [Apache-2.0](LICENSE). Components and artwork retain their respective terms. See [license scope](LICENSING.md) and [third-party notices](THIRD_PARTY_NOTICES.md).
