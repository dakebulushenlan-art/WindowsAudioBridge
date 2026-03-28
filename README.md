# WAB130 Virtual ASIO Bridge (Starter)

This repository is a starter implementation plan and code skeleton for a Windows virtual ASIO bridge intended to replace Dolby Audio Bridge in a narrow workflow:

- 130 ASIO output channels exposed to DAW (for example, Pro Tools Playback Engine)
- 130 ASIO input channels exposed to Dolby Atmos Renderer
- audio forwarding between output and input channels with no extra features

## Important constraints

This project cannot ship a real production ASIO driver without:

- Steinberg ASIO SDK (license required, manual download)
- a valid Windows driver strategy (user-mode ASIO DLL only vs kernel virtual endpoint + ASIO wrapper)
- compatibility testing on the exact Pro Tools + Dolby Atmos Renderer versions

This starter focuses on architecture and a compilable core routing engine, then incrementally adds real ASIO integration.

## Phased roadmap

1. **Phase 0 - Skeleton (done in this commit)**
   - repo structure
   - channel matrix/ringbuffer core
   - driver abstraction placeholder
2. **Phase 1 - ASIO SDK integration**
   - plug in real `IASIO` implementation
   - expose 130 in / 130 out channels and names
3. **Phase 2 - Callback and transport**
   - stable buffer switching
   - sample position/time info
   - start/stop/reset behavior
4. **Phase 3 - Multi-client bridge behavior**
   - robust routing for DAW -> Renderer workflow
   - lock strategy and underrun handling
5. **Phase 4 - Packaging and deployment**
   - installer, registration, logs
   - compatibility test matrix

## Build (core harness)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022"
cmake --build build --config Release
```

The current build creates a console harness to validate the routing core. Real ASIO driver entrypoints are intentionally stubbed until SDK wiring is added.

## Build ASIO driver DLL (new)

The repository now includes a first ASIO COM DLL skeleton target: `wab_asio130`.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -DWAB_BUILD_ASIO_DRIVER=ON
cmake --build build --config Release
```

Expected DLL output:

```text
build/Release/WabAsio130.dll
```

Register (admin shell):

```powershell
regsvr32 build\Release\WabAsio130.dll
```

Unregister:

```powershell
regsvr32 /u build\Release\WabAsio130.dll
```

Quick helper scripts:

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\register-driver.ps1
powershell -ExecutionPolicy Bypass -File .\scripts\unregister-driver.ps1
```

## Functional test checklist (your workflow)

1. Build with `-DWAB_BUILD_ASIO_DRIVER=ON`.
2. Register `WabAsio130.dll` as admin.
3. Launch Pro Tools, choose `WAB130 ASIO Bridge` as Playback Engine.
4. Route session outputs to driver output channels.
5. Launch Dolby Atmos Renderer, choose `WAB130 ASIO Bridge` as input.
6. Verify signal arrives on matching channel numbers (`Out n -> In n`).

Notes:

- first signal appears with one ASIO block latency (expected)
- current supported sample rates are 44.1k and 48k
- bridge path is intentionally minimal and does no format conversion

## Proxy mode (new)

The driver now supports a proxy path for DAR monitoring:

- enumerates installed ASIO drivers and loads one physical driver in background
- uses physical driver callback as the master clock source when available
- forwards the virtual driver output channels `1..12` to physical driver outputs `1..12`

Selection rule:

- set environment variable `WAB_PROXY_TARGET` to physical ASIO driver name
- if not set, first non-WAB ASIO driver is selected automatically

Example:

```powershell
$env:WAB_PROXY_TARGET = "RME Fireface USB ASIO"
```

Routing variables (all optional, 0-based):

- `WAB_PROXY_SRC_START` : virtual output start channel index (default `0`)
- `WAB_PROXY_DST_START` : hardware output start channel index (default `0`)
- `WAB_PROXY_ROUTE_CHANNELS` : channel count to copy (default `12`)

Example for DAR headphone path on channels 127/128 to hardware out 1/2:

```powershell
$env:WAB_PROXY_TARGET = "Universal Audio Volt"
$env:WAB_PROXY_SRC_START = "126"
$env:WAB_PROXY_DST_START = "0"
$env:WAB_PROXY_ROUTE_CHANNELS = "2"
```

You can call the driver control panel from host to show detected driver names.

## Notes on SDK source

- ASIO SDK copy is cloned to `third_party/asio_sdk`
- keep reviewing SDK license before distribution
- current DLL includes cross-process shared-memory bridge and COM registration exports
